idf_component_register(
    SRCS "ble_hid_mic.c"
    INCLUDE_DIRS "include"
    REQUIRES bt nvs_flash esp_timer
)
