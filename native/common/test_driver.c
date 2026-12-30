/* Portable scripted callback driver compiled on all platforms.
 * Exercises the exact Blood callback ABI and std.hot state lifetime across
 * repeated wheel and timer invocations without needing a live Win32 hook. */
#include "ssb_hook.h"

int32_t ssb_test_run_scripted(
    const ssb_raw_wheel_event_t *events,
    size_t event_count,
    const uint8_t *proc_names,
    size_t proc_names_len,
    const uint64_t *tick_times_us,
    size_t tick_count,
    ssb_wheel_cb_t on_wheel,
    ssb_tick_cb_t on_tick,
    ssb_hook_context_t *ctx,
    int32_t *out_actions,
    size_t out_actions_len,
    int32_t *out_v_sum,
    int32_t *out_h_sum
) {
    if (!on_wheel || !on_tick || !ctx) {
        return SSB_ERR_HOOK;
    }
    if ((event_count > 0u && !events) || (tick_count > 0u && !tick_times_us)) {
        return SSB_ERR_HOOK;
    }

    size_t name_off = 0;
    for (size_t i = 0; i < event_count; i++) {
        const uint8_t *name_ptr = NULL;
        size_t name_len = 0;
        if (proc_names && name_off < proc_names_len) {
            size_t start = name_off;
            while (name_off < proc_names_len && proc_names[name_off] != (uint8_t)'\n') {
                name_off++;
            }
            name_ptr = proc_names + start;
            name_len = name_off - start;
            if (name_off < proc_names_len && proc_names[name_off] == (uint8_t)'\n') {
                name_off++;
            }
        }
        int32_t action = on_wheel(&events[i], name_ptr, name_len, ctx);
        if (out_actions && i < out_actions_len) {
            out_actions[i] = action;
        }
    }

    int32_t v_sum = 0;
    int32_t h_sum = 0;
    int32_t active_ticks = 0;

    for (size_t j = 0; j < tick_count; j++) {
        int32_t guard = 0;
        int32_t rc = SSB_TICK_IDLE;
        do {
            ctx->emit_vertical = 0;
            ctx->emit_horizontal = 0;
            rc = on_tick(tick_times_us[j], ctx);
            v_sum += ctx->emit_vertical;
            h_sum += ctx->emit_horizontal;
            guard++;
        } while (rc == SSB_TICK_NOW && guard < 16);

        if (rc != SSB_TICK_IDLE) {
            active_ticks++;
        }
    }

    if (out_v_sum) {
        *out_v_sum = v_sum;
    }
    if (out_h_sum) {
        *out_h_sum = h_sum;
    }
    return active_ticks;
}

int32_t ssb_test_trigger_reload(
    const uint8_t *json_ptr,
    size_t json_len,
    ssb_reload_cb_t on_reload,
    ssb_hook_context_t *ctx,
    uint8_t *err_buf,
    size_t err_cap,
    uint32_t *out_err_len
) {
    if (!on_reload || !ctx) {
        return SSB_RELOAD_ERR_STATE;
    }
    if (json_len > 0u && !json_ptr) {
        return SSB_RELOAD_ERR_STATE;
    }
    if (err_cap > 0u && !err_buf) {
        return SSB_RELOAD_ERR_STATE;
    }
    uint32_t local_err_len = 0u;
    uint32_t *err_len_ptr = out_err_len ? out_err_len : &local_err_len;
    *err_len_ptr = 0u;
    return on_reload(json_ptr, json_len, err_buf, err_cap, err_len_ptr, ctx);
}

int32_t ssb_test_trigger_command(
    int32_t cmd,
    ssb_command_cb_t on_command,
    ssb_hook_context_t *ctx
) {
    if (!on_command || !ctx) {
        return -1;
    }
    return on_command(cmd, ctx);
}
