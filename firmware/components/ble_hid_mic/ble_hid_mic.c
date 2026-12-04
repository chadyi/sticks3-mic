#include "ble_hid_mic.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "nimble/hci_common.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "ble_hid_mic";

#define BLE_APPEARANCE_HID_KEYBOARD 0x03C1
#define PAIRING_WINDOW_MS (90 * 1000)
#define SECURITY_GRACE_MS 800
#define ADV_RETRY_DELAY_MS 1000

/* Standard 16-bit Service & Characteristic UUIDs */
#define UUID16_SVC_DIS             0x180A
#define UUID16_SVC_BATTERY         0x180F
#define UUID16_SVC_HID             0x1812

#define UUID16_CHR_MANUFACTURER    0x2A29
#define UUID16_CHR_MODEL_NUM       0x2A24
#define UUID16_CHR_FW_REV          0x2A26
#define UUID16_CHR_PNP_ID          0x2A50

#define UUID16_CHR_BATTERY_LEVEL   0x2A19

#define UUID16_CHR_HID_INFO        0x2A4A
#define UUID16_CHR_REPORT_MAP      0x2A4B
#define UUID16_CHR_HID_CTRL_PT     0x2A4C
#define UUID16_CHR_REPORT          0x2A4D
#define UUID16_CHR_PROTOCOL_MODE   0x2A4E
#define UUID16_CHR_BOOT_KB_IN      0x2A22
#define UUID16_DSC_REPORT_REF      0x2908

/* Custom StickS3-Mic Service: 534D0000-4D49-4331-8000-00805F9B34FB (reversed for NimBLE) */
static const ble_uuid128_t s_mic_service_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x31, 0x43, 0x49, 0x4d, 0x00, 0x00, 0x4d, 0x53);
static const ble_uuid128_t s_audio_tx_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x31, 0x43, 0x49, 0x4d, 0x01, 0x00, 0x4d, 0x53);
static const ble_uuid128_t s_control_rx_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x31, 0x43, 0x49, 0x4d, 0x02, 0x00, 0x4d, 0x53);
static const ble_uuid128_t s_status_tx_uuid =
    BLE_UUID128_INIT(0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
                     0x31, 0x43, 0x49, 0x4d, 0x03, 0x00, 0x4d, 0x53);

/* Standard 8-byte USB HID keyboard descriptor (Report ID 1, keys 0x00..0x73 incl. F13-F24). */
static const uint8_t s_hid_report_map[] = {
    0x05, 0x01, /* Usage Page (Generic Desktop) */
    0x09, 0x06, /* Usage (Keyboard) */
    0xA1, 0x01, /* Collection (Application) */
    0x85, 0x01, /*   Report ID (1) */
    0x05, 0x07, /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0, /*   Usage Minimum (Left Control) */
    0x29, 0xE7, /*   Usage Maximum (Right GUI) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x01, /*   Logical Maximum (1) */
    0x75, 0x01, /*   Report Size (1) */
    0x95, 0x08, /*   Report Count (8) */
    0x81, 0x02, /*   Input (Data, Variable, Absolute) - Modifier byte */
    0x95, 0x01, /*   Report Count (1) */
    0x75, 0x08, /*   Report Size (8) */
    0x81, 0x01, /*   Input (Constant) - Reserved byte */
    0x95, 0x05, /*   Report Count (5) */
    0x75, 0x01, /*   Report Size (1) */
    0x05, 0x08, /*   Usage Page (LEDs) */
    0x19, 0x01, /*   Usage Minimum (Num Lock) */
    0x29, 0x05, /*   Usage Maximum (Kana) */
    0x91, 0x02, /*   Output (Data, Variable, Absolute) - LEDs */
    0x95, 0x01, /*   Report Count (1) */
    0x75, 0x03, /*   Report Size (3) */
    0x91, 0x01, /*   Output (Constant) - LED padding */
    0x95, 0x06, /*   Report Count (6) */
    0x75, 0x08, /*   Report Size (8) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x73, /*   Logical Maximum (115, includes F13-F24) */
    0x05, 0x07, /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00, /*   Usage Minimum (0) */
    0x29, 0x73, /*   Usage Maximum (115) */
    0x81, 0x00, /*   Input (Data, Array) - 6 keycodes */
    0xC0        /* End Collection */
};

