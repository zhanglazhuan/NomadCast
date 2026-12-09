/* SQLite assumes release assertions do not evaluate their operands.
 * ESP-IDF's <assert.h> evaluates the operand even under NDEBUG
 * (assert(x) -> ((void)(x))), which forces SQLite to compile references to
 * SQLITE_DEBUG-only fields and variables and fails the build. Scope a
 * standard, non-evaluating NDEBUG assert() to this TU before the amalgamation
 * pulls in <assert.h>; its #pragma once keeps this override in effect. */
#include "sdkconfig.h"
#ifndef NDEBUG
#define NDEBUG 1
#endif
#include <assert.h>
#undef assert
#define assert(X) ((void)0)
#include "sqlite3.c"
