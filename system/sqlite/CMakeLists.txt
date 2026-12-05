idf_component_register(SRCS "sqlite_port.c" "sd_sqlite_vfs.c" INCLUDE_DIRS "." REQUIRES fatfs esp_timer esp_hw_support)
target_compile_definitions(${COMPONENT_LIB} PUBLIC SQLITE_THREADSAFE=0 SQLITE_OS_OTHER=1)
target_compile_definitions(${COMPONENT_LIB} PRIVATE SQLITE_OMIT_JSON SQLITE_OMIT_WAL SQLITE_OMIT_LOAD_EXTENSION SQLITE_OMIT_DEPRECATED SQLITE_DEFAULT_MEMSTATUS=0 SQLITE_DQS=0 SQLITE_TEMP_STORE=3 SQLITE_DEFAULT_CACHE_SIZE=-128 SQLITE_DEFAULT_PAGE_SIZE=4096 SQLITE_MAX_MMAP_SIZE=0 SQLITE_MAX_LENGTH=1048576 SQLITE_MAX_SQL_LENGTH=32768 SQLITE_MAX_VARIABLE_NUMBER=64 SQLITE_MAX_EXPR_DEPTH=64)
# Upstream amalgamation is compiled separately; project code retains its warnings.
set_source_files_properties(sqlite_port.c PROPERTIES COMPILE_OPTIONS "-Wno-unused-function;-Wno-implicit-fallthrough;-Wno-maybe-uninitialized")
