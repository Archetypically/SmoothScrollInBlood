/* SmoothScrollInBlood — Native Windows Installer & Uninstaller.
 *
 * A single-file, zero-dependency Win32 installer built in pure C11:
 * - Warm Porcelain & Oxblood visual theme derived from assets/icon/smoothscroll.svg,
 *   with automatic Windows light/dark mode and Windows 11 DWM titlebar blending.
 * - Per-user installation to %LOCALAPPDATA%\Programs\SmoothScrollInBlood (no UAC).
 * - Embeds smoothscroll.exe (RCDATA 101) and smoothscroll.com (RCDATA 102).
 * - Supports full interactive GUI flow and headless CLI flags (--silent, --uninstall,
 *   --dir <path>, --no-autostart, --no-path, --no-launch, --remove-config). */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#define COBJMACROS

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SSB_INST_APP_NAME       L"SmoothScrollInBlood"
#define SSB_INST_VERSION        L"0.1.0"
#define SSB_INST_PUBLISHER      L"SmoothScrollInBlood"
#define SSB_INST_TRAY_CLASS     L"SmoothScrollInBloodHiddenTray"
#define SSB_INST_WND_CLASS      L"SmoothScrollInBloodInstallerWnd"

#define SSB_INST_RES_ICON       1
#define SSB_INST_RES_EXE        101
#define SSB_INST_RES_COM        102

#define SSB_INST_PATH_CAP       1024u
#define SSB_INST_ENV_PATH_CAP   32768u

#define SSB_INST_UNINSTALL_KEY  L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\SmoothScrollInBlood"
#define SSB_INST_AUTOSTART_KEY  L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define SSB_INST_AUTOSTART_VAL  L"SmoothScrollInBlood"

#define SSB_WM_INST_PROGRESS    (WM_APP + 10u)
#define SSB_WM_INST_DONE        (WM_APP + 11u)

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

typedef struct SsbInstOptions {
    bool silent;
    bool uninstall;
    bool autostart;
    bool add_to_path;
    bool launch_after;
    bool remove_config;
    bool dir_explicit;
    wchar_t install_dir[SSB_INST_PATH_CAP];
} SsbInstOptions;

static wchar_t ssb_inst_ascii_lower(wchar_t c) {
    if (c >= L'A' && c <= L'Z') {
        return (wchar_t)(c - L'A' + L'a');
    }
    return c;
}

static bool ssb_inst_str_eq_ci(const wchar_t *a, const wchar_t *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (ssb_inst_ascii_lower(*a) != ssb_inst_ascii_lower(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == L'\0' && *b == L'\0';
}

static bool ssb_inst_normalize_dir(const wchar_t *in, wchar_t *out, size_t out_cap) {
    if (!in || !out || out_cap < 4u) {
        return false;
    }
    while (*in == L' ' || *in == L'\t') {
        in++;
    }
    size_t len = wcslen(in);
    while (len > 0u && (in[len - 1u] == L' ' || in[len - 1u] == L'\t')) {
        len--;
    }
    /* Strip trailing slashes except drive root like "C:\". */
    while (len > 3u && (in[len - 1u] == L'\\' || in[len - 1u] == L'/')) {
        len--;
    }
    if (len == 0u || len + 1u > out_cap) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        wchar_t ch = in[i];
        if (ch == L'"' || ch == L';' || ch < 0x20) {
            return false;
        }
        out[i] = (ch == L'/') ? L'\\' : ch;
    }
    out[len] = L'\0';
    return true;
}

static bool ssb_inst_path_seg_eq(const wchar_t *seg, size_t seg_len, const wchar_t *entry, size_t entry_len) {
    while (seg_len > 0u && (seg[0] == L' ' || seg[0] == L'\t')) {
        seg++;
        seg_len--;
    }
    while (seg_len > 0u && (seg[seg_len - 1u] == L' ' || seg[seg_len - 1u] == L'\t')) {
        seg_len--;
    }
    if (seg_len >= 2u && seg[0] == L'"' && seg[seg_len - 1u] == L'"') {
        seg++;
        seg_len -= 2u;
    }
    while (seg_len > 3u && (seg[seg_len - 1u] == L'\\' || seg[seg_len - 1u] == L'/')) {
        seg_len--;
    }
    while (entry_len > 3u && (entry[entry_len - 1u] == L'\\' || entry[entry_len - 1u] == L'/')) {
        entry_len--;
    }
    if (seg_len != entry_len) {
        return false;
    }
    for (size_t i = 0u; i < seg_len; i++) {
        wchar_t a = (seg[i] == L'/') ? L'\\' : ssb_inst_ascii_lower(seg[i]);
        wchar_t b = (entry[i] == L'/') ? L'\\' : ssb_inst_ascii_lower(entry[i]);
        if (a != b) {
            return false;
        }
    }
    return true;
}

/* Idempotently appends `entry` to a semicolon-delimited PATH string.
 * Sets *changed_out = true if the output differs from `current`. */
static bool ssb_inst_path_add_entry(
    const wchar_t *current,
    const wchar_t *entry,
    wchar_t *out,
    size_t out_cap,
    bool *changed_out
) {
    if (changed_out) {
        *changed_out = false;
    }
    if (!entry || entry[0] == L'\0' || !out || out_cap < 2u) {
        return false;
    }
    wchar_t norm[SSB_INST_PATH_CAP];
    if (!ssb_inst_normalize_dir(entry, norm, SSB_INST_PATH_CAP)) {
        return false;
    }
    size_t norm_len = wcslen(norm);
    const wchar_t *src = current ? current : L"";
    size_t src_len = wcslen(src);

    const wchar_t *p = src;
    while (*p != L'\0') {
        const wchar_t *semi = wcschr(p, L';');
        size_t seg_len = semi ? (size_t)(semi - p) : wcslen(p);
        if (seg_len > 0u && ssb_inst_path_seg_eq(p, seg_len, norm, norm_len)) {
            if (src_len + 1u > out_cap) {
                return false;
            }
            memcpy(out, src, (src_len + 1u) * sizeof(wchar_t));
            return true;
        }
        p = semi ? (semi + 1) : (p + seg_len);
    }

    bool need_semi = src_len > 0u && src[src_len - 1u] != L';';
    size_t total = src_len + (need_semi ? 1u : 0u) + norm_len;
    if (total + 1u > out_cap) {
        return false;
    }
    size_t pos = 0u;
    if (src_len > 0u) {
        memcpy(out, src, src_len * sizeof(wchar_t));
        pos += src_len;
    }
    if (need_semi) {
        out[pos++] = L';';
    }
    memcpy(out + pos, norm, (norm_len + 1u) * sizeof(wchar_t));
    if (changed_out) {
        *changed_out = true;
    }
    return true;
}

/* Removes all case-insensitive occurrences of `entry` from a semicolon-delimited PATH string. */
static bool ssb_inst_path_remove_entry(
    const wchar_t *current,
    const wchar_t *entry,
    wchar_t *out,
    size_t out_cap,
    bool *changed_out
) {
    if (changed_out) {
        *changed_out = false;
    }
    if (!entry || entry[0] == L'\0' || !out || out_cap < 2u) {
        return false;
    }
    wchar_t norm[SSB_INST_PATH_CAP];
    if (!ssb_inst_normalize_dir(entry, norm, SSB_INST_PATH_CAP)) {
        return false;
    }
    size_t norm_len = wcslen(norm);
    const wchar_t *src = current ? current : L"";
    size_t pos = 0u;
    bool removed = false;

    const wchar_t *p = src;
    while (*p != L'\0') {
        const wchar_t *semi = wcschr(p, L';');
        size_t seg_len = semi ? (size_t)(semi - p) : wcslen(p);
        if (seg_len > 0u && ssb_inst_path_seg_eq(p, seg_len, norm, norm_len)) {
            removed = true;
        } else if (seg_len > 0u) {
            size_t add = (pos > 0u ? 1u : 0u) + seg_len;
            if (pos + add + 1u > out_cap) {
                return false;
            }
            if (pos > 0u) {
                out[pos++] = L';';
            }
            memcpy(out + pos, p, seg_len * sizeof(wchar_t));
            pos += seg_len;
        }
        p = semi ? (semi + 1) : (p + seg_len);
    }
    out[pos] = L'\0';
    if (changed_out) {
        *changed_out = removed;
    }
    return true;
}

static void ssb_inst_options_init(SsbInstOptions *opt) {
    memset(opt, 0, sizeof(*opt));
    opt->autostart = true;
    opt->add_to_path = true;
    opt->launch_after = true;
}

static bool ssb_inst_ends_with_ci(const wchar_t *str, const wchar_t *suffix) {
    if (!str || !suffix) {
        return false;
    }
    size_t slen = wcslen(str);
    size_t suflen = wcslen(suffix);
    if (slen < suflen) {
        return false;
    }
    return ssb_inst_str_eq_ci(str + (slen - suflen), suffix);
}

/* Parses argv[1..argc-1] into SsbInstOptions. Returns false on unknown or malformed flags. */
static bool ssb_inst_parse_args(int argc, wchar_t **argv, SsbInstOptions *opt) {
    if (!opt) {
        return false;
    }
    if (argc > 0 && argv && argv[0] && ssb_inst_ends_with_ci(argv[0], L"-uninstall.exe")) {
        opt->uninstall = true;
    }
    for (int i = 1; i < argc; i++) {
        const wchar_t *arg = argv[i];
        if (ssb_inst_str_eq_ci(arg, L"--silent") || ssb_inst_str_eq_ci(arg, L"/S") || ssb_inst_str_eq_ci(arg, L"-s")) {
            opt->silent = true;
        } else if (ssb_inst_str_eq_ci(arg, L"--uninstall") || ssb_inst_str_eq_ci(arg, L"/U")) {
            opt->uninstall = true;
        } else if (ssb_inst_str_eq_ci(arg, L"--no-autostart")) {
            opt->autostart = false;
        } else if (ssb_inst_str_eq_ci(arg, L"--no-path")) {
            opt->add_to_path = false;
        } else if (ssb_inst_str_eq_ci(arg, L"--no-launch")) {
            opt->launch_after = false;
        } else if (ssb_inst_str_eq_ci(arg, L"--remove-config")) {
            opt->remove_config = true;
        } else if (ssb_inst_str_eq_ci(arg, L"--dir")) {
            if (i + 1 >= argc) {
                return false;
            }
            if (!ssb_inst_normalize_dir(argv[++i], opt->install_dir, SSB_INST_PATH_CAP)) {
                return false;
            }
            opt->dir_explicit = true;
        } else {
            return false;
        }
    }
    return true;
}

#ifndef SSB_INSTALLER_NO_MAIN

typedef enum SsbInstView {
    VIEW_INSTALL = 0,
    VIEW_UNINSTALL_CONFIRM = 1,
    VIEW_WORKING = 2,
    VIEW_DONE = 3,
    VIEW_ERROR = 4
} SsbInstView;

typedef enum SsbHitId {
    HIT_NONE = 0,
    HIT_CHANGE_DIR,
    HIT_OPT_AUTOSTART,
    HIT_OPT_PATH,
    HIT_OPT_LAUNCH,
    HIT_OPT_REMOVE_CONFIG,
    HIT_PRIMARY_BTN,
    HIT_SECONDARY_BTN
} SsbHitId;

typedef struct SsbPalette {
    COLORREF canvas;
    COLORREF card;
    COLORREF card_hover;
    COLORREF border;
    COLORREF ink_primary;
    COLORREF ink_secondary;
    COLORREF pill_bg;
    COLORREF pill_fg;
    COLORREF accent;
    COLORREF accent_hover;
    COLORREF accent_press;
    COLORREF accent_ink;
    COLORREF secondary_bg;
    COLORREF secondary_hover;
    COLORREF secondary_ink;
    COLORREF track;
    COLORREF check_border;
    COLORREF error_bg;
    COLORREF error_fg;
} SsbPalette;

static SsbInstOptions g_opt;
static SsbInstView g_view = VIEW_INSTALL;
static bool g_existing_install = false;
static bool g_dark_mode = false;
static UINT g_dpi = 96u;
static HICON g_app_icon = NULL;

static SsbHitId g_hover_id = HIT_NONE;
static SsbHitId g_press_id = HIT_NONE;

static int g_progress_pct = 0;
static wchar_t g_status_text[256] = L"Preparing...";
static wchar_t g_result_title[128] = L"";
static wchar_t g_result_detail[320] = L"";
static bool g_operation_ok = true;
static bool g_worker_running = false;
static bool g_uninstall_mode_ran = false;

static RECT g_rc_change_dir;
static RECT g_rc_opt_autostart;
static RECT g_rc_opt_path;
static RECT g_rc_opt_launch;
static RECT g_rc_opt_remove_cfg;
static RECT g_rc_primary_btn;
static RECT g_rc_secondary_btn;

static int ssb_scale(int px) {
    return MulDiv(px, (int)g_dpi, 96);
}

static bool ssb_query_apps_dark_mode(void) {
    DWORD val = 1u;
    DWORD cb = (DWORD)sizeof(val);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            NULL,
            &val,
            &cb
        ) == ERROR_SUCCESS) {
        return val == 0u;
    }
    return false;
}

