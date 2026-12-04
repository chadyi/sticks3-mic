#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "button_gpio.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "iot_button.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "audio_pipeline.h"
#include "ble_hid_mic.h"
#include "stick_s3_board.h"
#include "ui_status.h"

static const char *TAG = "sticks3_mic";

#define FIRMWARE_VERSION "0.1.0"
#define BATTERY_REFRESH_US (60 * 1000000ULL)
#define INACTIVITY_DIM_US (30 * 1000000ULL)
#define DISPLAY_ACTIVE_BRIGHTNESS 128
#define DISPLAY_DIM_BRIGHTNESS 32
#define DISPLAY_WAKE_FLUSH_MS 25
#define PAIR_HOLD_MS 3000
#define HOLD_TALK_START_MS 220
#define HID_TAP_HOLD_MS 50
#define HID_DOUBLE_TAP_GAP_MS 75
#define AUDIO_DRAIN_TAIL_MS 200
#define BLE_SLOW_DELAY_US (15 * 1000000ULL)
#define MAX_AUTO_ENTER_TIERS 8
#define NVS_CFG_NAMESPACE "stick_cfg"
#define NVS_CFG_KEY "v2"

typedef enum {
    MODE_CLICK_TO_TALK = 0,
    MODE_HOLD_TO_TALK = 1,
} interaction_mode_t;

typedef enum {
    TRIG_TAP = 0,
    TRIG_HOLD = 1,
    TRIG_DOUBLE_TAP = 2,
} trigger_mode_t;

typedef struct {
    uint32_t max_ms; /* 0 = catch-all '*' */
    uint16_t delay_ms;
} auto_enter_tier_t;

typedef struct {
    uint8_t mode;
    uint8_t trigger;
    uint8_t primary_mod;
    uint8_t primary_key;
    uint8_t sec_single_mod;
    uint8_t sec_single_key;
    uint8_t sec_double_mod;
    uint8_t sec_double_key;
    uint16_t sec_double_ms;
    uint16_t stop_delay_ms;
    bool auto_enter;
    uint16_t auto_enter_delay_ms;
    char auto_enter_tiers[96];
    bool single_button_mode;
    uint16_t primary_double_ms;
    uint16_t primary_long_ms;
    bool screen_off;
    uint32_t idle_sleep_s; /* 0 = firmware default (3600 off / 300 on) */
} stick_cfg_t;

typedef enum {
    EVT_BTN_PRIMARY_DOWN,
    EVT_BTN_PRIMARY_UP,
    EVT_BTN_SECONDARY_DOWN,
    EVT_BTN_SECONDARY_UP,
    EVT_PRIMARY_SINGLE_FIRED,
    EVT_PRIMARY_HOLD_FIRED,
    EVT_STOP_DELAY_FIRED,
    EVT_AUTO_ENTER_FIRED,
    EVT_BLE_SLOW_INTERVAL,
    EVT_SEC_SINGLE_FIRED,
    EVT_PAIR_HOLD_FIRED,
    EVT_BLE_CONNECTED,
    EVT_BLE_DISCONNECTED,
    EVT_PAIRING_OPENED,
    EVT_PAIRING_CLOSED,
    EVT_CONTROL_JSON,
    EVT_POWER_IRQ,
    EVT_BATTERY_REFRESH,
    EVT_INACTIVITY_DIM,
    EVT_DEEP_SLEEP,
} app_event_type_t;

typedef struct {
    app_event_type_t type;
    char *json;
} app_event_t;

static stick_cfg_t s_cfg;
static auto_enter_tier_t s_tiers[MAX_AUTO_ENTER_TIERS];
static size_t s_tier_count;

static QueueHandle_t s_event_queue;
static esp_pm_lock_handle_t s_cpu_freq_lock;
static bool s_cpu_locked;

static esp_timer_handle_t s_primary_click_timer;
static esp_timer_handle_t s_primary_hold_timer;
static esp_timer_handle_t s_stop_delay_timer;
static esp_timer_handle_t s_auto_enter_timer;
static esp_timer_handle_t s_ble_slow_timer;
static esp_timer_handle_t s_sec_click_timer;
static esp_timer_handle_t s_pair_hold_timer;
static esp_timer_handle_t s_inactivity_timer;
static esp_timer_handle_t s_deep_sleep_timer;
static esp_timer_handle_t s_battery_timer;

static uint16_t s_session_id;
static bool s_recording;
static bool s_stopping;
static bool s_stop_allow_auto_enter;
static int64_t s_record_start_us;
static uint32_t s_last_utterance_ms;

static bool s_primary_down;
static bool s_primary_click_pending;
static bool s_primary_ignore_up;
static bool s_sec_click_pending;
static bool s_pair_hold_fired;
static bool s_display_screen_off;
static bool s_display_dimmed;
static bool s_pairing_open;
static bool s_preserve_off_on_disconnect;

static int s_battery_percent = 100;
static bool s_battery_charging;
static bool s_usb_powered;
static bool s_battery_valid;

static void post_event(app_event_type_t type)
{
    if (s_event_queue) {
        app_event_t ev = {.type = type};
        (void)xQueueSend(s_event_queue, &ev, 0);
    }
}

static void post_event_from_isr(app_event_type_t type, BaseType_t *woken)
{
    if (s_event_queue) {
        app_event_t ev = {.type = type};
        (void)xQueueSendFromISR(s_event_queue, &ev, woken);
    }
}

