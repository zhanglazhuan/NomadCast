idf_component_register(
    SRCS "ota.c"
    INCLUDE_DIRS "."
    REQUIRES esp_https_ota esp_http_client json nvs_flash app_update flash_store esp_timer uilv
)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_BINARY_DIR}/font_resource")
    add_dependencies(${COMPONENT_LIB} font_resource_bin)
endif()
