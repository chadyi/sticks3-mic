#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define STICK_MIC_AUDIO_FLAG_DATA  0x00
#define STICK_MIC_AUDIO_FLAG_START 0x01
#define STICK_MIC_AUDIO_FLAG_END   0x02

#define STICK_MIC_MAX_CONTROL_JSON 512

typedef void (*ble_hid_mic_connection_cb_t)(bool connected);
typedef void (*ble_hid_mic_pairing_cb_t)(bool open);
typedef void (*ble_hid_mic_control_cb_t)(const char *json);

esp_err_t ble_hid_mic_init(void);
const char *ble_hid_mic_device_name(void);
const char *ble_hid_mic_device_id(void);

void ble_hid_mic_set_connection_callback(ble_hid_mic_connection_cb_t cb);
void ble_hid_mic_set_pairing_callback(ble_hid_mic_pairing_cb_t cb);
void ble_hid_mic_set_control_callback(ble_hid_mic_control_cb_t cb);

bool ble_hid_mic_is_connected(void);
bool ble_hid_mic_is_hid_ready(void);
bool ble_hid_mic_is_audio_subscribed(void);
bool ble_hid_mic_is_pairing_open(void);

void ble_hid_mic_open_pairing(bool clear_bonds);
void ble_hid_mic_set_battery(uint8_t percent);
void ble_hid_mic_set_status_json(const char *json);

esp_err_t ble_hid_mic_send_key_report(uint8_t modifiers, uint8_t keycode);
esp_err_t ble_hid_mic_send_key_release(void);
esp_err_t ble_hid_mic_send_key_tap(uint8_t modifiers, uint8_t keycode, uint32_t hold_ms);

esp_err_t ble_hid_mic_send_audio(uint16_t session_id, uint32_t seq, uint8_t flags,
                                 const uint8_t *payload, size_t len);
esp_err_t ble_hid_mic_request_slow_interval(void);
esp_err_t ble_hid_mic_request_fast_interval(void);
