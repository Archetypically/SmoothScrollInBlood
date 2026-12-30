/* Headless unit tests for native/win/cli_shim_win.c. */
#define SSB_SHIM_NO_MAIN 1
#include "cli_shim_win.c"

#include <stdio.h>

static int g_failed = 0;

#define ASSERT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
            g_failed++;                                                                        \
            return;                                                                            \
        }                                                                                      \
    } while (0)

#define ASSERT_WSTR_EQ(actual, expected)                                                       \
    do {                                                                                       \
        if (wcscmp((actual), (expected)) != 0) {                                               \
            fprintf(stderr, "FAIL %s:%d: wide string mismatch\n", __FILE__, __LINE__);         \
            g_failed++;                                                                        \
            return;                                                                            \
        }                                                                                      \
    } while (0)

static void test_resolve_sibling_exe(void) {
    wchar_t out[256];

    ASSERT_TRUE(ssb_shim_resolve_sibling_exe(L"C:\\Tools\\smoothscroll.com", out, 256u));
    ASSERT_WSTR_EQ(out, L"C:\\Tools\\smoothscroll.exe");

    ASSERT_TRUE(ssb_shim_resolve_sibling_exe(L"C:\\Program Files\\SmoothScrollInBlood\\SMOOTHSCROLL.COM", out, 256u));
    ASSERT_WSTR_EQ(out, L"C:\\Program Files\\SmoothScrollInBlood\\SMOOTHSCROLL.exe");

    ASSERT_TRUE(ssb_shim_resolve_sibling_exe(L"C:\\Tools\\custom_shim", out, 256u));
    ASSERT_WSTR_EQ(out, L"C:\\Tools\\smoothscroll.exe");

    ASSERT_TRUE(!ssb_shim_resolve_sibling_exe(L"", out, 256u));
    ASSERT_TRUE(!ssb_shim_resolve_sibling_exe(L"C:\\Tools\\smoothscroll.com", out, 10u));
}

static void test_skip_argv0(void) {
    ASSERT_WSTR_EQ(ssb_shim_skip_argv0(L"smoothscroll.com --version"), L"--version");
    ASSERT_WSTR_EQ(
        ssb_shim_skip_argv0(L"\"C:\\Program Files\\SmoothScroll\\smoothscroll.com\"   --config \"C:\\a b\\c.json\""),
        L"--config \"C:\\a b\\c.json\""
    );
    ASSERT_WSTR_EQ(ssb_shim_skip_argv0(L"\"C:\\smoothscroll.com\""), L"");
    ASSERT_WSTR_EQ(ssb_shim_skip_argv0(L"   smoothscroll.com   "), L"");
}

static void test_build_cmdline(void) {
    wchar_t out[256];

    ASSERT_TRUE(ssb_shim_build_cmdline(L"C:\\Program Files\\smoothscroll.exe", L"--version", out, 256u));
    ASSERT_WSTR_EQ(out, L"\"C:\\Program Files\\smoothscroll.exe\" --version");

    ASSERT_TRUE(ssb_shim_build_cmdline(L"C:\\smoothscroll.exe", L"", out, 256u));
    ASSERT_WSTR_EQ(out, L"\"C:\\smoothscroll.exe\"");

    ASSERT_TRUE(!ssb_shim_build_cmdline(L"C:\\bad\"path\\smoothscroll.exe", L"--help", out, 256u));
    ASSERT_TRUE(!ssb_shim_build_cmdline(L"C:\\smoothscroll.exe", L"--version", out, 12u));
}

int main(void) {
    test_resolve_sibling_exe();
    test_skip_argv0();
    test_build_cmdline();

    if (g_failed != 0) {
        fprintf(stderr, "cli_shim_win_tests: %d test(s) failed\n", g_failed);
        return 1;
    }
    printf("cli_shim_win_tests: all tests passed\n");
    return 0;
}