/* HID v1.11, Country 0, Flags: NormallyConnectable (0x02) | RemoteWake (0x01) */
static const uint8_t s_hid_info[4] = {0x11, 0x01, 0x00, 0x03};
/* USB-IF VID source (0x02), Espressif VID 0x303A, PID 0x5333, Ver 0x0100 */
static const uint8_t s_pnp_id[7] = {0x02, 0x3A, 0x30, 0x33, 0x53, 0x00, 0x01};
static const uint8_t s_report_ref_input[2] = {0x01, 0x01};  /* Report ID 1, Input */
static const uint8_t s_report_ref_output[2] = {0x01, 0x02}; /* Report ID 1, Output */

static char s_device_id[5] = "0000";
static char s_device_name[20] = "StickS3-Mic-0000";

static atomic_bool s_initialized;
static atomic_bool s_connected;
static atomic_bool s_pairing_open;
static atomic_bool s_hid_subscribed;
static atomic_bool s_boot_hid_subscribed;
static atomic_bool s_battery_subscribed;
static atomic_bool s_audio_subscribed;
static atomic_bool s_status_subscribed;
static atomic_uint_least8_t s_protocol_mode = 1; /* 1 = Report Protocol */
static atomic_uint_least8_t s_battery_level = 100;

static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint8_t s_own_addr_type;
static uint16_t s_hid_input_handle;
static uint16_t s_hid_boot_input_handle;
static uint16_t s_battery_handle;
static uint16_t s_audio_tx_handle;
static uint16_t s_status_tx_handle;

static uint8_t s_last_input_report[8];
static uint8_t s_led_output_state;
static SemaphoreHandle_t s_status_lock;
static char s_status_json[STICK_MIC_MAX_CONTROL_JSON] = "{\"firmware\":\"0.1.0\"}";

static ble_hid_mic_connection_cb_t s_connection_cb;
static ble_hid_mic_pairing_cb_t s_pairing_cb;
static ble_hid_mic_control_cb_t s_control_cb;

static struct ble_npl_callout s_adv_retry_callout;
static struct ble_npl_callout s_pairing_timeout;
static struct ble_npl_callout s_security_callout;
static struct ble_npl_event s_open_pairing_event;
static atomic_bool s_clear_bonds_on_pairing;

typedef enum {
    ITVL_NONE,
    ITVL_FAST,
    ITVL_SLOW,
} itvl_target_t;

static itvl_target_t s_itvl_target;
static bool s_itvl_in_flight;
static bool s_itvl_pending;

void ble_store_config_init(void);
static void start_advertising(void);
static void stop_advertising(void);

static int count_bonded_peers(void)
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    if (ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS) != 0) {
        return 0;
    }
    return count;
}

static void set_pairing_open(bool open)
{
    if (atomic_exchange(&s_pairing_open, open) == open) {
        return;
    }
    if (open) {
        ble_npl_callout_reset(&s_pairing_timeout, pdMS_TO_TICKS(PAIRING_WINDOW_MS));
    } else {
        ble_npl_callout_stop(&s_pairing_timeout);
    }
    ESP_LOGI(TAG, "pairing mode %s", open ? "opened" : "closed");
    if (s_pairing_cb) {
        s_pairing_cb(open);
    }
}

static void adv_retry_cb(struct ble_npl_event *ev)
{
    (void)ev;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE && !ble_gap_adv_active()) {
        start_advertising();
    }
}

static void pairing_timeout_cb(struct ble_npl_event *ev)
{
    (void)ev;
    set_pairing_open(false);
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        stop_advertising();
        ble_npl_callout_reset(&s_adv_retry_callout, 1);
    }
}

static void open_pairing_event_cb(struct ble_npl_event *ev)
{
    (void)ev;
    if (!ble_hs_synced()) {
        return;
    }
    const bool clear = atomic_exchange(&s_clear_bonds_on_pairing, false);
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    if (clear) {
        (void)ble_store_clear();
        ESP_LOGI(TAG, "cleared existing BLE bonds");
    }
    set_pairing_open(true);
    stop_advertising();
    ble_npl_callout_reset(&s_adv_retry_callout, pdMS_TO_TICKS(50));
}

