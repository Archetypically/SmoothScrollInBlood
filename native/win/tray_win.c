/* Windows notification-area (system tray) icon and context menu.
 *
 * Patterned after anomalyco/switchblade's tray_hotkey_win.c:
 * - A dedicated message thread owns a hidden top-level WS_POPUP window (never
 *   HWND_MESSAGE, which misses the TaskbarCreated broadcast when Explorer restarts).
 * - All shared state is guarded by SRWLOCK; callbacks, ShellExecuteW, and registry
 *   operations run outside locks and never execute on LowLevelMouseProc. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "ssb_settings.h"
#include "ssb_tray.h"

#define SSB_TRAY_CLASS          L"SmoothScrollInBloodHiddenTray"
#define SSB_TRAY_TITLE          L"SmoothScrollInBlood"
#define SSB_TRAY_UID            1u
#define SSB_TRAY_PATH_MAX       1024u

#define SSB_WM_TRAY             (WM_APP + 1u)
#define SSB_WM_TRAY_REFRESH     (WM_APP + 2u)
#define SSB_WM_TRAY_SHUTDOWN    (WM_APP + 3u)

#define SSB_MENU_ID_TOGGLE_PAUSE  1
#define SSB_MENU_ID_RELOAD_CONFIG 2
#define SSB_MENU_ID_OPEN_CONFIG   3
#define SSB_MENU_ID_AUTOSTART     4
#define SSB_MENU_ID_QUIT          5
#define SSB_MENU_ID_SETTINGS      6

#define SSB_AUTOSTART_SUBKEY    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define SSB_AUTOSTART_VALUE     L"SmoothScrollInBlood"

typedef int (WINAPI *ssb_set_preferred_app_mode_fn_t)(int);
typedef void (WINAPI *ssb_flush_menu_themes_fn_t)(void);

static SRWLOCK g_tray_lifecycle_mu = SRWLOCK_INIT;
static SRWLOCK g_tray_state_mu = SRWLOCK_INIT;

/* Guarded by g_tray_lifecycle_mu. */
static HANDLE g_tray_thread = NULL;
static DWORD  g_tray_thread_id = 0u;
static HANDLE g_tray_ready = NULL;
static bool   g_tray_atexit = false;

/* Guarded by g_tray_state_mu. */
static HWND                 g_tray_hwnd = NULL;
static bool                 g_tray_paused = false;
static wchar_t              g_tray_config_path[SSB_TRAY_PATH_MAX];
static uint8_t              g_tray_config_path_u8[SSB_TRAY_PATH_MAX * 3u];
static size_t               g_tray_config_path_u8_len = 0u;
static ssb_tray_action_cb_t g_tray_on_action = NULL;
static void                *g_tray_user_data = NULL;

/* Tray thread only. */
static UINT  g_tray_taskbar_msg = 0u;
static bool  g_tray_added = false;
static bool  g_tray_v4 = false;
static HICON g_tray_icon = NULL;
static UINT  g_tray_icon_dpi = 0u;
static bool  g_tray_icon_owned = false;

static const wchar_t *ssb_tray_tooltip_for_state(bool paused) {
    return paused ? L"SmoothScrollInBlood (Paused)" : L"SmoothScrollInBlood";
}

static const wchar_t *ssb_tray_pause_menu_label(bool paused) {
    return paused ? L"Resume" : L"Pause";
}

static bool ssb_tray_utf8_to_wide(const uint8_t *utf8, size_t utf8_len, wchar_t *out, size_t out_cap) {
    if (!utf8 || utf8_len == 0u || !out || out_cap < 2u) {
        return false;
    }
    if (utf8_len > (size_t)INT_MAX || memchr(utf8, 0, utf8_len) != NULL) {
        return false;
    }
    int n = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)utf8, (int)utf8_len, out, (int)(out_cap - 1u)
    );
    if (n <= 0) {
        return false;
    }
    out[n] = L'\0';
    for (int i = 0; i < n; i++) {
        if (out[i] < 0x20) {
            out[0] = L'\0';
            return false;
        }
    }
    return true;
}

