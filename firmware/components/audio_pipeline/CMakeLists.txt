idf_component_register(
    SRCS "audio_pipeline.c"
    INCLUDE_DIRS "include"
    REQUIRES ble_hid_mic es8311_input esp_timer
)
