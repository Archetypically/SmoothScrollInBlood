/* Non-Windows stub for the embedded Settings UI host. */
#include "ssb_settings.h"

int32_t ssb_settings_open(
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    ssb_settings_get_paused_fn_t get_paused,
    ssb_settings_action_fn_t on_action
) {
    (void)config_path_ptr;
    (void)config_path_len;
    (void)get_paused;
    (void)on_action;
    return SSB_SETTINGS_ERR_UNSUPPORTED;
}

void ssb_settings_stop(void) {
}
