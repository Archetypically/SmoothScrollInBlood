/* Standalone headless Win32 unit tests for native/win/tray_win.c.
 *
 * Includes tray_win.c directly so static helpers and thread-local/internal state
 * can be verified without expanding the exported C ABI.
 *
 * Strictly headless: never displays a visible window, never invokes ShellExecuteW,
 * and never writes to HKCU\...\CurrentVersion\Run. */
#include "tray_win.c"

#include <inttypes.h>
#include <stdio.h>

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

static void test_tooltip_and_pause_labels(void) {
    CHECK(wcscmp(ssb_tray_tooltip_for_state(false), L"SmoothScrollInBlood") == 0);
    CHECK(wcscmp(ssb_tray_tooltip_for_state(true), L"SmoothScrollInBlood (Paused)") == 0);
    CHECK(wcscmp(ssb_tray_pause_menu_label(false), L"Pause") == 0);
    CHECK(wcscmp(ssb_tray_pause_menu_label(true), L"Resume") == 0);
}

static void test_quote_path(void) {
    wchar_t out[64];

    CHECK(!ssb_tray_quote_path(NULL, out, 64u));
    CHECK(!ssb_tray_quote_path(L"", out, 64u));
    CHECK(!ssb_tray_quote_path(L"C:\\app.exe", NULL, 64u));
    CHECK(!ssb_tray_quote_path(L"C:\\app.exe", out, 3u));
    CHECK(!ssb_tray_quote_path(L"C:\\bad\"quote.exe", out, 64u));
    CHECK(!ssb_tray_quote_path(L"C:\\bad\nctrl.exe", out, 64u));

    CHECK(ssb_tray_quote_path(L"C:\\Program Files\\SmoothScroll\\smoothscroll.exe", out, 64u));
    CHECK(wcscmp(out, L"\"C:\\Program Files\\SmoothScroll\\smoothscroll.exe\"") == 0);

    /* Exact buffer boundary: len=3 ("a\b") requires 3 + 2 quotes + 1 NUL = 6 chars. */
    wchar_t exact[6];
    CHECK(!ssb_tray_quote_path(L"a\\b", exact, 5u));
    CHECK(ssb_tray_quote_path(L"a\\b", exact, 6u));
    CHECK(wcscmp(exact, L"\"a\\b\"") == 0);
}

static void test_autostart_isolated_registry_round_trip(void) {
    wchar_t subkey[128];
    int n = swprintf(
        subkey,
        sizeof(subkey) / sizeof(subkey[0]),
        L"Software\\SmoothScrollInBlood_Test_%lu",
        (unsigned long)GetCurrentProcessId()
    );
    CHECK(n > 0);
    static const wchar_t k_value[] = L"TestAutostart";
    static const wchar_t k_cmd[] = L"\"C:\\SmoothScrollInBlood\\smoothscroll.exe\"";

    (void)RegDeleteTreeW(HKEY_CURRENT_USER, subkey);

    CHECK(!ssb_autostart_is_enabled_in(HKEY_CURRENT_USER, subkey, k_value));
    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, NULL, k_value, k_cmd, true) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, subkey, NULL, k_cmd, true) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, subkey, k_value, L"", true) == SSB_TRAY_ERR_PARAM);

    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, subkey, k_value, k_cmd, true) == SSB_TRAY_OK);
    CHECK(ssb_autostart_is_enabled_in(HKEY_CURRENT_USER, subkey, k_value));

    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, subkey, k_value, NULL, false) == SSB_TRAY_OK);
    CHECK(!ssb_autostart_is_enabled_in(HKEY_CURRENT_USER, subkey, k_value));

    /* Disabling a missing entry is idempotent and returns SSB_TRAY_OK. */
    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, subkey, k_value, NULL, false) == SSB_TRAY_OK);

    (void)RegDeleteTreeW(HKEY_CURRENT_USER, subkey);
    CHECK(ssb_autostart_set_enabled_in(HKEY_CURRENT_USER, subkey, k_value, NULL, false) == SSB_TRAY_OK);
}

