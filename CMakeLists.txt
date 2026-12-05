# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Extra component paths (system/ holds system-level modules)
set(EXTRA_COMPONENT_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/system/uilv
    ${CMAKE_CURRENT_SOURCE_DIR}/drivers/cst836u
    ${CMAKE_CURRENT_SOURCE_DIR}/drivers/es8156
    ${CMAKE_CURRENT_SOURCE_DIR}/drivers/st7789
    ${CMAKE_CURRENT_SOURCE_DIR}/system/app_manager
    ${CMAKE_CURRENT_SOURCE_DIR}/system/launcher
    ${CMAKE_CURRENT_SOURCE_DIR}/system/usb_storage
    ${CMAKE_CURRENT_SOURCE_DIR}/system/controller
    ${CMAKE_CURRENT_SOURCE_DIR}/system/input
    ${CMAKE_CURRENT_SOURCE_DIR}/system/sleep_monitor
    ${CMAKE_CURRENT_SOURCE_DIR}/system/alarm_service
    ${CMAKE_CURRENT_SOURCE_DIR}/system/flash_store
    ${CMAKE_CURRENT_SOURCE_DIR}/system/clock
    ${CMAKE_CURRENT_SOURCE_DIR}/system/lang
    ${CMAKE_CURRENT_SOURCE_DIR}/system/battery_monitor
    ${CMAKE_CURRENT_SOURCE_DIR}/system/events
    ${CMAKE_CURRENT_SOURCE_DIR}/system/logs
    ${CMAKE_CURRENT_SOURCE_DIR}/system/ota
    ${CMAKE_CURRENT_SOURCE_DIR}/system/sqlite
    ${CMAKE_CURRENT_SOURCE_DIR}/system/media_db
    ${CMAKE_CURRENT_SOURCE_DIR}/system/audio_player
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/esp-adf/components/esp-adf-libs/esp_audio_codec
    ${CMAKE_CURRENT_SOURCE_DIR}/system/wifi
    ${CMAKE_CURRENT_SOURCE_DIR}/system/monitor
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/settings
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/podcast
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/radio
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/player
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/alarm
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/weather
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/esp-adf/components
)

# Global include for ADF-compatible board.h (available to all components)
# Board configs live in boards/<target>/ — currently esp32s3
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/boards/esp32s3)

# Central backend server config (NOMADCAST_SERVER_BASE) — one place to edit
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/config)

# Exclude conflicting ADF components (vendor/esp-adf)
set(EXCLUDE_COMPONENTS audio_board audio_hal display_service esp_peripherals audio_sal)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(NomadCast)

# Third-party warning exceptions are scoped to the actual ADF component targets.
idf_build_get_property(nomadcast_components BUILD_COMPONENTS)
foreach(component ${nomadcast_components})
    idf_component_get_property(component_dir ${component} COMPONENT_DIR)
    if(component_dir MATCHES "/vendor/esp-adf/")
        idf_component_get_property(component_lib ${component} COMPONENT_LIB)
        get_target_property(component_type ${component_lib} TYPE)
        if(NOT component_type STREQUAL "INTERFACE_LIBRARY")
            target_compile_options(${component_lib} PRIVATE
                -Wno-unused-variable -Wno-unused-function -Wno-calloc-transposed-args
                -Wno-deprecated-declarations -Wno-cpp
                $<$<COMPILE_LANGUAGE:C>:-Wno-absolute-value>)
        endif()
    endif()
endforeach()
