/* Embedded loopback HTTP Settings host for Windows.
 *
 * Starts lazily on 127.0.0.1:<ephemeral_port> when the user opens Settings from
 * the tray menu, authenticates every request with a per-session 128-bit random
 * token (BCryptGenRandom), serves the embedded ui/settings.html, reads/writes
 * config.json atomically, and triggers live hook reload / pause actions. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "ssb_settings.h"
#include "ssb_settings_html.h"
#include "ssb_tray.h"

#define SSB_SETTINGS_PATH_MAX      1024u
#define SSB_SETTINGS_TOKEN_HEX_LEN 32u
#define SSB_SETTINGS_MAX_BODY      (256u * 1024u)
#define SSB_SETTINGS_MAX_HEADER    (16u * 1024u)

static SRWLOCK g_settings_mu = SRWLOCK_INIT;
static HANDLE  g_settings_thread = NULL;
static SOCKET  g_settings_listen_sock = INVALID_SOCKET;
static SOCKET  g_settings_client_sock = INVALID_SOCKET;
static uint16_t g_settings_port = 0u;
static bool    g_settings_running = false;
static bool    g_settings_wsa_started = false;
static char    g_settings_token[SSB_SETTINGS_TOKEN_HEX_LEN + 1u];
static wchar_t g_settings_config_path_w[SSB_SETTINGS_PATH_MAX];
static char    g_settings_config_path_u8[SSB_SETTINGS_PATH_MAX * 3u];
static ssb_settings_get_paused_fn_t g_settings_get_paused = NULL;
static ssb_settings_action_fn_t     g_settings_on_action = NULL;

static bool ssb_settings_utf8_to_wide(
    const uint8_t *utf8,
    size_t utf8_len,
    wchar_t *out,
    size_t out_cap
) {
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

static bool ssb_settings_token_eq(const char *a, const char *b, size_t len) {
    if (!a || !b) {
        return false;
    }
    unsigned char diff = 0u;
    for (size_t i = 0u; i < len; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

static bool ssb_settings_generate_token(char out[SSB_SETTINGS_TOKEN_HEX_LEN + 1u]) {
    static const char k_hex[] = "0123456789abcdef";
    uint8_t raw[16];
    if (BCryptGenRandom(NULL, raw, (ULONG)sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return false;
    }
    for (size_t i = 0u; i < sizeof(raw); i++) {
        out[i * 2u] = k_hex[(raw[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = k_hex[raw[i] & 0x0Fu];
    }
    out[SSB_SETTINGS_TOKEN_HEX_LEN] = '\0';
    return true;
}

static size_t ssb_settings_json_escape(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0u) {
        return 0u;
    }
    size_t w = 0u;
    for (size_t i = 0u; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        const char *esc = NULL;
        char ubuf[7];
        if (c == '"') {
            esc = "\\\"";
        } else if (c == '\\') {
            esc = "\\\\";
        } else if (c == '\b') {
            esc = "\\b";
        } else if (c == '\f') {
            esc = "\\f";
        } else if (c == '\n') {
            esc = "\\n";
        } else if (c == '\r') {
            esc = "\\r";
        } else if (c == '\t') {
            esc = "\\t";
        } else if (c < 0x20u) {
            (void)snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
            esc = ubuf;
        }
        if (esc) {
            size_t elen = strlen(esc);
            if (w + elen >= dst_cap) {
                break;
            }
            memcpy(dst + w, esc, elen);
            w += elen;
        } else {
            if (w + 1u >= dst_cap) {
                break;
            }
            dst[w++] = (char)c;
        }
    }
    dst[w] = '\0';
    return w;
}

static bool ssb_settings_read_file_bytes(const wchar_t *path, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0u;
    if (!path || path[0] == L'\0') {
        return false;
    }
    HANDLE h = CreateFileW(
        path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || (uint64_t)sz.QuadPart > (uint64_t)SSB_SETTINGS_MAX_BODY) {
        (void)CloseHandle(h);
        return false;
    }
    size_t len = (size_t)sz.QuadPart;
    uint8_t *buf = (uint8_t *)malloc(len + 1u);
    if (!buf) {
        (void)CloseHandle(h);
        return false;
    }
    size_t total = 0u;
    while (total < len) {
        DWORD got = 0u;
        if (!ReadFile(h, buf + total, (DWORD)(len - total), &got, NULL) || got == 0u) {
            free(buf);
            (void)CloseHandle(h);
            return false;
        }
        total += (size_t)got;
    }
    (void)CloseHandle(h);
    buf[len] = 0u;
    *out_buf = buf;
    *out_len = len;
    return true;
}

static bool ssb_settings_write_file_atomic(const wchar_t *path, const uint8_t *data, size_t len) {
    if (!path || path[0] == L'\0' || !data || len == 0u || len > SSB_SETTINGS_MAX_BODY) {
        return false;
    }
    wchar_t tmp_path[SSB_SETTINGS_PATH_MAX + 16u];
    int n = swprintf(
        tmp_path,
        sizeof(tmp_path) / sizeof(tmp_path[0]),
        L"%ls.tmp.%lu",
        path,
        (unsigned long)GetCurrentProcessId()
    );
    if (n <= 0 || (size_t)n >= sizeof(tmp_path) / sizeof(tmp_path[0])) {
        return false;
    }

    HANDLE h = CreateFileW(
        tmp_path, GENERIC_WRITE, 0u, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    size_t written = 0u;
    while (written < len) {
        DWORD chunk = 0u;
        if (!WriteFile(h, data + written, (DWORD)(len - written), &chunk, NULL) || chunk == 0u) {
            (void)CloseHandle(h);
            (void)DeleteFileW(tmp_path);
            return false;
        }
        written += (size_t)chunk;
    }
    (void)FlushFileBuffers(h);
    (void)CloseHandle(h);

    if (!MoveFileExW(tmp_path, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        (void)DeleteFileW(tmp_path);
        return false;
    }
    return true;
}

static bool ssb_settings_send_all(SOCKET sock, const uint8_t *data, size_t len) {
    size_t sent = 0u;
    while (sent < len) {
        int chunk = (int)((len - sent) > 65536u ? 65536u : (len - sent));
        int rc = send(sock, (const char *)(data + sent), chunk, 0);
        if (rc <= 0) {
            return false;
        }
        sent += (size_t)rc;
    }
    return true;
}

static void ssb_settings_send_response(
    SOCKET sock,
    const char *status,
    const char *content_type,
    const uint8_t *body,
    size_t body_len
) {
    char header[512];
    int hlen = snprintf(
        header,
        sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Connection: close\r\n"
        "\r\n",
        status,
        content_type,
        body_len
    );
    if (hlen > 0 && (size_t)hlen < sizeof(header)) {
        (void)ssb_settings_send_all(sock, (const uint8_t *)header, (size_t)hlen);
        if (body && body_len > 0u) {
            (void)ssb_settings_send_all(sock, body, body_len);
        }
    }
}

static bool ssb_settings_find_header(
    const char *headers,
    size_t headers_len,
    const char *name,
    char *out_val,
    size_t out_cap
) {
    size_t name_len = strlen(name);
    size_t pos = 0u;
    while (pos < headers_len) {
        const char *line = headers + pos;
        const char *eol = strstr(line, "\r\n");
        size_t line_len = eol ? (size_t)(eol - line) : (headers_len - pos);
        if (line_len > name_len + 1u && line[name_len] == ':') {
            bool match = true;
            for (size_t i = 0u; i < name_len; i++) {
                if (tolower((unsigned char)line[i]) != tolower((unsigned char)name[i])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                size_t vstart = name_len + 1u;
                while (vstart < line_len && (line[vstart] == ' ' || line[vstart] == '\t')) {
                    vstart++;
                }
                size_t vend = line_len;
                while (vend > vstart && (line[vend - 1u] == ' ' || line[vend - 1u] == '\t')) {
                    vend--;
                }
                size_t vlen = vend - vstart;
                if (vlen >= out_cap) {
                    vlen = out_cap - 1u;
                }
                memcpy(out_val, line + vstart, vlen);
                out_val[vlen] = '\0';
                return true;
            }
        }
        if (!eol) {
            break;
        }
        pos = (size_t)((eol - headers) + 2);
    }
    return false;
}

static bool ssb_settings_looks_like_json_object(const uint8_t *buf, size_t len) {
    size_t start = 0u;
    while (start < len && isspace((unsigned char)buf[start])) {
        start++;
    }
    size_t end = len;
    while (end > start && isspace((unsigned char)buf[end - 1u])) {
        end--;
    }
    return (end > start + 1u) && buf[start] == '{' && buf[end - 1u] == '}';
}

static void ssb_settings_handle_client(SOCKET client) {
    DWORD timeout_ms = 3000u;
    (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, (int)sizeof(timeout_ms));
    (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, (int)sizeof(timeout_ms));

    char *buf = (char *)malloc(SSB_SETTINGS_MAX_HEADER + 1u);
    if (!buf) {
        return;
    }

    size_t received = 0u;
    char *header_end = NULL;
    while (received < SSB_SETTINGS_MAX_HEADER) {
        int rc = recv(client, buf + received, (int)(SSB_SETTINGS_MAX_HEADER - received), 0);
        if (rc <= 0) {
            break;
        }
        received += (size_t)rc;
        buf[received] = '\0';
        header_end = strstr(buf, "\r\n\r\n");
        if (header_end) {
            break;
        }
    }

    if (!header_end) {
        free(buf);
        return;
    }

    size_t header_len = (size_t)(header_end - buf);
    size_t body_offset = header_len + 4u;

    /* Parse request line strictly within the first CRLF: METHOD TARGET HTTP/1.x */
    char method[16];
    char target[512];
    method[0] = '\0';
    target[0] = '\0';
    const char *req_eol = strstr(buf, "\r\n");
    if (!req_eol || req_eol > header_end) {
        ssb_settings_send_response(client, "400 Bad Request", "text/plain; charset=utf-8", (const uint8_t *)"Bad Request", 11u);
        free(buf);
        return;
    }
    size_t req_line_len = (size_t)(req_eol - buf);
    char req_line[600];
    if (req_line_len == 0u || req_line_len >= sizeof(req_line)) {
        ssb_settings_send_response(client, "400 Bad Request", "text/plain; charset=utf-8", (const uint8_t *)"Bad Request", 11u);
        free(buf);
        return;
    }
    memcpy(req_line, buf, req_line_len);
    req_line[req_line_len] = '\0';
    const char *sp1 = strchr(req_line, ' ');
    if (!sp1 || sp1 == req_line) {
        ssb_settings_send_response(client, "400 Bad Request", "text/plain; charset=utf-8", (const uint8_t *)"Bad Request", 11u);
        free(buf);
        return;
    }
    size_t method_len = (size_t)(sp1 - req_line);
    const char *target_start = sp1 + 1;
    const char *sp2 = strchr(target_start, ' ');
    size_t target_len = sp2 ? (size_t)(sp2 - target_start) : strlen(target_start);
    if (method_len >= sizeof(method) || target_len == 0u || target_len >= sizeof(target)) {
        ssb_settings_send_response(client, "400 Bad Request", "text/plain; charset=utf-8", (const uint8_t *)"Bad Request", 11u);
        free(buf);
        return;
    }
    memcpy(method, req_line, method_len);
    method[method_len] = '\0';
    memcpy(target, target_start, target_len);
    target[target_len] = '\0';

    char expected_token[SSB_SETTINGS_TOKEN_HEX_LEN + 1u];
    wchar_t cfg_path_w[SSB_SETTINGS_PATH_MAX];
    char cfg_path_u8[SSB_SETTINGS_PATH_MAX * 3u];
    ssb_settings_get_paused_fn_t get_paused = NULL;
    ssb_settings_action_fn_t on_action = NULL;

    AcquireSRWLockShared(&g_settings_mu);
    memcpy(expected_token, g_settings_token, sizeof(expected_token));
    memcpy(cfg_path_w, g_settings_config_path_w, sizeof(cfg_path_w));
    memcpy(cfg_path_u8, g_settings_config_path_u8, sizeof(cfg_path_u8));
    get_paused = g_settings_get_paused;
    on_action = g_settings_on_action;
    ReleaseSRWLockShared(&g_settings_mu);

    /* Route 1: GET /?token=<hex> */
    if (strcmp(method, "GET") == 0 && (strncmp(target, "/?token=", 8) == 0)) {
        const char *qtok = target + 8;
        if (strlen(qtok) == SSB_SETTINGS_TOKEN_HEX_LEN &&
            ssb_settings_token_eq(qtok, expected_token, SSB_SETTINGS_TOKEN_HEX_LEN)) {
            ssb_settings_send_response(
                client, "200 OK", "text/html; charset=utf-8", ssb_settings_html_bytes, ssb_settings_html_len
            );
        } else {
            ssb_settings_send_response(client, "403 Forbidden", "text/plain; charset=utf-8", (const uint8_t *)"Forbidden", 9u);
        }
        free(buf);
        return;
    }

    /* All /api/ routes require X-SSB-Token header */
    char hdr_token[64];
    bool token_ok = ssb_settings_find_header(buf, header_len, "X-SSB-Token", hdr_token, sizeof(hdr_token)) &&
                    strlen(hdr_token) == SSB_SETTINGS_TOKEN_HEX_LEN &&
                    ssb_settings_token_eq(hdr_token, expected_token, SSB_SETTINGS_TOKEN_HEX_LEN);

    if (!token_ok) {
        ssb_settings_send_response(client, "403 Forbidden", "text/plain; charset=utf-8", (const uint8_t *)"Forbidden", 9u);
        free(buf);
        return;
    }

    /* Route 2: GET /api/state */
    if (strcmp(method, "GET") == 0 && strcmp(target, "/api/state") == 0) {
        bool paused = get_paused ? (get_paused() != 0u) : false;
        uint8_t *cfg_bytes = NULL;
        size_t cfg_len = 0u;
        bool has_cfg = ssb_settings_read_file_bytes(cfg_path_w, &cfg_bytes, &cfg_len);

        char escaped_path[SSB_SETTINGS_PATH_MAX * 4u];
        (void)ssb_settings_json_escape(cfg_path_u8, escaped_path, sizeof(escaped_path));

        char *escaped_cfg = NULL;
        if (has_cfg) {
            size_t esc_cap = cfg_len * 6u + 1u;
            escaped_cfg = (char *)malloc(esc_cap);
            if (!escaped_cfg) {
                free(cfg_bytes);
                ssb_settings_send_response(client, "500 Internal Server Error", "text/plain; charset=utf-8", (const uint8_t *)"Out of memory", 13u);
                free(buf);
                return;
            }
            (void)ssb_settings_json_escape((const char *)cfg_bytes, escaped_cfg, esc_cap);
        }

        size_t resp_cap = (escaped_cfg ? strlen(escaped_cfg) + 2u : 4u) + strlen(escaped_path) + 128u;
        char *resp = (char *)malloc(resp_cap);
        if (!resp) {
            free(escaped_cfg);
            free(cfg_bytes);
            ssb_settings_send_response(client, "500 Internal Server Error", "text/plain; charset=utf-8", (const uint8_t *)"Out of memory", 13u);
            free(buf);
            return;
        }
        int n = escaped_cfg
            ? snprintf(
                resp,
                resp_cap,
                "{\"connected\":true,\"paused\":%s,\"config_path\":\"%s\",\"config_raw\":\"%s\"}",
                paused ? "true" : "false",
                escaped_path,
                escaped_cfg
            )
            : snprintf(
                resp,
                resp_cap,
                "{\"connected\":true,\"paused\":%s,\"config_path\":\"%s\",\"config_raw\":null}",
                paused ? "true" : "false",
                escaped_path
            );
        if (n > 0 && (size_t)n < resp_cap) {
            ssb_settings_send_response(client, "200 OK", "application/json; charset=utf-8", (const uint8_t *)resp, (size_t)n);
        } else {
            ssb_settings_send_response(client, "500 Internal Server Error", "text/plain; charset=utf-8", (const uint8_t *)"Format error", 12u);
        }
        free(resp);
        free(escaped_cfg);
        free(cfg_bytes);
        free(buf);
        return;
    }

    /* Route 3: POST /api/pause */
    if (strcmp(method, "POST") == 0 && strcmp(target, "/api/pause") == 0) {
        bool was_paused = get_paused ? (get_paused() != 0u) : false;
        if (on_action) {
            on_action(SSB_TRAY_ACTION_TOGGLE_PAUSE);
        }
        char resp[64];
        int n = snprintf(resp, sizeof(resp), "{\"ok\":true,\"paused\":%s}", was_paused ? "false" : "true");
        if (n > 0) {
            ssb_settings_send_response(client, "200 OK", "application/json; charset=utf-8", (const uint8_t *)resp, (size_t)n);
        }
        free(buf);
        return;
    }

    /* Route 4: POST /api/config */
    if (strcmp(method, "POST") == 0 && strcmp(target, "/api/config") == 0) {
        char cl_str[32];
        if (!ssb_settings_find_header(buf, header_len, "Content-Length", cl_str, sizeof(cl_str))) {
            ssb_settings_send_response(client, "411 Length Required", "text/plain; charset=utf-8", (const uint8_t *)"Missing Content-Length", 22u);
            free(buf);
            return;
        }
        if (!isdigit((unsigned char)cl_str[0])) {
            ssb_settings_send_response(client, "400 Bad Request", "text/plain; charset=utf-8", (const uint8_t *)"Invalid Content-Length", 22u);
            free(buf);
            return;
        }
        errno = 0;
        char *endptr = NULL;
        unsigned long content_len = strtoul(cl_str, &endptr, 10);
        if (errno != 0 || !endptr || *endptr != '\0' || content_len == 0u || content_len > SSB_SETTINGS_MAX_BODY) {
            ssb_settings_send_response(client, "413 Payload Too Large", "text/plain; charset=utf-8", (const uint8_t *)"Invalid payload size", 20u);
            free(buf);
            return;
        }

        uint8_t *body = (uint8_t *)malloc((size_t)content_len + 1u);
        if (!body) {
            ssb_settings_send_response(client, "500 Internal Server Error", "text/plain; charset=utf-8", (const uint8_t *)"Out of memory", 13u);
            free(buf);
            return;
        }
        size_t already = received > body_offset ? (received - body_offset) : 0u;
        if (already > (size_t)content_len) {
            already = (size_t)content_len;
        }
        if (already > 0u) {
            memcpy(body, buf + body_offset, already);
        }
        size_t got_total = already;
        while (got_total < (size_t)content_len) {
            int rc = recv(client, (char *)(body + got_total), (int)((size_t)content_len - got_total), 0);
            if (rc <= 0) {
                break;
            }
            got_total += (size_t)rc;
        }
        body[got_total] = 0u;

        if (got_total != (size_t)content_len || !ssb_settings_looks_like_json_object(body, got_total)) {
            ssb_settings_send_response(client, "400 Bad Request", "text/plain; charset=utf-8", (const uint8_t *)"Expected JSON object", 20u);
            free(body);
            free(buf);
            return;
        }

        if (!ssb_settings_write_file_atomic(cfg_path_w, body, got_total)) {
            ssb_settings_send_response(client, "500 Internal Server Error", "text/plain; charset=utf-8", (const uint8_t *)"Failed to write config.json", 27u);
            free(body);
            free(buf);
            return;
        }
        free(body);

        if (on_action) {
            on_action(SSB_TRAY_ACTION_RELOAD);
        }
        static const char k_ok[] = "{\"ok\":true}";
        ssb_settings_send_response(client, "200 OK", "application/json; charset=utf-8", (const uint8_t *)k_ok, sizeof(k_ok) - 1u);
        free(buf);
        return;
    }

    ssb_settings_send_response(client, "404 Not Found", "text/plain; charset=utf-8", (const uint8_t *)"Not Found", 9u);
    free(buf);
}