static void security_callout_cb(struct ble_npl_event *ev)
{
    (void)ev;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(s_conn_handle, &desc) == 0 && !desc.sec_state.encrypted) {
        int rc = ble_gap_security_initiate(s_conn_handle);
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "security initiate rc=%d", rc);
        }
    }
}

static int dis_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    const uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    switch (uuid16) {
    case UUID16_CHR_MANUFACTURER: {
        const char *val = "M5Stack / sticks3-mic";
        return os_mbuf_append(ctxt->om, val, strlen(val)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    case UUID16_CHR_MODEL_NUM: {
        const char *val = "StickS3";
        return os_mbuf_append(ctxt->om, val, strlen(val)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    case UUID16_CHR_FW_REV: {
        const char *val = "0.1.0";
        return os_mbuf_append(ctxt->om, val, strlen(val)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    case UUID16_CHR_PNP_ID:
        return os_mbuf_append(ctxt->om, s_pnp_id, sizeof(s_pnp_id)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static int battery_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    const uint8_t level = atomic_load(&s_battery_level);
    return os_mbuf_append(ctxt->om, &level, sizeof(level)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int hid_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    const uintptr_t tag = (uintptr_t)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_DSC) {
        const uint8_t *ref = (tag == 2) ? s_report_ref_output : s_report_ref_input;
        return os_mbuf_append(ctxt->om, ref, 2) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    const uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    switch (uuid16) {
    case UUID16_CHR_HID_INFO:
        return os_mbuf_append(ctxt->om, s_hid_info, sizeof(s_hid_info)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_REPORT_MAP:
        return os_mbuf_append(ctxt->om, s_hid_report_map, sizeof(s_hid_report_map)) == 0
            ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_PROTOCOL_MODE:
        if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            uint8_t mode = atomic_load(&s_protocol_mode);
            return os_mbuf_append(ctxt->om, &mode, 1) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && OS_MBUF_PKTLEN(ctxt->om) >= 1) {
            uint8_t mode = 1;
            if (ble_hs_mbuf_to_flat(ctxt->om, &mode, 1, NULL) == 0) {
                atomic_store(&s_protocol_mode, mode ? 1 : 0);
            }
            return 0;
        }
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    case UUID16_CHR_HID_CTRL_PT:
        return 0;
    case UUID16_CHR_BOOT_KB_IN:
        return os_mbuf_append(ctxt->om, s_last_input_report, sizeof(s_last_input_report)) == 0
            ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_REPORT:
        if (tag == 2) {
            if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
                return os_mbuf_append(ctxt->om, &s_led_output_state, 1) == 0
                    ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
            }
            if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && OS_MBUF_PKTLEN(ctxt->om) >= 1) {
                (void)ble_hs_mbuf_to_flat(ctxt->om, &s_led_output_state, 1, NULL);
                return 0;
            }
            return 0;
        }
        return os_mbuf_append(ctxt->om, s_last_input_report, sizeof(s_last_input_report)) == 0
            ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    default:
        (void)attr_handle;
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static int audio_tx_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    return 0;
}

static int control_rx_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                                struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;
    if (conn_handle != s_conn_handle || ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    const uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0 || len >= STICK_MIC_MAX_CONTROL_JSON) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    char buf[STICK_MIC_MAX_CONTROL_JSON];
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, len, NULL) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    buf[len] = '\0';
    ESP_LOGD(TAG, "control rx: %s", buf);
    if (s_control_cb) {
        s_control_cb(buf);
    }
    return 0;
}

static int status_tx_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return 0;
    }
    xSemaphoreTake(s_status_lock, portMAX_DELAY);
    int rc = os_mbuf_append(ctxt->om, s_status_json, strlen(s_status_json));
    xSemaphoreGive(s_status_lock);
    return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def s_gatt_services[] = {
    /* 1. Device Information Service (0x180A) with PnP ID (required by macOS HOGP) */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID16_SVC_DIS),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_MANUFACTURER),
                .access_cb = dis_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_MODEL_NUM),
                .access_cb = dis_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_FW_REV),
                .access_cb = dis_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_PNP_ID),
                .access_cb = dis_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {0},
        },
    },
    /* 2. Battery Service (0x180F) for native macOS battery display */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID16_SVC_BATTERY),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_BATTERY_LEVEL),
                .access_cb = battery_access_cb,
                .val_handle = &s_battery_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    /* 3. HID Service (0x1812) - Standard BLE Keyboard (HOGP) */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID16_SVC_HID),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_HID_INFO),
                .access_cb = hid_access_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT_MAP),
                .access_cb = hid_access_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_HID_CTRL_PT),
                .access_cb = hid_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_PROTOCOL_MODE),
                .access_cb = hid_access_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_BOOT_KB_IN),
                .access_cb = hid_access_cb,
                .val_handle = &s_hid_boot_input_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = hid_access_cb,
                .arg = (void *)1,
                .val_handle = &s_hid_input_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .access_cb = hid_access_cb,
                        .arg = (void *)1,
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                    },
                    {0},
                },
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = hid_access_cb,
                .arg = (void *)2,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .access_cb = hid_access_cb,
                        .arg = (void *)2,
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                    },
                    {0},
                },
            },
            {0},
        },
    },
    /* 4. Custom StickS3-Mic Audio & Control Service */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_mic_service_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_audio_tx_uuid.u,
                .access_cb = audio_tx_access_cb,
                .val_handle = &s_audio_tx_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_control_rx_uuid.u,
                .access_cb = control_rx_access_cb,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
            },
            {
                .uuid = &s_status_tx_uuid.u,
                .access_cb = status_tx_access_cb,
                .val_handle = &s_status_tx_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    {0},
};

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "connect failed status=%d", event->connect.status);
            start_advertising();
            return 0;
        }
        s_conn_handle = event->connect.conn_handle;
        ESP_LOGI(TAG, "link established handle=%u (awaiting encryption)", s_conn_handle);
        /* Wait briefly for macOS BTLEServer to initiate SMP pairing/encryption before
         * nudging it, and defer DLE/MTU/interval updates until ENC_CHANGE to avoid
         * LL encryption MIC collisions. */
        ble_npl_callout_reset(&s_security_callout, pdMS_TO_TICKS(SECURITY_GRACE_MS));
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE: {
        struct ble_gap_conn_desc desc;
        if (event->enc_change.status == 0 &&
            ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0 &&
            desc.sec_state.encrypted) {
            ESP_LOGI(TAG, "link encrypted bonded=%d", desc.sec_state.bonded);
            ble_npl_callout_stop(&s_security_callout);
            const bool first_ready = !atomic_exchange(&s_connected, true);
            set_pairing_open(false);
            if (first_ready) {
                (void)ble_gap_set_data_len(s_conn_handle, BLE_HCI_SUGG_DEF_DATALEN_TX_OCTETS_MAX,
                                           BLE_HCI_SUGG_DEF_DATALEN_TX_TIME_MAX);
                if (ble_att_mtu(s_conn_handle) == BLE_ATT_MTU_DFLT) {
                    (void)ble_gattc_exchange_mtu(s_conn_handle, NULL, NULL);
                }
                if (s_connection_cb) {
                    s_connection_cb(true);
                }
            }
        } else {
            ESP_LOGW(TAG, "encryption change status=%d", event->enc_change.status);
        }
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected reason=%d", event->disconnect.reason);
        ble_npl_callout_stop(&s_security_callout);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        const bool was_connected = atomic_exchange(&s_connected, false);
        atomic_store(&s_hid_subscribed, false);
        atomic_store(&s_boot_hid_subscribed, false);
        atomic_store(&s_battery_subscribed, false);
        atomic_store(&s_audio_subscribed, false);
        atomic_store(&s_status_subscribed, false);
        memset(s_last_input_report, 0, sizeof(s_last_input_report));
        s_itvl_target = ITVL_NONE;
        s_itvl_in_flight = false;
        s_itvl_pending = false;
        if (was_connected && s_connection_cb) {
            s_connection_cb(false);
        }
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_hid_input_handle) {
            atomic_store(&s_hid_subscribed, event->subscribe.cur_notify);
            ESP_LOGI(TAG, "HID keyboard notify=%d", event->subscribe.cur_notify);
        } else if (event->subscribe.attr_handle == s_hid_boot_input_handle) {
            atomic_store(&s_boot_hid_subscribed, event->subscribe.cur_notify);
        } else if (event->subscribe.attr_handle == s_battery_handle) {
            atomic_store(&s_battery_subscribed, event->subscribe.cur_notify);
        } else if (event->subscribe.attr_handle == s_audio_tx_handle) {
            atomic_store(&s_audio_subscribed, event->subscribe.cur_notify);
            ESP_LOGI(TAG, "audio stream notify=%d", event->subscribe.cur_notify);
        } else if (event->subscribe.attr_handle == s_status_tx_handle) {
            atomic_store(&s_status_subscribed, event->subscribe.cur_notify);
        }
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
            ESP_LOGI(TAG, "conn updated interval=%u latency=%u timeout=%u",
                     desc.conn_itvl, desc.conn_latency, desc.supervision_timeout);
        }
        return 0;
    }

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu=%u", event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void start_advertising(void)
{
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE || ble_gap_adv_active()) {
        return;
    }

    const ble_uuid16_t hid_uuid = BLE_UUID16_INIT(UUID16_SVC_HID);
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.appearance = BLE_APPEARANCE_HID_KEYBOARD;
    fields.appearance_is_present = 1;
    fields.uuids16 = &hid_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.uuids128 = &s_mic_service_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv set fields rc=%d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.name = (const uint8_t *)s_device_name;
    rsp.name_len = strlen(s_device_name);
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv rsp fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    const bool fast_adv = atomic_load(&s_pairing_open) || count_bonded_peers() == 0;
    params.itvl_min = BLE_GAP_ADV_ITVL_MS(fast_adv ? 60 : 180);
    params.itvl_max = BLE_GAP_ADV_ITVL_MS(fast_adv ? 100 : 280);

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv start rc=%d, retrying", rc);
        ble_npl_callout_reset(&s_adv_retry_callout, pdMS_TO_TICKS(ADV_RETRY_DELAY_MS));
        return;
    }
    ESP_LOGI(TAG, "advertising as %s (HID + Mic)", s_device_name);
}

