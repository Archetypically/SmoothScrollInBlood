#ifndef SSB_HOOK_H
#define SSB_HOOK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ASCII "SSBWHL01" tag written into MOUSEINPUT.dwExtraInfo to detect self-injected events. */
#define SSB_INJECT_TAG UINT64_C(0x53534257484C3031)

/* Standard Windows wheel notch delta. */
#define SSB_WHEEL_DELTA 120

/* RawWheelEvent.flags bits. */
#define SSB_FLAG_INJECTED   1u
#define SSB_FLAG_CTRL       2u
#define SSB_FLAG_SHIFT      4u
#define SSB_FLAG_ALT        8u
#define SSB_FLAG_FULLSCREEN 16u

/* Action codes returned by on_wheel callback. */
#define SSB_ACTION_PASS             0
#define SSB_ACTION_SWALLOW          1
#define SSB_ACTION_SWALLOW_AND_TICK 2

/* Return codes from on_tick callback. */
#define SSB_TICK_IDLE 0
#define SSB_TICK_WAIT 1
#define SSB_TICK_NOW  2

/* Return codes from on_reload callback. */
#define SSB_RELOAD_OK        0
#define SSB_RELOAD_ERR_UTF8  1
#define SSB_RELOAD_ERR_JSON  2
#define SSB_RELOAD_ERR_STATE 3

/* Runtime control commands passed to on_command callback. */
#define SSB_CMD_TOGGLE_PAUSE 1
#define SSB_CMD_SET_PAUSED   2
#define SSB_CMD_SET_RESUMED  3

/* Return codes from ssb_hook_run / ssb_send_wheel. */
#define SSB_OK                  0
#define SSB_ERR_UNSUPPORTED     1
#define SSB_ERR_HOOK            2
#define SSB_ERR_TIMER           3
#define SSB_ERR_SEND_INPUT      4
#define SSB_ERR_BUSY            5
#define SSB_ERR_ALREADY_RUNNING 6

/* Matches Blood @repr(C) RawWheelEvent (40 bytes, no padding). */
typedef struct {
    int32_t  delta;
    uint32_t horizontal;
    int32_t  x;
    int32_t  y;
    uint32_t flags;
    uint32_t pid;
    uint64_t extra_info;
    uint64_t time_us;
} ssb_raw_wheel_event_t;

/* Matches Blood @repr(C) HookContext (32 bytes, no padding).
 * Strictly call-scoped to ssb_hook_run / ssb_test_run_scripted / ssb_test_trigger_reload / ssb_test_trigger_command. */
typedef struct {
    uint64_t state_handle;
    int32_t  emit_vertical;
    int32_t  emit_horizontal;
    uint32_t log_events;
    uint32_t tick_interval_us;
    uint32_t paused;
    uint32_t enable_tray;
} ssb_hook_context_t;

#ifndef __cplusplus
_Static_assert(sizeof(ssb_raw_wheel_event_t) == 40u, "ssb_raw_wheel_event_t must be 40 bytes");
_Static_assert(sizeof(ssb_hook_context_t) == 32u, "ssb_hook_context_t must be 32 bytes");
#endif

typedef int32_t (*ssb_wheel_cb_t)(
    const ssb_raw_wheel_event_t *ev,
    const uint8_t *proc_ptr,
    size_t proc_len,
    ssb_hook_context_t *ctx
);

typedef int32_t (*ssb_tick_cb_t)(
    uint64_t now_us,
    ssb_hook_context_t *ctx
);

typedef int32_t (*ssb_reload_cb_t)(
    const uint8_t *json_ptr,
    size_t json_len,
    uint8_t *err_buf,
    size_t err_cap,
    uint32_t *out_err_len,
    ssb_hook_context_t *ctx
);

typedef int32_t (*ssb_command_cb_t)(
    int32_t cmd,
    ssb_hook_context_t *ctx
);

uint32_t ssb_is_supported(void);

uint32_t ssb_refresh_hz(void);

int32_t ssb_hook_run(
    ssb_wheel_cb_t on_wheel,
    ssb_tick_cb_t on_tick,
    ssb_reload_cb_t on_reload,
    ssb_command_cb_t on_command,
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    ssb_hook_context_t *ctx,
    uint32_t tick_interval_us
);

void ssb_hook_stop(void);

int32_t ssb_send_wheel(int32_t delta, uint32_t horizontal);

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
);

int32_t ssb_test_trigger_reload(
    const uint8_t *json_ptr,
    size_t json_len,
    ssb_reload_cb_t on_reload,
    ssb_hook_context_t *ctx,
    uint8_t *err_buf,
    size_t err_cap,
    uint32_t *out_err_len
);

int32_t ssb_test_trigger_command(
    int32_t cmd,
    ssb_command_cb_t on_command,
    ssb_hook_context_t *ctx
);

#ifdef __cplusplus
}
#endif

#endif
