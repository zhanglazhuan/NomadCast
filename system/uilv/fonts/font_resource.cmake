# Generate data and firmware metadata together; neither may become stale.
idf_build_get_property(font_python PYTHON)
idf_build_get_property(font_build_dir BUILD_DIR)
idf_build_get_property(font_project_dir PROJECT_DIR)
partition_table_get_partition_info(font_partition_size "--partition-name fonts" "size")
if(NOT font_partition_size)
    message(FATAL_ERROR "The firmware requires the 'fonts' data partition (partitions_ota.csv)")
endif()

set(font_generated_dir "${font_build_dir}/font_resource")
set(font_generator "${font_project_dir}/tools/build_font_resource.py")
set(font_source "${CMAKE_CURRENT_LIST_DIR}/font_harmony.c")
set(font_keys "${font_project_dir}/system/lang/lang_strings.h")
set(font_strings "${font_project_dir}/system/lang/strings_zh_cn.c")
set(font_image "${font_generated_dir}/fonts.bin")
set(font_metadata "${font_generated_dir}/font_harmony_metadata.c")
set(font_emergency "${font_generated_dir}/font_emergency.c")
set(font_generated_header "${font_generated_dir}/font_resource_generated.h")

add_custom_command(
    OUTPUT "${font_image}" "${font_metadata}" "${font_emergency}" "${font_generated_header}"
    COMMAND ${font_python} "${font_generator}" --source "${font_source}"
        --keys "${font_keys}" --strings "${font_strings}"
        --output-dir "${font_generated_dir}" --partition-size "${font_partition_size}"
    DEPENDS "${font_generator}" "${font_source}" "${font_keys}" "${font_strings}"
    VERBATIM
)
add_custom_target(font_resource_bin ALL DEPENDS "${font_image}" "${font_metadata}"
                  "${font_emergency}" "${font_generated_header}")
add_dependencies(${COMPONENT_LIB} font_resource_bin)
target_sources(${COMPONENT_LIB} PRIVATE "${font_metadata}" "${font_emergency}")
target_include_directories(${COMPONENT_LIB} PRIVATE "${font_generated_dir}")

# Include the resource in normal full-device flashing and provide a dedicated target.
idf_component_get_property(font_flash_main_args esptool_py FLASH_ARGS)
idf_component_get_property(font_flash_sub_args esptool_py FLASH_SUB_ARGS)
esptool_py_flash_target(fonts-flash "${font_flash_main_args}" "${font_flash_sub_args}" ALWAYS_PLAINTEXT)
esptool_py_flash_to_partition(fonts-flash fonts "${font_image}")
add_dependencies(fonts-flash font_resource_bin)
esptool_py_flash_to_partition(flash fonts "${font_image}")
add_dependencies(flash font_resource_bin)