static bool ssb_tray_quote_path(const wchar_t *path, wchar_t *out, size_t out_cap) {
    if (!path || path[0] == L'\0' || !out || out_cap < 4u) {
        return false;
    }
    size_t len = wcslen(path);
    for (size_t i = 0u; i < len; i++) {
        if (path[i] == L'"' || path[i] < 0x20) {
            return false;
        }
    }
    if (len > out_cap - 3u) {
        return false;
    }
    out[0] = L'"';
    memcpy(out + 1u, path, len * sizeof(wchar_t));
    out[len + 1u] = L'"';
    out[len + 2u] = L'\0';
    return true;
}

static bool ssb_autostart_is_enabled_in(HKEY root, const wchar_t *subkey, const wchar_t *value_name) {
    DWORD cb = 0u;
    LONG rc = RegGetValueW(root, subkey, value_name, RRF_RT_REG_SZ, NULL, NULL, &cb);
    return rc == ERROR_SUCCESS && cb > (DWORD)sizeof(wchar_t);
}

static int32_t ssb_autostart_set_enabled_in(
    HKEY root,
    const wchar_t *subkey,
    const wchar_t *value_name,
    const wchar_t *command,
    bool enabled
) {
    if (!subkey || !value_name) {
        return SSB_TRAY_ERR_PARAM;
    }
    if (enabled) {
        if (!command || command[0] == L'\0') {
            return SSB_TRAY_ERR_PARAM;
        }
        size_t len = wcslen(command);
        size_t byte_len = (len + 1u) * sizeof(wchar_t);
        if (byte_len > (size_t)MAXDWORD) {
            return SSB_TRAY_ERR_PARAM;
        }
        HKEY hkey = NULL;
        LONG rc = RegCreateKeyExW(
            root, subkey, 0u, NULL, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, NULL, &hkey, NULL
        );
        if (rc != ERROR_SUCCESS) {
            return SSB_TRAY_ERR_SYSTEM;
        }
        rc = RegSetValueExW(hkey, value_name, 0u, REG_SZ, (const BYTE *)command, (DWORD)byte_len);
        (void)RegCloseKey(hkey);
        return rc == ERROR_SUCCESS ? SSB_TRAY_OK : SSB_TRAY_ERR_SYSTEM;
    }

    HKEY hkey = NULL;
    LONG rc = RegOpenKeyExW(root, subkey, 0u, KEY_SET_VALUE, &hkey);
    if (rc == ERROR_FILE_NOT_FOUND) {
        return SSB_TRAY_OK;
    }
    if (rc != ERROR_SUCCESS) {
        return SSB_TRAY_ERR_SYSTEM;
    }
    rc = RegDeleteValueW(hkey, value_name);
    (void)RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND) ? SSB_TRAY_OK : SSB_TRAY_ERR_SYSTEM;
}

static int32_t ssb_tray_open_config_wide(const wchar_t *path) {
    if (!path || path[0] == L'\0') {
        return SSB_TRAY_ERR_PARAM;
    }
    INT_PTR rc = (INT_PTR)ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL);
    if (rc > 32) {
        return SSB_TRAY_OK;
    }
    if (rc == SE_ERR_NOASSOC || rc == SE_ERR_ASSOCINCOMPLETE) {
        wchar_t quoted[SSB_TRAY_PATH_MAX + 2u];
        if (!ssb_tray_quote_path(path, quoted, SSB_TRAY_PATH_MAX + 2u)) {
            return SSB_TRAY_ERR_PARAM;
        }
        INT_PTR fb = (INT_PTR)ShellExecuteW(NULL, L"open", L"notepad.exe", quoted, NULL, SW_SHOWNORMAL);
        return fb > 32 ? SSB_TRAY_OK : SSB_TRAY_ERR_SYSTEM;
    }
    return SSB_TRAY_ERR_SYSTEM;
}

