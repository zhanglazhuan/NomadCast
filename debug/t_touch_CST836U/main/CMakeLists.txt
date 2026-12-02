idf_component_register(SRCS "sw_diag.c" "t_touch.c"
                       INCLUDE_DIRS "." "../../../boards/esp32s3"
                       REQUIRES driver esp_timer cst836u)