static void stop_advertising(void)
{
    if (ble_gap_adv_active()) {
        (void)ble_gap_adv_stop();
    }
}

static void on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer addr type failed rc=%d", rc);
        return;
    }
    if (count_bonded_peers() == 0) {
        set_pairing_open(true);
    }
    start_advertising();
}

static void on_reset(int reason)
{
    ESP_LOGE(TAG, "BLE host reset reason=%d", reason);
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_hid_mic_init(void)
{
    uint8_t mac[6] = {0};
    ESP_RETURN_ON_ERROR(esp_efuse_mac_get_default(mac), TAG, "read mac");
    snprintf(s_device_id, sizeof(s_device_id), "%02X%02X", mac[4], mac[5]);
    snprintf(s_device_name, sizeof(s_device_name), "StickS3-Mic-%s", s_device_id);

    s_status_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_status_lock != NULL, ESP_ERR_NO_MEM, TAG, "status lock");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs init");

    ESP_RETURN_ON_ERROR(nimble_port_init(), TAG, "nimble init");
    ble_svc_gap_init();
    ble_svc_gatt_init();

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();

    ESP_RETURN_ON_FALSE(ble_svc_gap_device_name_set(s_device_name) == 0, ESP_FAIL, TAG, "set name");
    ESP_RETURN_ON_FALSE(ble_svc_gap_device_appearance_set(BLE_APPEARANCE_HID_KEYBOARD) == 0,
                        ESP_FAIL, TAG, "set appearance");
    ESP_RETURN_ON_FALSE(ble_gatts_count_cfg(s_gatt_services) == 0, ESP_FAIL, TAG, "count gatt");
    ESP_RETURN_ON_FALSE(ble_gatts_add_svcs(s_gatt_services) == 0, ESP_FAIL, TAG, "add gatt");

    ble_npl_callout_init(&s_adv_retry_callout, nimble_port_get_dflt_eventq(), adv_retry_cb, NULL);
    ble_npl_callout_init(&s_pairing_timeout, nimble_port_get_dflt_eventq(), pairing_timeout_cb, NULL);
    ble_npl_callout_init(&s_security_callout, nimble_port_get_dflt_eventq(), security_callout_cb, NULL);
    ble_npl_event_init(&s_open_pairing_event, open_pairing_event_cb, NULL);

    nimble_port_freertos_init(nimble_host_task);
    atomic_store(&s_initialized, true);
    ESP_LOGI(TAG, "BLE HID + Mic ready as %s", s_device_name);
    return ESP_OK;
}

