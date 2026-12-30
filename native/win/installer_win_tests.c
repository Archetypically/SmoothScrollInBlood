/* Headless unit tests for native/win/installer_win.c pure helpers. */
#define SSB_INSTALLER_NO_MAIN 1
#include "installer_win.c"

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

static void test_normalize_dir(void) {
    wchar_t out[256];

    ASSERT_TRUE(ssb_inst_normalize_dir(L"  C:/Users/Test/Programs/SmoothScrollInBlood/  ", out, 256u));
    ASSERT_WSTR_EQ(out, L"C:\\Users\\Test\\Programs\\SmoothScrollInBlood");

    ASSERT_TRUE(ssb_inst_normalize_dir(L"C:\\", out, 256u));
    ASSERT_WSTR_EQ(out, L"C:\\");

    ASSERT_TRUE(!ssb_inst_normalize_dir(L"C:\\bad;path", out, 256u));
    ASSERT_TRUE(!ssb_inst_normalize_dir(L"C:\\bad\"path", out, 256u));
    ASSERT_TRUE(!ssb_inst_normalize_dir(L"   ", out, 256u));
}

static void test_path_add_and_remove(void) {
    wchar_t out[512];
    bool changed = false;

    /* Add to empty PATH. */
    ASSERT_TRUE(ssb_inst_path_add_entry(L"", L"C:\\Tools\\SSB", out, 512u, &changed));
    ASSERT_TRUE(changed);
    ASSERT_WSTR_EQ(out, L"C:\\Tools\\SSB");

    /* Add to existing PATH without trailing semicolon. */
    ASSERT_TRUE(ssb_inst_path_add_entry(L"C:\\Windows;C:\\Bin", L"C:\\Tools\\SSB\\", out, 512u, &changed));
    ASSERT_TRUE(changed);
    ASSERT_WSTR_EQ(out, L"C:\\Windows;C:\\Bin;C:\\Tools\\SSB");

    /* Idempotent when already present (case-insensitive, trailing slash ignored). */
    ASSERT_TRUE(ssb_inst_path_add_entry(L"C:\\Windows;c:\\tools\\ssb\\;C:\\Bin", L"C:\\Tools\\SSB", out, 512u, &changed));
    ASSERT_TRUE(!changed);
    ASSERT_WSTR_EQ(out, L"C:\\Windows;c:\\tools\\ssb\\;C:\\Bin");

    /* Remove matching entry while preserving neighbors cleanly. */
    ASSERT_TRUE(ssb_inst_path_remove_entry(L"C:\\Windows;c:\\tools\\ssb\\;C:\\Bin", L"C:\\Tools\\SSB", out, 512u, &changed));
    ASSERT_TRUE(changed);
    ASSERT_WSTR_EQ(out, L"C:\\Windows;C:\\Bin");

    /* Removing non-existent entry leaves PATH unchanged. */
    ASSERT_TRUE(ssb_inst_path_remove_entry(L"C:\\Windows;C:\\Bin", L"C:\\Tools\\SSB", out, 512u, &changed));
    ASSERT_TRUE(!changed);
    ASSERT_WSTR_EQ(out, L"C:\\Windows;C:\\Bin");
}

static void test_parse_args(void) {
    SsbInstOptions opt;
    ssb_inst_options_init(&opt);

    wchar_t *argv1[] = {
        L"SmoothScrollInBlood-Setup.exe",
        L"--silent",
        L"--no-autostart",
        L"--no-path",
        L"--no-launch",
        L"--dir",
        L"C:\\Temp\\SSB\\"
    };
    ASSERT_TRUE(ssb_inst_parse_args(7, argv1, &opt));
    ASSERT_TRUE(opt.silent);
    ASSERT_TRUE(!opt.uninstall);
    ASSERT_TRUE(!opt.autostart);
    ASSERT_TRUE(!opt.add_to_path);
    ASSERT_TRUE(!opt.launch_after);
    ASSERT_TRUE(opt.dir_explicit);
    ASSERT_WSTR_EQ(opt.install_dir, L"C:\\Temp\\SSB");

    ssb_inst_options_init(&opt);
    wchar_t *argv2[] = {
        L"SmoothScrollInBlood-Uninstall.exe",
        L"--uninstall",
        L"--remove-config",
        L"/S"
    };
    ASSERT_TRUE(ssb_inst_parse_args(4, argv2, &opt));
    ASSERT_TRUE(opt.silent);
    ASSERT_TRUE(opt.uninstall);
    ASSERT_TRUE(opt.remove_config);

    ssb_inst_options_init(&opt);
    wchar_t *argv3[] = { L"C:\\Programs\\SmoothScrollInBlood\\SmoothScrollInBlood-Uninstall.exe" };
    ASSERT_TRUE(ssb_inst_parse_args(1, argv3, &opt));
    ASSERT_TRUE(opt.uninstall);
    ASSERT_TRUE(!opt.silent);

    ssb_inst_options_init(&opt);
    wchar_t *argv_bad[] = { L"setup.exe", L"--unknown" };
    ASSERT_TRUE(!ssb_inst_parse_args(2, argv_bad, &opt));
}

int main(void) {
    test_normalize_dir();
    test_path_add_and_remove();
    test_parse_args();

    if (g_failed != 0) {
        fprintf(stderr, "installer_win_tests: %d test(s) failed\n", g_failed);
        return 1;
    }
    printf("installer_win_tests: all tests passed\n");
    return 0;
}
