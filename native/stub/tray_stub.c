/* Non-Windows stub for the Windows system tray service. */
#include "ssb_tray.h"

uint32_t ssb_tray_is_supported(void) {
    return 0u;
}

int32_t ssb_tray_start(
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    uint32_t initial_paused,
    ssb_tray_action_cb_t on_action,
    void *user_data
) {
    (void)config_path_ptr;
    (void)config_path_len;
    (void)initial_paused;
    (void)on_action;
    (void)user_data;
    return SSB_TRAY_ERR_UNSUPPORTED;
}

void ssb_tray_set_paused(uint32_t paused) {
    (void)paused;
}

void ssb_tray_stop(void) {
}

uint32_t ssb_tray_autostart_enabled(void) {
    return 0u;
}

int32_t ssb_tray_set_autostart(uint32_t enabled) {
    (void)enabled;
    return SSB_TRAY_ERR_UNSUPPORTED;
}

int32_t ssb_tray_open_config(const uint8_t *config_path_ptr, size_t config_path_len) {
    (void)config_path_ptr;
    (void)config_path_len;
    return SSB_TRAY_ERR_UNSUPPORTED;
}