static DWORD WINAPI ssb_settings_thread_proc(LPVOID param) {
    (void)param;
    for (;;) {
        SOCKET listen_sock = INVALID_SOCKET;
        bool running = false;
        AcquireSRWLockShared(&g_settings_mu);
        listen_sock = g_settings_listen_sock;
        running = g_settings_running;
        ReleaseSRWLockShared(&g_settings_mu);

        if (!running || listen_sock == INVALID_SOCKET) {
            break;
        }

        SOCKET client = accept(listen_sock, NULL, NULL);
        if (client == INVALID_SOCKET) {
            AcquireSRWLockShared(&g_settings_mu);
            running = g_settings_running;
            ReleaseSRWLockShared(&g_settings_mu);
            if (!running) {
                break;
            }
            continue;
        }

        AcquireSRWLockExclusive(&g_settings_mu);
        if (!g_settings_running) {
            ReleaseSRWLockExclusive(&g_settings_mu);
            (void)closesocket(client);
            break;
        }
        g_settings_client_sock = client;
        ReleaseSRWLockExclusive(&g_settings_mu);

        ssb_settings_handle_client(client);

        AcquireSRWLockExclusive(&g_settings_mu);
        SOCKET to_close = g_settings_client_sock;
        g_settings_client_sock = INVALID_SOCKET;
        ReleaseSRWLockExclusive(&g_settings_mu);
        if (to_close != INVALID_SOCKET) {
            (void)closesocket(to_close);
        }
    }
    return 0u;
}