static void test_open_config_validation(void) {
    static const uint8_t k_bad_utf8[] = { 0xFFu, 0xFEu, 0x80u };
    static const uint8_t k_embedded_nul[] = { 'c', 'f', 'g', 0x00u, '.', 'j', 's', 'o', 'n' };
    static const uint8_t k_ctrl_char[] = { 'c', '\n', 'f', 'g' };

    CHECK(ssb_tray_open_config(NULL, 0u) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_tray_open_config(NULL, 4u) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_tray_open_config((const uint8_t *)"", 0u) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_tray_open_config(k_bad_utf8, sizeof(k_bad_utf8)) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_tray_open_config(k_embedded_nul, sizeof(k_embedded_nul)) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_tray_open_config(k_ctrl_char, sizeof(k_ctrl_char)) == SSB_TRAY_ERR_PARAM);
}

static void test_build_menu_items_and_states(void) {
    wchar_t label[64];

    HMENU m1 = ssb_tray_build_menu(false, true, false);
    CHECK(m1 != NULL);
    if (m1) {
        CHECK_MSG(GetMenuItemCount(m1) == 9, "count=%d", GetMenuItemCount(m1));
        CHECK(GetMenuStringW(m1, (UINT)SSB_MENU_ID_SETTINGS, label, 64, MF_BYCOMMAND) > 0);
        CHECK(wcscmp(label, L"Settings...") == 0);
        CHECK((GetMenuState(m1, (UINT)SSB_MENU_ID_SETTINGS, MF_BYCOMMAND) & MF_GRAYED) == 0u);
        CHECK(GetMenuStringW(m1, (UINT)SSB_MENU_ID_TOGGLE_PAUSE, label, 64, MF_BYCOMMAND) > 0);
        CHECK(wcscmp(label, L"Pause") == 0);
        CHECK((GetMenuState(m1, (UINT)SSB_MENU_ID_RELOAD_CONFIG, MF_BYCOMMAND) & MF_GRAYED) == 0u);
        CHECK((GetMenuState(m1, (UINT)SSB_MENU_ID_OPEN_CONFIG, MF_BYCOMMAND) & MF_GRAYED) == 0u);
        CHECK((GetMenuState(m1, (UINT)SSB_MENU_ID_AUTOSTART, MF_BYCOMMAND) & MF_CHECKED) == 0u);
        (void)DestroyMenu(m1);
    }

    HMENU m2 = ssb_tray_build_menu(true, false, true);
    CHECK(m2 != NULL);
    if (m2) {
        CHECK_MSG(GetMenuItemCount(m2) == 9, "count=%d", GetMenuItemCount(m2));
        CHECK((GetMenuState(m2, (UINT)SSB_MENU_ID_SETTINGS, MF_BYCOMMAND) & MF_GRAYED) != 0u);
        CHECK(GetMenuStringW(m2, (UINT)SSB_MENU_ID_TOGGLE_PAUSE, label, 64, MF_BYCOMMAND) > 0);
        CHECK(wcscmp(label, L"Resume") == 0);
        CHECK((GetMenuState(m2, (UINT)SSB_MENU_ID_RELOAD_CONFIG, MF_BYCOMMAND) & MF_GRAYED) != 0u);
        CHECK((GetMenuState(m2, (UINT)SSB_MENU_ID_OPEN_CONFIG, MF_BYCOMMAND) & MF_GRAYED) != 0u);
        CHECK((GetMenuState(m2, (UINT)SSB_MENU_ID_AUTOSTART, MF_BYCOMMAND) & MF_CHECKED) != 0u);
        (void)DestroyMenu(m2);
    }
}

static int g_spy_count = 0;
static int32_t g_spy_last_action = 0;
static void *g_spy_last_user_data = NULL;

static void spy_tray_action_cb(int32_t action, void *user_data) {
    g_spy_count++;
    g_spy_last_action = action;
    g_spy_last_user_data = user_data;
}

static void test_dispatch_menu_cmd_callbacks(void) {
    int token = 42;
    g_spy_count = 0;
    g_spy_last_action = 0;
    g_spy_last_user_data = NULL;

    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_on_action = spy_tray_action_cb;
    g_tray_user_data = &token;
    ReleaseSRWLockExclusive(&g_tray_state_mu);

    ssb_tray_dispatch_menu_cmd(SSB_MENU_ID_TOGGLE_PAUSE);
    CHECK(g_spy_count == 1);
    CHECK(g_spy_last_action == SSB_TRAY_ACTION_TOGGLE_PAUSE);
    CHECK(g_spy_last_user_data == &token);

    ssb_tray_dispatch_menu_cmd(SSB_MENU_ID_RELOAD_CONFIG);
    CHECK(g_spy_count == 2);
    CHECK(g_spy_last_action == SSB_TRAY_ACTION_RELOAD);
    CHECK(g_spy_last_user_data == &token);

    ssb_tray_dispatch_menu_cmd(SSB_MENU_ID_QUIT);
    CHECK(g_spy_count == 3);
    CHECK(g_spy_last_action == SSB_TRAY_ACTION_QUIT);
    CHECK(g_spy_last_user_data == &token);

    ssb_tray_dispatch_menu_cmd(0);
    CHECK(g_spy_count == 3);

    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_on_action = NULL;
    g_tray_user_data = NULL;
    ReleaseSRWLockExclusive(&g_tray_state_mu);
}