static SsbPalette ssb_get_palette(bool dark) {
    SsbPalette p;
    if (dark) {
        p.canvas          = RGB(0x17, 0x14, 0x12);
        p.card            = RGB(0x22, 0x1E, 0x1B);
        p.card_hover      = RGB(0x2B, 0x26, 0x22);
        p.border          = RGB(0x38, 0x31, 0x2C);
        p.ink_primary     = RGB(0xF5, 0xF0, 0xEA);
        p.ink_secondary   = RGB(0xA8, 0x9D, 0x91);
        p.pill_bg         = RGB(0x38, 0x19, 0x1E);
        p.pill_fg         = RGB(0xF2, 0xA7, 0xB3);
        p.accent          = RGB(0xB4, 0x22, 0x38);
        p.accent_hover    = RGB(0xC9, 0x2D, 0x44);
        p.accent_press    = RGB(0x8E, 0x17, 0x29);
        p.accent_ink      = RGB(0xFF, 0xFE, 0xFB);
        p.secondary_bg    = RGB(0x2B, 0x26, 0x22);
        p.secondary_hover = RGB(0x35, 0x2F, 0x2A);
        p.secondary_ink   = RGB(0xE6, 0xDD, 0xD3);
        p.track           = RGB(0x30, 0x2A, 0x25);
        p.check_border    = RGB(0x6C, 0x61, 0x57);
        p.error_bg        = RGB(0x3A, 0x1A, 0x1E);
        p.error_fg        = RGB(0xF5, 0xA3, 0xAE);
    } else {
        p.canvas          = RGB(0xF5, 0xF0, 0xE8);
        p.card            = RGB(0xFF, 0xFE, 0xFB);
        p.card_hover      = RGB(0xF7, 0xF2, 0xEB);
        p.border          = RGB(0xDD, 0xD4, 0xC8);
        p.ink_primary     = RGB(0x1F, 0x1B, 0x18);
        p.ink_secondary   = RGB(0x6B, 0x60, 0x56);
        p.pill_bg         = RGB(0xED, 0xE3, 0xD6);
        p.pill_fg         = RGB(0x7A, 0x0E, 0x1A);
        p.accent          = RGB(0x7A, 0x0E, 0x1A);
        p.accent_hover    = RGB(0x94, 0x15, 0x24);
        p.accent_press    = RGB(0x5C, 0x0A, 0x13);
        p.accent_ink      = RGB(0xFF, 0xFE, 0xFB);
        p.secondary_bg    = RGB(0xED, 0xE6, 0xDC);
        p.secondary_hover = RGB(0xE2, 0xD8, 0xCB);
        p.secondary_ink   = RGB(0x3A, 0x32, 0x2C);
        p.track           = RGB(0xE4, 0xDC, 0xD0);
        p.check_border    = RGB(0xB3, 0xA6, 0x97);
        p.error_bg        = RGB(0xFC, 0xEC, 0xEE);
        p.error_fg        = RGB(0x8C, 0x14, 0x22);
    }
    return p;
}

static bool ssb_inst_join_path(const wchar_t *dir, const wchar_t *leaf, wchar_t *out, size_t cap) {
    int n = swprintf(out, cap, L"%ls\\%ls", dir, leaf);
    return n > 0 && (size_t)n < cap;
}

static bool ssb_inst_default_dir(wchar_t *out, size_t cap) {
    wchar_t base[SSB_INST_PATH_CAP];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, SSB_INST_PATH_CAP);
    if (n == 0u || n >= SSB_INST_PATH_CAP) {
        return false;
    }
    wchar_t combined[SSB_INST_PATH_CAP];
    int len = swprintf(combined, SSB_INST_PATH_CAP, L"%ls\\Programs\\%ls", base, SSB_INST_APP_NAME);
    if (len <= 0 || (size_t)len >= SSB_INST_PATH_CAP) {
        return false;
    }
    return ssb_inst_normalize_dir(combined, out, cap);
}

static bool ssb_inst_read_existing_install_dir(wchar_t *out, size_t cap) {
    wchar_t raw[SSB_INST_PATH_CAP];
    DWORD cb = (DWORD)sizeof(raw);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            SSB_INST_UNINSTALL_KEY,
            L"InstallLocation",
            RRF_RT_REG_SZ,
            NULL,
            raw,
            &cb
        ) == ERROR_SUCCESS && raw[0] != L'\0') {
        return ssb_inst_normalize_dir(raw, out, cap);
    }
    return false;
}