static void set_default_config(stick_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = MODE_CLICK_TO_TALK;
    cfg->trigger = TRIG_TAP;
    cfg->primary_mod = 0x40;    /* Right Option (WeType default) */
    cfg->primary_key = 0x00;
    cfg->sec_single_mod = 0x00;
    cfg->sec_single_key = 0x28; /* Return */
    cfg->sec_double_mod = 0x00;
    cfg->sec_double_key = 0x29; /* Escape */
    cfg->sec_double_ms = 280;
    cfg->stop_delay_ms = 180;
    cfg->auto_enter = true;
    cfg->auto_enter_delay_ms = 1500;
    strlcpy(cfg->auto_enter_tiers, "5:1000,15:1800,*:3000", sizeof(cfg->auto_enter_tiers));
    cfg->single_button_mode = true;
    cfg->primary_double_ms = 240;
    cfg->primary_long_ms = 550;
    cfg->screen_off = false;
    cfg->idle_sleep_s = 0;
}

static void parse_auto_enter_tiers(const char *raw)
{
    s_tier_count = 0;
    if (!raw || !raw[0]) {
        return;
    }
    char copy[96];
    strlcpy(copy, raw, sizeof(copy));

    auto_enter_tier_t fallback = {0};
    bool has_fallback = false;

    char *saveptr = NULL;
    char *tok = strtok_r(copy, ",", &saveptr);
    while (tok && s_tier_count < MAX_AUTO_ENTER_TIERS) {
        while (*tok && isspace((unsigned char)*tok)) tok++;
        char *colon = strchr(tok, ':');
        if (colon) {
            *colon = '\0';
            const char *bound_str = tok;
            const char *delay_str = colon + 1;
            while (*delay_str && isspace((unsigned char)*delay_str)) delay_str++;
            long delay = strtol(delay_str, NULL, 10);
            if (delay < 0) delay = 0;
            if (delay > 30000) delay = 30000;

            if (bound_str[0] == '*' || bound_str[0] == '+') {
                fallback.max_ms = 0;
                fallback.delay_ms = (uint16_t)delay;
                has_fallback = true;
            } else {
                double max_s = strtod(bound_str, NULL);
                if (max_s > 0.0) {
                    s_tiers[s_tier_count].max_ms = (uint32_t)(max_s * 1000.0);
                    s_tiers[s_tier_count].delay_ms = (uint16_t)delay;
                    s_tier_count++;
                }
            }
        }
        tok = strtok_r(NULL, ",", &saveptr);
    }

    /* Simple insertion sort ascending by max_ms */
    for (size_t i = 1; i < s_tier_count; ++i) {
        auto_enter_tier_t key = s_tiers[i];
        size_t j = i;
        while (j > 0 && s_tiers[j - 1].max_ms > key.max_ms) {
            s_tiers[j] = s_tiers[j - 1];
            j--;
        }
        s_tiers[j] = key;
    }
    if (has_fallback && s_tier_count < MAX_AUTO_ENTER_TIERS) {
        s_tiers[s_tier_count++] = fallback;
    }
}

static uint16_t resolve_auto_enter_delay_ms(uint32_t utterance_ms)
{
    if (s_tier_count == 0) {
        return s_cfg.auto_enter_delay_ms;
    }
    for (size_t i = 0; i < s_tier_count; ++i) {
        if (s_tiers[i].max_ms == 0 || utterance_ms < s_tiers[i].max_ms) {
            return s_tiers[i].delay_ms;
        }
    }
    return s_cfg.auto_enter_delay_ms;
}

static void load_config_from_nvs(void)
{
    set_default_config(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NVS_CFG_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_cfg);
        stick_cfg_t stored;
        if (nvs_get_blob(h, NVS_CFG_KEY, &stored, &len) == ESP_OK && len == sizeof(s_cfg)) {
            s_cfg = stored;
            s_cfg.auto_enter_tiers[sizeof(s_cfg.auto_enter_tiers) - 1] = '\0';
        }
        nvs_close(h);
    }
    parse_auto_enter_tiers(s_cfg.auto_enter_tiers);
}

static void save_config_to_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_CFG_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, NVS_CFG_KEY, &s_cfg, sizeof(s_cfg)) == ESP_OK) {
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
}

static uint64_t connected_deep_sleep_timeout_us(void)
{
    if (s_cfg.idle_sleep_s >= 30 && s_cfg.idle_sleep_s <= 86400) {
        return (uint64_t)s_cfg.idle_sleep_s * 1000000ULL;
    }
    if (s_display_screen_off) {
        return (uint64_t)CONFIG_STICK_MIC_SCREEN_OFF_DEEP_SLEEP_TIMEOUT_S * 1000000ULL;
    }
    return (uint64_t)CONFIG_STICK_MIC_DEEP_SLEEP_TIMEOUT_S * 1000000ULL;
}

static bool is_external_powered(void)
{
    return s_battery_charging || s_usb_powered;
}

static void restart_inactivity_timer(void)
{
    if (!s_inactivity_timer) return;
    (void)esp_timer_stop(s_inactivity_timer);
    if (!s_display_screen_off && !s_recording) {
        (void)esp_timer_start_once(s_inactivity_timer, INACTIVITY_DIM_US);
    }
}

static void restart_deep_sleep_timer(void)
{
    if (!s_deep_sleep_timer) return;
    (void)esp_timer_stop(s_deep_sleep_timer);
    if (!s_recording && !s_pairing_open && !is_external_powered()) {
        uint64_t timeout_us = connected_deep_sleep_timeout_us();
        const uint64_t disc_us = (uint64_t)CONFIG_STICK_MIC_DISCONNECTED_SLEEP_TIMEOUT_S * 1000000ULL;
        if (!ble_hid_mic_is_connected() && disc_us < timeout_us) {
            timeout_us = disc_us;
        }
        (void)esp_timer_start_once(s_deep_sleep_timer, timeout_us);
    }
}