static UINT ssb_tray_query_dpi(HWND hwnd) {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", NULL);
    UINT dpi = taskbar ? GetDpiForWindow(taskbar) : 0u;
    if (dpi == 0u && hwnd) {
        dpi = GetDpiForWindow(hwnd);
    }
    if (dpi == 0u) {
        dpi = GetDpiForSystem();
    }
    return dpi != 0u ? dpi : 96u;
}

static void ssb_tray_ensure_icon(HWND hwnd) {
    UINT dpi = ssb_tray_query_dpi(hwnd);
    if (g_tray_icon && g_tray_icon_dpi == dpi) {
        return;
    }
    int cx = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    int cy = GetSystemMetricsForDpi(SM_CYSMICON, dpi);
    if (cx <= 0) {
        cx = 16;
    }
    if (cy <= 0) {
        cy = 16;
    }
    HINSTANCE inst = GetModuleHandleW(NULL);
    HICON loaded = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    bool owned = loaded != NULL;
    if (!loaded) {
        loaded = (HICON)LoadImageW(
            NULL, IDI_APPLICATION, IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR | LR_SHARED
        );
        owned = false;
    }
    if (loaded) {
        if (g_tray_icon && g_tray_icon_owned) {
            (void)DestroyIcon(g_tray_icon);
        }
        g_tray_icon = loaded;
        g_tray_icon_owned = owned;
        g_tray_icon_dpi = dpi;
    }
}

static void ssb_tray_remove_icon(HWND hwnd) {
    if (!g_tray_added) {
        return;
    }
    NOTIFYICONDATAW del;
    memset(&del, 0, sizeof(del));
    del.cbSize = (DWORD)sizeof(del);
    del.hWnd = hwnd;
    del.uID = SSB_TRAY_UID;
    (void)Shell_NotifyIconW(NIM_DELETE, &del);
    g_tray_added = false;
    g_tray_v4 = false;
}

static void ssb_tray_emit_action(int32_t action) {
    ssb_tray_action_cb_t cb = NULL;
    void *user_data = NULL;
    AcquireSRWLockShared(&g_tray_state_mu);
    cb = g_tray_on_action;
    user_data = g_tray_user_data;
    ReleaseSRWLockShared(&g_tray_state_mu);
    if (cb) {
        cb(action, user_data);
    }
}

static bool ssb_tray_system_is_dark(void) {
    static const wchar_t k_key[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
    DWORD val = 1u;
    DWORD cb = (DWORD)sizeof(val);
    if (RegGetValueW(
            HKEY_CURRENT_USER, k_key, L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &val, &cb
        ) == ERROR_SUCCESS) {
        return val == 0u;
    }
    cb = (DWORD)sizeof(val);
    if (RegGetValueW(
            HKEY_CURRENT_USER, k_key, L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &val, &cb
        ) == ERROR_SUCCESS) {
        return val == 0u;
    }
    return false;
}

/* Sync Win32 popup menu theming with the taskbar light/dark theme via uxtheme ordinals 135/136. */
static void ssb_tray_apply_menu_theme(void) {
    static bool resolved = false;
    static ssb_set_preferred_app_mode_fn_t set_mode = NULL;
    static ssb_flush_menu_themes_fn_t flush_menus = NULL;
    if (!resolved) {
        resolved = true;
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (ux) {
            set_mode = (ssb_set_preferred_app_mode_fn_t)(uintptr_t)GetProcAddress(
                ux, MAKEINTRESOURCEA(135)
            );
            flush_menus = (ssb_flush_menu_themes_fn_t)(uintptr_t)GetProcAddress(
                ux, MAKEINTRESOURCEA(136)
            );
        }
    }
    if (set_mode) {
        (void)set_mode(ssb_tray_system_is_dark() ? 2 : 3);
    }
    if (flush_menus) {
        flush_menus();
    }
}

static uint32_t ssb_tray_get_paused_for_settings(void) {
    bool paused = false;
    AcquireSRWLockShared(&g_tray_state_mu);
    paused = g_tray_paused;
    ReleaseSRWLockShared(&g_tray_state_mu);
    return paused ? 1u : 0u;
}

static HMENU ssb_tray_build_menu(bool paused, bool has_config, bool autostart) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return NULL;
    }
    UINT cfg_flags = MF_STRING | (has_config ? 0u : MF_GRAYED);
    UINT autostart_flags = MF_STRING | (autostart ? MF_CHECKED : MF_UNCHECKED);
    (void)AppendMenuW(menu, cfg_flags, (UINT_PTR)SSB_MENU_ID_SETTINGS, L"Settings...");
    (void)AppendMenuW(menu, MF_SEPARATOR, 0u, NULL);
    (void)AppendMenuW(menu, MF_STRING, (UINT_PTR)SSB_MENU_ID_TOGGLE_PAUSE, ssb_tray_pause_menu_label(paused));
    (void)AppendMenuW(menu, cfg_flags, (UINT_PTR)SSB_MENU_ID_RELOAD_CONFIG, L"Reload Config");
    (void)AppendMenuW(menu, cfg_flags, (UINT_PTR)SSB_MENU_ID_OPEN_CONFIG, L"Open Config");
    (void)AppendMenuW(menu, MF_SEPARATOR, 0u, NULL);
    (void)AppendMenuW(menu, autostart_flags, (UINT_PTR)SSB_MENU_ID_AUTOSTART, L"Start with Windows");
    (void)AppendMenuW(menu, MF_SEPARATOR, 0u, NULL);
    (void)AppendMenuW(menu, MF_STRING, (UINT_PTR)SSB_MENU_ID_QUIT, L"Quit");
    if (has_config) {
        (void)SetMenuDefaultItem(menu, (UINT)SSB_MENU_ID_SETTINGS, FALSE);
    }
    return menu;
}

