#include "ui_status.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/lock.h>
#include <sys/param.h>

#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "stick_s3_board.h"

static const char *TAG = "ui_status";

#define LCD_WIDTH 135
#define LCD_HEIGHT 240
#define LCD_GAP_X 52
#define LCD_GAP_Y 40
#define LCD_PIXEL_CLOCK_HZ (20 * 1000 * 1000)
#define LCD_BACKLIGHT_PWM_HZ 5000
#define LCD_BACKLIGHT_DEFAULT 128

#define LVGL_DRAW_BUF_LINES 24
#define LVGL_TICK_PERIOD_MS 10
#define LVGL_TASK_MAX_DELAY_MS 500
#define LVGL_TASK_MIN_DELAY_MS (1000 / CONFIG_FREERTOS_HZ)
#define LVGL_TASK_STACK_SIZE (4 * 1024)
#define LVGL_TASK_PRIORITY 2

#define LCD_BACKLIGHT_LEDC_MODE LEDC_LOW_SPEED_MODE
#define LCD_BACKLIGHT_LEDC_TIMER LEDC_TIMER_0
#define LCD_BACKLIGHT_LEDC_CHANNEL LEDC_CHANNEL_0

static _lock_t s_lvgl_lock;
static bool s_ready;
static bool s_screen_off;
static bool s_backlight_paused;
static esp_timer_handle_t s_lvgl_tick_timer;
static TaskHandle_t s_lvgl_task;
static lv_display_t *s_display;
static lv_obj_t *s_screen;
static lv_obj_t *s_top_label;
static lv_obj_t *s_ble_dot;
static lv_obj_t *s_badge;
static lv_obj_t *s_badge_label;
static lv_obj_t *s_title_label;
static lv_obj_t *s_hint_label;
static lv_obj_t *s_battery_shell;
static lv_obj_t *s_battery_fill;
static lv_obj_t *s_battery_tip;
static lv_obj_t *s_battery_label;

static ui_state_t s_state = UI_STATE_BOOT;
static char s_device_name[24] = "StickS3-Mic";
static char s_title[32] = "Booting";
static char s_hint[64] = "Starting up";

static void wake_lvgl_task_if_active(void)
{
    if (s_lvgl_task && !s_screen_off) {
        xTaskNotifyGive(s_lvgl_task);
    }
}

static bool notify_lvgl_flush_ready(esp_lcd_panel_io_handle_t panel_io,
                                    esp_lcd_panel_io_event_data_t *edata,
                                    void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    lv_display_flush_ready((lv_display_t *)user_ctx);
    return false;
}

static void lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel = lv_display_get_user_data(display);
    const int x1 = area->x1;
    const int x2 = area->x2;
    const int y1 = area->y1;
    const int y2 = area->y2;

    lv_draw_sw_rgb565_swap(px_map, (x2 - x1 + 1) * (y2 - y1 + 1));
    esp_lcd_panel_draw_bitmap(panel, x1, y1, x2 + 1, y2 + 1, px_map);
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

static void lvgl_task(void *arg)
{
    (void)arg;
    while (true) {
        _lock_acquire(&s_lvgl_lock);
        if (s_screen_off) {
            _lock_release(&s_lvgl_lock);
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        uint32_t delay_ms = lv_timer_handler();
        _lock_release(&s_lvgl_lock);

        delay_ms = MAX(delay_ms, LVGL_TASK_MIN_DELAY_MS);
        delay_ms = MIN(delay_ms, LVGL_TASK_MAX_DELAY_MS);
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(delay_ms));
    }
}

static void render_locked(void)
{
    if (!s_ready) {
        return;
    }

    const bool dark = (s_state == UI_STATE_RESTING || s_state == UI_STATE_BOOT);
    lv_color_t bg = dark ? lv_color_hex(0x111827) : lv_color_hex(0x0f172a);
    lv_color_t accent = lv_color_hex(0x38bdf8);
    const char *glyph = "MIC";

    switch (s_state) {
    case UI_STATE_BOOT:
        accent = lv_color_hex(0x94a3b8);
        glyph = "BOOT";
        break;
    case UI_STATE_PAIRING:
        accent = lv_color_hex(0x60a5fa);
        glyph = "PAIR";
        break;
    case UI_STATE_DISCONNECTED:
        accent = lv_color_hex(0xf59e0b);
        glyph = "WAIT";
        break;
    case UI_STATE_READY:
        accent = lv_color_hex(0x34d399);
        glyph = "HID";
        break;
    case UI_STATE_RECORDING:
        bg = lv_color_hex(0x2b1215);
        accent = lv_color_hex(0xf87171);
        glyph = "REC";
        break;
    case UI_STATE_RESTING:
        accent = lv_color_hex(0x64748b);
        glyph = "IDLE";
        break;
    }

    lv_obj_set_style_bg_color(s_screen, bg, 0);
    lv_obj_set_style_bg_color(s_ble_dot, accent, 0);
    lv_obj_set_style_border_color(s_badge, accent, 0);
    lv_obj_set_style_text_color(s_badge_label, accent, 0);
    lv_label_set_text(s_badge_label, glyph);
    lv_label_set_text(s_title_label, s_title);
    lv_label_set_text(s_hint_label, s_hint);
    lv_label_set_text(s_top_label, s_device_name);
}

