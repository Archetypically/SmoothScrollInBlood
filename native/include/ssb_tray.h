#ifndef SSB_TRAY_H
#define SSB_TRAY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tray menu action codes delivered to ssb_tray_action_cb_t. */
#define SSB_TRAY_ACTION_TOGGLE_PAUSE 1
#define SSB_TRAY_ACTION_RELOAD       2
#define SSB_TRAY_ACTION_QUIT         3

/* Return codes from ssb_tray_* functions. */
#define SSB_TRAY_OK              0
#define SSB_TRAY_ERR_UNSUPPORTED 1
#define SSB_TRAY_ERR_INIT        2
#define SSB_TRAY_ERR_PARAM       3
#define SSB_TRAY_ERR_SYSTEM      4

typedef void (*ssb_tray_action_cb_t)(int32_t action, void *user_data);

uint32_t ssb_tray_is_supported(void);

int32_t ssb_tray_start(
    const uint8_t *config_path_ptr,
    size_t config_path_len,
    uint32_t initial_paused,
    ssb_tray_action_cb_t on_action,
    void *user_data
);

void ssb_tray_set_paused(uint32_t paused);

void ssb_tray_stop(void);

uint32_t ssb_tray_autostart_enabled(void);

int32_t ssb_tray_set_autostart(uint32_t enabled);

int32_t ssb_tray_open_config(const uint8_t *config_path_ptr, size_t config_path_len);

#ifdef __cplusplus
}
#endif

#endif
