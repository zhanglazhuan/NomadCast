#ifndef PLAYER_CONTROLLER_H
#define PLAYER_CONTROLLER_H

struct PlayerApp;
struct PlayerModel;
struct PlayerView;

typedef struct PlayerController {
    struct PlayerModel* model;
    struct PlayerView* view;
} PlayerController;

void player_controller_init(struct PlayerApp* app);
void player_controller_deinit(struct PlayerApp* app);

/* Start playing a local SD audio file (builds the sibling-file queue). */
void player_controller_play_file(struct PlayerApp* app, const char* path);

/* Advance / retreat within the playback queue. No-op at the ends. */
void player_controller_play_next(struct PlayerApp* app);
void player_controller_play_prev(struct PlayerApp* app);

/* Toggle play/pause of the current file (physical play/pause key). */
void player_controller_toggle_play_pause(struct PlayerApp* app);

/* Toggle loop mode between sequential and single-loop. */
void player_controller_toggle_loop(struct PlayerApp* app);

/* Navigation helpers — track the active page in the model so the physical
 * back key can decide between "up one folder" and "pop the page stack". */
void player_nav_push(struct PlayerApp* app, int from, int to);
void player_nav_replace(struct PlayerApp* app, int to);
void player_go_up(struct PlayerApp* app);

#endif // PLAYER_CONTROLLER_H
