idf_component_register(
    SRCS "ui_status.c"
    INCLUDE_DIRS "include"
    REQUIRES stick_s3_board esp_driver_spi esp_lcd
    PRIV_REQUIRES esp_driver_ledc esp_timer lvgl
)
