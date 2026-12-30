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
#include <shellapi.h>
#include <dwmapi.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ssb_hook.h"
#include "ssb_tray.h"

#define SSB_PROC_CACHE_SIZE 16u
#define SSB_PROC_CACHE_TTL_MS 2000u
#define SSB_FULLSCREEN_CACHE_TTL_MS 500u
#define SSB_PROC_NAME_MAX 96u
#define SSB_LOG_RING_SIZE 32u
#define SSB_CONFIG_PATH_MAX 1024u
#define SSB_CONFIG_DISPLAY_MAX 512u
#define SSB_MAX_CONFIG_BYTES (1024u * 1024u)
#define SSB_RELOAD_ERR_CAP 512u
#define SSB_INSTANCE_MUTEX_NAME L"Local\\SmoothScrollInBlood"
#define SSB_WM_TOGGLE_PAUSE  (WM_APP + 10u)
#define SSB_WM_RELOAD_CONFIG (WM_APP + 11u)

typedef struct {
    DWORD pid;
    ULONGLONG expires_ms;
    uint8_t name[SSB_PROC_NAME_MAX];
    size_t name_len;
} ssb_proc_entry_t;

typedef struct {
    bool valid;
    bool is_fullscreen;
    ULONGLONG expires_ms;
} ssb_fullscreen_cache_t;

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
static __declspec(thread) ssb_fullscreen_cache_t t_fullscreen_cache = { false, false, 0u };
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

typedef HRESULT (*ssb_quns_query_fn_t)(QUERY_USER_NOTIFICATION_STATE *out_state);

static bool ssb_notification_state_is_fullscreen(QUERY_USER_NOTIFICATION_STATE state) {
    return state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_BUSY;
}

static HRESULT ssb_query_user_notification_state_win32(QUERY_USER_NOTIFICATION_STATE *out_state) {
    return SHQueryUserNotificationState(out_state);
}

static bool ssb_is_fullscreen_cached_at(ULONGLONG now_ms, ssb_quns_query_fn_t query_fn) {
    if (t_fullscreen_cache.valid && now_ms < t_fullscreen_cache.expires_ms) {
        return t_fullscreen_cache.is_fullscreen;
    }
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    bool fullscreen = false;
    if (query_fn && SUCCEEDED(query_fn(&state))) {
        fullscreen = ssb_notification_state_is_fullscreen(state);
    }
    t_fullscreen_cache.valid = true;
    t_fullscreen_cache.is_fullscreen = fullscreen;
    t_fullscreen_cache.expires_ms = now_ms + SSB_FULLSCREEN_CACHE_TTL_MS;
    return fullscreen;
}

static uint32_t ssb_query_fullscreen_flag(void) {
    return ssb_is_fullscreen_cached_at(GetTickCount64(), ssb_query_user_notification_state_win32)
        ? SSB_FLAG_FULLSCREEN
        : 0u;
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
            ev.flags = (injected ? SSB_FLAG_INJECTED : 0u)
                | ssb_query_modifier_flags()
                | ssb_query_fullscreen_flag();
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

static uint32_t ssb_round_hz_ratio(uint32_t num, uint32_t den) {
    if (num == 0u || den == 0u) {
        return 0u;
    }
    uint64_t rounded = ((uint64_t)num + ((uint64_t)den / UINT64_C(2))) / (uint64_t)den;
    if (rounded > (uint64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)rounded;
}

static uint32_t ssb_select_refresh_hz(uint32_t disp_hz, uint32_t dwm_hz) {
    /* Windows uses 0 and 1 to mean "hardware default" in DEVMODEW.dmDisplayFrequency. */
    if (disp_hz <= 1u) {
        return dwm_hz > 1u ? dwm_hz : 0u;
    }
    if (dwm_hz <= 1u) {
        return disp_hz;
    }
    /* Prefer rounded DWM rate when EnumDisplaySettingsW truncates NTSC rates (e.g. 59.94 -> 59). */
    if (dwm_hz == disp_hz + 1u) {
        return dwm_hz;
    }
    return disp_hz;
}

static uint32_t ssb_query_display_refresh_hz(void) {
    POINT pt = { 0, 0 };
    (void)GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    if (mon != NULL) {
        MONITORINFOEXW mi;
        memset(&mi, 0, sizeof(mi));
        mi.cbSize = (DWORD)sizeof(mi);
        if (GetMonitorInfoW(mon, (LPMONITORINFO)&mi)) {
            DEVMODEW dm;
            memset(&dm, 0, sizeof(dm));
            dm.dmSize = (WORD)sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
                && (dm.dmFields & DM_DISPLAYFREQUENCY) != 0u
                && dm.dmDisplayFrequency > 1u) {
                return (uint32_t)dm.dmDisplayFrequency;
            }
        }
    }

    DEVMODEW dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = (WORD)sizeof(dm);
    if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm)
        && (dm.dmFields & DM_DISPLAYFREQUENCY) != 0u
        && dm.dmDisplayFrequency > 1u) {
        return (uint32_t)dm.dmDisplayFrequency;
    }
    return 0u;
}

