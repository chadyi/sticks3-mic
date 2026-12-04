#include "audio_pipeline.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "opus.h"

#include "audio_input.h"
#include "ble_hid_mic.h"

static const char *TAG = "audio_pipeline";

#define AUDIO_SAMPLE_RATE AUDIO_INPUT_SAMPLE_RATE
#define AUDIO_CHANNELS 1
#define AUDIO_FRAME_MS 60
#define AUDIO_FRAME_SAMPLES ((AUDIO_SAMPLE_RATE * AUDIO_FRAME_MS) / 1000)
#define AUDIO_WARMUP_FRAMES 3
#define AUDIO_FADE_IN_SAMPLES ((AUDIO_SAMPLE_RATE * 15) / 1000)
#define OPUS_BITRATE 20000
#define OPUS_MAX_PACKET_SIZE 220
#define OPUS_COMPLEXITY CONFIG_VOICE_STICK_OPUS_COMPLEXITY

#define TX_QUEUE_DEPTH 50
#define TX_RETRY_DELAY_MS 20
#define TX_MAX_RETRIES 30
#define TX_DRAIN_TIMEOUT_MS 500
#define TASK_EXIT_WAIT_MS 800

#define AUDIO_TASK_STACK 32768
#define AUDIO_TASK_CORE (portNUM_PROCESSORS - 1)

typedef struct {
    uint16_t session_id;
    uint32_t seq;
    uint8_t flags;
    uint16_t len;
    uint8_t data[OPUS_MAX_PACKET_SIZE];
} audio_packet_t;

static atomic_bool s_running;
static bool s_initialized;
static uint16_t s_session_id;
static atomic_uint_least32_t s_seq;
static TaskHandle_t s_audio_task;
static TaskHandle_t s_tx_task;
static QueueHandle_t s_tx_queue;
static OpusEncoder *s_opus_encoder;

