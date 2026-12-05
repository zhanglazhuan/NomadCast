idf_component_register(SRCS "t_m4a.c" "http_source.c"
    INCLUDE_DIRS "." "../../../boards/esp32s3"
    REQUIRES esp_wifi esp_netif nvs_flash esp_http_client mbedtls esp_timer
             esp_driver_i2s es8156 esp_audio_codec esp_extractor)