static void ssb_tray_dispatch_menu_cmd(int cmd) {
    switch (cmd) {
    case SSB_MENU_ID_SETTINGS: {
        uint8_t path_u8[SSB_TRAY_PATH_MAX * 3u];
        size_t path_len = 0u;
        AcquireSRWLockShared(&g_tray_state_mu);
        path_len = g_tray_config_path_u8_len;
        if (path_len > 0u && path_len <= sizeof(path_u8)) {
            memcpy(path_u8, g_tray_config_path_u8, path_len);
        } else {
            path_len = 0u;
        }
        ReleaseSRWLockShared(&g_tray_state_mu);
        if (path_len > 0u) {
            (void)ssb_settings_open(
                path_u8, path_len, ssb_tray_get_paused_for_settings, ssb_tray_emit_action
            );
        }
        break;
    }
    case SSB_MENU_ID_TOGGLE_PAUSE:
        ssb_tray_emit_action(SSB_TRAY_ACTION_TOGGLE_PAUSE);
        break;
    case SSB_MENU_ID_RELOAD_CONFIG:
        ssb_tray_emit_action(SSB_TRAY_ACTION_RELOAD);
        break;
    case SSB_MENU_ID_OPEN_CONFIG: {
        wchar_t path[SSB_TRAY_PATH_MAX];
        AcquireSRWLockShared(&g_tray_state_mu);
        memcpy(path, g_tray_config_path, sizeof(path));
        ReleaseSRWLockShared(&g_tray_state_mu);
        if (path[0] != L'\0') {
            (void)ssb_tray_open_config_wide(path);
        }
        break;
    }
    case SSB_MENU_ID_AUTOSTART:
        (void)ssb_tray_set_autostart(ssb_tray_autostart_enabled() ? 0u : 1u);
        break;
    case SSB_MENU_ID_QUIT:
        ssb_tray_emit_action(SSB_TRAY_ACTION_QUIT);
        break;
    default:
        break;
    }
}