static void create_ui_locked(void)
{
    s_screen = lv_display_get_screen_active(s_display);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_text_color(s_screen, lv_color_hex(0xf8fafc), 0);
    lv_obj_set_style_pad_all(s_screen, 8, 0);

    s_ble_dot = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_ble_dot);
    lv_obj_set_size(s_ble_dot, 8, 8);
    lv_obj_set_style_radius(s_ble_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ble_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ble_dot, lv_color_hex(0x60a5fa), 0);
    lv_obj_align(s_ble_dot, LV_ALIGN_TOP_LEFT, 0, 6);

    s_top_label = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_top_label, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(s_top_label, lv_color_hex(0x94a3b8), 0);
    lv_label_set_long_mode(s_top_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(s_top_label, 66);
    lv_obj_align(s_top_label, LV_ALIGN_TOP_LEFT, 12, 4);

    s_battery_shell = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_battery_shell);
    lv_obj_set_size(s_battery_shell, 20, 10);
    lv_obj_set_style_radius(s_battery_shell, 3, 0);
    lv_obj_set_style_border_width(s_battery_shell, 1, 0);
    lv_obj_set_style_border_color(s_battery_shell, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_style_bg_opa(s_battery_shell, LV_OPA_TRANSP, 0);
    lv_obj_align(s_battery_shell, LV_ALIGN_TOP_RIGHT, -30, 4);

    s_battery_fill = lv_obj_create(s_battery_shell);
    lv_obj_remove_style_all(s_battery_fill);
    lv_obj_set_size(s_battery_fill, 12, 6);
    lv_obj_set_style_radius(s_battery_fill, 2, 0);
    lv_obj_set_style_bg_opa(s_battery_fill, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_battery_fill, lv_color_hex(0x34d399), 0);
    lv_obj_align(s_battery_fill, LV_ALIGN_LEFT_MID, 2, 0);

    s_battery_tip = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_battery_tip);
    lv_obj_set_size(s_battery_tip, 2, 5);
    lv_obj_set_style_radius(s_battery_tip, 1, 0);
    lv_obj_set_style_bg_opa(s_battery_tip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_battery_tip, lv_color_hex(0x94a3b8), 0);
    lv_obj_align_to(s_battery_tip, s_battery_shell, LV_ALIGN_OUT_RIGHT_MID, 1, 0);

    s_battery_label = lv_label_create(s_screen);
    lv_label_set_text(s_battery_label, "--%");
    lv_obj_set_style_text_font(s_battery_label, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(s_battery_label, lv_color_hex(0x94a3b8), 0);
    lv_obj_set_width(s_battery_label, 28);
    lv_obj_set_style_text_align(s_battery_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(s_battery_label, LV_ALIGN_TOP_RIGHT, 0, 4);

    s_badge = lv_obj_create(s_screen);
    lv_obj_remove_style_all(s_badge);
    lv_obj_set_size(s_badge, 84, 84);
    lv_obj_set_style_radius(s_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_badge, 3, 0);
    lv_obj_set_style_border_color(s_badge, lv_color_hex(0x38bdf8), 0);
    lv_obj_set_style_bg_opa(s_badge, LV_OPA_TRANSP, 0);
    lv_obj_align(s_badge, LV_ALIGN_TOP_MID, 0, 52);

    s_badge_label = lv_label_create(s_badge);
    lv_obj_set_style_text_font(s_badge_label, &lv_font_montserrat_20, 0);
    lv_obj_center(s_badge_label);

    s_title_label = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_title_label, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_title_label, lv_color_hex(0xf8fafc), 0);
    lv_obj_set_width(s_title_label, LCD_WIDTH - 16);
    lv_obj_set_style_text_align(s_title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_title_label, LV_ALIGN_TOP_MID, 0, 156);

    s_hint_label = lv_label_create(s_screen);
    lv_obj_set_style_text_font(s_hint_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_hint_label, lv_color_hex(0x94a3b8), 0);
    lv_label_set_long_mode(s_hint_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_hint_label, LCD_WIDTH - 16);
    lv_obj_set_style_text_align(s_hint_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_hint_label, LV_ALIGN_BOTTOM_MID, 0, -14);

    s_ready = true;
    render_locked();
}