const char *ble_hid_mic_device_name(void) { return s_device_name; }
const char *ble_hid_mic_device_id(void) { return s_device_id; }

void ble_hid_mic_set_connection_callback(ble_hid_mic_connection_cb_t cb) { s_connection_cb = cb; }
void ble_hid_mic_set_pairing_callback(ble_hid_mic_pairing_cb_t cb) { s_pairing_cb = cb; }
void ble_hid_mic_set_control_callback(ble_hid_mic_control_cb_t cb) { s_control_cb = cb; }

bool ble_hid_mic_is_connected(void) { return atomic_load(&s_connected); }
bool ble_hid_mic_is_hid_ready(void)
{
    return atomic_load(&s_connected) &&
           (atomic_load(&s_hid_subscribed) || atomic_load(&s_boot_hid_subscribed));
}
bool ble_hid_mic_is_audio_subscribed(void)
{
    return atomic_load(&s_connected) && atomic_load(&s_audio_subscribed);
}
bool ble_hid_mic_is_pairing_open(void) { return atomic_load(&s_pairing_open); }

void ble_hid_mic_open_pairing(bool clear_bonds)
{
    if (!atomic_load(&s_initialized)) {
        return;
    }
    atomic_store(&s_clear_bonds_on_pairing, clear_bonds);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_open_pairing_event);
}

