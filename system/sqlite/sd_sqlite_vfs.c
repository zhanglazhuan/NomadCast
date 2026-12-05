/* Single-owner SD VFS. All descriptors go through newlib, including the USB
 * access guard. One live MAIN_DB connection per path; no external processes
 * may access the volume while firmware owns it. No atomic-sector claims. */
#include "sqlite3.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif
#ifdef _WIN32
#include <io.h>
#define fsync _commit
#endif
#define SD_PATH_MAX 512
#define SD_DB_CONNECTIONS 4
static char s_main_paths[SD_DB_CONNECTIONS][SD_PATH_MAX];
typedef struct {
    sqlite3_file base;
    int fd;
    int main_slot;
    int lock;
} sd_sqlite_file_t;
static int sd_close(sqlite3_file *base) {
    sd_sqlite_file_t *f = (sd_sqlite_file_t *)base;
    if (close(f->fd) != 0)
        return SQLITE_IOERR_CLOSE;
    if (f->main_slot >= 0)
        s_main_paths[f->main_slot][0] = 0;
    f->base.pMethods = NULL;
    return SQLITE_OK;
}
static int sd_seek(sd_sqlite_file_t *f, sqlite3_int64 offset) {
    if (offset < 0 || offset > INT32_MAX)
        return -1;
    return lseek(f->fd, (off_t)offset, SEEK_SET) == (off_t)offset ? 0 : -1;
}
static int sd_read(sqlite3_file *base, void *buffer, int size, sqlite3_int64 offset) {
    sd_sqlite_file_t *f = (sd_sqlite_file_t *)base;
    if (sd_seek(f, offset))
        return SQLITE_IOERR_SEEK;
    int done = 0;
    while (done < size) {
        int n = (int)read(f->fd, (char *)buffer + done, (size_t)(size - done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return SQLITE_IOERR_READ;
        if (n == 0) {
            memset((char *)buffer + done, 0, (size_t)(size - done));
            return SQLITE_IOERR_SHORT_READ;
        }
        done += n;
    }
    return SQLITE_OK;
}
static int sd_write(sqlite3_file *base, const void *buffer, int size, sqlite3_int64 offset) {
    sd_sqlite_file_t *f = (sd_sqlite_file_t *)base;
    if (sd_seek(f, offset))
        return SQLITE_IOERR_SEEK;
    int done = 0;
    while (done < size) {
        int n = (int)write(f->fd, (const char *)buffer + done, (size_t)(size - done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return errno == ENOSPC ? SQLITE_FULL : SQLITE_IOERR_WRITE;
        done += n;
    }
    return SQLITE_OK;
}
static int sd_truncate(sqlite3_file *base, sqlite3_int64 size) {
    if (size < 0 || size > INT32_MAX)
        return SQLITE_FULL;
#ifdef _WIN32
    return _chsize_s(((sd_sqlite_file_t *)base)->fd, (size_t)size) == 0 ? SQLITE_OK : SQLITE_IOERR_TRUNCATE;
#else
    return ftruncate(((sd_sqlite_file_t *)base)->fd, (off_t)size) == 0 ? SQLITE_OK : SQLITE_IOERR_TRUNCATE;
#endif
}
static int sd_sync(sqlite3_file *base, int flags) {
    (void)flags;
    return fsync(((sd_sqlite_file_t *)base)->fd) == 0 ? SQLITE_OK : SQLITE_IOERR_FSYNC;
}
static int sd_size(sqlite3_file *base, sqlite3_int64 *size) {
    struct stat st;
    if (fstat(((sd_sqlite_file_t *)base)->fd, &st))
        return SQLITE_IOERR_FSTAT;
    *size = st.st_size;
    return SQLITE_OK;
}
/* A second main connection is rejected at xOpen; USB owns the entire volume
 * exclusively. These locks track SQLite's single connection state only. */
static int sd_lock(sqlite3_file *base, int lock) {
    ((sd_sqlite_file_t *)base)->lock = lock;
    return SQLITE_OK;
}
static int sd_unlock(sqlite3_file *base, int lock) {
    ((sd_sqlite_file_t *)base)->lock = lock;
    return SQLITE_OK;
}
static int sd_reserved(sqlite3_file *base, int *result) {
    *result = ((sd_sqlite_file_t *)base)->lock >= SQLITE_LOCK_RESERVED;
    return SQLITE_OK;
}
static int sd_control(sqlite3_file *base, int op, void *arg) {
    (void)base;
    (void)op;
    (void)arg;
    return SQLITE_NOTFOUND;
}
static int sd_sector(sqlite3_file *base) {
    (void)base;
    return 512;
}
static int sd_caps(sqlite3_file *base) {
    (void)base;
    return 0;
}
static const sqlite3_io_methods s_sd_methods = {.iVersion = 1,
                                                .xClose = sd_close,
                                                .xRead = sd_read,
                                                .xWrite = sd_write,
                                                .xTruncate = sd_truncate,
                                                .xSync = sd_sync,
                                                .xFileSize = sd_size,
                                                .xLock = sd_lock,
                                                .xUnlock = sd_unlock,
                                                .xCheckReservedLock = sd_reserved,
                                                .xFileControl = sd_control,
                                                .xSectorSize = sd_sector,
                                                .xDeviceCharacteristics = sd_caps};
static int sd_open(sqlite3_vfs *vfs, const char *path, sqlite3_file *base, int flags, int *actual) {
    (void)vfs;
    sd_sqlite_file_t *f = (sd_sqlite_file_t *)base;
    memset(f, 0, sizeof(*f));
    f->main_slot = -1;
    if (!path || !path[0] || strlen(path) >= SD_PATH_MAX || flags & SQLITE_OPEN_DELETEONCLOSE)
        return SQLITE_CANTOPEN;
    if (flags & SQLITE_OPEN_MAIN_DB) {
        int slot = -1;
        for (int i = 0; i < SD_DB_CONNECTIONS; i++) {
            if (!strcmp(s_main_paths[i], path))
                return SQLITE_BUSY;
            if (!s_main_paths[i][0] && slot < 0)
                slot = i;
        }
        if (slot < 0)
            return SQLITE_BUSY;
        f->main_slot = slot;
    }
    int mode = (flags & SQLITE_OPEN_READONLY) ? O_RDONLY : O_RDWR;
    if (flags & SQLITE_OPEN_CREATE)
        mode |= O_CREAT;
    if (flags & SQLITE_OPEN_EXCLUSIVE)
        mode |= O_EXCL;
#ifdef O_BINARY
    mode |= O_BINARY;
#endif
    f->fd = open(path, mode, 0600);
    if (f->fd < 0)
        return SQLITE_CANTOPEN;
    if (f->main_slot >= 0)
        snprintf(s_main_paths[f->main_slot], SD_PATH_MAX, "%s", path);
    f->base.pMethods = &s_sd_methods;
    if (actual)
        *actual = flags;
    return SQLITE_OK;
}
static int sd_delete(sqlite3_vfs *vfs, const char *path, int sync_dir) {
    (void)vfs;
    (void)sync_dir;
    /* ESP-IDF FatFs unlink calls sync_fs (metadata and CTRL_SYNC). PERSIST
     * journals avoid directory deletion as the normal commit point. */
    return unlink(path) == 0 || errno == ENOENT ? SQLITE_OK : SQLITE_IOERR_DELETE;
}
static int sd_access(sqlite3_vfs *vfs, const char *path, int flags, int *result) {
    (void)vfs;
    struct stat st;
    if (stat(path, &st)) {
        if (errno == ENOENT) {
            *result = 0;
            return SQLITE_OK;
        }
        return SQLITE_IOERR_ACCESS;
    }
    *result = flags == SQLITE_ACCESS_EXISTS
                  ? 1
                  : access(path, flags == SQLITE_ACCESS_READWRITE ? R_OK | W_OK : R_OK) == 0;
    return SQLITE_OK;
}
static int sd_fullpath(sqlite3_vfs *vfs, const char *path, int size, char *out) {
    (void)vfs;
    /* Callers use one canonical absolute path. Reject aliases instead of
     * bypassing the single-owner registry with ../ or alternate spellings. */
    if (!path || strstr(path, "/../") || strstr(path, "/./") || strstr(path, "//"))
        return SQLITE_CANTOPEN;
    int n = snprintf(out, (size_t)size, "%s", path);
    return n >= 0 && n < size ? SQLITE_OK : SQLITE_CANTOPEN;
}
static int sd_random(sqlite3_vfs *vfs, int size, char *out) {
    (void)vfs;
#ifdef ESP_PLATFORM
    esp_fill_random(out, (size_t)size);
#else
    for (int i = 0; i < size; i++)
        out[i] = (char)rand();
#endif
    return size;
}
static int sd_sleep(sqlite3_vfs *vfs, int us) {
    (void)vfs;
#ifdef ESP_PLATFORM
    vTaskDelay(pdMS_TO_TICKS((us + 999) / 1000));
#else
    (void)us;
#endif
    return us;
}
static int sd_time(sqlite3_vfs *vfs, sqlite3_int64 *out) {
    (void)vfs;
    *out = (sqlite3_int64)time(NULL) * 1000 + 210866760000000LL;
    return SQLITE_OK;
}
static int sd_time_double(sqlite3_vfs *vfs, double *out) {
    sqlite3_int64 t;
    int rc = sd_time(vfs, &t);
    *out = (double)t / 86400000.0;
    return rc;
}
static sqlite3_vfs s_sd_vfs = {.iVersion = 2,
                               .szOsFile = sizeof(sd_sqlite_file_t),
                               .mxPathname = SD_PATH_MAX - 1,
                               .zName = "nomadcast-sd",
                               .xOpen = sd_open,
                               .xDelete = sd_delete,
                               .xAccess = sd_access,
                               .xFullPathname = sd_fullpath,
                               .xRandomness = sd_random,
                               .xSleep = sd_sleep,
                               .xCurrentTime = sd_time_double,
                               .xCurrentTimeInt64 = sd_time};
int sqlite3_os_init(void) { return sqlite3_vfs_register(&s_sd_vfs, 1); }
int sqlite3_os_end(void) { return SQLITE_OK; }