static esp_err_t wait_for_tasks_to_exit(TickType_t timeout_ticks)
{
    TickType_t deadline = xTaskGetTickCount() + timeout_ticks;
    while (s_audio_task != NULL || s_tx_task != NULL) {
        if (xTaskGetTickCount() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

static esp_err_t init_opus(void)
{
    int error = OPUS_OK;
    s_opus_encoder = opus_encoder_create(AUDIO_SAMPLE_RATE, AUDIO_CHANNELS,
                                         OPUS_APPLICATION_VOIP, &error);
    ESP_RETURN_ON_FALSE(s_opus_encoder != NULL && error == OPUS_OK,
                        ESP_FAIL, TAG, "create opus encoder error=%d", error);
    opus_encoder_ctl(s_opus_encoder, OPUS_SET_VBR(0));
    opus_encoder_ctl(s_opus_encoder, OPUS_SET_BITRATE(OPUS_BITRATE));
    opus_encoder_ctl(s_opus_encoder, OPUS_SET_DTX(0));
    opus_encoder_ctl(s_opus_encoder, OPUS_SET_COMPLEXITY(OPUS_COMPLEXITY));
    opus_encoder_ctl(s_opus_encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    return ESP_OK;
}

static void deinit_session_resources(void)
{
    if (s_opus_encoder) {
        opus_encoder_destroy(s_opus_encoder);
        s_opus_encoder = NULL;
    }
    audio_input_close();
}

static void enqueue_packet(const audio_packet_t *pkt, uint32_t *dropped)
{
    if (xQueueSend(s_tx_queue, pkt, 0) == pdTRUE) {
        return;
    }
    audio_packet_t discard;
    (void)xQueueReceive(s_tx_queue, &discard, 0);
    (void)xQueueSend(s_tx_queue, pkt, 0);
    if (dropped) {
        (*dropped)++;
    }
}

static void apply_dc_block(int16_t *samples, size_t count, int32_t *x_prev, int32_t *y_prev)
{
    int32_t xp = *x_prev;
    int32_t yp = *y_prev;
    for (size_t i = 0; i < count; ++i) {
        const int32_t x = samples[i];
        int32_t y = x - xp + ((yp * 255) >> 8);
        xp = x;
        yp = y;
        if (y > 32767) y = 32767;
        else if (y < -32768) y = -32768;
        samples[i] = (int16_t)y;
    }
    *x_prev = xp;
    *y_prev = yp;
}

static void audio_task(void *arg)
{
    (void)arg;
    int16_t mono[AUDIO_FRAME_SAMPLES];
    uint8_t opus_buf[OPUS_MAX_PACKET_SIZE];
    uint32_t enqueued = 0;
    uint32_t dropped = 0;
    int32_t dc_x_prev = 0;
    int32_t dc_y_prev = 0;

    /* Discard initial ES8311 ADC power-on DC transient while priming the DC blocker. */
    for (int w = 0; w < AUDIO_WARMUP_FRAMES && atomic_load(&s_running); ++w) {
        if (audio_input_read(mono, AUDIO_FRAME_SAMPLES) == ESP_OK) {
            apply_dc_block(mono, AUDIO_FRAME_SAMPLES, &dc_x_prev, &dc_y_prev);
        }
    }

    while (atomic_load(&s_running)) {
        esp_err_t err = audio_input_read(mono, AUDIO_FRAME_SAMPLES);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "audio read failed: %s", esp_err_to_name(err));
            continue;
        }
        if (!atomic_load(&s_running)) {
            break;
        }
        apply_dc_block(mono, AUDIO_FRAME_SAMPLES, &dc_x_prev, &dc_y_prev);
        if (enqueued == 0) {
            const size_t ramp = AUDIO_FADE_IN_SAMPLES < AUDIO_FRAME_SAMPLES
                ? AUDIO_FADE_IN_SAMPLES : AUDIO_FRAME_SAMPLES;
            for (size_t i = 0; i < ramp; ++i) {
                mono[i] = (int16_t)(((int32_t)mono[i] * (int32_t)i) / (int32_t)ramp);
            }
        }
        opus_int32 encoded = opus_encode(s_opus_encoder, mono, AUDIO_FRAME_SAMPLES,
                                         opus_buf, sizeof(opus_buf));
        if (encoded < 0) {
            ESP_LOGE(TAG, "opus encode failed: %d", (int)encoded);
            continue;
        }
        audio_packet_t pkt = {
            .session_id = s_session_id,
            .seq = atomic_fetch_add(&s_seq, 1),
            .flags = STICK_MIC_AUDIO_FLAG_DATA,
            .len = (uint16_t)encoded,
        };
        memcpy(pkt.data, opus_buf, encoded);
        enqueue_packet(&pkt, &dropped);
        enqueued++;
    }

    audio_packet_t end_pkt = {
        .session_id = s_session_id,
        .seq = atomic_fetch_add(&s_seq, 1),
        .flags = STICK_MIC_AUDIO_FLAG_END,
        .len = 0,
    };
    enqueue_packet(&end_pkt, NULL);
    ESP_LOGI(TAG, "audio capture done frames=%" PRIu32 " drops=%" PRIu32, enqueued, dropped);
    s_audio_task = NULL;
    vTaskDelete(NULL);
}

static bool send_packet_with_retry(const audio_packet_t *pkt, TickType_t deadline, bool has_deadline)
{
    for (int i = 0; i < TX_MAX_RETRIES; ++i) {
        esp_err_t err = ble_hid_mic_send_audio(pkt->session_id, pkt->seq, pkt->flags,
                                               pkt->len ? pkt->data : NULL, pkt->len);
        if (err == ESP_OK) {
            return true;
        }
        if (err == ESP_ERR_INVALID_STATE) {
            return false;
        }
        if (has_deadline && xTaskGetTickCount() >= deadline) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(TX_RETRY_DELAY_MS));
    }
    return false;
}

static void tx_task(void *arg)
{
    (void)arg;
    audio_packet_t pkt;
    bool draining = false;
    TickType_t deadline = 0;

    while (true) {
        if (xQueueReceive(s_tx_queue, &pkt, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (!draining && !atomic_load(&s_running)) {
            draining = true;
            deadline = xTaskGetTickCount() + pdMS_TO_TICKS(TX_DRAIN_TIMEOUT_MS);
        }
        if (pkt.flags == STICK_MIC_AUDIO_FLAG_END && pkt.len == 0) {
            (void)send_packet_with_retry(&pkt, xTaskGetTickCount() + pdMS_TO_TICKS(200), true);
            break;
        }
        if (draining && xTaskGetTickCount() >= deadline) {
            continue;
        }
        (void)send_packet_with_retry(&pkt, deadline, draining);
    }

    while (s_audio_task != NULL) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    deinit_session_resources();
    s_tx_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t audio_pipeline_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    s_tx_queue = xQueueCreate(TX_QUEUE_DEPTH, sizeof(audio_packet_t));
    ESP_RETURN_ON_FALSE(s_tx_queue != NULL, ESP_ERR_NO_MEM, TAG, "create tx queue");
    s_initialized = true;
    return ESP_OK;
}

esp_err_t audio_pipeline_start(uint16_t session_id)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "not initialized");
    if (atomic_load(&s_running)) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(wait_for_tasks_to_exit(pdMS_TO_TICKS(TASK_EXIT_WAIT_MS)),
                        TAG, "previous capture still exiting");

    xQueueReset(s_tx_queue);
    s_session_id = session_id;
    atomic_store(&s_seq, 0);

    ESP_RETURN_ON_ERROR(audio_input_open(), TAG, "open mic");
    esp_err_t err = init_opus();
    if (err != ESP_OK) {
        audio_input_close();
        return err;
    }

    audio_packet_t start_pkt = {
        .session_id = s_session_id,
        .seq = atomic_fetch_add(&s_seq, 1),
        .flags = STICK_MIC_AUDIO_FLAG_START,
        .len = 0,
    };
    enqueue_packet(&start_pkt, NULL);

    atomic_store(&s_running, true);
    if (xTaskCreatePinnedToCore(tx_task, "audio_tx", 4096, NULL, 5, &s_tx_task, 0) != pdPASS) {
        atomic_store(&s_running, false);
        deinit_session_resources();
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(audio_task, "audio_cap", AUDIO_TASK_STACK, NULL, 5,
                                &s_audio_task, AUDIO_TASK_CORE) != pdPASS) {
        atomic_store(&s_running, false);
        audio_packet_t end_pkt = {
            .session_id = s_session_id,
            .seq = atomic_fetch_add(&s_seq, 1),
            .flags = STICK_MIC_AUDIO_FLAG_END,
            .len = 0,
        };
        enqueue_packet(&end_pkt, NULL);
        (void)wait_for_tasks_to_exit(pdMS_TO_TICKS(TASK_EXIT_WAIT_MS));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t audio_pipeline_stop(bool wait_for_exit)
{
    if (!atomic_load(&s_running) && s_audio_task == NULL && s_tx_task == NULL) {
        return ESP_OK;
    }
    atomic_store(&s_running, false);
    if (wait_for_exit) {
        return wait_for_tasks_to_exit(pdMS_TO_TICKS(TASK_EXIT_WAIT_MS));
    }
    return ESP_OK;
}

bool audio_pipeline_is_running(void)
{
    return atomic_load(&s_running);
}
