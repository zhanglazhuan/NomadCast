#ifndef PLAYER_MODEL_H
#define PLAYER_MODEL_H

#include <stdbool.h>
#include <stdint.h>

struct PlayerApp;

#define PLAYER_SD_ROOT  "/sdcard"
#define PLAYER_PATH_MAX 256
#define PLAYER_MAX_QUEUE 512

typedef enum {
    PLAYER_LOOP_SEQUENTIAL = 0,  /* Sequential playback — advance through the folder, stop at end */
    PLAYER_LOOP_SINGLE,          /* Repeat single track — repeat the current track */
} player_loop_mode_t;

typedef struct PlayerModel {
    char current_file[PLAYER_PATH_MAX];  /* last played file (full path) */
    char current_dir[PLAYER_PATH_MAX];   /* directory shown by the Files page */
    int  current_page;                    /* PAGE_FILES / PAGE_PLAYER (view.h) */

    /* Playback queue — sibling audio files of current_file, sorted by name. */
    char **queue;                         /* full paths, heap-allocated */
    int    queue_count;
    int    queue_index;                   /* index of current_file in queue, or -1 */
    player_loop_mode_t loop_mode;
} PlayerModel;

void player_model_init(struct PlayerApp* app);
void player_model_deinit(struct PlayerApp* app);

/* (Re)build the playback queue from the directory containing `path` and
 * locate `path` within it. Frees any previous queue. */
void player_model_build_queue(struct PlayerApp* app, const char *path);
void player_model_clear_queue(struct PlayerApp* app);

#endif // PLAYER_MODEL_H