static int32_t ssb_settings_ensure_started_locked(void) {
    if (g_settings_running && g_settings_listen_sock != INVALID_SOCKET && g_settings_port != 0u) {
        return SSB_SETTINGS_OK;
    }

    if (!g_settings_wsa_started) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            return SSB_SETTINGS_ERR_INIT;
        }
        g_settings_wsa_started = true;
    }

    if (!ssb_settings_generate_token(g_settings_token)) {
        return SSB_SETTINGS_ERR_INIT;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        return SSB_SETTINGS_ERR_INIT;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0u;

    if (bind(s, (const struct sockaddr *)&addr, (int)sizeof(addr)) == SOCKET_ERROR) {
        (void)closesocket(s);
        return SSB_SETTINGS_ERR_INIT;
    }

    struct sockaddr_in bound;
    int bound_len = (int)sizeof(bound);
    if (getsockname(s, (struct sockaddr *)&bound, &bound_len) == SOCKET_ERROR) {
        (void)closesocket(s);
        return SSB_SETTINGS_ERR_INIT;
    }

    if (listen(s, 8) == SOCKET_ERROR) {
        (void)closesocket(s);
        return SSB_SETTINGS_ERR_INIT;
    }

    g_settings_listen_sock = s;
    g_settings_port = ntohs(bound.sin_port);
    g_settings_running = true;

    g_settings_thread = CreateThread(NULL, 0u, ssb_settings_thread_proc, NULL, 0u, NULL);
    if (!g_settings_thread) {
        g_settings_running = false;
        (void)closesocket(g_settings_listen_sock);
        g_settings_listen_sock = INVALID_SOCKET;
        g_settings_port = 0u;
        return SSB_SETTINGS_ERR_INIT;
    }

    return SSB_SETTINGS_OK;
}

