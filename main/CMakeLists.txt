idf_component_register(SRCS "NomadCast.cpp"
                    INCLUDE_DIRS "."
                    REQUIRES usb_storage st7789 lvgl esp_lcd driver esp_timer app_manager launcher settings podcast radio player weather alarm alarm_service input uilv flash_store sleep_monitor clock lang battery_monitor events audio_player ota controller monitor media_db)

target_include_directories(${COMPONENT_LIB} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../system/uilv/framework
    ${CMAKE_CURRENT_SOURCE_DIR}/../system/uilv/widgets
)