static void render_ui_state(void)
{
    if (s_pairing_open) {
        ui_status_set_state(UI_STATE_PAIRING, "Pairing", ble_hid_mic_device_name());
        return;
    }
    if (!ble_hid_mic_is_connected()) {
        ui_status_set_state(UI_STATE_DISCONNECTED, "Waiting", "Hold side 3s to pair");
        return;
    }
    if (s_recording) {
        const char *rec_hint = (s_cfg.single_button_mode && s_cfg.mode == MODE_CLICK_TO_TALK)
            ? "1x Stop / Hold Esc"
            : "Speak now";
        ui_status_set_state(UI_STATE_RECORDING, "Listening", rec_hint);
        return;
    }
    if (s_display_dimmed) {
        ui_status_set_state(UI_STATE_RESTING, "Resting", "");
        return;
    }
    const char *ready_hint = s_cfg.mode == MODE_HOLD_TO_TALK
        ? (s_cfg.single_button_mode ? "Hold Talk / 1x Enter" : "Hold front to talk")
        : ((s_cfg.single_button_mode && s_cfg.primary_double_ms > 0)
               ? "1x Talk / 2x Enter"
               : "Click front to talk");
    ui_status_set_state(UI_STATE_READY, "Ready", ready_hint);
}

static void publish_status(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "fw", FIRMWARE_VERSION);
    cJSON_AddNumberToObject(root, "bat", s_battery_percent);
    cJSON_AddBoolToObject(root, "chg", s_battery_charging);
    cJSON_AddBoolToObject(root, "usb", s_usb_powered);
    cJSON_AddBoolToObject(root, "rec", s_recording);
    cJSON_AddBoolToObject(root, "hid", ble_hid_mic_is_hid_ready());
    cJSON_AddBoolToObject(root, "off", s_display_screen_off);
    cJSON_AddNumberToObject(root, "slp", (double)(connected_deep_sleep_timeout_us() / 1000000ULL));
    cJSON_AddStringToObject(root, "mode", s_cfg.mode == MODE_HOLD_TO_TALK ? "hold_to_talk" : "click_to_talk");
    cJSON_AddBoolToObject(root, "auto", s_cfg.auto_enter);
    cJSON_AddBoolToObject(root, "sbtn", s_cfg.single_button_mode);
    char *printed = cJSON_PrintUnformatted(root);
    if (printed) {
        ble_hid_mic_set_status_json(printed);
        cJSON_free(printed);
    }
    cJSON_Delete(root);
}

static bool should_display_be_off(void)
{
    if (s_pairing_open) {
        return false;
    }
    if (ble_hid_mic_is_connected()) {
        return s_cfg.screen_off;
    }
    return s_preserve_off_on_disconnect && s_cfg.screen_off;
}

static void sync_display_power(void)
{
    const bool want_off = should_display_be_off();
    if (want_off == s_display_screen_off) {
        return;
    }
    if (want_off) {
        if (ui_status_set_screen_off(true) == ESP_OK) {
            s_display_screen_off = true;
            s_display_dimmed = false;
            restart_inactivity_timer();
            restart_deep_sleep_timer();
            ESP_LOGI(TAG, "display powered off (idle sleep %" PRIu64 "s)",
                     connected_deep_sleep_timeout_us() / 1000000ULL);
        }
        return;
    }

    if (ui_status_set_screen_off(false) == ESP_OK) {
        s_display_screen_off = false;
        s_display_dimmed = false;
        render_ui_state();
        vTaskDelay(pdMS_TO_TICKS(DISPLAY_WAKE_FLUSH_MS));
        ESP_ERROR_CHECK_WITHOUT_ABORT(ui_status_set_brightness(DISPLAY_ACTIVE_BRIGHTNESS));
        restart_inactivity_timer();
        restart_deep_sleep_timer();
        ESP_LOGI(TAG, "display powered on");
    }
}

static void note_activity(void)
{
    if (!s_display_screen_off && s_display_dimmed) {
        if (ui_status_set_brightness(DISPLAY_ACTIVE_BRIGHTNESS) == ESP_OK) {
            s_display_dimmed = false;
            render_ui_state();
        }
    }
    restart_inactivity_timer();
    restart_deep_sleep_timer();
}

static void set_cpu_lock(bool acquire)
{
    if (acquire && !s_cpu_locked) {
        if (esp_pm_lock_acquire(s_cpu_freq_lock) == ESP_OK) {
            s_cpu_locked = true;
        }
    } else if (!acquire && s_cpu_locked) {
        (void)esp_pm_lock_release(s_cpu_freq_lock);
        s_cpu_locked = false;
    }
}

static void send_primary_trigger_start(void)
{
    if (s_cfg.primary_mod == 0 && s_cfg.primary_key == 0) return;
    switch (s_cfg.trigger) {
    case TRIG_HOLD:
        (void)ble_hid_mic_send_key_report(s_cfg.primary_mod, s_cfg.primary_key);
        break;
    case TRIG_DOUBLE_TAP:
        (void)ble_hid_mic_send_key_tap(s_cfg.primary_mod, s_cfg.primary_key, HID_TAP_HOLD_MS);
        vTaskDelay(pdMS_TO_TICKS(HID_DOUBLE_TAP_GAP_MS));
        (void)ble_hid_mic_send_key_tap(s_cfg.primary_mod, s_cfg.primary_key, HID_TAP_HOLD_MS);
        break;
    case TRIG_TAP:
    default:
        (void)ble_hid_mic_send_key_tap(s_cfg.primary_mod, s_cfg.primary_key, HID_TAP_HOLD_MS);
        break;
    }
}