static bool ssb_inst_file_exists(const wchar_t *path) {
    DWORD attrs = GetFileAttributesW(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

static bool ssb_inst_mkdir_recursive(const wchar_t *dir) {
    wchar_t buf[SSB_INST_PATH_CAP];
    size_t len = wcslen(dir);
    if (len == 0u || len >= SSB_INST_PATH_CAP) {
        return false;
    }
    memcpy(buf, dir, (len + 1u) * sizeof(wchar_t));
    for (size_t i = 3u; i < len; i++) {
        if (buf[i] == L'\\') {
            buf[i] = L'\0';
            (void)CreateDirectoryW(buf, NULL);
            buf[i] = L'\\';
        }
    }
    if (CreateDirectoryW(buf, NULL)) {
        return true;
    }
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        DWORD attrs = GetFileAttributesW(buf);
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    }
    return false;
}

static void ssb_inst_stop_running(void) {
    HWND tray = FindWindowW(SSB_INST_TRAY_CLASS, NULL);
    if (!tray) {
        return;
    }
    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(tray, &pid);
    HANDLE proc = pid != 0u ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
    (void)PostMessageW(tray, WM_CLOSE, 0u, 0);
    if (proc) {
        (void)WaitForSingleObject(proc, 3000u);
        (void)CloseHandle(proc);
    } else {
        Sleep(250u);
    }
}

static bool ssb_inst_extract_resource(WORD res_id, const wchar_t *dest_path, DWORD *size_out) {
    HMODULE mod = GetModuleHandleW(NULL);
    HRSRC hr = FindResourceW(mod, MAKEINTRESOURCEW(res_id), RT_RCDATA);
    if (!hr) {
        return false;
    }
    DWORD size = SizeofResource(mod, hr);
    HGLOBAL hg = LoadResource(mod, hr);
    if (!hg || size == 0u) {
        return false;
    }
    const void *data = LockResource(hg);
    if (!data) {
        return false;
    }
    if (size_out) {
        *size_out = size;
    }

    wchar_t tmp_path[SSB_INST_PATH_CAP];
    int n = swprintf(tmp_path, SSB_INST_PATH_CAP, L"%ls.tmp", dest_path);
    if (n <= 0 || (size_t)n >= SSB_INST_PATH_CAP) {
        return false;
    }

    HANDLE fh = CreateFileW(
        tmp_path, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (fh == INVALID_HANDLE_VALUE) {
        return false;
    }
    const uint8_t *bytes = (const uint8_t *)data;
    DWORD remaining = size;
    bool write_ok = true;
    while (remaining > 0u) {
        DWORD written = 0u;
        if (!WriteFile(fh, bytes, remaining, &written, NULL) || written == 0u) {
            write_ok = false;
            break;
        }
        bytes += written;
        remaining -= written;
    }
    (void)CloseHandle(fh);
    if (!write_ok) {
        (void)DeleteFileW(tmp_path);
        return false;
    }
    if (!MoveFileExW(tmp_path, dest_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        (void)DeleteFileW(tmp_path);
        return false;
    }
    return true;
}

static bool ssb_inst_shortcut_path(wchar_t *out, size_t cap) {
    wchar_t appdata[SSB_INST_PATH_CAP];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, SSB_INST_PATH_CAP);
    if (n == 0u || n >= SSB_INST_PATH_CAP) {
        return false;
    }
    int len = swprintf(
        out, cap, L"%ls\\Microsoft\\Windows\\Start Menu\\Programs\\%ls.lnk", appdata, SSB_INST_APP_NAME
    );
    return len > 0 && (size_t)len < cap;
}

static bool ssb_inst_create_shortcut(const wchar_t *exe_path, const wchar_t *work_dir) {
    wchar_t lnk_path[SSB_INST_PATH_CAP];
    if (!ssb_inst_shortcut_path(lnk_path, SSB_INST_PATH_CAP)) {
        return false;
    }
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool com_inited = SUCCEEDED(hr);
    IShellLinkW *link = NULL;
    hr = CoCreateInstance(
        &CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link
    );
    bool ok = false;
    if (SUCCEEDED(hr) && link) {
        (void)IShellLinkW_SetPath(link, exe_path);
        (void)IShellLinkW_SetWorkingDirectory(link, work_dir);
        (void)IShellLinkW_SetDescription(link, L"Smooth mouse-wheel scrolling utility for Windows");
        (void)IShellLinkW_SetIconLocation(link, exe_path, 0);
        IPersistFile *pf = NULL;
        if (SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&pf)) && pf) {
            ok = SUCCEEDED(IPersistFile_Save(pf, lnk_path, TRUE));
            IPersistFile_Release(pf);
        }
        IShellLinkW_Release(link);
    }
    if (com_inited) {
        CoUninitialize();
    }
    return ok;
}

static bool ssb_inst_reg_set_sz(HKEY hkey, const wchar_t *name, const wchar_t *val) {
    DWORD cb = (DWORD)((wcslen(val) + 1u) * sizeof(wchar_t));
    return RegSetValueExW(hkey, name, 0u, REG_SZ, (const BYTE *)val, cb) == ERROR_SUCCESS;
}

static bool ssb_inst_reg_set_dword(HKEY hkey, const wchar_t *name, DWORD val) {
    return RegSetValueExW(hkey, name, 0u, REG_DWORD, (const BYTE *)&val, (DWORD)sizeof(val)) == ERROR_SUCCESS;
}

static bool ssb_inst_write_uninstall_reg(
    const wchar_t *install_dir,
    const wchar_t *exe_path,
    const wchar_t *uninstaller_path,
    DWORD total_bytes
) {
    HKEY hkey = NULL;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER,
            SSB_INST_UNINSTALL_KEY,
            0u,
            NULL,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            NULL,
            &hkey,
            NULL
        ) != ERROR_SUCCESS) {
        return false;
    }

    wchar_t uninstall_cmd[SSB_INST_PATH_CAP + 32u];
    wchar_t quiet_cmd[SSB_INST_PATH_CAP + 48u];
    wchar_t icon_val[SSB_INST_PATH_CAP + 8u];
    (void)swprintf(uninstall_cmd, SSB_INST_PATH_CAP + 32u, L"\"%ls\" --uninstall", uninstaller_path);
    (void)swprintf(quiet_cmd, SSB_INST_PATH_CAP + 48u, L"\"%ls\" --uninstall --silent", uninstaller_path);
    (void)swprintf(icon_val, SSB_INST_PATH_CAP + 8u, L"%ls,0", exe_path);

    DWORD kb = (total_bytes + 1023u) / 1024u;
    if (kb == 0u) {
        kb = 1u;
    }

    bool ok = true;
    ok &= ssb_inst_reg_set_sz(hkey, L"DisplayName", SSB_INST_APP_NAME);
    ok &= ssb_inst_reg_set_sz(hkey, L"DisplayVersion", SSB_INST_VERSION);
    ok &= ssb_inst_reg_set_sz(hkey, L"Publisher", SSB_INST_PUBLISHER);
    ok &= ssb_inst_reg_set_sz(hkey, L"InstallLocation", install_dir);
    ok &= ssb_inst_reg_set_sz(hkey, L"DisplayIcon", icon_val);
    ok &= ssb_inst_reg_set_sz(hkey, L"UninstallString", uninstall_cmd);
    ok &= ssb_inst_reg_set_sz(hkey, L"QuietUninstallString", quiet_cmd);
    ok &= ssb_inst_reg_set_dword(hkey, L"EstimatedSize", kb);
    ok &= ssb_inst_reg_set_dword(hkey, L"NoModify", 1u);
    ok &= ssb_inst_reg_set_dword(hkey, L"NoRepair", 1u);
    (void)RegCloseKey(hkey);
    return ok;
}

static bool ssb_inst_set_autostart(const wchar_t *exe_path, bool enable) {
    HKEY hkey = NULL;
    if (enable) {
        if (RegCreateKeyExW(
                HKEY_CURRENT_USER,
                SSB_INST_AUTOSTART_KEY,
                0u,
                NULL,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE,
                NULL,
                &hkey,
                NULL
            ) != ERROR_SUCCESS) {
            return false;
        }
        wchar_t quoted[SSB_INST_PATH_CAP + 4u];
        (void)swprintf(quoted, SSB_INST_PATH_CAP + 4u, L"\"%ls\"", exe_path);
        bool ok = ssb_inst_reg_set_sz(hkey, SSB_INST_AUTOSTART_VAL, quoted);
        (void)RegCloseKey(hkey);
        return ok;
    }
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, SSB_INST_AUTOSTART_KEY, 0u, KEY_SET_VALUE, &hkey);
    if (rc == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    rc = RegDeleteValueW(hkey, SSB_INST_AUTOSTART_VAL);
    (void)RegCloseKey(hkey);
    return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
}

