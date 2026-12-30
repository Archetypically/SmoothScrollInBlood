/* Windows console (.com) CLI shim for SmoothScrollInBlood.
 *
 * smoothscroll.exe is linked with /SUBSYSTEM:WINDOWS so Explorer and Startup
 * launches never flash a console window. Windows searches .COM before .EXE
 * via PATHEXT, so running `smoothscroll` from cmd.exe, PowerShell, or Git Bash
 * invokes this tiny /SUBSYSTEM:CONSOLE shim, which spawns the sibling
 * smoothscroll.exe with inherited standard handles and forwards its exit code. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define SSB_SHIM_PATH_CAP 4096u

static bool ssb_shim_eq_ascii_ci(wchar_t a, wchar_t b) {
    if (a >= L'A' && a <= L'Z') {
        a = (wchar_t)(a - L'A' + L'a');
    }
    if (b >= L'A' && b <= L'Z') {
        b = (wchar_t)(b - L'A' + L'a');
    }
    return a == b;
}

static bool ssb_shim_ends_with_com(const wchar_t *path, size_t len) {
    if (len < 4u) {
        return false;
    }
    return path[len - 4u] == L'.' &&
           ssb_shim_eq_ascii_ci(path[len - 3u], L'c') &&
           ssb_shim_eq_ascii_ci(path[len - 2u], L'o') &&
           ssb_shim_eq_ascii_ci(path[len - 1u], L'm');
}

/* Resolves the sibling smoothscroll.exe path from this .com module's path. */
static bool ssb_shim_resolve_sibling_exe(const wchar_t *self_path, wchar_t *out, size_t out_cap) {
    if (!self_path || self_path[0] == L'\0' || !out || out_cap < 18u) {
        return false;
    }
    size_t len = wcslen(self_path);
    if (ssb_shim_ends_with_com(self_path, len)) {
        if (len + 1u > out_cap) {
            return false;
        }
        memcpy(out, self_path, len * sizeof(wchar_t));
        out[len - 3u] = L'e';
        out[len - 2u] = L'x';
        out[len - 1u] = L'e';
        out[len] = L'\0';
        return true;
    }

    const wchar_t *sep = NULL;
    for (size_t i = 0u; i < len; i++) {
        if (self_path[i] == L'\\' || self_path[i] == L'/') {
            sep = self_path + i;
        }
    }
    static const wchar_t k_exe[] = L"smoothscroll.exe";
    size_t exe_len = wcslen(k_exe);
    size_t prefix_len = sep ? (size_t)(sep - self_path + 1) : 0u;
    if (prefix_len + exe_len + 1u > out_cap) {
        return false;
    }
    if (prefix_len > 0u) {
        memcpy(out, self_path, prefix_len * sizeof(wchar_t));
    }
    memcpy(out + prefix_len, k_exe, (exe_len + 1u) * sizeof(wchar_t));
    return true;
}

/* Returns a pointer to the raw argument tail following argv[0] in a Windows command line. */
static const wchar_t *ssb_shim_skip_argv0(const wchar_t *cmdline) {
    if (!cmdline) {
        return L"";
    }
    const wchar_t *p = cmdline;
    while (*p == L' ' || *p == L'\t') {
        p++;
    }
    if (*p == L'"') {
        p++;
        while (*p != L'\0' && *p != L'"') {
            p++;
        }
        if (*p == L'"') {
            p++;
        }
    } else {
        while (*p != L'\0' && *p != L' ' && *p != L'\t') {
            p++;
        }
    }
    while (*p == L' ' || *p == L'\t') {
        p++;
    }
    return p;
}

/* Builds `"<exe_path>" <raw_args>` for CreateProcessW. */
static bool ssb_shim_build_cmdline(
    const wchar_t *exe_path,
    const wchar_t *raw_args,
    wchar_t *out,
    size_t out_cap
) {
    if (!exe_path || exe_path[0] == L'\0' || !out || out_cap < 4u) {
        return false;
    }
    size_t exe_len = wcslen(exe_path);
    for (size_t i = 0u; i < exe_len; i++) {
        if (exe_path[i] == L'"') {
            return false;
        }
    }
    size_t args_len = raw_args ? wcslen(raw_args) : 0u;
    size_t needed = 1u + exe_len + 1u + (args_len > 0u ? (1u + args_len) : 0u) + 1u;
    if (needed > out_cap) {
        return false;
    }
    size_t pos = 0u;
    out[pos++] = L'"';
    memcpy(out + pos, exe_path, exe_len * sizeof(wchar_t));
    pos += exe_len;
    out[pos++] = L'"';
    if (args_len > 0u) {
        out[pos++] = L' ';
        memcpy(out + pos, raw_args, args_len * sizeof(wchar_t));
        pos += args_len;
    }
    out[pos] = L'\0';
    return true;
}