static void send_primary_trigger_stop(void)
{
    if (s_cfg.primary_mod == 0 && s_cfg.primary_key == 0) return;
    switch (s_cfg.trigger) {
    case TRIG_HOLD:
        (void)ble_hid_mic_send_key_release();
        break;
    case TRIG_DOUBLE_TAP:
        (void)ble_hid_mic_send_key_tap(s_cfg.primary_mod, s_cfg.primary_key, HID_TAP_HOLD_MS);
        vTaskDelay(pdMS_TO_TICKS(HID_DOUBLE_TAP_GAP_MS));
        (void)ble_hid_mic_send_key_tap(s_cfg.primary_mod, s_cfg.primary_key, HID_TAP_HOLD_MS);
        break;
    case TRIG_TAP:
    default:
        (void)ble_hid_mic_send_key_tap(s_cfg.primary_mod, s_cfg.primary_key, HID_TAP_HOLD_MS);
        break;
    }
}

static void cancel_auto_enter(void)
{
    if (s_auto_enter_timer) {
        (void)esp_timer_stop(s_auto_enter_timer);
    }
}

static void schedule_ble_slow_interval(void)
{
    if (!s_ble_slow_timer) return;
    (void)esp_timer_stop(s_ble_slow_timer);
    if (ble_hid_mic_is_connected() && !s_recording) {
        (void)esp_timer_start_once(s_ble_slow_timer, BLE_SLOW_DELAY_US);
    }
}

static void start_recording(void)
{
    if (s_recording || !ble_hid_mic_is_connected()) {
        return;
    }
    cancel_auto_enter();
    (void)esp_timer_stop(s_stop_delay_timer);
    (void)esp_timer_stop(s_ble_slow_timer);

    set_cpu_lock(true);
    (void)ble_hid_mic_request_fast_interval();
    esp_err_t err = audio_pipeline_start(++s_session_id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "audio start failed: %s (continuing with HID trigger)", esp_err_to_name(err));
    }

    s_recording = true;
    s_stopping = false;
    s_record_start_us = esp_timer_get_time();
    send_primary_trigger_start();
    note_activity();
    render_ui_state();
    publish_status();
    ESP_LOGI(TAG, "recording started session=%u", s_session_id);
}

static void finish_stop_recording(void)
{
    if (!s_recording) {
        return;
    }
    (void)esp_timer_stop(s_stop_delay_timer);

    /* Wait for all queued trailing Opus frames to finish BLE transmission, then let
     * macOS CoreAudio + 60 ms prebuffer finish playing them into BlackHole 2ch before
     * sending the external IME stop shortcut so final syllables are never clipped. */
    (void)audio_pipeline_stop(true);
    vTaskDelay(pdMS_TO_TICKS(AUDIO_DRAIN_TAIL_MS));

    send_primary_trigger_stop();
    set_cpu_lock(false);

    const bool allow_auto_enter = s_stop_allow_auto_enter;
    s_recording = false;
    s_stopping = false;
    render_ui_state();
    publish_status();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    schedule_ble_slow_interval();

    if (allow_auto_enter && s_cfg.auto_enter &&
        (s_cfg.sec_single_mod != 0 || s_cfg.sec_single_key != 0)) {
        const uint16_t delay_ms = resolve_auto_enter_delay_ms(s_last_utterance_ms);
        ESP_LOGI(TAG, "recording stopped (%" PRIu32 "ms), scheduling auto-enter in %ums",
                 s_last_utterance_ms, delay_ms);
        if (delay_ms == 0) {
            (void)ble_hid_mic_send_key_tap(s_cfg.sec_single_mod, s_cfg.sec_single_key, HID_TAP_HOLD_MS);
        } else {
            (void)esp_timer_start_once(s_auto_enter_timer, (uint64_t)delay_ms * 1000ULL);
        }
    } else {
        ESP_LOGI(TAG, "recording stopped (%" PRIu32 "ms)", s_last_utterance_ms);
    }
}

static void request_stop_recording(bool allow_auto_enter)
{
    if (!s_recording || s_stopping) {
        return;
    }
    int64_t elapsed_us = esp_timer_get_time() - s_record_start_us;
    s_last_utterance_ms = elapsed_us > 0 ? (uint32_t)(elapsed_us / 1000LL) : 0;
    s_stopping = true;
    s_stop_allow_auto_enter = allow_auto_enter;

    if (s_cfg.stop_delay_ms > 0) {
        (void)esp_timer_start_once(s_stop_delay_timer, (uint64_t)s_cfg.stop_delay_ms * 1000ULL);
    } else {
        finish_stop_recording();
    }
}

static void abort_recording(void)
{
    cancel_auto_enter();
    (void)esp_timer_stop(s_stop_delay_timer);
    if (!s_recording) {
        return;
    }
    if (s_cfg.trigger == TRIG_HOLD) {
        (void)ble_hid_mic_send_key_release();
    }
    (void)audio_pipeline_stop(true);
    set_cpu_lock(false);
    s_recording = false;
    s_stopping = false;
    render_ui_state();
    publish_status();
    restart_inactivity_timer();
    restart_deep_sleep_timer();
    schedule_ble_slow_interval();
}