static bool ssb_inst_update_user_path(const wchar_t *dir, bool add) {
    HKEY hkey = NULL;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Environment",
            0u,
            NULL,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            NULL,
            &hkey,
            NULL
        ) != ERROR_SUCCESS) {
        return false;
    }

    wchar_t *cur = (wchar_t *)calloc(SSB_INST_ENV_PATH_CAP, sizeof(wchar_t));
    wchar_t *next = (wchar_t *)calloc(SSB_INST_ENV_PATH_CAP, sizeof(wchar_t));
    if (!cur || !next) {
        free(cur);
        free(next);
        (void)RegCloseKey(hkey);
        return false;
    }

    DWORD type = REG_EXPAND_SZ;
    DWORD cb = (DWORD)((SSB_INST_ENV_PATH_CAP - 1u) * sizeof(wchar_t));
    LONG rc = RegQueryValueExW(hkey, L"Path", NULL, &type, (LPBYTE)cur, &cb);
    if (rc == ERROR_FILE_NOT_FOUND) {
        cur[0] = L'\0';
        type = REG_EXPAND_SZ;
    } else if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        free(cur);
        free(next);
        (void)RegCloseKey(hkey);
        return false;
    }

    bool changed = false;
    bool ok = add
        ? ssb_inst_path_add_entry(cur, dir, next, SSB_INST_ENV_PATH_CAP, &changed)
        : ssb_inst_path_remove_entry(cur, dir, next, SSB_INST_ENV_PATH_CAP, &changed);

    if (ok && changed) {
        DWORD out_cb = (DWORD)((wcslen(next) + 1u) * sizeof(wchar_t));
        ok = RegSetValueExW(hkey, L"Path", 0u, type, (const BYTE *)next, out_cb) == ERROR_SUCCESS;
        if (ok) {
            DWORD_PTR res = 0u;
            (void)SendMessageTimeoutW(
                HWND_BROADCAST,
                WM_SETTINGCHANGE,
                0u,
                (LPARAM)L"Environment",
                SMTO_ABORTIFHUNG,
                1500u,
                &res
            );
        }
    }

    free(cur);
    free(next);
    (void)RegCloseKey(hkey);
    return ok;
}

static bool g_pending_self_delete = false;
static wchar_t g_self_delete_exe[SSB_INST_PATH_CAP];
static wchar_t g_self_delete_dir[SSB_INST_PATH_CAP];

static void ssb_inst_schedule_self_delete(const wchar_t *self_path, const wchar_t *dir_path) {
    /* Schedule removal of the uninstaller copy and empty install directory after this process exits. */
    (void)MoveFileExW(self_path, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);

    wchar_t sys_dir[SSB_INST_PATH_CAP];
    UINT sys_len = GetSystemDirectoryW(sys_dir, SSB_INST_PATH_CAP);
    if (sys_len == 0u || sys_len >= SSB_INST_PATH_CAP) {
        return;
    }
    wchar_t cmd_exe[SSB_INST_PATH_CAP];
    if (!ssb_inst_join_path(sys_dir, L"cmd.exe", cmd_exe, SSB_INST_PATH_CAP)) {
        return;
    }

    wchar_t cmd[SSB_INST_PATH_CAP * 2u + 128u];
    int n = swprintf(
        cmd,
        SSB_INST_PATH_CAP * 2u + 128u,
        L"\"%ls\" /C ping 127.0.0.1 -n 2 >NUL & del /F /Q \"%ls\" >NUL 2>&1 & rmdir \"%ls\" >NUL 2>&1",
        cmd_exe,
        self_path,
        dir_path
    );
    if (n <= 0 || (size_t)n >= SSB_INST_PATH_CAP * 2u + 128u) {
        return;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (CreateProcessW(cmd_exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, sys_dir, &si, &pi)) {
        (void)CloseHandle(pi.hThread);
        (void)CloseHandle(pi.hProcess);
    }
}

static void ssb_inst_report_progress(HWND hwnd, int pct, const wchar_t *msg) {
    if (!hwnd) {
        return;
    }
    wchar_t *copy = _wcsdup(msg);
    if (!PostMessageW(hwnd, SSB_WM_INST_PROGRESS, (WPARAM)pct, (LPARAM)copy)) {
        free(copy);
    }
}

static bool ssb_inst_perform_install(HWND hwnd, const SsbInstOptions *opt, wchar_t *err_buf, size_t err_cap) {
    ssb_inst_report_progress(hwnd, 10, L"Stopping any running instance...");
    ssb_inst_stop_running();

    ssb_inst_report_progress(hwnd, 25, L"Preparing install folder...");
    if (!ssb_inst_mkdir_recursive(opt->install_dir)) {
        (void)swprintf(err_buf, err_cap, L"Could not create install directory:\n%ls", opt->install_dir);
        return false;
    }

    wchar_t exe_path[SSB_INST_PATH_CAP];
    wchar_t com_path[SSB_INST_PATH_CAP];
    wchar_t uninst_path[SSB_INST_PATH_CAP];
    if (!ssb_inst_join_path(opt->install_dir, L"smoothscroll.exe", exe_path, SSB_INST_PATH_CAP) ||
        !ssb_inst_join_path(opt->install_dir, L"smoothscroll.com", com_path, SSB_INST_PATH_CAP) ||
        !ssb_inst_join_path(opt->install_dir, L"SmoothScrollInBlood-Uninstall.exe", uninst_path, SSB_INST_PATH_CAP)) {
        (void)swprintf(err_buf, err_cap, L"Install directory path is too long.");
        return false;
    }

    DWORD exe_sz = 0u;
    DWORD com_sz = 0u;
    ssb_inst_report_progress(hwnd, 45, L"Installing smoothscroll.exe...");
    if (!ssb_inst_extract_resource(SSB_INST_RES_EXE, exe_path, &exe_sz)) {
        (void)swprintf(err_buf, err_cap, L"Failed to write smoothscroll.exe. Make sure it is not locked by another process.");
        return false;
    }

    ssb_inst_report_progress(hwnd, 60, L"Installing smoothscroll.com CLI shim...");
    if (!ssb_inst_extract_resource(SSB_INST_RES_COM, com_path, &com_sz)) {
        (void)swprintf(err_buf, err_cap, L"Failed to write smoothscroll.com.");
        return false;
    }

    ssb_inst_report_progress(hwnd, 72, L"Installing uninstaller...");
    wchar_t self_path[SSB_INST_PATH_CAP];
    DWORD self_len = GetModuleFileNameW(NULL, self_path, SSB_INST_PATH_CAP);
    if (self_len > 0u && self_len < SSB_INST_PATH_CAP && !ssb_inst_str_eq_ci(self_path, uninst_path)) {
        (void)CopyFileW(self_path, uninst_path, FALSE);
    }

    ssb_inst_report_progress(hwnd, 82, L"Creating Start Menu shortcut...");
    (void)ssb_inst_create_shortcut(exe_path, opt->install_dir);

    ssb_inst_report_progress(hwnd, 90, L"Registering SmoothScrollInBlood...");
    if (!ssb_inst_write_uninstall_reg(opt->install_dir, exe_path, uninst_path, exe_sz + com_sz)) {
        (void)swprintf(err_buf, err_cap, L"Failed to write Windows uninstall registration.");
        return false;
    }

    if (opt->autostart) {
        (void)ssb_inst_set_autostart(exe_path, true);
    }
    if (opt->add_to_path) {
        (void)ssb_inst_update_user_path(opt->install_dir, true);
    }

    if (opt->launch_after) {
        ssb_inst_report_progress(hwnd, 96, L"Launching SmoothScrollInBlood...");
        (void)ShellExecuteW(NULL, L"open", exe_path, NULL, opt->install_dir, SW_SHOWNORMAL);
    }

    ssb_inst_report_progress(hwnd, 100, L"Complete");
    return true;
}

static bool ssb_inst_perform_uninstall(HWND hwnd, const SsbInstOptions *opt, wchar_t *err_buf, size_t err_cap) {
    (void)err_buf;
    (void)err_cap;
    ssb_inst_report_progress(hwnd, 15, L"Stopping SmoothScrollInBlood...");
    ssb_inst_stop_running();

    ssb_inst_report_progress(hwnd, 35, L"Removing shortcuts and startup entry...");
    wchar_t lnk_path[SSB_INST_PATH_CAP];
    if (ssb_inst_shortcut_path(lnk_path, SSB_INST_PATH_CAP)) {
        (void)DeleteFileW(lnk_path);
    }
    (void)ssb_inst_set_autostart(L"", false);

    ssb_inst_report_progress(hwnd, 55, L"Cleaning user PATH and registry...");
    (void)ssb_inst_update_user_path(opt->install_dir, false);
    (void)RegDeleteTreeW(HKEY_CURRENT_USER, SSB_INST_UNINSTALL_KEY);

    ssb_inst_report_progress(hwnd, 75, L"Removing installed files...");
    wchar_t exe_path[SSB_INST_PATH_CAP];
    wchar_t com_path[SSB_INST_PATH_CAP];
    wchar_t uninst_path[SSB_INST_PATH_CAP];
    if (ssb_inst_join_path(opt->install_dir, L"smoothscroll.exe", exe_path, SSB_INST_PATH_CAP)) {
        (void)DeleteFileW(exe_path);
    }
    if (ssb_inst_join_path(opt->install_dir, L"smoothscroll.com", com_path, SSB_INST_PATH_CAP)) {
        (void)DeleteFileW(com_path);
    }

    if (opt->remove_config) {
        wchar_t appdata[SSB_INST_PATH_CAP];
        DWORD n = GetEnvironmentVariableW(L"APPDATA", appdata, SSB_INST_PATH_CAP);
        if (n > 0u && n < SSB_INST_PATH_CAP) {
            wchar_t cfg_dir[SSB_INST_PATH_CAP];
            wchar_t cfg_file[SSB_INST_PATH_CAP];
            if (ssb_inst_join_path(appdata, SSB_INST_APP_NAME, cfg_dir, SSB_INST_PATH_CAP) &&
                ssb_inst_join_path(cfg_dir, L"config.json", cfg_file, SSB_INST_PATH_CAP)) {
                (void)DeleteFileW(cfg_file);
                (void)RemoveDirectoryW(cfg_dir);
            }
        }
    }

    if (ssb_inst_join_path(opt->install_dir, L"SmoothScrollInBlood-Uninstall.exe", uninst_path, SSB_INST_PATH_CAP)) {
        wchar_t self_path[SSB_INST_PATH_CAP];
        DWORD self_len = GetModuleFileNameW(NULL, self_path, SSB_INST_PATH_CAP);
        if (self_len > 0u && self_len < SSB_INST_PATH_CAP && ssb_inst_str_eq_ci(self_path, uninst_path)) {
            (void)wcscpy_s(g_self_delete_exe, SSB_INST_PATH_CAP, uninst_path);
            (void)wcscpy_s(g_self_delete_dir, SSB_INST_PATH_CAP, opt->install_dir);
            g_pending_self_delete = true;
        } else {
            (void)DeleteFileW(uninst_path);
            (void)RemoveDirectoryW(opt->install_dir);
        }
    }

    ssb_inst_report_progress(hwnd, 100, L"Complete");
    return true;
}

static DWORD WINAPI ssb_inst_worker_thread(LPVOID param) {
    HWND hwnd = (HWND)param;
    wchar_t err[320];
    err[0] = L'\0';
    bool ok = false;
    if (g_uninstall_mode_ran) {
        ok = ssb_inst_perform_uninstall(hwnd, &g_opt, err, 320u);
    } else {
        ok = ssb_inst_perform_install(hwnd, &g_opt, err, 320u);
    }
    wchar_t *err_copy = ok ? NULL : _wcsdup(err);
    if (!PostMessageW(hwnd, SSB_WM_INST_DONE, (WPARAM)(ok ? 1 : 0), (LPARAM)err_copy)) {
        free(err_copy);
    }
    return 0u;
}

static void ssb_inst_apply_dwm(HWND hwnd) {
    BOOL dark = g_dark_mode ? TRUE : FALSE;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, (DWORD)sizeof(dark));
    DWORD corner = DWMWCP_ROUND;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, (DWORD)sizeof(corner));
    SsbPalette pal = ssb_get_palette(g_dark_mode);
    COLORREF cap = pal.canvas;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &cap, (DWORD)sizeof(cap));
}

