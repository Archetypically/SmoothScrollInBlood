/* Standalone headless Win32 unit tests for native/win/settings_win.c.
 *
 * Strictly headless: never invokes ShellExecuteW or opens a browser window. */
#include "settings_win.c"

#include <stdio.h>

static int g_failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

static void test_token_generation_and_compare(void) {
    char tok1[SSB_SETTINGS_TOKEN_HEX_LEN + 1u];
    char tok2[SSB_SETTINGS_TOKEN_HEX_LEN + 1u];
    CHECK(ssb_settings_generate_token(tok1));
    CHECK(ssb_settings_generate_token(tok2));
    CHECK(strlen(tok1) == SSB_SETTINGS_TOKEN_HEX_LEN);
    CHECK(strlen(tok2) == SSB_SETTINGS_TOKEN_HEX_LEN);
    CHECK(ssb_settings_token_eq(tok1, tok1, SSB_SETTINGS_TOKEN_HEX_LEN));
    CHECK(!ssb_settings_token_eq(tok1, tok2, SSB_SETTINGS_TOKEN_HEX_LEN));
}

static void test_json_escape(void) {
    char out[128];
    (void)ssb_settings_json_escape("C:\\Users\\test\\config.json", out, sizeof(out));
    CHECK(strcmp(out, "C:\\\\Users\\\\test\\\\config.json") == 0);
    (void)ssb_settings_json_escape("a\"b\nc", out, sizeof(out));
    CHECK(strcmp(out, "a\\\"b\\nc") == 0);
}

static void test_header_lookup_and_json_check(void) {
    const char *hdr =
        "POST /api/config HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "x-ssb-token: abcdef0123456789abcdef0123456789\r\n"
        "Content-Length: 18\r\n";
    char val[64];
    CHECK(ssb_settings_find_header(hdr, strlen(hdr), "X-SSB-Token", val, sizeof(val)));
    CHECK(strcmp(val, "abcdef0123456789abcdef0123456789") == 0);
    CHECK(ssb_settings_find_header(hdr, strlen(hdr), "Content-Length", val, sizeof(val)));
    CHECK(strcmp(val, "18") == 0);
    CHECK(!ssb_settings_find_header(hdr, strlen(hdr), "X-Missing", val, sizeof(val)));

    CHECK(ssb_settings_looks_like_json_object((const uint8_t *)"  {\"a\":1}\n", 10u));
    CHECK(!ssb_settings_looks_like_json_object((const uint8_t *)"[1,2,3]", 7u));
    CHECK(!ssb_settings_looks_like_json_object((const uint8_t *)"", 0u));
}

static void test_embedded_html_present(void) {
    CHECK(ssb_settings_html_len > 1000u);
    CHECK(memcmp(ssb_settings_html_bytes, "<!DOCTYPE html>", 15u) == 0);
}

int main(void) {
    test_token_generation_and_compare();
    test_json_escape();
    test_header_lookup_and_json_check();
    test_embedded_html_present();

    if (g_failures > 0) {
        fprintf(stderr, "settings_win_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("settings_win_tests: all tests passed\n");
    return 0;
}