static void handle_control_json(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return;
    }
    const char *cmd = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "cmd"));
    if (!cmd) {
        cJSON_Delete(root);
        return;
    }

    if (strcmp(cmd, "get_status") == 0) {
        publish_status();
    } else if (strcmp(cmd, "set_screen_off") == 0) {
        const cJSON *off = cJSON_GetObjectItemCaseSensitive(root, "off");
        if (cJSON_IsBool(off)) {
            s_cfg.screen_off = cJSON_IsTrue(off);
            save_config_to_nvs();
            sync_display_power();
            publish_status();
        }
    } else if (strcmp(cmd, "set_config") == 0) {
        const cJSON *item = NULL;
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "mode")) && cJSON_IsString(item)) {
            s_cfg.mode = (strcmp(item->valuestring, "hold_to_talk") == 0)
                ? MODE_HOLD_TO_TALK : MODE_CLICK_TO_TALK;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "trigger")) && cJSON_IsString(item)) {
            if (strcmp(item->valuestring, "hold") == 0) s_cfg.trigger = TRIG_HOLD;
            else if (strcmp(item->valuestring, "double_tap") == 0) s_cfg.trigger = TRIG_DOUBLE_TAP;
            else s_cfg.trigger = TRIG_TAP;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "primary_mod")) && cJSON_IsNumber(item)) {
            s_cfg.primary_mod = (uint8_t)item->valueint;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "primary_key")) && cJSON_IsNumber(item)) {
            s_cfg.primary_key = (uint8_t)item->valueint;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "sec_single_mod")) && cJSON_IsNumber(item)) {
            s_cfg.sec_single_mod = (uint8_t)item->valueint;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "sec_single_key")) && cJSON_IsNumber(item)) {
            s_cfg.sec_single_key = (uint8_t)item->valueint;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "sec_double_mod")) && cJSON_IsNumber(item)) {
            s_cfg.sec_double_mod = (uint8_t)item->valueint;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "sec_double_key")) && cJSON_IsNumber(item)) {
            s_cfg.sec_double_key = (uint8_t)item->valueint;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "sec_double_ms")) && cJSON_IsNumber(item)) {
            int v = item->valueint;
            if (v < 100) v = 100;
            if (v > 1000) v = 1000;
            s_cfg.sec_double_ms = (uint16_t)v;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "stop_delay_ms")) && cJSON_IsNumber(item)) {
            int v = item->valueint;
            if (v < 0) v = 0;
            if (v > 2000) v = 2000;
            s_cfg.stop_delay_ms = (uint16_t)v;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "auto_enter")) && cJSON_IsBool(item)) {
            s_cfg.auto_enter = cJSON_IsTrue(item);
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "auto_enter_delay_ms")) && cJSON_IsNumber(item)) {
            int v = item->valueint;
            if (v < 0) v = 0;
            if (v > 30000) v = 30000;
            s_cfg.auto_enter_delay_ms = (uint16_t)v;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "auto_enter_tiers")) && cJSON_IsString(item)) {
            strlcpy(s_cfg.auto_enter_tiers, item->valuestring, sizeof(s_cfg.auto_enter_tiers));
            parse_auto_enter_tiers(s_cfg.auto_enter_tiers);
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "single_btn")) && cJSON_IsBool(item)) {
            s_cfg.single_button_mode = cJSON_IsTrue(item);
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "primary_double_ms")) && cJSON_IsNumber(item)) {
            int v = item->valueint;
            if (v <= 0) s_cfg.primary_double_ms = 0;
            else if (v < 100) s_cfg.primary_double_ms = 100;
            else if (v > 1000) s_cfg.primary_double_ms = 1000;
            else s_cfg.primary_double_ms = (uint16_t)v;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "primary_long_ms")) && cJSON_IsNumber(item)) {
            int v = item->valueint;
            if (v < 300) v = 300;
            if (v > 1500) v = 1500;
            s_cfg.primary_long_ms = (uint16_t)v;
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "screen_off")) && cJSON_IsBool(item)) {
            s_cfg.screen_off = cJSON_IsTrue(item);
        }
        if ((item = cJSON_GetObjectItemCaseSensitive(root, "idle_sleep_s")) && cJSON_IsNumber(item)) {
            int v = item->valueint;
            if (v <= 0) s_cfg.idle_sleep_s = 0;
            else if (v < 30) s_cfg.idle_sleep_s = 30;
            else if (v > 86400) s_cfg.idle_sleep_s = 86400;
            else s_cfg.idle_sleep_s = (uint32_t)v;
        }
        (void)esp_timer_stop(s_primary_click_timer);
        (void)esp_timer_stop(s_primary_hold_timer);
        s_primary_click_pending = false;
        s_primary_ignore_up = false;
        s_primary_down = false;
        save_config_to_nvs();
        sync_display_power();
        render_ui_state();
        restart_deep_sleep_timer();
        publish_status();
        ESP_LOGI(TAG, "config updated: mode=%u sbtn=%d dbl=%u lng=%u auto=%d off=%d sleep=%" PRIu32,
                 s_cfg.mode, s_cfg.single_button_mode, s_cfg.primary_double_ms, s_cfg.primary_long_ms,
                 s_cfg.auto_enter, s_cfg.screen_off, s_cfg.idle_sleep_s);
    }

    cJSON_Delete(root);
}

static void update_battery(void)
{
    int level = 0;
    bool charging = false;
    bool usb = false;
    esp_err_t err = stick_s3_board_battery_level(&level);
    if (err == ESP_OK) err = stick_s3_board_battery_charging(&charging);
    if (err == ESP_OK) err = stick_s3_board_usb_powered(&usb);
    if (err != ESP_OK) {
        return;
    }
    const bool ext_changed = !s_battery_valid || (charging != s_battery_charging) || (usb != s_usb_powered);
    const bool pct_changed = !s_battery_valid || (level != s_battery_percent);
    s_battery_valid = true;
    s_battery_percent = level;
    s_battery_charging = charging;
    s_usb_powered = usb;

    ui_status_set_battery(level, charging, usb);
    ble_hid_mic_set_battery((uint8_t)level);
    if (ext_changed) {
        restart_deep_sleep_timer();
    }
    if (ext_changed || pct_changed) {
        publish_status();
    }
}