static HFONT ssb_make_font(int pt, int weight) {
    int height = -MulDiv(pt, (int)g_dpi, 72);
    HFONT f = CreateFontW(
        height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI Variable"
    );
    if (!f) {
        f = CreateFontW(
            height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"
        );
    }
    return f;
}

static void ssb_draw_round_rect(HDC hdc, RECT r, int radius, COLORREF fill, COLORREF stroke) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, stroke);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    int rad = ssb_scale(radius);
    (void)RoundRect(hdc, r.left, r.top, r.right, r.bottom, rad, rad);
    (void)SelectObject(hdc, old_br);
    (void)SelectObject(hdc, old_pen);
    (void)DeleteObject(br);
    (void)DeleteObject(pen);
}

static void ssb_draw_checkbox_row(
    HDC hdc,
    RECT row,
    bool checked,
    bool hovered,
    const wchar_t *title,
    const wchar_t *subtitle,
    HFONT f_title,
    HFONT f_sub,
    const SsbPalette *pal
) {
    if (hovered) {
        ssb_draw_round_rect(hdc, row, 8, pal->card_hover, pal->card_hover);
    }

    int box_sz = ssb_scale(18);
    int bx = row.left + ssb_scale(12);
    int by = row.top + ((row.bottom - row.top) - box_sz) / 2;
    RECT box = { bx, by, bx + box_sz, by + box_sz };
    ssb_draw_round_rect(
        hdc, box, 5,
        checked ? pal->accent : pal->card,
        checked ? pal->accent : pal->check_border
    );

    if (checked) {
        HPEN check_pen = CreatePen(PS_SOLID, ssb_scale(2) > 0 ? ssb_scale(2) : 2, pal->accent_ink);
        HGDIOBJ old_pen = SelectObject(hdc, check_pen);
        (void)MoveToEx(hdc, bx + ssb_scale(4), by + ssb_scale(9), NULL);
        (void)LineTo(hdc, bx + ssb_scale(7), by + ssb_scale(13));
        (void)LineTo(hdc, bx + ssb_scale(14), by + ssb_scale(5));
        (void)SelectObject(hdc, old_pen);
        (void)DeleteObject(check_pen);
    }

    int tx = bx + box_sz + ssb_scale(12);
    RECT rt = { tx, row.top + ssb_scale(7), row.right - ssb_scale(12), row.top + ssb_scale(26) };
    RECT rs = { tx, row.top + ssb_scale(26), row.right - ssb_scale(12), row.bottom - ssb_scale(4) };

    SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ old_f = SelectObject(hdc, f_title);
    SetTextColor(hdc, pal->ink_primary);
    (void)DrawTextW(hdc, title, -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    (void)SelectObject(hdc, f_sub);
    SetTextColor(hdc, pal->ink_secondary);
    (void)DrawTextW(hdc, subtitle, -1, &rs, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    (void)SelectObject(hdc, old_f);
}

static void ssb_draw_button(
    HDC hdc,
    RECT r,
    const wchar_t *label,
    bool primary,
    bool hovered,
    bool pressed,
    HFONT font,
    const SsbPalette *pal
) {
    COLORREF fill;
    COLORREF border;
    COLORREF ink;
    if (primary) {
        fill = pressed ? pal->accent_press : (hovered ? pal->accent_hover : pal->accent);
        border = fill;
        ink = pal->accent_ink;
    } else {
        fill = hovered ? pal->secondary_hover : pal->secondary_bg;
        border = pal->border;
        ink = pal->secondary_ink;
    }
    ssb_draw_round_rect(hdc, r, 10, fill, border);
    SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ old_f = SelectObject(hdc, font);
    SetTextColor(hdc, ink);
    (void)DrawTextW(hdc, label, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    (void)SelectObject(hdc, old_f);
}

static void ssb_clear_hit_rects(void) {
    SetRectEmpty(&g_rc_change_dir);
    SetRectEmpty(&g_rc_opt_autostart);
    SetRectEmpty(&g_rc_opt_path);
    SetRectEmpty(&g_rc_opt_launch);
    SetRectEmpty(&g_rc_opt_remove_cfg);
    SetRectEmpty(&g_rc_primary_btn);
    SetRectEmpty(&g_rc_secondary_btn);
}

static void ssb_paint_installer(HWND hwnd, HDC hdc, RECT client) {
    (void)hwnd;
    SsbPalette pal = ssb_get_palette(g_dark_mode);
    ssb_clear_hit_rects();

    HBRUSH bg = CreateSolidBrush(pal.canvas);
    (void)FillRect(hdc, &client, bg);
    (void)DeleteObject(bg);

    HFONT f_title = ssb_make_font(16, FW_SEMIBOLD);
    HFONT f_sub   = ssb_make_font(9, FW_NORMAL);
    HFONT f_label = ssb_make_font(9, FW_SEMIBOLD);
    HFONT f_row   = ssb_make_font(10, FW_SEMIBOLD);
    HFONT f_btn   = ssb_make_font(10, FW_SEMIBOLD);
    HFONT f_pill  = ssb_make_font(8, FW_SEMIBOLD);

    int pad = ssb_scale(24);
    int w = client.right - client.left;
    int h = client.bottom - client.top;

    /* Header: 56px app icon + title + version pill + tagline */
    int icon_sz = ssb_scale(56);
    int hy = ssb_scale(18);
    if (g_app_icon) {
        (void)DrawIconEx(hdc, pad, hy, g_app_icon, icon_sz, icon_sz, 0u, NULL, DI_NORMAL);
    }

    int htx = pad + icon_sz + ssb_scale(16);
    SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ old_f = SelectObject(hdc, f_title);
    SetTextColor(hdc, pal.ink_primary);
    SIZE title_sz = { 0, 0 };
    (void)GetTextExtentPoint32W(hdc, SSB_INST_APP_NAME, (int)wcslen(SSB_INST_APP_NAME), &title_sz);
    RECT r_title = { htx, hy + ssb_scale(4), w - pad, hy + ssb_scale(32) };
    (void)DrawTextW(hdc, SSB_INST_APP_NAME, -1, &r_title, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    /* Version pill next to title */
    wchar_t pill_txt[32];
    (void)swprintf(pill_txt, 32u, L"v%ls", SSB_INST_VERSION);
    int px = htx + title_sz.cx + ssb_scale(10);
    RECT r_pill = { px, hy + ssb_scale(9), px + ssb_scale(48), hy + ssb_scale(29) };
    if (r_pill.right < w - pad) {
        ssb_draw_round_rect(hdc, r_pill, 10, pal.pill_bg, pal.pill_bg);
        (void)SelectObject(hdc, f_pill);
        SetTextColor(hdc, pal.pill_fg);
        (void)DrawTextW(hdc, pill_txt, -1, &r_pill, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    (void)SelectObject(hdc, f_sub);
    SetTextColor(hdc, pal.ink_secondary);
    RECT r_tag = { htx, hy + ssb_scale(33), w - pad, hy + ssb_scale(54) };
    (void)DrawTextW(hdc, L"Silky mouse-wheel scrolling for Windows", -1, &r_tag, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    int y = hy + icon_sz + ssb_scale(22);

    if (g_view == VIEW_INSTALL) {
        /* Card 1: Install Location */
        RECT card1 = { pad, y, w - pad, y + ssb_scale(74) };
        ssb_draw_round_rect(hdc, card1, 12, pal.card, pal.border);

        (void)SelectObject(hdc, f_label);
        SetTextColor(hdc, pal.ink_secondary);
        RECT r_loc_lbl = { card1.left + ssb_scale(16), card1.top + ssb_scale(12), card1.right - ssb_scale(100), card1.top + ssb_scale(30) };
        (void)DrawTextW(hdc, L"INSTALL LOCATION", -1, &r_loc_lbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        (void)SelectObject(hdc, f_sub);
        SetTextColor(hdc, pal.ink_primary);
        RECT r_loc_val = { card1.left + ssb_scale(16), card1.top + ssb_scale(34), card1.right - ssb_scale(106), card1.bottom - ssb_scale(12) };
        (void)DrawTextW(hdc, g_opt.install_dir, -1, &r_loc_val, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);

        g_rc_change_dir.left = card1.right - ssb_scale(94);
        g_rc_change_dir.top = card1.top + ssb_scale(22);
        g_rc_change_dir.right = card1.right - ssb_scale(14);
        g_rc_change_dir.bottom = card1.bottom - ssb_scale(22);
        ssb_draw_button(
            hdc, g_rc_change_dir, L"Change...", false,
            g_hover_id == HIT_CHANGE_DIR, g_press_id == HIT_CHANGE_DIR, f_pill, &pal
        );

        y = card1.bottom + ssb_scale(14);

        /* Card 2: Options */
        int row_h = ssb_scale(48);
        RECT card2 = { pad, y, w - pad, y + ssb_scale(16) + row_h * 3 };
        ssb_draw_round_rect(hdc, card2, 12, pal.card, pal.border);

        int ry = card2.top + ssb_scale(8);
        g_rc_opt_autostart = (RECT){ card2.left + ssb_scale(6), ry, card2.right - ssb_scale(6), ry + row_h };
        ssb_draw_checkbox_row(
            hdc, g_rc_opt_autostart, g_opt.autostart, g_hover_id == HIT_OPT_AUTOSTART,
            L"Start with Windows", L"Launch quietly in the system tray at sign-in",
            f_row, f_sub, &pal
        );
        ry += row_h;

        g_rc_opt_path = (RECT){ card2.left + ssb_scale(6), ry, card2.right - ssb_scale(6), ry + row_h };
        ssb_draw_checkbox_row(
            hdc, g_rc_opt_path, g_opt.add_to_path, g_hover_id == HIT_OPT_PATH,
            L"Add smoothscroll to user PATH", L"Use the smoothscroll CLI shim from any terminal",
            f_row, f_sub, &pal
        );
        ry += row_h;

        g_rc_opt_launch = (RECT){ card2.left + ssb_scale(6), ry, card2.right - ssb_scale(6), ry + row_h };
        ssb_draw_checkbox_row(
            hdc, g_rc_opt_launch, g_opt.launch_after, g_hover_id == HIT_OPT_LAUNCH,
            L"Launch after install", L"Start smooth scrolling right away",
            f_row, f_sub, &pal
        );

        /* Primary CTA */
        int btn_h = ssb_scale(42);
        int bottom_y = h - pad - (g_existing_install ? ssb_scale(32) : 0);
        g_rc_primary_btn = (RECT){ pad, bottom_y - btn_h, w - pad, bottom_y };
        ssb_draw_button(
            hdc, g_rc_primary_btn,
            g_existing_install ? L"Update SmoothScrollInBlood" : L"Install SmoothScrollInBlood",
            true, g_hover_id == HIT_PRIMARY_BTN, g_press_id == HIT_PRIMARY_BTN, f_btn, &pal
        );

        if (g_existing_install) {
            g_rc_secondary_btn = (RECT){ pad + ssb_scale(80), bottom_y + ssb_scale(6), w - pad - ssb_scale(80), h - ssb_scale(8) };
            (void)SelectObject(hdc, f_sub);
            SetTextColor(hdc, g_hover_id == HIT_SECONDARY_BTN ? pal.accent : pal.ink_secondary);
            (void)DrawTextW(hdc, L"Uninstall existing installation", -1, &g_rc_secondary_btn, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    } else if (g_view == VIEW_UNINSTALL_CONFIRM) {
        RECT card = { pad, y, w - pad, y + ssb_scale(178) };
        ssb_draw_round_rect(hdc, card, 12, pal.card, pal.border);

        (void)SelectObject(hdc, f_row);
        SetTextColor(hdc, pal.ink_primary);
        RECT r_q = { card.left + ssb_scale(18), card.top + ssb_scale(18), card.right - ssb_scale(18), card.top + ssb_scale(42) };
        (void)DrawTextW(hdc, L"Remove SmoothScrollInBlood from this PC?", -1, &r_q, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        (void)SelectObject(hdc, f_sub);
        SetTextColor(hdc, pal.ink_secondary);
        RECT r_p = { card.left + ssb_scale(18), card.top + ssb_scale(44), card.right - ssb_scale(18), card.top + ssb_scale(84) };
        wchar_t msg[SSB_INST_PATH_CAP + 96u];
        (void)swprintf(
            msg, SSB_INST_PATH_CAP + 96u,
            L"This removes binaries, Start Menu shortcut, startup entry, and user PATH entry from:\n%ls",
            g_opt.install_dir
        );
        (void)DrawTextW(hdc, msg, -1, &r_p, DT_LEFT | DT_WORDBREAK);

        int row_h = ssb_scale(48);
        g_rc_opt_remove_cfg = (RECT){ card.left + ssb_scale(6), card.bottom - row_h - ssb_scale(12), card.right - ssb_scale(6), card.bottom - ssb_scale(12) };
        ssb_draw_checkbox_row(
            hdc, g_rc_opt_remove_cfg, g_opt.remove_config, g_hover_id == HIT_OPT_REMOVE_CONFIG,
            L"Also remove configuration file", L"Deletes %APPDATA%\\SmoothScrollInBlood\\config.json",
            f_row, f_sub, &pal
        );

        int btn_h = ssb_scale(42);
        int gap = ssb_scale(12);
        int half = (w - pad * 2 - gap) / 2;
        g_rc_secondary_btn = (RECT){ pad, h - pad - btn_h, pad + half, h - pad };
        g_rc_primary_btn = (RECT){ pad + half + gap, h - pad - btn_h, w - pad, h - pad };
        ssb_draw_button(
            hdc, g_rc_secondary_btn, L"Cancel", false,
            g_hover_id == HIT_SECONDARY_BTN, g_press_id == HIT_SECONDARY_BTN, f_btn, &pal
        );
        ssb_draw_button(
            hdc, g_rc_primary_btn, L"Uninstall", true,
            g_hover_id == HIT_PRIMARY_BTN, g_press_id == HIT_PRIMARY_BTN, f_btn, &pal
        );
    } else if (g_view == VIEW_WORKING) {
        RECT card = { pad, y + ssb_scale(20), w - pad, y + ssb_scale(148) };
        ssb_draw_round_rect(hdc, card, 12, pal.card, pal.border);

        (void)SelectObject(hdc, f_row);
        SetTextColor(hdc, pal.ink_primary);
        RECT r_st = { card.left + ssb_scale(20), card.top + ssb_scale(24), card.right - ssb_scale(20), card.top + ssb_scale(50) };
        (void)DrawTextW(hdc, g_uninstall_mode_ran ? L"Removing SmoothScrollInBlood..." : L"Installing SmoothScrollInBlood...", -1, &r_st, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        (void)SelectObject(hdc, f_sub);
        SetTextColor(hdc, pal.ink_secondary);
        RECT r_step = { card.left + ssb_scale(20), card.top + ssb_scale(52), card.right - ssb_scale(20), card.top + ssb_scale(74) };
        (void)DrawTextW(hdc, g_status_text, -1, &r_step, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        RECT track = { card.left + ssb_scale(20), card.top + ssb_scale(88), card.right - ssb_scale(20), card.top + ssb_scale(98) };
        ssb_draw_round_rect(hdc, track, 5, pal.track, pal.track);
        int pct = g_progress_pct < 0 ? 0 : (g_progress_pct > 100 ? 100 : g_progress_pct);
        if (pct > 0) {
            int fill_w = MulDiv(track.right - track.left, pct, 100);
            if (fill_w < ssb_scale(10)) {
                fill_w = ssb_scale(10);
            }
            RECT fill_r = { track.left, track.top, track.left + fill_w, track.bottom };
            ssb_draw_round_rect(hdc, fill_r, 5, pal.accent, pal.accent);
        }
    } else {
        /* VIEW_DONE or VIEW_ERROR */
        bool is_err = (g_view == VIEW_ERROR);
        RECT card = { pad, y + ssb_scale(12), w - pad, y + ssb_scale(196) };
        ssb_draw_round_rect(hdc, card, 12, is_err ? pal.error_bg : pal.card, pal.border);

        int badge_sz = ssb_scale(40);
        int bx = card.left + ssb_scale(20);
        int by = card.top + ssb_scale(22);
        RECT badge = { bx, by, bx + badge_sz, by + badge_sz };
        ssb_draw_round_rect(hdc, badge, 20, is_err ? pal.error_fg : pal.accent, is_err ? pal.error_fg : pal.accent);
        HPEN pen = CreatePen(PS_SOLID, ssb_scale(3) > 0 ? ssb_scale(3) : 3, pal.accent_ink);
        HGDIOBJ old_pen = SelectObject(hdc, pen);
        if (is_err) {
            (void)MoveToEx(hdc, bx + ssb_scale(13), by + ssb_scale(13), NULL);
            (void)LineTo(hdc, bx + ssb_scale(27), by + ssb_scale(27));
            (void)MoveToEx(hdc, bx + ssb_scale(27), by + ssb_scale(13), NULL);
            (void)LineTo(hdc, bx + ssb_scale(13), by + ssb_scale(27));
        } else {
            (void)MoveToEx(hdc, bx + ssb_scale(11), by + ssb_scale(21), NULL);
            (void)LineTo(hdc, bx + ssb_scale(17), by + ssb_scale(27));
            (void)LineTo(hdc, bx + ssb_scale(29), by + ssb_scale(13));
        }
        (void)SelectObject(hdc, old_pen);
        (void)DeleteObject(pen);

        (void)SelectObject(hdc, f_title);
        SetTextColor(hdc, is_err ? pal.error_fg : pal.ink_primary);
        RECT r_rt = { bx + badge_sz + ssb_scale(14), by + ssb_scale(4), card.right - ssb_scale(18), by + ssb_scale(36) };
        (void)DrawTextW(hdc, g_result_title, -1, &r_rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        (void)SelectObject(hdc, f_sub);
        SetTextColor(hdc, is_err ? pal.error_fg : pal.ink_secondary);
        RECT r_rd = { card.left + ssb_scale(20), by + badge_sz + ssb_scale(18), card.right - ssb_scale(20), card.bottom - ssb_scale(16) };
        (void)DrawTextW(hdc, g_result_detail, -1, &r_rd, DT_LEFT | DT_WORDBREAK);

        int btn_h = ssb_scale(42);
        g_rc_primary_btn = (RECT){ pad, h - pad - btn_h, w - pad, h - pad };
        ssb_draw_button(
            hdc, g_rc_primary_btn, is_err ? L"Close" : L"Done", true,
            g_hover_id == HIT_PRIMARY_BTN, g_press_id == HIT_PRIMARY_BTN, f_btn, &pal
        );
    }

    (void)SelectObject(hdc, old_f);
    (void)DeleteObject(f_title);
    (void)DeleteObject(f_sub);
    (void)DeleteObject(f_label);
    (void)DeleteObject(f_row);
    (void)DeleteObject(f_btn);
    (void)DeleteObject(f_pill);
}

static SsbHitId ssb_hit_test(POINT pt) {
    if (g_worker_running) {
        return HIT_NONE;
    }
    if (PtInRect(&g_rc_change_dir, pt)) return HIT_CHANGE_DIR;
    if (PtInRect(&g_rc_opt_autostart, pt)) return HIT_OPT_AUTOSTART;
    if (PtInRect(&g_rc_opt_path, pt)) return HIT_OPT_PATH;
    if (PtInRect(&g_rc_opt_launch, pt)) return HIT_OPT_LAUNCH;
    if (PtInRect(&g_rc_opt_remove_cfg, pt)) return HIT_OPT_REMOVE_CONFIG;
    if (PtInRect(&g_rc_primary_btn, pt)) return HIT_PRIMARY_BTN;
    if (PtInRect(&g_rc_secondary_btn, pt)) return HIT_SECONDARY_BTN;
    return HIT_NONE;
}

static void ssb_pick_folder(HWND hwnd) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool com_inited = SUCCEEDED(hr);
    IFileOpenDialog *dlg = NULL;
    hr = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg);
    if (SUCCEEDED(hr) && dlg) {
        DWORD opts = 0u;
        if (SUCCEEDED(IFileOpenDialog_GetOptions(dlg, &opts))) {
            (void)IFileOpenDialog_SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        }
        (void)IFileOpenDialog_SetTitle(dlg, L"Choose SmoothScrollInBlood Install Folder");
        if (SUCCEEDED(IFileOpenDialog_Show(dlg, hwnd))) {
            IShellItem *item = NULL;
            if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item)) && item) {
                PWSTR path = NULL;
                if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path)) && path) {
                    (void)ssb_inst_normalize_dir(path, g_opt.install_dir, SSB_INST_PATH_CAP);
                    CoTaskMemFree(path);
                }
                IShellItem_Release(item);
            }
        }
        IFileOpenDialog_Release(dlg);
    }
    if (com_inited) {
        CoUninitialize();
    }
}

static void ssb_start_worker(HWND hwnd, bool uninstall_mode) {
    if (g_worker_running) {
        return;
    }
    g_worker_running = true;
    g_uninstall_mode_ran = uninstall_mode;
    g_view = VIEW_WORKING;
    g_hover_id = HIT_NONE;
    g_press_id = HIT_NONE;
    ssb_clear_hit_rects();
    g_progress_pct = 5;
    (void)wcscpy_s(g_status_text, 256u, L"Starting...");
    (void)InvalidateRect(hwnd, NULL, FALSE);
    HANDLE th = CreateThread(NULL, 0u, ssb_inst_worker_thread, hwnd, 0u, NULL);
    if (th) {
        (void)CloseHandle(th);
    } else {
        g_worker_running = false;
        g_view = VIEW_ERROR;
        (void)wcscpy_s(g_result_title, 128u, L"Unable to start");
        (void)wcscpy_s(g_result_detail, 320u, L"Failed to start installer worker thread.");
        (void)InvalidateRect(hwnd, NULL, FALSE);
    }
}

static void ssb_activate_hit(HWND hwnd, SsbHitId hit) {
    switch (hit) {
    case HIT_CHANGE_DIR:
        ssb_pick_folder(hwnd);
        break;
    case HIT_OPT_AUTOSTART:
        g_opt.autostart = !g_opt.autostart;
        break;
    case HIT_OPT_PATH:
        g_opt.add_to_path = !g_opt.add_to_path;
        break;
    case HIT_OPT_LAUNCH:
        g_opt.launch_after = !g_opt.launch_after;
        break;
    case HIT_OPT_REMOVE_CONFIG:
        g_opt.remove_config = !g_opt.remove_config;
        break;
    case HIT_PRIMARY_BTN:
        if (g_view == VIEW_INSTALL) {
            ssb_start_worker(hwnd, false);
        } else if (g_view == VIEW_UNINSTALL_CONFIRM) {
            ssb_start_worker(hwnd, true);
        } else if (g_view == VIEW_DONE || g_view == VIEW_ERROR) {
            (void)DestroyWindow(hwnd);
        }
        break;
    case HIT_SECONDARY_BTN:
        if (g_view == VIEW_INSTALL && g_existing_install) {
            g_view = VIEW_UNINSTALL_CONFIRM;
            g_hover_id = HIT_NONE;
            g_press_id = HIT_NONE;
            ssb_clear_hit_rects();
        } else if (g_view == VIEW_UNINSTALL_CONFIRM) {
            (void)DestroyWindow(hwnd);
        }
        break;
    default:
        break;
    }
    (void)InvalidateRect(hwnd, NULL, FALSE);
}

static LRESULT CALLBACK ssb_inst_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_dpi = GetDpiForWindow(hwnd);
        if (g_dpi == 0u) {
            g_dpi = 96u;
        }
        g_dark_mode = ssb_query_apps_dark_mode();
        ssb_inst_apply_dwm(hwnd);
        g_app_icon = (HICON)LoadImageW(
            GetModuleHandleW(NULL), MAKEINTRESOURCEW(SSB_INST_RES_ICON),
            IMAGE_ICON, ssb_scale(56), ssb_scale(56), LR_DEFAULTCOLOR
        );
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        (void)GetClientRect(hwnd, &rc);
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right - rc.left, rc.bottom - rc.top);
        HGDIOBJ old_bmp = SelectObject(mem, bmp);
        ssb_paint_installer(hwnd, mem, rc);
        (void)BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, mem, 0, 0, SRCCOPY);
        (void)SelectObject(mem, old_bmp);
        (void)DeleteObject(bmp);
        (void)DeleteDC(mem);
        (void)EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        SsbHitId hit = ssb_hit_test(pt);
        if (hit != g_hover_id) {
            g_hover_id = hit;
            (void)InvalidateRect(hwnd, NULL, FALSE);
        }
        TRACKMOUSEEVENT tme;
        tme.cbSize = (DWORD)sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        tme.dwHoverTime = 0u;
        (void)TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        if (g_hover_id != HIT_NONE) {
            g_hover_id = HIT_NONE;
            (void)InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_CAPTURECHANGED:
        if (g_press_id != HIT_NONE) {
            g_press_id = HIT_NONE;
            (void)InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && g_hover_id != HIT_NONE) {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            return TRUE;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_LBUTTONDOWN: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        g_press_id = ssb_hit_test(pt);
        if (g_press_id != HIT_NONE) {
            SetCapture(hwnd);
            (void)InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        SsbHitId released = ssb_hit_test(pt);
        SsbHitId pressed = g_press_id;
        g_press_id = HIT_NONE;
        if (GetCapture() == hwnd) {
            (void)ReleaseCapture();
        }
        if (pressed != HIT_NONE && pressed == released) {
            ssb_activate_hit(hwnd, pressed);
        } else {
            (void)InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_KEYDOWN:
        if (wp == VK_RETURN && !g_worker_running) {
            ssb_activate_hit(hwnd, HIT_PRIMARY_BTN);
            return 0;
        }
        if (wp == VK_ESCAPE && !g_worker_running) {
            (void)DestroyWindow(hwnd);
            return 0;
        }
        return 0;

    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t *)lp, L"ImmersiveColorSet") == 0) {
            g_dark_mode = ssb_query_apps_dark_mode();
            ssb_inst_apply_dwm(hwnd);
            (void)InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        if (g_app_icon) {
            (void)DestroyIcon(g_app_icon);
        }
        g_app_icon = (HICON)LoadImageW(
            GetModuleHandleW(NULL), MAKEINTRESOURCEW(SSB_INST_RES_ICON),
            IMAGE_ICON, ssb_scale(56), ssb_scale(56), LR_DEFAULTCOLOR
        );
        const RECT *sug = (const RECT *)lp;
        if (sug) {
            (void)SetWindowPos(
                hwnd, NULL, sug->left, sug->top, sug->right - sug->left, sug->bottom - sug->top,
                SWP_NOZORDER | SWP_NOACTIVATE
            );
        }
        (void)InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case SSB_WM_INST_PROGRESS: {
        g_progress_pct = (int)wp;
        wchar_t *txt = (wchar_t *)lp;
        if (txt) {
            (void)wcscpy_s(g_status_text, 256u, txt);
            free(txt);
        }
        (void)InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case SSB_WM_INST_DONE: {
        g_worker_running = false;
        g_operation_ok = (wp != 0u);
        wchar_t *err = (wchar_t *)lp;
        if (g_operation_ok) {
            g_view = VIEW_DONE;
            if (g_uninstall_mode_ran) {
                (void)wcscpy_s(g_result_title, 128u, L"SmoothScrollInBlood removed");
                (void)wcscpy_s(
                    g_result_detail, 320u,
                    L"All application files, shortcuts, and startup registrations have been cleaned up."
                );
            } else {
                (void)wcscpy_s(g_result_title, 128u, L"SmoothScrollInBlood is ready");
                (void)swprintf(
                    g_result_detail, 320u,
                    L"Installed to %ls.\n\nLook for the blood-drop icon in your system tray to pause, reload, or open config.json.",
                    g_opt.install_dir
                );
            }
        } else {
            g_view = VIEW_ERROR;
            (void)wcscpy_s(g_result_title, 128u, L"Something went wrong");
            (void)wcscpy_s(g_result_detail, 320u, err ? err : L"The operation did not complete.");
        }
        free(err);
        (void)InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_CLOSE:
        if (g_worker_running) {
            return 0;
        }
        (void)DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_app_icon) {
            (void)DestroyIcon(g_app_icon);
            g_app_icon = NULL;
        }
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show) {
    (void)prev;
    (void)cmdline;

    ssb_inst_options_init(&g_opt);
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        bool ok = ssb_inst_parse_args(argc, argv, &g_opt);
        LocalFree(argv);
        if (!ok) {
            return 2;
        }
    }

    wchar_t existing_dir[SSB_INST_PATH_CAP];
    if (ssb_inst_read_existing_install_dir(existing_dir, SSB_INST_PATH_CAP)) {
        wchar_t existing_exe[SSB_INST_PATH_CAP];
        if (ssb_inst_join_path(existing_dir, L"smoothscroll.exe", existing_exe, SSB_INST_PATH_CAP) &&
            ssb_inst_file_exists(existing_exe)) {
            g_existing_install = true;
        }
        if (!g_opt.dir_explicit) {
            (void)wcscpy_s(g_opt.install_dir, SSB_INST_PATH_CAP, existing_dir);
        }
    }
    if (g_opt.install_dir[0] == L'\0') {
        if (!ssb_inst_default_dir(g_opt.install_dir, SSB_INST_PATH_CAP)) {
            return 1;
        }
    }

    if (g_opt.silent) {
        wchar_t err[320];
        err[0] = L'\0';
        bool ok = g_opt.uninstall
            ? ssb_inst_perform_uninstall(NULL, &g_opt, err, 320u)
            : ssb_inst_perform_install(NULL, &g_opt, err, 320u);
        if (g_pending_self_delete) {
            ssb_inst_schedule_self_delete(g_self_delete_exe, g_self_delete_dir);
        }
        return ok ? 0 : 1;
    }

    g_view = g_opt.uninstall ? VIEW_UNINSTALL_CONFIRM : VIEW_INSTALL;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = (UINT)sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ssb_inst_wndproc;
    wc.hInstance = inst;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(SSB_INST_RES_ICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(SSB_INST_RES_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = SSB_INST_WND_CLASS;
    if (!RegisterClassExW(&wc)) {
        return 1;
    }

    g_dpi = GetDpiForSystem();
    if (g_dpi == 0u) {
        g_dpi = 96u;
    }
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr = { 0, 0, ssb_scale(480), ssb_scale(468) };
    (void)AdjustWindowRectExForDpi(&wr, style, FALSE, 0u, g_dpi);
    int win_w = wr.right - wr.left;
    int win_h = wr.bottom - wr.top;

    RECT work = { 0, 0, 1280, 800 };
    (void)SystemParametersInfoW(SPI_GETWORKAREA, 0u, &work, 0u);
    int x = work.left + ((work.right - work.left) - win_w) / 2;
    int y = work.top + ((work.bottom - work.top) - win_h) / 2;

    HWND hwnd = CreateWindowExW(
        0u,
        SSB_INST_WND_CLASS,
        L"SmoothScrollInBlood Setup",
        style,
        x, y, win_w, win_h,
        NULL, NULL, inst, NULL
    );
    if (!hwnd) {
        return 1;
    }

    (void)ShowWindow(hwnd, show);
    (void)UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
        (void)TranslateMessage(&msg);
        (void)DispatchMessageW(&msg);
    }
    if (g_pending_self_delete) {
        ssb_inst_schedule_self_delete(g_self_delete_exe, g_self_delete_dir);
    }
    return g_operation_ok ? 0 : 1;
}
#endif