static bool ssb_settings_launch_url(uint16_t port, const char *token) {
    wchar_t url[160];
    int n = swprintf(
        url,
        sizeof(url) / sizeof(url[0]),
        L"http://127.0.0.1:%u/?token=%hs",
        (unsigned int)port,
        token
    );
    if (n <= 0 || (size_t)n >= sizeof(url) / sizeof(url[0])) {
        return false;
    }

    /* Prefer Edge app-mode window (clean chrome-less desktop utility window on Win 10/11). */
    wchar_t edge_args[224];
    int en = swprintf(
        edge_args,
        sizeof(edge_args) / sizeof(edge_args[0]),
        L"--app=%ls --window-size=1320,800",
        url
    );
    if (en > 0 && (size_t)en < sizeof(edge_args) / sizeof(edge_args[0])) {
        HINSTANCE rc_edge = ShellExecuteW(NULL, L"open", L"msedge.exe", edge_args, NULL, SW_SHOWNORMAL);
        if ((intptr_t)rc_edge > 32) {
            return true;
        }
    }

    HINSTANCE rc = ShellExecuteW(NULL, L"open", url, NULL, NULL, SW_SHOWNORMAL);
    return (intptr_t)rc > 32;
}

int32_t ssb_settings_open(
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    ssb_settings_get_paused_fn_t get_paused,
    ssb_settings_action_fn_t on_action
) {
    wchar_t wide_path[SSB_SETTINGS_PATH_MAX];
    if (!ssb_settings_utf8_to_wide(config_path_ptr, config_path_len, wide_path, SSB_SETTINGS_PATH_MAX)) {
        return SSB_SETTINGS_ERR_PARAM;
    }
    if (config_path_len >= sizeof(g_settings_config_path_u8)) {
        return SSB_SETTINGS_ERR_PARAM;
    }

    uint16_t port = 0u;
    char token[SSB_SETTINGS_TOKEN_HEX_LEN + 1u];

    AcquireSRWLockExclusive(&g_settings_mu);
    memcpy(g_settings_config_path_w, wide_path, sizeof(g_settings_config_path_w));
    memcpy(g_settings_config_path_u8, config_path_ptr, config_path_len);
    g_settings_config_path_u8[config_path_len] = '\0';
    g_settings_get_paused = get_paused;
    g_settings_on_action = on_action;

    int32_t rc = ssb_settings_ensure_started_locked();
    if (rc == SSB_SETTINGS_OK) {
        port = g_settings_port;
        memcpy(token, g_settings_token, sizeof(token));
    }
    ReleaseSRWLockExclusive(&g_settings_mu);

    if (rc != SSB_SETTINGS_OK) {
        return rc;
    }

    return ssb_settings_launch_url(port, token) ? SSB_SETTINGS_OK : SSB_SETTINGS_ERR_LAUNCH;
}