static void enter_deep_sleep(void)
{
    if (s_recording || s_pairing_open || is_external_powered()) {
        restart_deep_sleep_timer();
        return;
    }
    bool charging = false;
    bool usb = false;
    if (stick_s3_board_battery_charging(&charging) == ESP_OK &&
        stick_s3_board_usb_powered(&usb) == ESP_OK && (charging || usb)) {
        s_battery_charging = charging;
        s_usb_powered = usb;
        restart_deep_sleep_timer();
        return;
    }
    if (gpio_get_level(STICK_S3_PIN_BUTTON_FRONT) == 0) {
        restart_deep_sleep_timer();
        return;
    }
    ESP_LOGI(TAG, "entering deep sleep");
    set_cpu_lock(false);
    ui_status_prepare_deep_sleep();
    if (stick_s3_arm_deep_sleep() != ESP_OK) {
        if (!s_display_screen_off) {
            (void)ui_status_set_screen_off(false);
            render_ui_state();
            vTaskDelay(pdMS_TO_TICKS(DISPLAY_WAKE_FLUSH_MS));
            (void)ui_status_set_brightness(s_display_dimmed ? DISPLAY_DIM_BRIGHTNESS : DISPLAY_ACTIVE_BRIGHTNESS);
        }
        restart_deep_sleep_timer();
        return;
    }
    esp_deep_sleep_start();
}

static void reset_primary_gesture_state(void)
{
    if (s_primary_click_timer) (void)esp_timer_stop(s_primary_click_timer);
    if (s_primary_hold_timer) (void)esp_timer_stop(s_primary_hold_timer);
    s_primary_down = false;
    s_primary_click_pending = false;
    s_primary_ignore_up = false;
}

static void send_secondary_single_action(const char *source)
{
    cancel_auto_enter();
    ESP_LOGI(TAG, "%s -> send (0x%02x, 0x%02x)", source, s_cfg.sec_single_mod, s_cfg.sec_single_key);
    (void)ble_hid_mic_send_key_tap(s_cfg.sec_single_mod, s_cfg.sec_single_key, HID_TAP_HOLD_MS);
}

static void send_secondary_double_action(const char *source)
{
    ESP_LOGI(TAG, "%s -> cancel (0x%02x, 0x%02x)", source, s_cfg.sec_double_mod, s_cfg.sec_double_key);
    abort_recording();
    (void)ble_hid_mic_send_key_tap(s_cfg.sec_double_mod, s_cfg.sec_double_key, HID_TAP_HOLD_MS);
}

