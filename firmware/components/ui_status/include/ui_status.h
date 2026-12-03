#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    UI_STATE_BOOT = 0,
    UI_STATE_PAIRING,
    UI_STATE_DISCONNECTED,
    UI_STATE_READY,
    UI_STATE_RECORDING,
    UI_STATE_RESTING,
} ui_state_t;

esp_err_t ui_status_init(void);
esp_err_t ui_status_set_brightness(uint8_t brightness);
esp_err_t ui_status_set_screen_off(bool off);
void ui_status_prepare_deep_sleep(void);

void ui_status_set_device_name(const char *name);
void ui_status_set_state(ui_state_t state, const char *title, const char *hint);
void ui_status_set_battery(int percent, bool charging, bool usb_powered);
