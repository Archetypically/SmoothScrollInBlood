/* Windows WH_MOUSE_LL hook, high-resolution waitable timer, and SendInput shim.
 *
 * Safety invariants:
 * - HookContext and callback pointers live in thread-local storage ONLY while
 *   ssb_hook_run is active and are cleared after UnhookWindowsHookEx before return.
 * - LowLevelMouseProc performs no I/O and no SendInput to respect LowLevelHooksTimeout.
 * - Observed-event logging and SendInput run on the message loop right after the hook returns. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#include <windows.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ssb_hook.h"

#define SSB_PROC_CACHE_SIZE 16u
#define SSB_PROC_CACHE_TTL_MS 2000u
#define SSB_PROC_NAME_MAX 96u
#define SSB_LOG_RING_SIZE 32u

typedef struct {
    DWORD pid;
    ULONGLONG expires_ms;
    uint8_t name[SSB_PROC_NAME_MAX];
    size_t name_len;
} ssb_proc_entry_t;

typedef struct {
    int32_t delta;
    uint32_t horizontal;
    uint32_t flags;
    uint32_t pid;
    int32_t action;
    uint8_t proc[SSB_PROC_NAME_MAX];
    size_t proc_len;
} ssb_log_entry_t;

static volatile LONG g_active_tid = 0;

static __declspec(thread) ssb_wheel_cb_t t_on_wheel = NULL;
static __declspec(thread) ssb_hook_context_t *t_ctx = NULL;
static __declspec(thread) bool t_need_tick = false;
static __declspec(thread) LARGE_INTEGER t_qpc_freq = { 0 };
static __declspec(thread) ssb_proc_entry_t t_proc_cache[SSB_PROC_CACHE_SIZE];
static __declspec(thread) uint32_t t_proc_cache_next = 0u;
static __declspec(thread) ssb_log_entry_t t_log_ring[SSB_LOG_RING_SIZE];
static __declspec(thread) uint32_t t_log_head = 0u;
static __declspec(thread) uint32_t t_log_tail = 0u;

static uint64_t ssb_qpc_ticks_to_us(uint64_t ticks, uint64_t freq) {
    if (freq == 0u) {
        return 0u;
    }
    /* Split whole seconds and remainder to avoid 64-bit multiplication overflow. */
    uint64_t secs = ticks / freq;
    uint64_t rem = ticks % freq;
    return secs * UINT64_C(1000000) + (rem * UINT64_C(1000000)) / freq;
}

static uint64_t ssb_now_us(void) {
    LARGE_INTEGER counter;
    if (t_qpc_freq.QuadPart == 0) {
        (void)QueryPerformanceFrequency(&t_qpc_freq);
    }
    if (t_qpc_freq.QuadPart <= 0 || !QueryPerformanceCounter(&counter)) {
        return GetTickCount64() * UINT64_C(1000);
    }
    return ssb_qpc_ticks_to_us((uint64_t)counter.QuadPart, (uint64_t)t_qpc_freq.QuadPart);
}

static size_t ssb_lookup_proc_name(DWORD pid, const uint8_t **out_ptr) {
    *out_ptr = NULL;
    if (pid == 0u) {
        return 0u;
    }
    ULONGLONG now_ms = GetTickCount64();
    for (uint32_t i = 0u; i < SSB_PROC_CACHE_SIZE; i++) {
        if (t_proc_cache[i].pid == pid && now_ms < t_proc_cache[i].expires_ms) {
            *out_ptr = t_proc_cache[i].name;
            return t_proc_cache[i].name_len;
        }
    }

    uint8_t utf8[SSB_PROC_NAME_MAX];
    size_t utf8_len = 0u;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != NULL) {
        wchar_t full_path[MAX_PATH];
        DWORD path_len = (DWORD)(sizeof(full_path) / sizeof(full_path[0]));
        if (QueryFullProcessImageNameW(proc, 0u, full_path, &path_len) && path_len > 0u) {
            const wchar_t *base = full_path;
            for (DWORD k = path_len; k > 0u; k--) {
                wchar_t ch = full_path[k - 1u];
                if (ch == L'\\' || ch == L'/') {
                    base = &full_path[k];
                    break;
                }
            }
            int converted = WideCharToMultiByte(
                CP_UTF8, 0u, base, -1, (char *)utf8, (int)SSB_PROC_NAME_MAX, NULL, NULL
            );
            if (converted > 1) {
                utf8_len = (size_t)(converted - 1);
            }
        }
        (void)CloseHandle(proc);
    }

    uint32_t slot = t_proc_cache_next % SSB_PROC_CACHE_SIZE;
    t_proc_cache_next++;
    t_proc_cache[slot].pid = pid;
    t_proc_cache[slot].expires_ms = now_ms + SSB_PROC_CACHE_TTL_MS;
    t_proc_cache[slot].name_len = utf8_len;
    if (utf8_len > 0u) {
        memcpy(t_proc_cache[slot].name, utf8, utf8_len);
    }
    *out_ptr = t_proc_cache[slot].name;
    return utf8_len;
}