static void app_event_task(void *arg)
{
    (void)arg;
    app_event_t ev;
    while (xQueueReceive(s_event_queue, &ev, portMAX_DELAY) == pdTRUE) {
        switch (ev.type) {
        case EVT_BTN_PRIMARY_DOWN:
            if (!ble_hid_mic_is_connected()) {
                s_primary_ignore_up = true;
                s_preserve_off_on_disconnect = false;
                sync_display_power();
                note_activity();
                if (!ble_hid_mic_is_pairing_open()) {
                    ble_hid_mic_open_pairing(false);
                }
                break;
            }
            note_activity();
            s_primary_down = true;
            s_primary_ignore_up = false;

            if (!s_cfg.single_button_mode) {
                if (s_cfg.mode == MODE_HOLD_TO_TALK) {
                    start_recording();
                } else if (s_recording && !s_stopping) {
                    request_stop_recording(true);
                } else if (!s_recording) {
                    start_recording();
                }
                break;
            }

            if (s_stopping) {
                s_primary_ignore_up = true;
                break;
            }

            if (!s_recording && s_primary_click_pending) {
                (void)esp_timer_stop(s_primary_click_timer);
                s_primary_click_pending = false;
                s_primary_ignore_up = true;
                if (s_cfg.mode == MODE_HOLD_TO_TALK) {
                    send_secondary_double_action("primary double-click (hold mode)");
                } else {
                    send_secondary_single_action("primary double-click (click mode)");
                }
                break;
            }

            (void)esp_timer_stop(s_primary_hold_timer);
            {
                const uint32_t hold_ms = (s_cfg.mode == MODE_HOLD_TO_TALK && !s_recording)
                    ? HOLD_TALK_START_MS
                    : s_cfg.primary_long_ms;
                (void)esp_timer_start_once(s_primary_hold_timer, (uint64_t)hold_ms * 1000ULL);
            }
            break;

        case EVT_BTN_PRIMARY_UP:
            s_primary_down = false;
            (void)esp_timer_stop(s_primary_hold_timer);

            if (!ble_hid_mic_is_connected()) {
                s_primary_ignore_up = false;
                break;
            }
            if (!s_cfg.single_button_mode) {
                if (s_cfg.mode == MODE_HOLD_TO_TALK && s_recording && !s_stopping) {
                    request_stop_recording(true);
                }
                break;
            }
            if (s_primary_ignore_up) {
                s_primary_ignore_up = false;
                break;
            }

            if (s_recording) {
                if (!s_stopping) {
                    request_stop_recording(true);
                }
                break;
            }

            if (s_cfg.primary_double_ms > 0) {
                s_primary_click_pending = true;
                (void)esp_timer_start_once(s_primary_click_timer, (uint64_t)s_cfg.primary_double_ms * 1000ULL);
            } else if (s_cfg.mode == MODE_HOLD_TO_TALK) {
                send_secondary_single_action("primary short-click (hold mode)");
            } else {
                start_recording();
            }
            break;

        case EVT_PRIMARY_SINGLE_FIRED:
            if (s_primary_click_pending && ble_hid_mic_is_connected() && !s_recording) {
                s_primary_click_pending = false;
                if (s_cfg.mode == MODE_HOLD_TO_TALK) {
                    send_secondary_single_action("primary single-click (hold mode)");
                } else {
                    start_recording();
                }
            }
            break;

        case EVT_PRIMARY_HOLD_FIRED:
            if (!s_primary_down || !ble_hid_mic_is_connected() || !s_cfg.single_button_mode) {
                break;
            }
            if (s_cfg.mode == MODE_HOLD_TO_TALK && !s_recording) {
                start_recording();
            } else {
                s_primary_ignore_up = true;
                send_secondary_double_action(s_recording ? "primary long-press (recording)" : "primary long-press (idle)");
            }
            break;

        case EVT_BTN_SECONDARY_DOWN:
            s_pair_hold_fired = false;
            (void)esp_timer_stop(s_pair_hold_timer);
            (void)esp_timer_start_once(s_pair_hold_timer, (uint64_t)PAIR_HOLD_MS * 1000ULL);
            note_activity();
            break;

        case EVT_BTN_SECONDARY_UP:
            (void)esp_timer_stop(s_pair_hold_timer);
            if (s_pair_hold_fired) {
                s_pair_hold_fired = false;
                break;
            }
            if (!ble_hid_mic_is_connected()) {
                s_preserve_off_on_disconnect = false;
                sync_display_power();
                break;
            }
            if (s_sec_click_pending) {
                (void)esp_timer_stop(s_sec_click_timer);
                s_sec_click_pending = false;
                send_secondary_double_action("secondary double-click");
            } else {
                s_sec_click_pending = true;
                (void)esp_timer_start_once(s_sec_click_timer, (uint64_t)s_cfg.sec_double_ms * 1000ULL);
            }
            break;

        case EVT_SEC_SINGLE_FIRED:
            if (s_sec_click_pending) {
                s_sec_click_pending = false;
                send_secondary_single_action("secondary single-click");
            }
            break;

        case EVT_PAIR_HOLD_FIRED:
            s_pair_hold_fired = true;
            s_sec_click_pending = false;
            (void)esp_timer_stop(s_sec_click_timer);
            reset_primary_gesture_state();
            abort_recording();
            ESP_LOGI(TAG, "side button held 3s -> clearing bonds & opening pairing");
            ble_hid_mic_open_pairing(true);
            break;

        case EVT_STOP_DELAY_FIRED:
            finish_stop_recording();
            break;

        case EVT_AUTO_ENTER_FIRED:
            if (ble_hid_mic_is_connected() && !s_recording) {
                ESP_LOGI(TAG, "auto-enter fired -> sending key (0x%02x, 0x%02x)",
                         s_cfg.sec_single_mod, s_cfg.sec_single_key);
                (void)ble_hid_mic_send_key_tap(s_cfg.sec_single_mod, s_cfg.sec_single_key, HID_TAP_HOLD_MS);
            }
            break;

        case EVT_BLE_SLOW_INTERVAL:
            if (ble_hid_mic_is_connected() && !s_recording) {
                (void)ble_hid_mic_request_slow_interval();
            }
            break;

        case EVT_BLE_CONNECTED:
            s_preserve_off_on_disconnect = true;
            s_pairing_open = false;
            sync_display_power();
            render_ui_state();
            note_activity();
            publish_status();
            schedule_ble_slow_interval();
            break;

        case EVT_BLE_DISCONNECTED:
            (void)esp_timer_stop(s_ble_slow_timer);
            reset_primary_gesture_state();
            abort_recording();
            s_sec_click_pending = false;
            (void)esp_timer_stop(s_sec_click_timer);
            sync_display_power();
            render_ui_state();
            restart_deep_sleep_timer();
            break;

        case EVT_PAIRING_OPENED:
            s_pairing_open = true;
            s_preserve_off_on_disconnect = false;
            sync_display_power();
            note_activity();
            render_ui_state();
            break;

        case EVT_PAIRING_CLOSED:
            s_pairing_open = false;
            sync_display_power();
            render_ui_state();
            restart_deep_sleep_timer();
            break;

        case EVT_CONTROL_JSON:
            if (ev.json) {
                handle_control_json(ev.json);
                free(ev.json);
            }
            break;

        case EVT_POWER_IRQ:
            stick_s3_power_events_rearm();
            update_battery();
            break;

        case EVT_BATTERY_REFRESH:
            update_battery();
            break;

        case EVT_INACTIVITY_DIM:
            if (!s_display_screen_off && !s_recording && !s_display_dimmed) {
                if (ui_status_set_brightness(DISPLAY_DIM_BRIGHTNESS) == ESP_OK) {
                    s_display_dimmed = true;
                    render_ui_state();
                }
            }
            break;

        case EVT_DEEP_SLEEP:
            enter_deep_sleep();
            break;
        }
    }
}

static void timer_cb(void *arg) { post_event((app_event_type_t)(uintptr_t)arg); }
static void primary_down_cb(void *h, void *u) { (void)h; (void)u; post_event(EVT_BTN_PRIMARY_DOWN); }
static void primary_up_cb(void *h, void *u) { (void)h; (void)u; post_event(EVT_BTN_PRIMARY_UP); }
static void secondary_down_cb(void *h, void *u) { (void)h; (void)u; post_event(EVT_BTN_SECONDARY_DOWN); }
static void secondary_up_cb(void *h, void *u) { (void)h; (void)u; post_event(EVT_BTN_SECONDARY_UP); }

