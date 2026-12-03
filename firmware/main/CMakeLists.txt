idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES stick_s3_board ui_status ble_hid_mic audio_pipeline button cjson esp_driver_gpio esp_pm esp_timer nvs_flash
)