static void ssb_tray_context_menu(HWND hwnd, POINT anchor, bool has_anchor) {
    POINT pt = anchor;
    bool valid = has_anchor && (pt.x != 0 || pt.y != 0) && (pt.x != -1 || pt.y != -1);
    if (!valid && !GetCursorPos(&pt)) {
        pt.x = 0;
        pt.y = 0;
    }

    bool paused = false;
    bool has_config = false;
    AcquireSRWLockShared(&g_tray_state_mu);
    paused = g_tray_paused;
    has_config = g_tray_config_path[0] != L'\0';
    ReleaseSRWLockShared(&g_tray_state_mu);

    bool autostart = ssb_tray_autostart_enabled() != 0u;
    ssb_tray_apply_menu_theme();
    HMENU menu = ssb_tray_build_menu(paused, has_config, autostart);
    if (!menu) {
        return;
    }

    (void)SetForegroundWindow(hwnd);
    int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    (void)DestroyMenu(menu);
    (void)PostMessageW(hwnd, WM_NULL, 0u, 0);

    if (IsWindow(hwnd) && cmd > 0) {
        ssb_tray_dispatch_menu_cmd(cmd);
    }
}

static void ssb_tray_apply(HWND hwnd) {
    if (!hwnd) {
        return;
    }
    bool paused = false;
    AcquireSRWLockShared(&g_tray_state_mu);
    paused = g_tray_paused;
    ReleaseSRWLockShared(&g_tray_state_mu);

    ssb_tray_ensure_icon(hwnd);

    NOTIFYICONDATAW nid;
    memset(&nid, 0, sizeof(nid));
    nid.cbSize = (DWORD)sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = SSB_TRAY_UID;
    /* NOTIFYICON_VERSION_4 suppresses szTip unless NIF_SHOWTIP is set. */
    nid.uFlags = NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    if (g_tray_icon) {
        nid.uFlags |= NIF_ICON;
        nid.hIcon = g_tray_icon;
    }
    nid.uCallbackMessage = SSB_WM_TRAY;
    const wchar_t *tip = ssb_tray_tooltip_for_state(paused);
    size_t tip_len = wcslen(tip);
    size_t tip_cap = (sizeof(nid.szTip) / sizeof(nid.szTip[0])) - 1u;
    if (tip_len > tip_cap) {
        tip_len = tip_cap;
    }
    memcpy(nid.szTip, tip, tip_len * sizeof(wchar_t));
    nid.szTip[tip_len] = L'\0';

    if (g_tray_added && Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        return;
    }
    /* First add or shell reset: attempt NIM_ADD and upgrade to NOTIFYICON_VERSION_4. */
    g_tray_added = false;
    g_tray_v4 = false;
    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        g_tray_added = true;
        NOTIFYICONDATAW ver;
        memset(&ver, 0, sizeof(ver));
        ver.cbSize = (DWORD)sizeof(ver);
        ver.hWnd = hwnd;
        ver.uID = SSB_TRAY_UID;
        ver.uVersion = NOTIFYICON_VERSION_4;
        g_tray_v4 = Shell_NotifyIconW(NIM_SETVERSION, &ver) != FALSE;
    }
}