static uint32_t ssb_query_dwm_refresh_hz(void) {
    DWM_TIMING_INFO timing;
    memset(&timing, 0, sizeof(timing));
    timing.cbSize = (UINT)sizeof(timing);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &timing))) {
        uint32_t hz = ssb_round_hz_ratio(timing.rateRefresh.uiNumerator, timing.rateRefresh.uiDenominator);
        if (hz > 1u) {
            return hz;
        }
    }
    return 0u;
}

uint32_t ssb_refresh_hz(void) {
    return ssb_select_refresh_hz(ssb_query_display_refresh_hz(), ssb_query_dwm_refresh_hz());
}

void ssb_hook_stop(void) {
    LONG tid = InterlockedCompareExchange(&g_active_tid, 0, 0);
    if (tid != 0) {
        (void)PostThreadMessageW((DWORD)tid, WM_QUIT, 0u, 0);
    }
}

static void ssb_hook_post_thread_msg(UINT msg) {
    LONG tid = InterlockedCompareExchange(&g_active_tid, 0, 0);
    if (tid != 0) {
        (void)PostThreadMessageW((DWORD)tid, msg, 0u, 0);
    }
}

static void ssb_hook_on_tray_action(int32_t action, void *user_data) {
    (void)user_data;
    if (action == SSB_TRAY_ACTION_TOGGLE_PAUSE) {
        ssb_hook_post_thread_msg(SSB_WM_TOGGLE_PAUSE);
    } else if (action == SSB_TRAY_ACTION_RELOAD) {
        ssb_hook_post_thread_msg(SSB_WM_RELOAD_CONFIG);
    } else if (action == SSB_TRAY_ACTION_QUIT) {
        ssb_hook_stop();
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

typedef struct {
    HANDLE change_handle;
    wchar_t file_path[SSB_CONFIG_PATH_MAX];
    char display_path[SSB_CONFIG_DISPLAY_MAX];
    bool active;
    bool has_last_seen;
    uint64_t last_seen_hash;
    size_t last_seen_len;
} ssb_config_watcher_t;

static uint64_t ssb_fnv1a64(const uint8_t *data, size_t len) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool ssb_utf8_to_wide(const uint8_t *utf8, size_t utf8_len, wchar_t *out, size_t out_cap) {
    if (!utf8 || utf8_len == 0u || !out || out_cap < 2u) {
        return false;
    }
    if (utf8_len > (size_t)INT_MAX) {
        return false;
    }
    int n = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)utf8, (int)utf8_len, out, (int)(out_cap - 1u)
    );
    if (n <= 0) {
        return false;
    }
    out[n] = L'\0';
    return true;
}

