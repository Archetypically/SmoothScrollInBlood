#ifndef SSB_SETTINGS_H
#define SSB_SETTINGS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SSB_SETTINGS_OK              0
#define SSB_SETTINGS_ERR_UNSUPPORTED 1
#define SSB_SETTINGS_ERR_PARAM       2
#define SSB_SETTINGS_ERR_INIT        3
#define SSB_SETTINGS_ERR_LAUNCH      4

typedef uint32_t (*ssb_settings_get_paused_fn_t)(void);
typedef void (*ssb_settings_action_fn_t)(int32_t action);

/* Starts the loopback settings host if not already running and opens the UI. */
int32_t ssb_settings_open(
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    ssb_settings_get_paused_fn_t get_paused,
    ssb_settings_action_fn_t on_action
);

/* Stops the loopback settings host and releases its socket and thread. */
void ssb_settings_stop(void);

#ifdef __cplusplus
}
#endif

#endif