static LRESULT CALLBACK ssb_tray_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case SSB_WM_TRAY_REFRESH:
        ssb_tray_apply(hwnd);
        return 0;
    case SSB_WM_TRAY_SHUTDOWN:
        (void)EndMenu();
        (void)DestroyWindow(hwnd);
        return 0;
    case SSB_WM_TRAY: {
        UINT ev = g_tray_v4 ? LOWORD(lp) : (UINT)lp;
        if (g_tray_v4) {
            /* Under NOTIFYICON_VERSION_4, WM_LBUTTONUP fires alongside NIN_SELECT and
             * WM_RBUTTONUP fires alongside WM_CONTEXTMENU; handle only v4 events. */
            if (ev == WM_CONTEXTMENU || ev == NIN_SELECT || ev == NIN_KEYSELECT) {
                POINT pt = { GET_X_LPARAM(wp), GET_Y_LPARAM(wp) };
                ssb_tray_context_menu(hwnd, pt, true);
            }
        } else if (ev == WM_RBUTTONUP || ev == WM_LBUTTONUP) {
            POINT pt = { 0, 0 };
            ssb_tray_context_menu(hwnd, pt, false);
        }
        return 0;
    }
    case WM_DPICHANGED:
        ssb_tray_apply(hwnd);
        return 0;
    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t *)lp, L"ImmersiveColorSet") == 0) {
            ssb_tray_apply(hwnd);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_CLOSE:
        ssb_tray_remove_icon(hwnd);
        ssb_tray_emit_action(SSB_TRAY_ACTION_QUIT);
        return 0;
    case WM_ENDSESSION:
        if (wp) {
            ssb_tray_remove_icon(hwnd);
            ssb_tray_emit_action(SSB_TRAY_ACTION_QUIT);
        }
        return 0;
    case WM_DESTROY:
        ssb_tray_remove_icon(hwnd);
        if (g_tray_icon && g_tray_icon_owned) {
            (void)DestroyIcon(g_tray_icon);
        }
        g_tray_icon = NULL;
        g_tray_icon_owned = false;
        g_tray_icon_dpi = 0u;
        AcquireSRWLockExclusive(&g_tray_state_mu);
        g_tray_hwnd = NULL;
        ReleaseSRWLockExclusive(&g_tray_state_mu);
        PostQuitMessage(0);
        return 0;
    default:
        if (g_tray_taskbar_msg != 0u && msg == g_tray_taskbar_msg) {
            /* Explorer restarted: the shell dropped existing tray icons, so re-add ours. */
            g_tray_added = false;
            g_tray_v4 = false;
            ssb_tray_apply(hwnd);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static DWORD WINAPI ssb_tray_thread_proc(LPVOID param) {
    HANDLE ready = (HANDLE)param;
    (void)SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = (UINT)sizeof(wc);
    wc.lpfnWndProc = ssb_tray_wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = SSB_TRAY_CLASS;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        if (ready) {
            (void)SetEvent(ready);
        }
        return 0u;
    }

    /* Hidden top-level window (never shown) receives tray callbacks and TaskbarCreated;
     * HWND_MESSAGE would miss the TaskbarCreated broadcast. */
    HWND hwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW, SSB_TRAY_CLASS, SSB_TRAY_TITLE, WS_POPUP, 0, 0, 0, 0, NULL, NULL, inst, NULL
    );
    if (!hwnd) {
        if (ready) {
            (void)SetEvent(ready);
        }
        return 0u;
    }

    g_tray_taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
    g_tray_added = false;
    g_tray_v4 = false;
    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_hwnd = hwnd;
    ReleaseSRWLockExclusive(&g_tray_state_mu);

    ssb_tray_apply(hwnd);
    if (ready) {
        (void)SetEvent(ready);
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
        (void)TranslateMessage(&msg);
        (void)DispatchMessageW(&msg);
    }
    (void)UnregisterClassW(SSB_TRAY_CLASS, inst);
    return 0u;
}

uint32_t ssb_tray_is_supported(void) {
    return 1u;
}