esp_err_t ui_status_init(void)
{
    const ledc_timer_config_t backlight_timer = {
        .speed_mode = LCD_BACKLIGHT_LEDC_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LCD_BACKLIGHT_LEDC_TIMER,
        .freq_hz = LCD_BACKLIGHT_PWM_HZ,
        .clk_cfg = LEDC_USE_RC_FAST_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&backlight_timer), TAG, "configure backlight timer");

    const ledc_channel_config_t backlight_channel = {
        .gpio_num = STICK_S3_PIN_LCD_BL,
        .speed_mode = LCD_BACKLIGHT_LEDC_MODE,
        .channel = LCD_BACKLIGHT_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LCD_BACKLIGHT_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_KEEP_ALIVE,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&backlight_channel), TAG, "configure backlight channel");

    spi_bus_config_t bus_config = {
        .sclk_io_num = STICK_S3_PIN_LCD_SCK,
        .mosi_io_num = STICK_S3_PIN_LCD_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * LVGL_DRAW_BUF_LINES * sizeof(lv_color16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_CH_AUTO),
                        TAG, "init lcd spi bus");

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = STICK_S3_PIN_LCD_DC,
        .cs_gpio_num = STICK_S3_PIN_LCD_CS,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config, &io),
                        TAG, "create lcd panel io");

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = STICK_S3_PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &panel_config, &panel), TAG, "create st7789");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "reset panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "init panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), TAG, "invert panel colors");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(panel, LCD_GAP_X, LCD_GAP_Y), TAG, "set panel gap");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "display on");

    lv_init();
    s_display = lv_display_create(LCD_WIDTH, LCD_HEIGHT);
    ESP_RETURN_ON_FALSE(s_display != NULL, ESP_ERR_NO_MEM, TAG, "create lvgl display");

    const size_t draw_buf_size = LCD_WIDTH * LVGL_DRAW_BUF_LINES * sizeof(lv_color16_t);
    void *buf1 = spi_bus_dma_memory_alloc(SPI2_HOST, draw_buf_size, 0);
    void *buf2 = spi_bus_dma_memory_alloc(SPI2_HOST, draw_buf_size, 0);
    ESP_RETURN_ON_FALSE(buf1 && buf2, ESP_ERR_NO_MEM, TAG, "alloc lvgl buffers");

    lv_display_set_buffers(s_display, buf1, buf2, draw_buf_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_user_data(s_display, panel);
    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_display, lvgl_flush_cb);

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = notify_lvgl_flush_ready,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_register_event_callbacks(io, &cbs, s_display),
                        TAG, "register lcd callbacks");

    const esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .name = "lvgl_tick",
        .skip_unhandled_events = true,
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&tick_args, &s_lvgl_tick_timer), TAG, "create lvgl tick");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_lvgl_tick_timer, LVGL_TICK_PERIOD_MS * 1000),
                        TAG, "start lvgl tick");

    _lock_acquire(&s_lvgl_lock);
    create_ui_locked();
    _lock_release(&s_lvgl_lock);

    BaseType_t ok = xTaskCreate(lvgl_task, "lvgl", LVGL_TASK_STACK_SIZE,
                                NULL, LVGL_TASK_PRIORITY, &s_lvgl_task);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create lvgl task");

    ESP_RETURN_ON_ERROR(ui_status_set_brightness(LCD_BACKLIGHT_DEFAULT), TAG, "set backlight");
    return ESP_OK;
}

