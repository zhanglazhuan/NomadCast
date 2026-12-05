/* SQLite assumes release assertions do not evaluate their operands.
 * ESP-IDF can evaluate NDEBUG assertions; scope the override to this TU. */
#include "sdkconfig.h"
#undef CONFIG_COMPILER_ASSERT_NDEBUG_EVALUATE
#define CONFIG_COMPILER_ASSERT_NDEBUG_EVALUATE 0
#ifndef NDEBUG
#define NDEBUG 1
#endif
#include "sqlite3.c"
