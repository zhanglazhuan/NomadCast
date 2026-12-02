idf_component_register(
    SRCS "wifi_hal.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_netif esp_event nvs_flash driver events esp_timer
)