void ssb_settings_stop(void) {
    HANDLE thread = NULL;
    SOCKET listen_sock = INVALID_SOCKET;
    SOCKET client_sock = INVALID_SOCKET;

    AcquireSRWLockExclusive(&g_settings_mu);
    g_settings_running = false;
    listen_sock = g_settings_listen_sock;
    g_settings_listen_sock = INVALID_SOCKET;
    client_sock = g_settings_client_sock;
    g_settings_client_sock = INVALID_SOCKET;
    g_settings_port = 0u;
    thread = g_settings_thread;
    g_settings_thread = NULL;
    g_settings_get_paused = NULL;
    g_settings_on_action = NULL;
    ReleaseSRWLockExclusive(&g_settings_mu);

    if (listen_sock != INVALID_SOCKET) {
        (void)closesocket(listen_sock);
    }
    if (client_sock != INVALID_SOCKET) {
        (void)closesocket(client_sock);
    }

    bool thread_exited = true;
    if (thread) {
        thread_exited = WaitForSingleObject(thread, 3000u) == WAIT_OBJECT_0;
        (void)CloseHandle(thread);
    }

    if (thread_exited) {
        AcquireSRWLockExclusive(&g_settings_mu);
        if (g_settings_wsa_started) {
            (void)WSACleanup();
            g_settings_wsa_started = false;
        }
        ReleaseSRWLockExclusive(&g_settings_mu);
    }
}
