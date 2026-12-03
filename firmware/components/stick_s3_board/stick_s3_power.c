#include "stick_s3_board.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "stick_s3_power";

#define BMI270_I2C_ADDR 0x68
#define BMI270_REG_PWR_CONF 0x7c
#define BMI270_REG_PWR_CTRL 0x7d
#define BMI270_ADV_POWER_SAVE 0x03

static stick_s3_power_event_cb_t s_power_event_cb;

void stick_s3_put_imu_in_suspend(void)
{
    i2c_master_bus_handle_t bus = stick_s3_board_i2c_bus();
    if (!bus) {
        return;
    }
    if (i2c_master_probe(bus, BMI270_I2C_ADDR, 20) != ESP_OK) {
        return;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BMI270_I2C_ADDR,
        .scl_speed_hz = 100000,
    };
    i2c_master_dev_handle_t dev = NULL;
    if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) != ESP_OK) {
        return;
    }
    const uint8_t pwr_off[] = {BMI270_REG_PWR_CTRL, 0x00};
    const uint8_t pwr_save[] = {BMI270_REG_PWR_CONF, BMI270_ADV_POWER_SAVE};
    (void)i2c_master_transmit(dev, pwr_off, sizeof(pwr_off), 20);
    esp_rom_delay_us(450);
    (void)i2c_master_transmit(dev, pwr_save, sizeof(pwr_save), 20);
    esp_rom_delay_us(450);
    (void)i2c_master_bus_rm_device(dev);
    ESP_LOGI(TAG, "BMI270 placed in suspend mode");
}

static void IRAM_ATTR pmic_irq_isr(void *arg)
{
    (void)arg;
    gpio_intr_disable(STICK_S3_PIN_PMIC_IRQ);
    if (s_power_event_cb) {
        s_power_event_cb();
    }
}

esp_err_t stick_s3_power_events_init(stick_s3_power_event_cb_t callback)
{
    s_power_event_cb = callback;

    gpio_config_t irq_config = {
        .pin_bit_mask = 1ULL << STICK_S3_PIN_PMIC_IRQ,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&irq_config), TAG, "config pmic irq");
    ESP_RETURN_ON_ERROR(gpio_wakeup_enable(STICK_S3_PIN_PMIC_IRQ, GPIO_INTR_LOW_LEVEL),
                        TAG, "enable pmic irq wakeup");
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(STICK_S3_PIN_PMIC_IRQ, pmic_irq_isr, NULL),
                        TAG, "add pmic irq handler");
    ESP_RETURN_ON_ERROR(gpio_set_intr_type(STICK_S3_PIN_PMIC_IRQ, GPIO_INTR_LOW_LEVEL),
                        TAG, "set pmic irq type");
    return gpio_intr_enable(STICK_S3_PIN_PMIC_IRQ);
}

void stick_s3_power_events_rearm(void)
{
    uint8_t sys_status = 0;
    esp_err_t err = stick_s3_board_clear_power_irqs(&sys_status);
    if (err == ESP_OK && sys_status) {
        ESP_LOGI(TAG, "PMIC sys irq=0x%02x", sys_status);
    }
    gpio_intr_enable(STICK_S3_PIN_PMIC_IRQ);
}

esp_err_t stick_s3_arm_deep_sleep(void)
{
    const gpio_num_t wake_gpio = STICK_S3_PIN_BUTTON_FRONT;
    if (!esp_sleep_is_valid_wakeup_gpio(wake_gpio)) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    stick_s3_board_prepare_deep_sleep();
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    (void)rtc_gpio_pulldown_dis(wake_gpio);
    (void)rtc_gpio_pullup_en(wake_gpio);

    ESP_RETURN_ON_ERROR(
        esp_sleep_enable_ext1_wakeup_io(1ULL << wake_gpio, ESP_EXT1_WAKEUP_ANY_LOW),
        TAG, "enable deep sleep wake");

    int wait_ms = 0;
    while (gpio_get_level(wake_gpio) == 0 && wait_ms < 200) {
        vTaskDelay(pdMS_TO_TICKS(10));
        wait_ms += 10;
    }
    if (gpio_get_level(wake_gpio) == 0) {
        ESP_LOGW(TAG, "front button still low after %d ms, abort deep sleep", wait_ms);
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "deep sleep armed, wake on front button GPIO%d", wake_gpio);
    return ESP_OK;
}
