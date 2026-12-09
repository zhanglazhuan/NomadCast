#ifndef NOMADCAST_MEDIA_DB_H
#define NOMADCAST_MEDIA_DB_H
#include "sqlite3.h"
#include <stdbool.h>
#ifndef MEDIA_DB_ROOT
#define MEDIA_DB_ROOT "/sdcard/.nomadcast/sqlite-v1"
#endif
#define MEDIA_DB_PATH MEDIA_DB_ROOT "/catalog.sqlite"
typedef int (*media_db_operation_t)(sqlite3 *database, void *argument);
typedef void (*media_db_resume_hook_t)(void);
/* Operations execute only on the storage owner. Borrowed arguments remain
 * valid until return; no timed-out request can later access freed memory. */
bool media_db_init(void);
int media_db_run(media_db_operation_t operation, void *argument);
bool media_db_suspend(void);
void media_db_resume(void);
/* Register a callback fired after the DB comes back from suspend; used to
 * flush writes that were deferred while the volume was handed to USB/OTA. */
void media_db_add_resume_hook(media_db_resume_hook_t hook);
/* True after a corrupt catalog was detected and rebuilt empty; the app should
 * re-index the SD audio files to repopulate it. */
bool media_db_needs_rescan(void);
int media_db_exec(sqlite3 *database, const char *sql);
int media_db_begin(sqlite3 *database);
int media_db_end(sqlite3 *database, int result);
bool media_db_prepare_dir(const char *directory);
#endif
