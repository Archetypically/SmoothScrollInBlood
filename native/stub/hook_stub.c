/* Non-Windows stub for live WH_MOUSE_LL hooking. */
#include "ssb_hook.h"

uint32_t ssb_is_supported(void) {
    return 0u;
}

uint32_t ssb_refresh_hz(void) {
    return 0u;
}

int32_t ssb_hook_run(
    ssb_wheel_cb_t on_wheel,
    ssb_tick_cb_t on_tick,
    ssb_reload_cb_t on_reload,
    ssb_command_cb_t on_command,
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    ssb_hook_context_t *ctx,
    uint32_t tick_interval_us
) {
    (void)on_wheel;
    (void)on_tick;
    (void)on_reload;
    (void)on_command;
    (void)config_path_ptr;
    (void)config_path_len;
    (void)ctx;
    (void)tick_interval_us;
    return SSB_ERR_UNSUPPORTED;
}

void ssb_hook_stop(void) {
}

int32_t ssb_send_wheel(int32_t delta, uint32_t horizontal) {
    (void)delta;
    (void)horizontal;
    return SSB_ERR_UNSUPPORTED;
}
