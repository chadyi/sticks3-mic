#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t audio_pipeline_init(void);
esp_err_t audio_pipeline_start(uint16_t session_id);
esp_err_t audio_pipeline_stop(bool wait_for_exit);
bool audio_pipeline_is_running(void);
