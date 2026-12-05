#ifndef PLAY_HISTORY_H
#define PLAY_HISTORY_H
#include <stdbool.h>
#include <stdint.h>
#define PLAY_HISTORY_PAGE_SIZE 20
#define PLAY_HISTORY_PATH_MAX 512
typedef struct {
    char path[PLAY_HISTORY_PATH_MAX];
    char title[256];
    int64_t resume_byte;
    int resume_sec;
    int64_t last_updated;
    int64_t order;
} play_history_entry_t;
void play_history_init(void);
void play_history_reset(void);
void play_history_save(void);
void play_history_upsert(const char *path, int64_t byte, int sec);
void play_history_remove(const char *path);
bool play_history_find(const char *path, play_history_entry_t *out);
int play_history_count(void);
bool play_history_get(int index, play_history_entry_t *out);
bool play_history_cursor_page(int64_t cursor, bool previous, play_history_entry_t *out, int *count,
                              int *total);
bool play_history_page(int offset, play_history_entry_t *out, int *count, int *total);
/* Main/app task only. The active-playback monotonic clock is independent of
 * seek position and wall-clock corrections. Checkpoints are idempotent. */
void play_history_tick(const char *path, bool playing, int64_t monotonic_ms);
void play_history_session_end(int64_t monotonic_ms);
int64_t play_history_total_ms(void);
#endif