#ifndef SSB_SHIM_NO_MAIN
static void ssb_shim_write_err_ascii(const char *msg) {
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (!err || err == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0u;
    (void)WriteFile(err, msg, (DWORD)strlen(msg), &written, NULL);
}

static HANDLE ssb_shim_dup_inheritable(DWORD std_id, bool *owned_out) {
    *owned_out = false;
    HANDLE h = GetStdHandle(std_id);
    if (!h || h == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    HANDLE dup = NULL;
    if (DuplicateHandle(
            GetCurrentProcess(),
            h,
            GetCurrentProcess(),
            &dup,
            0u,
            TRUE,
            DUPLICATE_SAME_ACCESS
        )) {
        *owned_out = true;
        return dup;
    }
    /* Console pseudo-handles on older hosts may reject DuplicateHandle; ensure inheritable directly. */
    (void)SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    return h;
}

static BOOL WINAPI ssb_shim_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
        /* Let the child process receive the console control event and exit cleanly. */
        return TRUE;
    }
    return FALSE;
}

int wmain(void) {
    wchar_t self_path[SSB_SHIM_PATH_CAP];
    DWORD self_len = GetModuleFileNameW(NULL, self_path, SSB_SHIM_PATH_CAP);
    if (self_len == 0u || self_len >= SSB_SHIM_PATH_CAP) {
        ssb_shim_write_err_ascii("smoothscroll.com: failed to resolve executable path\n");
        return 1;
    }
    self_path[self_len] = L'\0';

    wchar_t exe_path[SSB_SHIM_PATH_CAP];
    if (!ssb_shim_resolve_sibling_exe(self_path, exe_path, SSB_SHIM_PATH_CAP)) {
        ssb_shim_write_err_ascii("smoothscroll.com: failed to resolve sibling smoothscroll.exe\n");
        return 1;
    }

    const wchar_t *raw_args = ssb_shim_skip_argv0(GetCommandLineW());
    size_t cmd_cap = wcslen(exe_path) + wcslen(raw_args) + 8u;
    wchar_t *cmdline = (wchar_t *)malloc(cmd_cap * sizeof(wchar_t));
    if (!cmdline) {
        ssb_shim_write_err_ascii("smoothscroll.com: out of memory\n");
        return 1;
    }
    if (!ssb_shim_build_cmdline(exe_path, raw_args, cmdline, cmd_cap)) {
        free(cmdline);
        ssb_shim_write_err_ascii("smoothscroll.com: invalid command line\n");
        return 1;
    }

    bool own_in = false;
    bool own_out = false;
    bool own_err = false;
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = ssb_shim_dup_inheritable(STD_INPUT_HANDLE, &own_in);
    si.hStdOutput = ssb_shim_dup_inheritable(STD_OUTPUT_HANDLE, &own_out);
    si.hStdError = ssb_shim_dup_inheritable(STD_ERROR_HANDLE, &own_err);

    (void)SetConsoleCtrlHandler(ssb_shim_ctrl_handler, TRUE);

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(
        exe_path,
        cmdline,
        NULL,
        NULL,
        TRUE,
        0u,
        NULL,
        NULL,
        &si,
        &pi
    );

    free(cmdline);
    if (own_in && si.hStdInput) {
        (void)CloseHandle(si.hStdInput);
    }
    if (own_out && si.hStdOutput) {
        (void)CloseHandle(si.hStdOutput);
    }
    if (own_err && si.hStdError) {
        (void)CloseHandle(si.hStdError);
    }

    if (!ok) {
        ssb_shim_write_err_ascii("smoothscroll.com: failed to launch sibling smoothscroll.exe\n");
        return 1;
    }

    (void)CloseHandle(pi.hThread);
    (void)WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exit_code = 1u;
    (void)GetExitCodeProcess(pi.hProcess, &exit_code);
    (void)CloseHandle(pi.hProcess);
    return (int)exit_code;
}
#endif
