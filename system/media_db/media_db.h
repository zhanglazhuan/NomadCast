#ifndef NOMADCAST_MEDIA_DB_H
#define NOMADCAST_MEDIA_DB_H
#include "sqlite3.h"
#include <stdbool.h>
#ifndef MEDIA_DB_ROOT
#define MEDIA_DB_ROOT "/sdcard/.nomadcast/sqlite-v1"
#endif
#define MEDIA_DB_PATH MEDIA_DB_ROOT "/catalog.sqlite"
typedef int (*media_db_operation_t)(sqlite3 *database, void *argument);
/* Operations execute only on the storage owner. Borrowed arguments remain
 * valid until return; no timed-out request can later access freed memory. */
bool media_db_init(void);
int media_db_run(media_db_operation_t operation, void *argument);
bool media_db_suspend(void);
void media_db_resume(void);
int media_db_exec(sqlite3 *database, const char *sql);
int media_db_begin(sqlite3 *database);
int media_db_end(sqlite3 *database, int result);
bool media_db_prepare_dir(const char *directory);
#endif
