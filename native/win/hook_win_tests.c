/* Standalone headless Win32 unit tests for native/win/hook_win.c.
 *
 * Includes hook_win.c directly so static helpers and thread-local state can be
 * verified without expanding the exported C ABI.
 *
 * Strictly headless: no visible windows, no registry writes, and no simulated
 * global input (ssb_send_wheel is only exercised with delta == 0). */
#include "hook_win.c"

#include <fcntl.h>
#include <inttypes.h>
#include <io.h>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_MSG(cond, fmt, ...)                                                \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(                                                             \
                stderr,                                                          \
                "FAIL %s:%d: %s (" fmt ")\n",                                    \
                __FILE__,                                                        \
                __LINE__,                                                        \
                #cond,                                                           \
                __VA_ARGS__                                                      \
            );                                                                   \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

static bool ascii_eq_ci(const uint8_t *buf, size_t len, const char *expected) {
    if (!buf || !expected) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        if (expected[i] == '\0') {
            return false;
        }
        unsigned char a = (unsigned char)buf[i];
        unsigned char b = (unsigned char)expected[i];
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a + ('a' - 'A'));
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b + ('a' - 'A'));
        }
        if (a != b) {
            return false;
        }
    }
    return expected[len] == '\0';
}

static bool capture_log_flush(char *buf, size_t cap, size_t *out_len) {
    if (!buf || cap == 0u || !out_len) {
        return false;
    }
    buf[0] = '\0';
    *out_len = 0u;

    int fds[2];
    if (_pipe(fds, 32768u, _O_BINARY) != 0) {
        return false;
    }
    FILE *fp = _fdopen(fds[1], "wb");
    if (!fp) {
        (void)_close(fds[1]);
        (void)_close(fds[0]);
        return false;
    }

    ssb_log_flush_to(fp);
    (void)fclose(fp); /* Also closes fds[1]. */

    size_t total = 0u;
    bool ok = true;
    while (total + 1u < cap) {
        int n = _read(fds[0], buf + total, (unsigned int)(cap - 1u - total));
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    (void)_close(fds[0]);
    buf[total] = '\0';
    *out_len = total;
    return ok;
}

static void test_now_us_monotonic_and_non_overflow(void) {
    uint64_t got = 0u;

    got = ssb_qpc_ticks_to_us(0u, UINT64_C(10000000));
    CHECK_MSG(got == 0u, "got=%" PRIu64, got);

    got = ssb_qpc_ticks_to_us(UINT64_C(12345), 0u);
    CHECK_MSG(got == 0u, "got=%" PRIu64, got);

    got = ssb_qpc_ticks_to_us(UINT64_C(12345), UINT64_C(10000000));
    CHECK_MSG(got == UINT64_C(1234), "got=%" PRIu64, got);

    got = ssb_qpc_ticks_to_us(UINT64_C(10000000), UINT64_C(10000000));
    CHECK_MSG(got == UINT64_C(1000000), "got=%" PRIu64, got);

    /* Values above UINT64_MAX / 1_000_000 (~1.84e13) overflow naive (ticks * 1e6) / freq. */
    got = ssb_qpc_ticks_to_us(UINT64_C(30000005000000), UINT64_C(10000000));
    CHECK_MSG(got == UINT64_C(3000000500000), "got=%" PRIu64, got);

    got = ssb_qpc_ticks_to_us(UINT64_C(30000001500000000), UINT64_C(3000000000));
    CHECK_MSG(got == UINT64_C(10000000500000), "got=%" PRIu64, got);

    got = ssb_qpc_ticks_to_us(UINT64_C(10000009999999999), UINT64_C(10000000000));
    CHECK_MSG(got == UINT64_C(1000000999999), "got=%" PRIu64, got);

    /* Live QPC monotonicity and frequency initialization. */
    t_qpc_freq.QuadPart = 0;
    uint64_t prev = ssb_now_us();
    CHECK_MSG(t_qpc_freq.QuadPart > 0, "freq=%lld", (long long)t_qpc_freq.QuadPart);
    for (int i = 0; i < 1000; i++) {
        uint64_t cur = ssb_now_us();
        CHECK_MSG(cur >= prev, "iter=%d prev=%" PRIu64 " cur=%" PRIu64, i, prev, cur);
        prev = cur;
    }

    uint64_t t0 = ssb_now_us();
    Sleep(20u);
    uint64_t t1 = ssb_now_us();
    CHECK_MSG(t1 > t0, "t0=%" PRIu64 " t1=%" PRIu64, t0, t1);
    uint64_t dt = t1 - t0;
    CHECK_MSG(dt >= UINT64_C(1000) && dt < UINT64_C(5000000), "dt=%" PRIu64, dt);

    /* GetTickCount64 fallback path when QPC frequency is unavailable/invalid. */
    t_qpc_freq.QuadPart = -1;
    ULONGLONG ms_before = GetTickCount64();
    uint64_t fb = ssb_now_us();
    ULONGLONG ms_after = GetTickCount64();
    CHECK_MSG(
        fb >= ms_before * UINT64_C(1000) && fb <= ms_after * UINT64_C(1000),
        "before=%" PRIu64 " fb=%" PRIu64 " after=%" PRIu64,
        (uint64_t)ms_before,
        fb,
        (uint64_t)ms_after
    );
    CHECK_MSG(fb % UINT64_C(1000) == 0u, "fb=%" PRIu64, fb);
    t_qpc_freq.QuadPart = 0;
}

static void test_proc_cache_hit_ttl_and_eviction(void) {
    static const char k_self_exe[] = "hook_win_tests.exe";
    static const char k_cached_hit[] = "cached_hit.exe";
    static const char k_slot0_tag[] = "slot0_tag.exe";

    memset(t_proc_cache, 0, sizeof(t_proc_cache));
    t_proc_cache_next = 0u;

    const uint8_t *name = (const uint8_t *)1;
    size_t len = ssb_lookup_proc_name(0u, &name);
    CHECK(len == 0u);
    CHECK(name == NULL);
    CHECK(t_proc_cache_next == 0u);

    DWORD self_pid = GetCurrentProcessId();
    ULONGLONG before_ms = GetTickCount64();
    len = ssb_lookup_proc_name(self_pid, &name);
    ULONGLONG after_ms = GetTickCount64();

    CHECK_MSG(len == strlen(k_self_exe), "len=%zu", len);
    CHECK(ascii_eq_ci(name, len, k_self_exe));
    for (size_t i = 0u; i < len; i++) {
        CHECK(name[i] != '\\' && name[i] != '/');
    }
    CHECK_MSG(t_proc_cache_next == 1u, "next=%" PRIu32, t_proc_cache_next);
    CHECK(t_proc_cache[0].pid == self_pid);
    CHECK(t_proc_cache[0].expires_ms >= before_ms + SSB_PROC_CACHE_TTL_MS);
    CHECK(t_proc_cache[0].expires_ms <= after_ms + SSB_PROC_CACHE_TTL_MS);

    /* Cache hit returns cached bytes without advancing replacement cursor. */
    memcpy(t_proc_cache[0].name, k_cached_hit, sizeof(k_cached_hit) - 1u);
    t_proc_cache[0].name_len = sizeof(k_cached_hit) - 1u;
    t_proc_cache[0].expires_ms = GetTickCount64() + UINT64_C(60000);

    len = ssb_lookup_proc_name(self_pid, &name);
    CHECK_MSG(len == sizeof(k_cached_hit) - 1u, "len=%zu", len);
    CHECK(name == t_proc_cache[0].name);
    CHECK(memcmp(name, k_cached_hit, sizeof(k_cached_hit) - 1u) == 0);
    CHECK_MSG(t_proc_cache_next == 1u, "next=%" PRIu32, t_proc_cache_next);

    /* TTL expiry boundary (now_ms >= expires_ms) forces refresh into next slot. */
    t_proc_cache[0].expires_ms = GetTickCount64();
    ULONGLONG before_refresh_ms = GetTickCount64();
    len = ssb_lookup_proc_name(self_pid, &name);

    CHECK_MSG(t_proc_cache_next == 2u, "next=%" PRIu32, t_proc_cache_next);
    CHECK(name == t_proc_cache[1].name);
    CHECK(ascii_eq_ci(name, len, k_self_exe));
    CHECK(t_proc_cache[1].expires_ms >= before_refresh_ms + SSB_PROC_CACHE_TTL_MS);

    /* Full-table round-robin eviction and negative-entry caching. */
    memset(t_proc_cache, 0, sizeof(t_proc_cache));
    t_proc_cache_next = 0u;

    len = ssb_lookup_proc_name(self_pid, &name);
    CHECK(ascii_eq_ci(name, len, k_self_exe));
    memcpy(t_proc_cache[0].name, k_slot0_tag, sizeof(k_slot0_tag) - 1u);
    t_proc_cache[0].name_len = sizeof(k_slot0_tag) - 1u;
    t_proc_cache[0].expires_ms = GetTickCount64() + UINT64_C(60000);

    /* Windows PIDs are multiples of 4, so values congruent to 1 mod 4 never exist. */
    for (uint32_t i = 0u; i < SSB_PROC_CACHE_SIZE - 1u; i++) {
        DWORD fake_pid = (DWORD)(0xFFFFFF01u + i * 4u);
        len = ssb_lookup_proc_name(fake_pid, &name);
        CHECK_MSG(len == 0u, "i=%" PRIu32 " len=%zu", i, len);
    }
    CHECK_MSG(t_proc_cache_next == SSB_PROC_CACHE_SIZE, "next=%" PRIu32, t_proc_cache_next);

    /* Slot 0 is still resident and tagged before wrap-around. */
    len = ssb_lookup_proc_name(self_pid, &name);
    CHECK(len == sizeof(k_slot0_tag) - 1u);
    CHECK(memcmp(name, k_slot0_tag, sizeof(k_slot0_tag) - 1u) == 0);
    CHECK_MSG(t_proc_cache_next == SSB_PROC_CACHE_SIZE, "next=%" PRIu32, t_proc_cache_next);

    /* One more distinct PID wraps around and evicts slot 0. */
    DWORD evictor_pid = (DWORD)(0xFFFFFF01u + SSB_PROC_CACHE_SIZE * 4u);
    len = ssb_lookup_proc_name(evictor_pid, &name);
    CHECK(len == 0u);
    CHECK_MSG(t_proc_cache_next == SSB_PROC_CACHE_SIZE + 1u, "next=%" PRIu32, t_proc_cache_next);
    CHECK_MSG(t_proc_cache[0].pid == evictor_pid, "slot0_pid=%lu", (unsigned long)t_proc_cache[0].pid);

    /* Evictor PID is negatively cached (no cursor advance on re-lookup). */
    len = ssb_lookup_proc_name(evictor_pid, &name);
    CHECK(len == 0u);
    CHECK_MSG(t_proc_cache_next == SSB_PROC_CACHE_SIZE + 1u, "next=%" PRIu32, t_proc_cache_next);

    /* self_pid misses after eviction and reloads real basename into slot 1. */
    len = ssb_lookup_proc_name(self_pid, &name);
    CHECK_MSG(t_proc_cache_next == SSB_PROC_CACHE_SIZE + 2u, "next=%" PRIu32, t_proc_cache_next);
    CHECK(name == t_proc_cache[1].name);
    CHECK(ascii_eq_ci(name, len, k_self_exe));
}

static void test_log_ring_push_drop_and_flush_order(void) {
    char out[8192];
    size_t out_len = 0u;

    t_log_head = 0u;
    t_log_tail = 0u;
    CHECK(capture_log_flush(out, sizeof(out), &out_len));
    CHECK_MSG(out_len == 0u, "out_len=%zu", out_len);
    CHECK(t_log_tail == t_log_head);

    /* Mixed entries verify formatting, <unknown>, and FIFO order. */
    static const char k_notepad[] = "notepad.exe";
    static const char k_explorer[] = "explorer.exe";
    ssb_log_push(120, 0u, 0u, 100u, SSB_ACTION_PASS, (const uint8_t *)k_notepad, sizeof(k_notepad) - 1u);
    ssb_log_push(
        -120,
        1u,
        SSB_FLAG_INJECTED,
        200u,
        SSB_ACTION_SWALLOW,
        (const uint8_t *)k_explorer,
        sizeof(k_explorer) - 1u
    );
    ssb_log_push(240, 0u, 0u, 300u, SSB_ACTION_SWALLOW_AND_TICK, NULL, 0u);
    ssb_log_push(-60, 1u, 0u, 400u, SSB_ACTION_PASS, (const uint8_t *)"", 0u);

    static const char k_expected_mixed[] =
        "[wheel] axis=V delta=120 flags=0x0 pid=100 proc=notepad.exe action=pass\n"
        "[wheel] axis=H delta=-120 flags=0x1 pid=200 proc=explorer.exe action=swallow\n"
        "[wheel] axis=V delta=240 flags=0x0 pid=300 proc=<unknown> action=swallow\n"
        "[wheel] axis=H delta=-60 flags=0x0 pid=400 proc=<unknown> action=pass\n";

    CHECK(capture_log_flush(out, sizeof(out), &out_len));
    CHECK_MSG(
        out_len == sizeof(k_expected_mixed) - 1u && strcmp(out, k_expected_mixed) == 0,
        "out=%s",
        out
    );
    CHECK(t_log_tail == t_log_head);

    /* Full-ring drop keeps oldest (SSB_LOG_RING_SIZE - 1) entries in FIFO order. */
    static const char k_app[] = "app.exe";
    const uint32_t capacity = SSB_LOG_RING_SIZE - 1u;
    t_log_head = 0u;
    t_log_tail = 0u;
    for (uint32_t i = 0u; i < SSB_LOG_RING_SIZE + 5u; i++) {
        ssb_log_push(
            1000 + (int32_t)i,
            0u,
            0u,
            5000u + i,
            SSB_ACTION_PASS,
            (const uint8_t *)k_app,
            sizeof(k_app) - 1u
        );
    }
    CHECK_MSG(t_log_head == capacity, "head=%" PRIu32, t_log_head);
    CHECK_MSG(t_log_tail == 0u, "tail=%" PRIu32, t_log_tail);

    CHECK(capture_log_flush(out, sizeof(out), &out_len));
    char expected[8192];
    size_t pos = 0u;
    for (uint32_t i = 0u; i < capacity; i++) {
        int n = snprintf(
            expected + pos,
            sizeof(expected) - pos,
            "[wheel] axis=V delta=%d flags=0x0 pid=%u proc=app.exe action=pass\n",
            1000 + (int)i,
            (unsigned int)(5000u + i)
        );
        CHECK(n > 0 && pos + (size_t)n < sizeof(expected));
        if (n > 0) {
            pos += (size_t)n;
        }
    }
    CHECK_MSG(out_len == pos && strcmp(out, expected) == 0, "out_len=%zu expected_len=%zu", out_len, pos);
    for (uint32_t i = capacity; i < SSB_LOG_RING_SIZE + 5u; i++) {
        char needle[32];
        (void)snprintf(needle, sizeof(needle), "delta=%d ", 1000 + (int)i);
        CHECK_MSG(strstr(out, needle) == NULL, "unexpected=%s", needle);
    }
    CHECK_MSG(t_log_tail == capacity && t_log_head == capacity, "tail=%" PRIu32 " head=%" PRIu32, t_log_tail, t_log_head);

    /* Wrap-around ordering across end of ring buffer. */
    for (uint32_t i = 0u; i < 10u; i++) {
        ssb_log_push(
            2000 + (int32_t)i,
            1u,
            0u,
            6000u + i,
            SSB_ACTION_SWALLOW,
            (const uint8_t *)k_app,
            sizeof(k_app) - 1u
        );
    }
    CHECK_MSG(t_log_head == 9u, "head=%" PRIu32, t_log_head);
    CHECK(capture_log_flush(out, sizeof(out), &out_len));
    pos = 0u;
    expected[0] = '\0';
    for (uint32_t i = 0u; i < 10u; i++) {
        int n = snprintf(
            expected + pos,
            sizeof(expected) - pos,
            "[wheel] axis=H delta=%d flags=0x0 pid=%u proc=app.exe action=swallow\n",
            2000 + (int)i,
            (unsigned int)(6000u + i)
        );
        CHECK(n > 0 && pos + (size_t)n < sizeof(expected));
        if (n > 0) {
            pos += (size_t)n;
        }
    }
    CHECK_MSG(out_len == pos && strcmp(out, expected) == 0, "out=%s", out);
    CHECK_MSG(t_log_tail == 9u && t_log_head == 9u, "tail=%" PRIu32 " head=%" PRIu32, t_log_tail, t_log_head);

    /* Process names longer than SSB_PROC_NAME_MAX - 1 are truncated and NUL-terminated. */
    uint8_t long_name[120];
    memset(long_name, 'x', sizeof(long_name));
    uint32_t slot = t_log_head;
    ssb_log_push(120, 0u, 0u, 7000u, SSB_ACTION_PASS, long_name, sizeof(long_name));
    CHECK_MSG(t_log_ring[slot].proc_len == SSB_PROC_NAME_MAX - 1u, "proc_len=%zu", t_log_ring[slot].proc_len);
    CHECK(t_log_ring[slot].proc[SSB_PROC_NAME_MAX - 1u] == 0u);

    CHECK(capture_log_flush(out, sizeof(out), &out_len));
    char trunc_name[SSB_PROC_NAME_MAX];
    memset(trunc_name, 'x', SSB_PROC_NAME_MAX - 1u);
    trunc_name[SSB_PROC_NAME_MAX - 1u] = '\0';
    int n = snprintf(
        expected,
        sizeof(expected),
        "[wheel] axis=V delta=120 flags=0x0 pid=7000 proc=%s action=pass\n",
        trunc_name
    );
    CHECK(n > 0 && out_len == (size_t)n && strcmp(out, expected) == 0);
}

static int g_spy_calls = 0;
static int32_t g_spy_action = SSB_ACTION_PASS;
static ssb_raw_wheel_event_t g_spy_last_ev;

static int32_t spy_wheel_cb(
    const ssb_raw_wheel_event_t *ev,
    const uint8_t *proc_ptr,
    size_t proc_len,
    ssb_hook_context_t *ctx
) {
    (void)proc_ptr;
    (void)proc_len;
    (void)ctx;
    g_spy_calls++;
    if (ev) {
        g_spy_last_ev = *ev;
    }
    return g_spy_action;
}

static void test_modifier_flags_capture(void) {
    CHECK(SSB_FLAG_INJECTED == 1u);
    CHECK(SSB_FLAG_CTRL == 2u);
    CHECK(SSB_FLAG_SHIFT == 4u);
    CHECK(SSB_FLAG_ALT == 8u);
    CHECK((SSB_FLAG_INJECTED & (SSB_FLAG_CTRL | SSB_FLAG_SHIFT | SSB_FLAG_ALT)) == 0u);
    CHECK((SSB_FLAG_CTRL & (SSB_FLAG_SHIFT | SSB_FLAG_ALT)) == 0u);
    CHECK((SSB_FLAG_SHIFT & SSB_FLAG_ALT) == 0u);

    /* Only the high bit (0x8000) indicates key-down; toggle bit 1 and positive values do not. */
    CHECK(ssb_modifier_flags_from_key_states(0, 0, 0) == 0u);
    CHECK(ssb_modifier_flags_from_key_states((SHORT)1, (SHORT)1, (SHORT)1) == 0u);
    CHECK(ssb_modifier_flags_from_key_states((SHORT)INT16_MAX, (SHORT)INT16_MAX, (SHORT)INT16_MAX) == 0u);

    CHECK(ssb_modifier_flags_from_key_states((SHORT)INT16_MIN, 0, 0) == SSB_FLAG_CTRL);
    CHECK(ssb_modifier_flags_from_key_states(0, (SHORT)(INT16_MIN + 1), 0) == SSB_FLAG_SHIFT);
    CHECK(ssb_modifier_flags_from_key_states(0, 0, (SHORT)-1) == SSB_FLAG_ALT);
    CHECK(
        ssb_modifier_flags_from_key_states((SHORT)INT16_MIN, (SHORT)-1, 0)
        == (SSB_FLAG_CTRL | SSB_FLAG_SHIFT)
    );
    CHECK(
        ssb_modifier_flags_from_key_states((SHORT)-1, (SHORT)1, (SHORT)INT16_MIN)
        == (SSB_FLAG_CTRL | SSB_FLAG_ALT)
    );
    CHECK(
        ssb_modifier_flags_from_key_states((SHORT)INT16_MAX, (SHORT)INT16_MIN, (SHORT)(INT16_MIN + 1))
        == (SSB_FLAG_SHIFT | SSB_FLAG_ALT)
    );
    CHECK(
        ssb_modifier_flags_from_key_states((SHORT)-1, (SHORT)INT16_MIN, (SHORT)(INT16_MIN + 1))
        == (SSB_FLAG_CTRL | SSB_FLAG_SHIFT | SSB_FLAG_ALT)
    );

    uint32_t live_mods = ssb_query_modifier_flags();
    CHECK((live_mods & ~(SSB_FLAG_CTRL | SSB_FLAG_SHIFT | SSB_FLAG_ALT)) == 0u);
}

static void test_mouse_proc_inject_fast_path_and_dispatch(void) {
    ssb_hook_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.log_events = 1u;

    memset(&g_spy_last_ev, 0, sizeof(g_spy_last_ev));
    g_spy_calls = 0;
    g_spy_action = SSB_ACTION_SWALLOW_AND_TICK;

    t_on_wheel = spy_wheel_cb;
    t_ctx = &ctx;
    t_need_tick = false;
    t_log_head = 0u;
    t_log_tail = 0u;
    memset(t_proc_cache, 0, sizeof(t_proc_cache));
    t_proc_cache_next = 0u;

    MSLLHOOKSTRUCT ms;
    memset(&ms, 0, sizeof(ms));
    ms.pt.x = -32000;
    ms.pt.y = -32000;
    ms.mouseData = (DWORD)((uint32_t)(uint16_t)(int16_t)(120) << 16);
    ms.flags = LLMHF_INJECTED;
    ms.dwExtraInfo = (ULONG_PTR)SSB_INJECT_TAG;

    /* Self-injected vertical and horizontal wheel events bypass callback and logging. */
    LRESULT lr = ssb_mouse_proc(HC_ACTION, WM_MOUSEWHEEL, (LPARAM)&ms);
    CHECK_MSG(lr == 0, "lr=%lld", (long long)lr);
    CHECK(g_spy_calls == 0);
    CHECK(!t_need_tick);
    CHECK(t_log_head == 0u && t_log_tail == 0u);

    lr = ssb_mouse_proc(HC_ACTION, WM_MOUSEHWHEEL, (LPARAM)&ms);
    CHECK_MSG(lr == 0, "lr=%lld", (long long)lr);
    CHECK(g_spy_calls == 0);
    CHECK(!t_need_tick);
    CHECK(t_log_head == 0u && t_log_tail == 0u);

    /* Injected with non-matching tag is forwarded to callback with SSB_FLAG_INJECTED. */
    g_spy_action = SSB_ACTION_PASS;
    ms.mouseData = (DWORD)((uint32_t)(uint16_t)(int16_t)(-120) << 16);
    ms.flags = LLMHF_INJECTED;
    ms.dwExtraInfo = (ULONG_PTR)(SSB_INJECT_TAG ^ UINT64_C(1));

    uint32_t expected_mods = ssb_query_modifier_flags();
    lr = ssb_mouse_proc(HC_ACTION, WM_MOUSEWHEEL, (LPARAM)&ms);
    CHECK_MSG(lr == 0, "lr=%lld", (long long)lr);
    CHECK_MSG(g_spy_calls == 1, "calls=%d", g_spy_calls);
    CHECK_MSG(g_spy_last_ev.delta == -120, "delta=%" PRId32, g_spy_last_ev.delta);
    CHECK(g_spy_last_ev.horizontal == 0u);
    CHECK(g_spy_last_ev.flags == (SSB_FLAG_INJECTED | expected_mods));
    CHECK(g_spy_last_ev.extra_info == (SSB_INJECT_TAG ^ UINT64_C(1)));
    CHECK(g_spy_last_ev.x == -32000 && g_spy_last_ev.y == -32000);
    CHECK(!t_need_tick);
    CHECK_MSG(t_log_head == 1u, "log_head=%" PRIu32, t_log_head);

    /* Matching tag WITHOUT LLMHF_INJECTED is NOT skipped by fast path. */
    g_spy_action = SSB_ACTION_SWALLOW_AND_TICK;
    ms.mouseData = (DWORD)((uint32_t)(uint16_t)(int16_t)(120) << 16);
    ms.flags = 0u;
    ms.dwExtraInfo = (ULONG_PTR)SSB_INJECT_TAG;

    expected_mods = ssb_query_modifier_flags();
    lr = ssb_mouse_proc(HC_ACTION, WM_MOUSEHWHEEL, (LPARAM)&ms);
    CHECK_MSG(lr == 1, "lr=%lld", (long long)lr);
    CHECK_MSG(g_spy_calls == 2, "calls=%d", g_spy_calls);
    CHECK_MSG(g_spy_last_ev.delta == 120, "delta=%" PRId32, g_spy_last_ev.delta);
    CHECK(g_spy_last_ev.horizontal == 1u);
    CHECK(g_spy_last_ev.flags == expected_mods);
    CHECK(t_need_tick);
    CHECK_MSG(t_log_head == 2u, "log_head=%" PRIu32, t_log_head);

    /* SSB_ACTION_SWALLOW returns 1 without requesting a tick. */
    t_need_tick = false;
    g_spy_action = SSB_ACTION_SWALLOW;
    lr = ssb_mouse_proc(HC_ACTION, WM_MOUSEWHEEL, (LPARAM)&ms);
    CHECK_MSG(lr == 1, "lr=%lld", (long long)lr);
    CHECK_MSG(g_spy_calls == 3, "calls=%d", g_spy_calls);
    CHECK(!t_need_tick);

    /* Non-wheel message and negative nCode pass through untouched. */
    lr = ssb_mouse_proc(HC_ACTION, WM_MOUSEMOVE, (LPARAM)&ms);
    CHECK(lr == 0);
    CHECK(g_spy_calls == 3);

    lr = ssb_mouse_proc(-1, WM_MOUSEWHEEL, (LPARAM)&ms);
    CHECK(lr == 0);
    CHECK(g_spy_calls == 3);

    t_on_wheel = NULL;
    t_ctx = NULL;
    t_need_tick = false;
    t_log_head = 0u;
    t_log_tail = 0u;
}

static int32_t lifecycle_wheel_cb(
    const ssb_raw_wheel_event_t *ev,
    const uint8_t *proc_ptr,
    size_t proc_len,
    ssb_hook_context_t *ctx
) {
    (void)ev;
    (void)proc_ptr;
    (void)proc_len;
    (void)ctx;
    return SSB_ACTION_PASS;
}

static int32_t lifecycle_tick_cb(uint64_t now_us, ssb_hook_context_t *ctx) {
    (void)now_us;
    (void)ctx;
    return SSB_TICK_IDLE;
}

typedef struct {
    ssb_hook_context_t ctx;
    uint32_t tick_interval_us;
    int32_t rc;
    ssb_wheel_cb_t tls_on_wheel_after;
    ssb_hook_context_t *tls_ctx_after;
    bool tls_need_tick_after;
    LONG active_tid_after;
} hook_worker_args_t;

static DWORD WINAPI hook_worker_proc(LPVOID param) {
    hook_worker_args_t *args = (hook_worker_args_t *)param;
    /* Pre-dirty TLS fields to confirm ssb_hook_run resets and clears them on exit. */
    t_on_wheel = lifecycle_wheel_cb;
    t_ctx = &args->ctx;
    t_need_tick = true;

    args->rc = ssb_hook_run(
        lifecycle_wheel_cb,
        lifecycle_tick_cb,
        &args->ctx,
        args->tick_interval_us
    );
    args->tls_on_wheel_after = t_on_wheel;
    args->tls_ctx_after = t_ctx;
    args->tls_need_tick_after = t_need_tick;
    args->active_tid_after = InterlockedCompareExchange(&g_active_tid, 0, 0);
    return 0u;
}

static bool wait_for_active_tid(HANDLE thread, DWORD timeout_ms) {
    ULONGLONG start_ms = GetTickCount64();
    while (GetTickCount64() - start_ms < (ULONGLONG)timeout_ms) {
        if (InterlockedCompareExchange(&g_active_tid, 0, 0) != 0) {
            return true;
        }
        if (WaitForSingleObject(thread, 1u) == WAIT_OBJECT_0) {
            break;
        }
    }
    return InterlockedCompareExchange(&g_active_tid, 0, 0) != 0;
}

static void check_worker_cleaned_up(const hook_worker_args_t *args) {
    CHECK_MSG(args->rc == SSB_OK, "rc=%" PRId32, args->rc);
    CHECK(args->tls_on_wheel_after == NULL);
    CHECK(args->tls_ctx_after == NULL);
    CHECK(!args->tls_need_tick_after);
    CHECK_MSG(args->active_tid_after == 0, "active_tid_after=%ld", (long)args->active_tid_after);
    CHECK_MSG(
        InterlockedCompareExchange(&g_active_tid, 0, 0) == 0,
        "g_active_tid=%ld",
        (long)InterlockedCompareExchange(&g_active_tid, 0, 0)
    );
}

static void init_worker_args(hook_worker_args_t *args, uint32_t tick_interval_us) {
    memset(args, 0, sizeof(*args));
    args->tick_interval_us = tick_interval_us;
    args->rc = -1;
    args->tls_on_wheel_after = lifecycle_wheel_cb;
    args->tls_ctx_after = &args->ctx;
    args->tls_need_tick_after = true;
    args->active_tid_after = -1;
}

static void stop_and_join_worker(HANDLE thread, const hook_worker_args_t *args) {
    ssb_hook_stop();
    DWORD wait_rc = WaitForSingleObject(thread, 5000u);
    CHECK_MSG(wait_rc == WAIT_OBJECT_0, "wait_rc=%lu", (unsigned long)wait_rc);
    if (wait_rc != WAIT_OBJECT_0) {
        ssb_hook_stop();
        wait_rc = WaitForSingleObject(thread, 1000u);
    }
    (void)CloseHandle(thread);
    if (wait_rc == WAIT_OBJECT_0) {
        check_worker_cleaned_up(args);
    }
}

static void test_hook_run_and_concurrent_stop_lifecycle(void) {
    CHECK(ssb_is_supported() == 1u);
    CHECK(ssb_send_wheel(0, 0u) == SSB_OK);
    CHECK(ssb_send_wheel(0, 1u) == SSB_OK);

    /* Calling ssb_hook_stop while idle must be a safe no-op. */
    ssb_hook_stop();
    CHECK(InterlockedCompareExchange(&g_active_tid, 0, 0) == 0);

    ssb_hook_context_t main_ctx;
    memset(&main_ctx, 0, sizeof(main_ctx));

    CHECK(ssb_hook_run(NULL, lifecycle_tick_cb, &main_ctx, 8333u) == SSB_ERR_HOOK);
    CHECK(ssb_hook_run(lifecycle_wheel_cb, NULL, &main_ctx, 8333u) == SSB_ERR_HOOK);
    CHECK(ssb_hook_run(lifecycle_wheel_cb, lifecycle_tick_cb, NULL, 8333u) == SSB_ERR_HOOK);
    CHECK(InterlockedCompareExchange(&g_active_tid, 0, 0) == 0);

    /* Cycle 1: settled worker loop, concurrent SSB_ERR_BUSY, then stop. */
    hook_worker_args_t args1;
    init_worker_args(&args1, 8333u);

    HANDLE t1 = CreateThread(NULL, 0u, hook_worker_proc, &args1, 0u, NULL);
    CHECK(t1 != NULL);
    if (t1 != NULL) {
        bool started = wait_for_active_tid(t1, 5000u);
        CHECK(started);
        CHECK(WaitForSingleObject(t1, 0u) == WAIT_TIMEOUT);

        Sleep(20u);
        int32_t busy_rc = ssb_hook_run(lifecycle_wheel_cb, lifecycle_tick_cb, &main_ctx, 8333u);
        CHECK_MSG(busy_rc == SSB_ERR_BUSY, "busy_rc=%" PRId32, busy_rc);
        CHECK(t_on_wheel == NULL);
        CHECK(t_ctx == NULL);

        stop_and_join_worker(t1, &args1);
    }

    /* Cycle 2: immediate concurrent stop as soon as g_active_tid is published, proving re-entry. */
    hook_worker_args_t args2;
    init_worker_args(&args2, 8333u);

    HANDLE t2 = CreateThread(NULL, 0u, hook_worker_proc, &args2, 0u, NULL);
    CHECK(t2 != NULL);
    if (t2 != NULL) {
        bool started = wait_for_active_tid(t2, 5000u);
        CHECK(started);
        stop_and_join_worker(t2, &args2);
    }
}

int main(void) {
    test_now_us_monotonic_and_non_overflow();
    test_proc_cache_hit_ttl_and_eviction();
    test_log_ring_push_drop_and_flush_order();
    test_modifier_flags_capture();
    test_mouse_proc_inject_fast_path_and_dispatch();
    test_hook_run_and_concurrent_stop_lifecycle();

    if (g_failures != 0) {
        fprintf(stderr, "hook_win_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    fprintf(stdout, "hook_win_tests: all 6 suites passed\n");
    return 0;
}
