idf_component_register(
    SRCS "stick_s3_board.c" "stick_s3_power.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_gpio esp_driver_i2c
    PRIV_REQUIRES esp_hw_support esp_rom
)