static bool ssb_extract_parent_dir(const wchar_t *abs_path, wchar_t *out_dir, size_t out_cap) {
    if (!abs_path || !out_dir || out_cap < 2u) {
        return false;
    }
    size_t len = wcslen(abs_path);
    size_t last_sep = len;
    for (size_t i = len; i > 0u; i--) {
        wchar_t ch = abs_path[i - 1u];
        if (ch == L'\\' || ch == L'/') {
            last_sep = i - 1u;
            break;
        }
    }
    if (last_sep == len) {
        return false;
    }
    /* Preserve trailing backslash for drive roots such as "C:\config.json". */
    size_t copy_len = (last_sep == 2u && abs_path[1] == L':') ? 3u : (last_sep == 0u ? 1u : last_sep);
    if (copy_len >= out_cap) {
        return false;
    }
    memcpy(out_dir, abs_path, copy_len * sizeof(wchar_t));
    out_dir[copy_len] = L'\0';
    return true;
}

static bool ssb_read_file_bytes(
    const wchar_t *path,
    uint8_t **out_buf,
    size_t *out_len,
    DWORD *out_err
) {
    if (!path || !out_buf || !out_len) {
        if (out_err) {
            *out_err = ERROR_INVALID_PARAMETER;
        }
        return false;
    }
    *out_buf = NULL;
    *out_len = 0u;
    if (out_err) {
        *out_err = ERROR_SUCCESS;
    }

    HANDLE fh = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (fh == INVALID_HANDLE_VALUE) {
        if (out_err) {
            *out_err = GetLastError();
        }
        return false;
    }

    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(fh, &fsize) || fsize.QuadPart < 0) {
        DWORD err = GetLastError();
        (void)CloseHandle(fh);
        if (out_err) {
            *out_err = err != ERROR_SUCCESS ? err : ERROR_READ_FAULT;
        }
        return false;
    }
    if ((uint64_t)fsize.QuadPart > (uint64_t)SSB_MAX_CONFIG_BYTES) {
        (void)CloseHandle(fh);
        if (out_err) {
            *out_err = ERROR_FILE_TOO_LARGE;
        }
        return false;
    }

    size_t size = (size_t)fsize.QuadPart;
    uint8_t *buf = (uint8_t *)malloc(size > 0u ? size : 1u);
    if (!buf) {
        (void)CloseHandle(fh);
        if (out_err) {
            *out_err = ERROR_NOT_ENOUGH_MEMORY;
        }
        return false;
    }

    size_t total = 0u;
    while (total < size) {
        DWORD chunk = (DWORD)((size - total) > (size_t)MAXDWORD ? (size_t)MAXDWORD : (size - total));
        DWORD got = 0u;
        if (!ReadFile(fh, buf + total, chunk, &got, NULL)) {
            DWORD err = GetLastError();
            free(buf);
            (void)CloseHandle(fh);
            if (out_err) {
                *out_err = err;
            }
            return false;
        }
        if (got == 0u) {
            break;
        }
        total += (size_t)got;
    }

    (void)CloseHandle(fh);
    *out_buf = buf;
    *out_len = total;
    return true;
}

static void ssb_config_watcher_close(ssb_config_watcher_t *w) {
    if (!w) {
        return;
    }
    if (w->change_handle != NULL && w->change_handle != INVALID_HANDLE_VALUE) {
        (void)FindCloseChangeNotification(w->change_handle);
        w->change_handle = INVALID_HANDLE_VALUE;
    }
    w->active = false;
}

