cmake_minimum_required(VERSION 3.16)
set(COMPONENTS main)
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../drivers/es8156"
    "${CMAKE_CURRENT_LIST_DIR}/../../vendor/esp-adf/components/esp-adf-libs/esp_audio_codec")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(t_m4a)