int32_t ssb_tray_start(
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    uint32_t initial_paused,
    ssb_tray_action_cb_t on_action,
    void *user_data
) {
    if (config_path_len > 0u && !config_path_ptr) {
        return SSB_TRAY_ERR_PARAM;
    }
    if (config_path_len >= sizeof(g_tray_config_path_u8)) {
        return SSB_TRAY_ERR_PARAM;
    }
    wchar_t wide_path[SSB_TRAY_PATH_MAX];
    wide_path[0] = L'\0';
    if (config_path_len > 0u && !ssb_tray_utf8_to_wide(config_path_ptr, config_path_len, wide_path, SSB_TRAY_PATH_MAX)) {
        return SSB_TRAY_ERR_PARAM;
    }

    AcquireSRWLockExclusive(&g_tray_lifecycle_mu);
    if (g_tray_thread != NULL) {
        ReleaseSRWLockExclusive(&g_tray_lifecycle_mu);
        return SSB_TRAY_ERR_INIT;
    }

    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_hwnd = NULL;
    g_tray_paused = (initial_paused != 0u);
    memcpy(g_tray_config_path, wide_path, sizeof(g_tray_config_path));
    if (config_path_len > 0u) {
        memcpy(g_tray_config_path_u8, config_path_ptr, config_path_len);
    }
    g_tray_config_path_u8[config_path_len] = 0u;
    g_tray_config_path_u8_len = config_path_len;
    g_tray_on_action = on_action;
    g_tray_user_data = user_data;
    ReleaseSRWLockExclusive(&g_tray_state_mu);

    g_tray_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_tray_ready) {
        AcquireSRWLockExclusive(&g_tray_state_mu);
        g_tray_config_path[0] = L'\0';
        g_tray_config_path_u8_len = 0u;
        g_tray_on_action = NULL;
        g_tray_user_data = NULL;
        ReleaseSRWLockExclusive(&g_tray_state_mu);
        ReleaseSRWLockExclusive(&g_tray_lifecycle_mu);
        return SSB_TRAY_ERR_INIT;
    }

    g_tray_thread = CreateThread(NULL, 0u, ssb_tray_thread_proc, g_tray_ready, 0u, &g_tray_thread_id);
    if (!g_tray_thread) {
        (void)CloseHandle(g_tray_ready);
        g_tray_ready = NULL;
        g_tray_thread_id = 0u;
        AcquireSRWLockExclusive(&g_tray_state_mu);
        g_tray_config_path[0] = L'\0';
        g_tray_config_path_u8_len = 0u;
        g_tray_on_action = NULL;
        g_tray_user_data = NULL;
        ReleaseSRWLockExclusive(&g_tray_state_mu);
        ReleaseSRWLockExclusive(&g_tray_lifecycle_mu);
        return SSB_TRAY_ERR_INIT;
    }

    if (!g_tray_atexit) {
        g_tray_atexit = true;
        (void)atexit(ssb_tray_stop);
    }

    DWORD wait_rc = WaitForSingleObject(g_tray_ready, 5000u);
    HWND hwnd = NULL;
    AcquireSRWLockShared(&g_tray_state_mu);
    hwnd = g_tray_hwnd;
    ReleaseSRWLockShared(&g_tray_state_mu);

    if (wait_rc == WAIT_OBJECT_0 && hwnd != NULL) {
        ReleaseSRWLockExclusive(&g_tray_lifecycle_mu);
        return SSB_TRAY_OK;
    }

    HANDLE thread = g_tray_thread;
    DWORD tid = g_tray_thread_id;
    HANDLE ready = g_tray_ready;
    g_tray_thread = NULL;
    g_tray_thread_id = 0u;
    g_tray_ready = NULL;
    ReleaseSRWLockExclusive(&g_tray_lifecycle_mu);

    if (hwnd != NULL) {
        (void)PostMessageW(hwnd, SSB_WM_TRAY_SHUTDOWN, 0u, 0);
    } else if (tid != 0u) {
        (void)PostThreadMessageW(tid, WM_QUIT, 0u, 0);
    }
    if (WaitForSingleObject(thread, 3000u) == WAIT_TIMEOUT && hwnd != NULL) {
        NOTIFYICONDATAW del;
        memset(&del, 0, sizeof(del));
        del.cbSize = (DWORD)sizeof(del);
        del.hWnd = hwnd;
        del.uID = SSB_TRAY_UID;
        (void)Shell_NotifyIconW(NIM_DELETE, &del);
    }
    (void)CloseHandle(thread);
    (void)CloseHandle(ready);

    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_hwnd = NULL;
    g_tray_config_path[0] = L'\0';
    g_tray_config_path_u8_len = 0u;
    g_tray_on_action = NULL;
    g_tray_user_data = NULL;
    ReleaseSRWLockExclusive(&g_tray_state_mu);
    return SSB_TRAY_ERR_INIT;
}

void ssb_tray_set_paused(uint32_t paused) {
    HWND hwnd = NULL;
    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_paused = (paused != 0u);
    hwnd = g_tray_hwnd;
    ReleaseSRWLockExclusive(&g_tray_state_mu);
    if (hwnd != NULL) {
        (void)PostMessageW(hwnd, SSB_WM_TRAY_REFRESH, 0u, 0);
    }
}