static void ssb_config_watcher_init(
    ssb_config_watcher_t *w,
    const uint8_t *path_ptr,
    size_t path_len,
    FILE *err_out
) {
    memset(w, 0, sizeof(*w));
    w->change_handle = INVALID_HANDLE_VALUE;
    if (!path_ptr || path_len == 0u) {
        return;
    }

    size_t disp_len = path_len < (SSB_CONFIG_DISPLAY_MAX - 1u)
        ? path_len
        : (SSB_CONFIG_DISPLAY_MAX - 1u);
    memcpy(w->display_path, path_ptr, disp_len);
    w->display_path[disp_len] = '\0';

    wchar_t raw_wide[SSB_CONFIG_PATH_MAX];
    if (!ssb_utf8_to_wide(path_ptr, path_len, raw_wide, SSB_CONFIG_PATH_MAX)) {
        if (err_out) {
            fprintf(err_out, "smoothscroll: warning: invalid UTF-8 config path '%s'; live reload disabled\n", w->display_path);
            (void)fflush(err_out);
        }
        return;
    }

    DWORD full_len = GetFullPathNameW(raw_wide, SSB_CONFIG_PATH_MAX, w->file_path, NULL);
    if (full_len == 0u || full_len >= SSB_CONFIG_PATH_MAX) {
        if (err_out) {
            fprintf(err_out, "smoothscroll: warning: failed to resolve config path '%s'; live reload disabled\n", w->display_path);
            (void)fflush(err_out);
        }
        return;
    }

    wchar_t watch_dir[SSB_CONFIG_PATH_MAX];
    if (!ssb_extract_parent_dir(w->file_path, watch_dir, SSB_CONFIG_PATH_MAX)) {
        if (err_out) {
            fprintf(err_out, "smoothscroll: warning: cannot determine parent directory for '%s'; live reload disabled\n", w->display_path);
            (void)fflush(err_out);
        }
        return;
    }

    HANDLE h = FindFirstChangeNotificationW(
        watch_dir,
        FALSE,
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE
    );
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err_out) {
            fprintf(
                err_out,
                "smoothscroll: warning: unable to watch config directory for '%s' (win32 error %lu); live reload disabled\n",
                w->display_path,
                (unsigned long)err
            );
            (void)fflush(err_out);
        }
        return;
    }

    w->change_handle = h;
    w->active = true;

    uint8_t *init_buf = NULL;
    size_t init_len = 0u;
    DWORD read_err = ERROR_SUCCESS;
    if (ssb_read_file_bytes(w->file_path, &init_buf, &init_len, &read_err)) {
        w->last_seen_hash = ssb_fnv1a64(init_buf, init_len);
        w->last_seen_len = init_len;
        w->has_last_seen = true;
        free(init_buf);
    }
}

static int32_t ssb_config_watcher_try_reload_ex(
    ssb_config_watcher_t *w,
    ssb_reload_cb_t on_reload,
    ssb_hook_context_t *ctx,
    FILE *out,
    FILE *err_out,
    bool force
) {
    if (!w || !on_reload || !ctx || w->file_path[0] == L'\0') {
        return SSB_RELOAD_ERR_STATE;
    }

    uint8_t *buf = NULL;
    size_t len = 0u;
    DWORD read_err = ERROR_SUCCESS;
    if (!ssb_read_file_bytes(w->file_path, &buf, &len, &read_err)) {
        w->has_last_seen = false;
        if (err_out) {
            fprintf(
                err_out,
                "smoothscroll: config reload failed (%s): unable to read file (win32 error %lu); keeping previous config\n",
                w->display_path,
                (unsigned long)read_err
            );
            (void)fflush(err_out);
        }
        return -1;
    }

    uint64_t hash = ssb_fnv1a64(buf, len);
    if (!force && w->has_last_seen && hash == w->last_seen_hash && len == w->last_seen_len) {
        free(buf);
        return SSB_RELOAD_OK;
    }

    w->last_seen_hash = hash;
    w->last_seen_len = len;
    w->has_last_seen = true;

    uint8_t err_buf[SSB_RELOAD_ERR_CAP];
    memset(err_buf, 0, sizeof(err_buf));
    uint32_t err_len = 0u;
    int32_t rc = on_reload(buf, len, err_buf, sizeof(err_buf) - 1u, &err_len, ctx);
    free(buf);

    if (rc == SSB_RELOAD_OK) {
        if (out) {
            fprintf(out, "smoothscroll: reloaded config from %s\n", w->display_path);
            (void)fflush(out);
        }
    } else if (err_out) {
        size_t shown_len = err_len < (SSB_RELOAD_ERR_CAP - 1u)
            ? (size_t)err_len
            : (SSB_RELOAD_ERR_CAP - 1u);
        if (shown_len > 0u) {
            fprintf(
                err_out,
                "smoothscroll: config reload failed (%s): %.*s; keeping previous config\n",
                w->display_path,
                (int)shown_len,
                (const char *)err_buf
            );
        } else {
            fprintf(
                err_out,
                "smoothscroll: config reload failed (%s): error code %d; keeping previous config\n",
                w->display_path,
                (int)rc
            );
        }
        (void)fflush(err_out);
    }
    return rc;
}