esp_err_t ui_status_set_brightness(uint8_t brightness)
{
    if (brightness == 0) {
        ESP_RETURN_ON_ERROR(ledc_stop(LCD_BACKLIGHT_LEDC_MODE, LCD_BACKLIGHT_LEDC_CHANNEL, 0),
                            TAG, "stop backlight");
        if (!s_backlight_paused) {
            if (ledc_timer_pause(LCD_BACKLIGHT_LEDC_MODE, LCD_BACKLIGHT_LEDC_TIMER) == ESP_OK) {
                s_backlight_paused = true;
            }
        }
        return ESP_OK;
    }
    if (s_backlight_paused) {
        ESP_RETURN_ON_ERROR(ledc_timer_resume(LCD_BACKLIGHT_LEDC_MODE, LCD_BACKLIGHT_LEDC_TIMER),
                            TAG, "resume backlight timer");
        s_backlight_paused = false;
    }
    ESP_RETURN_ON_ERROR(ledc_set_duty(LCD_BACKLIGHT_LEDC_MODE, LCD_BACKLIGHT_LEDC_CHANNEL, brightness),
                        TAG, "set backlight duty");
    return ledc_update_duty(LCD_BACKLIGHT_LEDC_MODE, LCD_BACKLIGHT_LEDC_CHANNEL);
}

esp_err_t ui_status_set_screen_off(bool off)
{
    if (off) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(ui_status_set_brightness(0));
        _lock_acquire(&s_lvgl_lock);
        if (!s_screen_off) {
            s_screen_off = true;
            if (s_lvgl_tick_timer) {
                esp_err_t err = esp_timer_stop(s_lvgl_tick_timer);
                if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                    ESP_LOGW(TAG, "stop lvgl tick failed: %s", esp_err_to_name(err));
                }
            }
            if (s_display) {
                esp_lcd_panel_handle_t panel = lv_display_get_user_data(s_display);
                if (panel) {
                    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_lcd_panel_disp_on_off(panel, false));
                    esp_err_t err = esp_lcd_panel_disp_sleep(panel, true);
                    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
                        ESP_LOGW(TAG, "panel sleep enter failed: %s", esp_err_to_name(err));
                    }
                }
            }
        }
        _lock_release(&s_lvgl_lock);
        if (s_lvgl_task) {
            xTaskNotifyGive(s_lvgl_task);
        }
        return ESP_OK;
    }

    _lock_acquire(&s_lvgl_lock);
    if (s_screen_off) {
        if (s_display) {
            esp_lcd_panel_handle_t panel = lv_display_get_user_data(s_display);
            if (panel) {
                esp_err_t err = esp_lcd_panel_disp_sleep(panel, false);
                if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
                    ESP_LOGW(TAG, "panel sleep exit failed: %s", esp_err_to_name(err));
                }
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_lcd_panel_disp_on_off(panel, true));
            }
        }
        if (s_lvgl_tick_timer) {
            esp_err_t err = esp_timer_start_periodic(s_lvgl_tick_timer, LVGL_TICK_PERIOD_MS * 1000);
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "restart lvgl tick failed: %s", esp_err_to_name(err));
            }
        }
        s_screen_off = false;
        if (s_ready && s_screen) {
            render_locked();
            lv_obj_invalidate(s_screen);
        }
    }
    _lock_release(&s_lvgl_lock);
    if (s_lvgl_task) {
        xTaskNotifyGive(s_lvgl_task);
    }
    return ESP_OK;
}

void ui_status_prepare_deep_sleep(void)
{
    (void)ui_status_set_screen_off(true);
}

void ui_status_set_device_name(const char *name)
{
    _lock_acquire(&s_lvgl_lock);
    strlcpy(s_device_name, (name && name[0]) ? name : "StickS3-Mic", sizeof(s_device_name));
    render_locked();
    _lock_release(&s_lvgl_lock);
    wake_lvgl_task_if_active();
}

void ui_status_set_state(ui_state_t state, const char *title, const char *hint)
{
    _lock_acquire(&s_lvgl_lock);
    s_state = state;
    strlcpy(s_title, title ? title : "", sizeof(s_title));
    strlcpy(s_hint, hint ? hint : "", sizeof(s_hint));
    render_locked();
    _lock_release(&s_lvgl_lock);
    wake_lvgl_task_if_active();
}

void ui_status_set_battery(int percent, bool charging, bool usb_powered)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    _lock_acquire(&s_lvgl_lock);
    if (s_ready) {
        const int fill_w = MAX(2, (percent * 14) / 100);
        lv_obj_set_width(s_battery_fill, fill_w);
        lv_obj_set_style_bg_color(s_battery_fill,
                                  percent <= 20 ? lv_color_hex(0xf87171) :
                                  (charging || usb_powered) ? lv_color_hex(0x38bdf8) :
                                  lv_color_hex(0x34d399),
                                  0);
        lv_label_set_text_fmt(s_battery_label, "%d%%", percent);
    }
    _lock_release(&s_lvgl_lock);
    wake_lvgl_task_if_active();
}