static void test_tray_thread_lifecycle_and_messages(void) {
    CHECK(ssb_tray_is_supported() == 1u);

    /* Stopping while idle is a safe no-op. */
    ssb_tray_stop();
    ssb_tray_set_paused(1u);

    static const uint8_t k_bad_utf8[] = { 0xFFu, 0xFEu };
    CHECK(ssb_tray_start(NULL, 4u, 0u, spy_tray_action_cb, NULL) == SSB_TRAY_ERR_PARAM);
    CHECK(ssb_tray_start(k_bad_utf8, sizeof(k_bad_utf8), 0u, spy_tray_action_cb, NULL) == SSB_TRAY_ERR_PARAM);

    static const char k_cfg[] = "C:\\SmoothScrollInBlood\\config.json";
    CHECK(ssb_tray_start((const uint8_t *)k_cfg, strlen(k_cfg), 0u, spy_tray_action_cb, NULL) == SSB_TRAY_OK);
    CHECK(ssb_tray_start((const uint8_t *)k_cfg, strlen(k_cfg), 0u, spy_tray_action_cb, NULL) == SSB_TRAY_ERR_INIT);

    HWND hwnd = NULL;
    AcquireSRWLockShared(&g_tray_state_mu);
    hwnd = g_tray_hwnd;
    ReleaseSRWLockShared(&g_tray_state_mu);

    CHECK(hwnd != NULL);
    if (hwnd != NULL) {
        CHECK(!IsWindowVisible(hwnd));
        CHECK(ssb_tray_query_dpi(hwnd) >= 96u);

        ssb_tray_set_paused(1u);
        ssb_tray_set_paused(0u);

        UINT taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
        if (taskbar_msg != 0u) {
            (void)SendMessageW(hwnd, taskbar_msg, 0u, 0);
        }
        RECT suggested = { 0, 0, 0, 0 };
        (void)SendMessageW(hwnd, WM_DPICHANGED, MAKEWPARAM(120, 120), (LPARAM)&suggested);
        (void)SendMessageW(hwnd, WM_SETTINGCHANGE, 0u, (LPARAM)L"ImmersiveColorSet");
        CHECK(SendMessageW(hwnd, WM_QUERYENDSESSION, 0u, 0) == TRUE);
    }

    ssb_tray_stop();
    AcquireSRWLockShared(&g_tray_state_mu);
    CHECK(g_tray_hwnd == NULL);
    CHECK(g_tray_on_action == NULL);
    CHECK(g_tray_config_path[0] == L'\0');
    ReleaseSRWLockShared(&g_tray_state_mu);
    CHECK(g_tray_thread == NULL);

    /* Second stop is idempotent; icon loading works cleanly outside the tray thread. */
    ssb_tray_stop();
    ssb_tray_ensure_icon(NULL);
    CHECK(g_tray_icon != NULL);
    if (g_tray_icon && g_tray_icon_owned) {
        (void)DestroyIcon(g_tray_icon);
    }
    g_tray_icon = NULL;
    g_tray_icon_owned = false;
    g_tray_icon_dpi = 0u;

    /* Second start/stop cycle succeeds cleanly. */
    CHECK(ssb_tray_start(NULL, 0u, 1u, spy_tray_action_cb, NULL) == SSB_TRAY_OK);
    ssb_tray_stop();
    CHECK(g_tray_thread == NULL);
}

int main(void) {
    test_tooltip_and_pause_labels();
    test_quote_path();
    test_autostart_isolated_registry_round_trip();
    test_open_config_validation();
    test_build_menu_items_and_states();
    test_dispatch_menu_cmd_callbacks();
    test_tray_thread_lifecycle_and_messages();

    if (g_failures != 0) {
        fprintf(stderr, "tray_win_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    fprintf(stdout, "tray_win_tests: all 7 suites passed\n");
    return 0;
}