void ble_hid_mic_set_battery(uint8_t percent)
{
    if (percent > 100) percent = 100;
    const uint8_t prev = atomic_exchange(&s_battery_level, percent);
    if (prev != percent && atomic_load(&s_connected) && atomic_load(&s_battery_subscribed) &&
        s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(&percent, 1);
        if (om) {
            (void)ble_gatts_notify_custom(s_conn_handle, s_battery_handle, om);
        }
    }
}

void ble_hid_mic_set_status_json(const char *json)
{
    if (!json || !s_status_lock) {
        return;
    }
    xSemaphoreTake(s_status_lock, portMAX_DELAY);
    strlcpy(s_status_json, json, sizeof(s_status_json));
    const size_t len = strlen(s_status_json);
    xSemaphoreGive(s_status_lock);

    if (atomic_load(&s_connected) && atomic_load(&s_status_subscribed) &&
        s_conn_handle != BLE_HS_CONN_HANDLE_NONE && len > 0) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(s_status_json, len);
        if (om) {
            (void)ble_gatts_notify_custom(s_conn_handle, s_status_tx_handle, om);
        }
    }
}

esp_err_t ble_hid_mic_send_key_report(uint8_t modifiers, uint8_t keycode)
{
    if (!atomic_load(&s_connected) || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool boot_mode = atomic_load(&s_protocol_mode) == 0;
    const uint16_t handle = (boot_mode && atomic_load(&s_boot_hid_subscribed))
        ? s_hid_boot_input_handle
        : s_hid_input_handle;
    if (handle == 0 || (!atomic_load(&s_hid_subscribed) && !atomic_load(&s_boot_hid_subscribed))) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t report[8] = {modifiers, 0x00, keycode, 0, 0, 0, 0, 0};
    memcpy(s_last_input_report, report, sizeof(report));

    for (int attempt = 0; attempt < 5; ++attempt) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(report, sizeof(report));
        if (!om) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        int rc = ble_gatts_notify_custom(s_conn_handle, handle, om);
        if (rc == 0) {
            return ESP_OK;
        }
        if (rc != BLE_HS_ENOMEM) {
            ESP_LOGW(TAG, "HID notify failed rc=%d", rc);
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t ble_hid_mic_send_key_release(void)
{
    return ble_hid_mic_send_key_report(0, 0);
}

esp_err_t ble_hid_mic_send_key_tap(uint8_t modifiers, uint8_t keycode, uint32_t hold_ms)
{
    if (modifiers == 0 && keycode == 0) {
        return ESP_OK;
    }
    esp_err_t err = ble_hid_mic_send_key_report(modifiers, keycode);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(hold_ms > 0 ? hold_ms : 25));
    return ble_hid_mic_send_key_release();
}

esp_err_t ble_hid_mic_send_audio(uint16_t session_id, uint32_t seq, uint8_t flags,
                                 const uint8_t *payload, size_t len)
{
    if (!ble_hid_mic_is_audio_subscribed() || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len > UINT16_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    const uint8_t header[12] = {
        1,
        flags,
        (uint8_t)(session_id & 0xff),
        (uint8_t)(session_id >> 8),
        (uint8_t)(seq & 0xff),
        (uint8_t)((seq >> 8) & 0xff),
        (uint8_t)((seq >> 16) & 0xff),
        (uint8_t)((seq >> 24) & 0xff),
        (uint8_t)(len & 0xff),
        (uint8_t)(len >> 8),
        0,
        0,
    };
    struct os_mbuf *om = ble_hs_mbuf_from_flat(header, sizeof(header));
    if (!om) {
        return ESP_ERR_NO_MEM;
    }
    if (len > 0 && payload && os_mbuf_append(om, payload, len) != 0) {
        os_mbuf_free_chain(om);
        return ESP_FAIL;
    }
    int rc = ble_gatts_notify_custom(s_conn_handle, s_audio_tx_handle, om);
    if (rc != 0) {
        return rc == BLE_HS_ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    return ESP_OK;
}

static void conn_params_cb(uint16_t conn_handle, int status, void *arg)
{
    (void)arg;
    if (conn_handle != s_conn_handle) {
        return;
    }
    s_itvl_in_flight = false;
    ESP_LOGD(TAG, "conn params status=%d", status);
    if (s_itvl_pending) {
        s_itvl_pending = false;
        itvl_target_t pending = s_itvl_target;
        s_itvl_target = ITVL_NONE;
        if (pending == ITVL_FAST) {
            (void)ble_hid_mic_request_fast_interval();
        } else if (pending == ITVL_SLOW) {
            (void)ble_hid_mic_request_slow_interval();
        }
    }
}

static esp_err_t request_interval(itvl_target_t target, struct ble_l2cap_sig_update_params *params)
{
    if (!atomic_load(&s_connected) || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_itvl_target == target) {
        return ESP_OK;
    }
    s_itvl_target = target;
    if (s_itvl_in_flight) {
        s_itvl_pending = true;
        return ESP_OK;
    }
    int rc = ble_l2cap_sig_update(s_conn_handle, params, conn_params_cb, NULL);
    if (rc != 0) {
        s_itvl_target = ITVL_NONE;
        return ESP_FAIL;
    }
    s_itvl_in_flight = true;
    return ESP_OK;
}

esp_err_t ble_hid_mic_request_fast_interval(void)
{
    struct ble_gap_conn_desc desc;
    if (atomic_load(&s_connected) && s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_find(s_conn_handle, &desc) == 0 &&
        desc.conn_itvl <= 24 && desc.conn_latency == 0) {
        s_itvl_target = ITVL_FAST;
        return ESP_OK;
    }
    struct ble_l2cap_sig_update_params params = {
        .itvl_min = 12,
        .itvl_max = 24,
        .slave_latency = 0,
        .timeout_multiplier = 400,
    };
    /* Force re-negotiation if the host hasn't applied fast params yet. */
    if (s_itvl_target == ITVL_FAST) {
        s_itvl_target = ITVL_NONE;
    }
    return request_interval(ITVL_FAST, &params);
}

esp_err_t ble_hid_mic_request_slow_interval(void)
{
    struct ble_l2cap_sig_update_params params = {
        .itvl_min = 12,
        .itvl_max = 24,
        .slave_latency = 15,
        .timeout_multiplier = 600,
    };
    return request_interval(ITVL_SLOW, &params);
}