static void ssb_log_push(
    int32_t delta,
    uint32_t horizontal,
    uint32_t flags,
    uint32_t pid,
    int32_t action,
    const uint8_t *proc_ptr,
    size_t proc_len
) {
    uint32_t next_head = (t_log_head + 1u) % SSB_LOG_RING_SIZE;
    if (next_head == t_log_tail) {
        return; /* Drop log entry rather than stalling the hook thread. */
    }
    ssb_log_entry_t *e = &t_log_ring[t_log_head];
    e->delta = delta;
    e->horizontal = horizontal;
    e->flags = flags;
    e->pid = pid;
    e->action = action;
    size_t copy_len = proc_len < (SSB_PROC_NAME_MAX - 1u) ? proc_len : (SSB_PROC_NAME_MAX - 1u);
    if (proc_ptr && copy_len > 0u) {
        memcpy(e->proc, proc_ptr, copy_len);
    }
    e->proc[copy_len] = 0u;
    e->proc_len = copy_len;
    t_log_head = next_head;
}

static void ssb_log_flush_to(FILE *out) {
    bool wrote = false;
    while (t_log_tail != t_log_head) {
        const ssb_log_entry_t *e = &t_log_ring[t_log_tail];
        const char *axis = e->horizontal ? "H" : "V";
        const char *act = (e->action == SSB_ACTION_SWALLOW || e->action == SSB_ACTION_SWALLOW_AND_TICK)
            ? "swallow" : "pass";
        fprintf(
            out,
            "[wheel] axis=%s delta=%d flags=0x%x pid=%u proc=%s action=%s\n",
            axis,
            e->delta,
            e->flags,
            e->pid,
            e->proc_len > 0u ? (const char *)e->proc : "<unknown>",
            act
        );
        t_log_tail = (t_log_tail + 1u) % SSB_LOG_RING_SIZE;
        wrote = true;
    }
    if (wrote) {
        (void)fflush(out);
    }
}

static void ssb_log_flush(void) {
    ssb_log_flush_to(stdout);
}

static uint32_t ssb_modifier_flags_from_key_states(SHORT ctrl, SHORT shift, SHORT alt) {
    uint32_t flags = 0u;
    if (((uint16_t)ctrl & 0x8000u) != 0u) {
        flags |= SSB_FLAG_CTRL;
    }
    if (((uint16_t)shift & 0x8000u) != 0u) {
        flags |= SSB_FLAG_SHIFT;
    }
    if (((uint16_t)alt & 0x8000u) != 0u) {
        flags |= SSB_FLAG_ALT;
    }
    return flags;
}

static uint32_t ssb_query_modifier_flags(void) {
    return ssb_modifier_flags_from_key_states(
        GetKeyState(VK_CONTROL),
        GetKeyState(VK_SHIFT),
        GetKeyState(VK_MENU)
    );
}

static LRESULT CALLBACK ssb_mouse_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL)) {
        const MSLLHOOKSTRUCT *ms = (const MSLLHOOKSTRUCT *)lParam;
        bool injected = (ms->flags & LLMHF_INJECTED) != 0u;
        if (injected && (uint64_t)ms->dwExtraInfo == SSB_INJECT_TAG) {
            return CallNextHookEx(NULL, nCode, wParam, lParam);
        }

        if (t_on_wheel && t_ctx) {
            DWORD pid = 0u;
            HWND hwnd = WindowFromPoint(ms->pt);
            if (hwnd != NULL) {
                HWND root = GetAncestor(hwnd, GA_ROOT);
                (void)GetWindowThreadProcessId(root != NULL ? root : hwnd, &pid);
            }
            const uint8_t *proc_ptr = NULL;
            size_t proc_len = ssb_lookup_proc_name(pid, &proc_ptr);

            ssb_raw_wheel_event_t ev;
            ev.delta = (int32_t)(int16_t)HIWORD(ms->mouseData);
            ev.horizontal = (wParam == WM_MOUSEHWHEEL) ? 1u : 0u;
            ev.x = (int32_t)ms->pt.x;
            ev.y = (int32_t)ms->pt.y;
            ev.flags = (injected ? SSB_FLAG_INJECTED : 0u) | ssb_query_modifier_flags();
            ev.pid = (uint32_t)pid;
            ev.extra_info = (uint64_t)ms->dwExtraInfo;
            ev.time_us = ssb_now_us();

            int32_t action = t_on_wheel(&ev, proc_ptr, proc_len, t_ctx);
            if (t_ctx->log_events != 0u) {
                ssb_log_push(ev.delta, ev.horizontal, ev.flags, ev.pid, action, proc_ptr, proc_len);
            }
            if (action == SSB_ACTION_SWALLOW_AND_TICK) {
                t_need_tick = true;
            }
            if (action == SSB_ACTION_SWALLOW || action == SSB_ACTION_SWALLOW_AND_TICK) {
                return 1;
            }
        }
    }
    return CallNextHookEx(NULL, nCode, wParam, lParam);
}