static void ble_conn_cb(bool connected) { post_event(connected ? EVT_BLE_CONNECTED : EVT_BLE_DISCONNECTED); }
static void ble_pair_cb(bool open) { post_event(open ? EVT_PAIRING_OPENED : EVT_PAIRING_CLOSED); }
static void ble_ctrl_cb(const char *json)
{
    if (!json || !s_event_queue) return;
    char *copy = strdup(json);
    if (!copy) return;
    app_event_t ev = {.type = EVT_CONTROL_JSON, .json = copy};
    if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
        free(copy);
    }
}

static void IRAM_ATTR power_irq_cb(void)
{
    if (!xPortInIsrContext()) {
        post_event(EVT_POWER_IRQ);
        return;
    }
    BaseType_t woken = pdFALSE;
    post_event_from_isr(EVT_POWER_IRQ, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

static esp_err_t make_timer(const char *name, app_event_type_t type, esp_timer_handle_t *out)
{
    const esp_timer_create_args_t args = {
        .callback = timer_cb,
        .arg = (void *)(uintptr_t)type,
        .name = name,
        .skip_unhandled_events = true,
    };
    return esp_timer_create(&args, out);
}

void app_main(void)
{
    ESP_LOGI(TAG, "StickS3-Mic v%s booting (reset=%d)", FIRMWARE_VERSION, esp_reset_reason());

    const esp_pm_config_t pm_init = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
        .light_sleep_enable = false,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_init));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "audio_cpu", &s_cpu_freq_lock));

    ESP_ERROR_CHECK(stick_s3_board_init());
    stick_s3_put_imu_in_suspend();
    ESP_ERROR_CHECK(ui_status_init());

    s_event_queue = xQueueCreate(24, sizeof(app_event_t));
    ESP_ERROR_CHECK(s_event_queue ? ESP_OK : ESP_ERR_NO_MEM);

    ESP_ERROR_CHECK(make_timer("pri_single", EVT_PRIMARY_SINGLE_FIRED, &s_primary_click_timer));
    ESP_ERROR_CHECK(make_timer("pri_hold", EVT_PRIMARY_HOLD_FIRED, &s_primary_hold_timer));
    ESP_ERROR_CHECK(make_timer("stop_delay", EVT_STOP_DELAY_FIRED, &s_stop_delay_timer));
    ESP_ERROR_CHECK(make_timer("auto_enter", EVT_AUTO_ENTER_FIRED, &s_auto_enter_timer));
    ESP_ERROR_CHECK(make_timer("ble_slow", EVT_BLE_SLOW_INTERVAL, &s_ble_slow_timer));
    ESP_ERROR_CHECK(make_timer("sec_single", EVT_SEC_SINGLE_FIRED, &s_sec_click_timer));
    ESP_ERROR_CHECK(make_timer("pair_hold", EVT_PAIR_HOLD_FIRED, &s_pair_hold_timer));
    ESP_ERROR_CHECK(make_timer("inactivity", EVT_INACTIVITY_DIM, &s_inactivity_timer));
    ESP_ERROR_CHECK(make_timer("deep_sleep", EVT_DEEP_SLEEP, &s_deep_sleep_timer));
    ESP_ERROR_CHECK(make_timer("battery", EVT_BATTERY_REFRESH, &s_battery_timer));

    ble_hid_mic_set_connection_callback(ble_conn_cb);
    ble_hid_mic_set_pairing_callback(ble_pair_cb);
    ble_hid_mic_set_control_callback(ble_ctrl_cb);
    ESP_ERROR_CHECK(ble_hid_mic_init());
    load_config_from_nvs();
    ui_status_set_device_name(ble_hid_mic_device_name());
    ESP_ERROR_CHECK(audio_pipeline_init());

    const button_config_t btn_cfg = {0};
    const button_gpio_config_t front_cfg = {
        .gpio_num = STICK_S3_PIN_BUTTON_FRONT,
        .active_level = 0,
        .enable_power_save = true,
    };
    const button_gpio_config_t side_cfg = {
        .gpio_num = STICK_S3_PIN_BUTTON_SIDE,
        .active_level = 0,
        .enable_power_save = true,
    };
    button_handle_t front_btn = NULL;
    button_handle_t side_btn = NULL;
    ESP_ERROR_CHECK(iot_button_new_gpio_device(&btn_cfg, &front_cfg, &front_btn));
    ESP_ERROR_CHECK(iot_button_new_gpio_device(&btn_cfg, &side_cfg, &side_btn));
    ESP_ERROR_CHECK(iot_button_register_cb(front_btn, BUTTON_PRESS_DOWN, NULL, primary_down_cb, NULL));
    ESP_ERROR_CHECK(iot_button_register_cb(front_btn, BUTTON_PRESS_UP, NULL, primary_up_cb, NULL));
    ESP_ERROR_CHECK(iot_button_register_cb(side_btn, BUTTON_PRESS_DOWN, NULL, secondary_down_cb, NULL));
    ESP_ERROR_CHECK(iot_button_register_cb(side_btn, BUTTON_PRESS_UP, NULL, secondary_up_cb, NULL));

    ESP_ERROR_CHECK(xTaskCreate(app_event_task, "app_event", 5120, NULL, 6, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);

    update_battery();
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_battery_timer, BATTERY_REFRESH_US));
    ESP_ERROR_CHECK(stick_s3_power_events_init(power_irq_cb));
    render_ui_state();
    note_activity();

#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
    const esp_pm_config_t pm_run = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_run));
#endif
}
