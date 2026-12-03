idf_component_register(
    SRCS "audio_input.c"
    INCLUDE_DIRS "include"
    REQUIRES stick_s3_board esp_driver_i2s esp_driver_i2c
    PRIV_REQUIRES esp_codec_dev
)