static int32_t ssb_config_watcher_try_reload_to(
    ssb_config_watcher_t *w,
    ssb_reload_cb_t on_reload,
    ssb_hook_context_t *ctx,
    FILE *out,
    FILE *err_out
) {
    return ssb_config_watcher_try_reload_ex(w, on_reload, ctx, out, err_out, false);
}

static void ssb_config_watcher_handle_event(
    ssb_config_watcher_t *w,
    ssb_reload_cb_t on_reload,
    ssb_hook_context_t *ctx,
    FILE *out,
    FILE *err_out
) {
    if (!w || !w->active) {
        return;
    }
    /* Re-arm before reading so edits arriving during the reload are not missed. */
    if (!FindNextChangeNotification(w->change_handle)) {
        DWORD err = GetLastError();
        if (err_out) {
            fprintf(
                err_out,
                "smoothscroll: warning: config watcher stopped for '%s' (win32 error %lu)\n",
                w->display_path,
                (unsigned long)err
            );
            (void)fflush(err_out);
        }
        ssb_config_watcher_close(w);
        return;
    }
    (void)ssb_config_watcher_try_reload_to(w, on_reload, ctx, out, err_out);
}

static int32_t ssb_instance_mutex_acquire_named(const wchar_t *name, HANDLE *out_mutex) {
    if (out_mutex) {
        *out_mutex = NULL;
    }
    if (!name || !out_mutex) {
        return SSB_ERR_HOOK;
    }
    SetLastError(ERROR_SUCCESS);
    HANDLE mutex = CreateMutexW(NULL, TRUE, name);
    DWORD err = GetLastError();
    if (mutex == NULL) {
        return err == ERROR_ACCESS_DENIED ? SSB_ERR_ALREADY_RUNNING : SSB_ERR_HOOK;
    }
    if (err == ERROR_ALREADY_EXISTS) {
        (void)CloseHandle(mutex);
        return SSB_ERR_ALREADY_RUNNING;
    }
    *out_mutex = mutex;
    return SSB_OK;
}

static void ssb_instance_mutex_release(HANDLE *mutex) {
    if (mutex && *mutex != NULL) {
        (void)ReleaseMutex(*mutex);
        (void)CloseHandle(*mutex);
        *mutex = NULL;
    }
}