void ssb_tray_stop(void) {
    AcquireSRWLockExclusive(&g_tray_lifecycle_mu);
    HANDLE thread = g_tray_thread;
    DWORD tid = g_tray_thread_id;
    HANDLE ready = g_tray_ready;
    g_tray_thread = NULL;
    g_tray_thread_id = 0u;
    g_tray_ready = NULL;
    ReleaseSRWLockExclusive(&g_tray_lifecycle_mu);

    if (thread) {
        HWND hwnd = NULL;
        AcquireSRWLockShared(&g_tray_state_mu);
        hwnd = g_tray_hwnd;
        ReleaseSRWLockShared(&g_tray_state_mu);
        if (GetCurrentThreadId() == tid) {
            if (hwnd != NULL) {
                (void)EndMenu();
                (void)DestroyWindow(hwnd);
            }
        } else {
            if (hwnd != NULL) {
                (void)PostMessageW(hwnd, SSB_WM_TRAY_SHUTDOWN, 0u, 0);
            } else if (tid != 0u) {
                (void)PostThreadMessageW(tid, WM_QUIT, 0u, 0);
            }
            if (WaitForSingleObject(thread, 3000u) == WAIT_TIMEOUT && hwnd != NULL) {
                NOTIFYICONDATAW del;
                memset(&del, 0, sizeof(del));
                del.cbSize = (DWORD)sizeof(del);
                del.hWnd = hwnd;
                del.uID = SSB_TRAY_UID;
                (void)Shell_NotifyIconW(NIM_DELETE, &del);
            }
        }
        (void)CloseHandle(thread);
    }
    if (ready) {
        (void)CloseHandle(ready);
    }

    ssb_settings_stop();

    AcquireSRWLockExclusive(&g_tray_state_mu);
    g_tray_hwnd = NULL;
    g_tray_config_path[0] = L'\0';
    g_tray_config_path_u8_len = 0u;
    g_tray_on_action = NULL;
    g_tray_user_data = NULL;
    ReleaseSRWLockExclusive(&g_tray_state_mu);
}

uint32_t ssb_tray_autostart_enabled(void) {
    return ssb_autostart_is_enabled_in(HKEY_CURRENT_USER, SSB_AUTOSTART_SUBKEY, SSB_AUTOSTART_VALUE)
        ? 1u
        : 0u;
}

int32_t ssb_tray_set_autostart(uint32_t enabled) {
    if (enabled == 0u) {
        return ssb_autostart_set_enabled_in(
            HKEY_CURRENT_USER, SSB_AUTOSTART_SUBKEY, SSB_AUTOSTART_VALUE, NULL, false
        );
    }
    wchar_t exe_path[SSB_TRAY_PATH_MAX];
    DWORD n = GetModuleFileNameW(NULL, exe_path, SSB_TRAY_PATH_MAX);
    if (n == 0u || n >= SSB_TRAY_PATH_MAX) {
        return SSB_TRAY_ERR_SYSTEM;
    }
    wchar_t quoted[SSB_TRAY_PATH_MAX + 2u];
    if (!ssb_tray_quote_path(exe_path, quoted, SSB_TRAY_PATH_MAX + 2u)) {
        return SSB_TRAY_ERR_PARAM;
    }
    return ssb_autostart_set_enabled_in(
        HKEY_CURRENT_USER, SSB_AUTOSTART_SUBKEY, SSB_AUTOSTART_VALUE, quoted, true
    );
}

int32_t ssb_tray_open_config(const uint8_t *config_path_ptr, size_t config_path_len) {
    if (!config_path_ptr || config_path_len == 0u) {
        return SSB_TRAY_ERR_PARAM;
    }
    wchar_t wide_path[SSB_TRAY_PATH_MAX];
    if (!ssb_tray_utf8_to_wide(config_path_ptr, config_path_len, wide_path, SSB_TRAY_PATH_MAX)) {
        return SSB_TRAY_ERR_PARAM;
    }
    return ssb_tray_open_config_wide(wide_path);
}