static BOOL WINAPI ssb_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        ssb_hook_stop();
        return TRUE;
    }
    return FALSE;
}

static void ssb_arm_timer(HANDLE timer, uint32_t interval_us) {
    LARGE_INTEGER due;
    int64_t us = interval_us > 0u ? (int64_t)interval_us : 8333;
    due.QuadPart = -10LL * us; /* Relative time in 100-ns units. */
    (void)SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
}

uint32_t ssb_is_supported(void) {
    return 1u;
}

void ssb_hook_stop(void) {
    LONG tid = InterlockedCompareExchange(&g_active_tid, 0, 0);
    if (tid != 0) {
        (void)PostThreadMessageW((DWORD)tid, WM_QUIT, 0u, 0);
    }
}

int32_t ssb_send_wheel(int32_t delta, uint32_t horizontal) {
    if (delta == 0) {
        return SSB_OK;
    }
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = horizontal ? MOUSEEVENTF_HWHEEL : MOUSEEVENTF_WHEEL;
    in.mi.mouseData = (DWORD)delta;
    in.mi.dwExtraInfo = (ULONG_PTR)SSB_INJECT_TAG;
    UINT sent = SendInput(1u, &in, (int)sizeof(in));
    return sent == 1u ? SSB_OK : SSB_ERR_SEND_INPUT;
}

int32_t ssb_hook_run(
    ssb_wheel_cb_t on_wheel,
    ssb_tick_cb_t on_tick,
    ssb_hook_context_t *ctx,
    uint32_t tick_interval_us
) {
    if (!on_wheel || !on_tick || !ctx) {
        return SSB_ERR_HOOK;
    }

    /* Force creation of the thread message queue before publishing g_active_tid so
     * a concurrent ssb_hook_stop() cannot lose WM_QUIT to ERROR_INVALID_THREAD_ID. */
    MSG msg;
    (void)PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

    LONG self_tid = (LONG)GetCurrentThreadId();
    if (InterlockedCompareExchange(&g_active_tid, self_tid, 0) != 0) {
        return SSB_ERR_BUSY;
    }

    memset(t_proc_cache, 0, sizeof(t_proc_cache));
    t_proc_cache_next = 0u;
    t_log_head = 0u;
    t_log_tail = 0u;
    t_need_tick = false;
    t_on_wheel = on_wheel;
    t_ctx = ctx;

    HANDLE timer = CreateWaitableTimerExW(
        NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS
    );
    if (timer == NULL) {
        timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    }
    if (timer == NULL) {
        t_on_wheel = NULL;
        t_ctx = NULL;
        (void)InterlockedExchange(&g_active_tid, 0);
        return SSB_ERR_TIMER;
    }

    (void)SetConsoleCtrlHandler(ssb_ctrl_handler, TRUE);
    HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, ssb_mouse_proc, GetModuleHandleW(NULL), 0u);
    if (hook == NULL) {
        (void)SetConsoleCtrlHandler(ssb_ctrl_handler, FALSE);
        (void)CloseHandle(timer);
        t_on_wheel = NULL;
        t_ctx = NULL;
        (void)InterlockedExchange(&g_active_tid, 0);
        return SSB_ERR_HOOK;
    }

    int32_t loop_rc = SSB_OK;
    bool running = true;
    while (running) {
        HANDLE wait_handles[1] = { timer };
        DWORD wait_rc = t_need_tick
            ? WAIT_OBJECT_0
            : MsgWaitForMultipleObjectsEx(1u, wait_handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (wait_rc == WAIT_FAILED) {
            loop_rc = SSB_ERR_HOOK;
            break;
        }

        while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            (void)TranslateMessage(&msg);
            (void)DispatchMessageW(&msg);
        }

        ssb_log_flush();

        if (!running) {
            break;
        }

        if (wait_rc == WAIT_OBJECT_0 || t_need_tick) {
            t_need_tick = false;
            int32_t guard = 0;
            int32_t rc = SSB_TICK_IDLE;
            do {
                ctx->emit_vertical = 0;
                ctx->emit_horizontal = 0;
                rc = on_tick(ssb_now_us(), ctx);
                if (ctx->emit_vertical != 0) {
                    (void)ssb_send_wheel(ctx->emit_vertical, 0u);
                }
                if (ctx->emit_horizontal != 0) {
                    (void)ssb_send_wheel(ctx->emit_horizontal, 1u);
                }
                guard++;
            } while (rc == SSB_TICK_NOW && guard < 16);

            if (rc == SSB_TICK_WAIT || rc == SSB_TICK_NOW) {
                ssb_arm_timer(timer, tick_interval_us);
            }
        }
    }

    (void)UnhookWindowsHookEx(hook);
    (void)SetConsoleCtrlHandler(ssb_ctrl_handler, FALSE);
    (void)CloseHandle(timer);

    /* Clear thread-local pointers before returning so HookContext never outlives the call. */
    t_on_wheel = NULL;
    t_ctx = NULL;
    t_need_tick = false;
    (void)InterlockedExchange(&g_active_tid, 0);
    return loop_rc;
}