int32_t ssb_hook_run(
    ssb_wheel_cb_t on_wheel,
    ssb_tick_cb_t on_tick,
    ssb_reload_cb_t on_reload,
    ssb_command_cb_t on_command,
    const uint8_t *config_path_ptr,
    size_t config_path_len,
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

    HANDLE instance_mutex = NULL;
    int32_t mutex_rc = ssb_instance_mutex_acquire_named(SSB_INSTANCE_MUTEX_NAME, &instance_mutex);
    if (mutex_rc != SSB_OK) {
        (void)InterlockedExchange(&g_active_tid, 0);
        return mutex_rc;
    }

    memset(t_proc_cache, 0, sizeof(t_proc_cache));
    t_proc_cache_next = 0u;
    memset(&t_fullscreen_cache, 0, sizeof(t_fullscreen_cache));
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
        ssb_instance_mutex_release(&instance_mutex);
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
        ssb_instance_mutex_release(&instance_mutex);
        (void)InterlockedExchange(&g_active_tid, 0);
        return SSB_ERR_HOOK;
    }

    ssb_config_watcher_t watcher;
    memset(&watcher, 0, sizeof(watcher));
    watcher.change_handle = INVALID_HANDLE_VALUE;
    if (on_reload && config_path_ptr && config_path_len > 0u) {
        ssb_config_watcher_init(&watcher, config_path_ptr, config_path_len, stderr);
    }

    bool tray_started = false;
    if (ctx->enable_tray != 0u) {
        int32_t tray_rc = ssb_tray_start(
            config_path_ptr, config_path_len, ctx->paused, ssb_hook_on_tray_action, NULL
        );
        if (tray_rc == SSB_TRAY_OK) {
            tray_started = true;
        } else {
            fprintf(stderr, "smoothscroll: warning: failed to start system tray (code %d)\n", (int)tray_rc);
            (void)fflush(stderr);
        }
    }

    int32_t loop_rc = SSB_OK;
    bool running = true;
    while (running) {
        HANDLE wait_handles[2] = { timer, NULL };
        DWORD handle_count = 1u;
        if (watcher.active) {
            wait_handles[1] = watcher.change_handle;
            handle_count = 2u;
        }
        DWORD wait_rc = t_need_tick
            ? WAIT_OBJECT_0
            : MsgWaitForMultipleObjectsEx(handle_count, wait_handles, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (wait_rc == WAIT_FAILED) {
            loop_rc = SSB_ERR_HOOK;
            break;
        }

        bool need_manual_reload = false;
        while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            if (msg.message == SSB_WM_TOGGLE_PAUSE) {
                if (on_command) {
                    int32_t next_paused = on_command(SSB_CMD_TOGGLE_PAUSE, ctx);
                    if (next_paused >= 0) {
                        ctx->paused = next_paused ? 1u : 0u;
                        if (ctx->paused != 0u) {
                            (void)CancelWaitableTimer(timer);
                            t_need_tick = false;
                        }
                        if (tray_started) {
                            ssb_tray_set_paused(ctx->paused);
                        }
                    }
                }
                continue;
            }
            if (msg.message == SSB_WM_RELOAD_CONFIG) {
                need_manual_reload = true;
                continue;
            }
            (void)TranslateMessage(&msg);
            (void)DispatchMessageW(&msg);
        }

        ssb_log_flush();

        if (!running) {
            break;
        }

        if (watcher.active && (wait_rc == (WAIT_OBJECT_0 + 1u) || WaitForSingleObject(watcher.change_handle, 0u) == WAIT_OBJECT_0)) {
            if (need_manual_reload) {
                if (!FindNextChangeNotification(watcher.change_handle)) {
                    DWORD err = GetLastError();
                    fprintf(
                        stderr,
                        "smoothscroll: warning: config watcher stopped for '%s' (win32 error %lu)\n",
                        watcher.display_path,
                        (unsigned long)err
                    );
                    (void)fflush(stderr);
                    ssb_config_watcher_close(&watcher);
                }
            } else {
                ssb_config_watcher_handle_event(&watcher, on_reload, ctx, stdout, stderr);
            }
        }

        if (need_manual_reload && on_reload && watcher.file_path[0] != L'\0') {
            (void)ssb_config_watcher_try_reload_ex(&watcher, on_reload, ctx, stdout, stderr, true);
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
                uint32_t effective_tick_us = ctx->tick_interval_us > 0u
                    ? ctx->tick_interval_us
                    : tick_interval_us;
                ssb_arm_timer(timer, effective_tick_us);
            }
        }
    }

    ssb_config_watcher_close(&watcher);
    (void)UnhookWindowsHookEx(hook);
    (void)SetConsoleCtrlHandler(ssb_ctrl_handler, FALSE);
    (void)CloseHandle(timer);

    /* Clear thread-local pointers before returning so HookContext never outlives the call. */
    t_on_wheel = NULL;
    t_ctx = NULL;
    t_need_tick = false;
    if (tray_started) {
        ssb_tray_stop();
    }
    ssb_instance_mutex_release(&instance_mutex);
    (void)InterlockedExchange(&g_active_tid, 0);
    return loop_rc;
}
