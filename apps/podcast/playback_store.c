#include "playback_store.h"
#include "play_history.h"
#include "media_db.h"
#include "podcast_store.h"
#include <limits.h>
#include <string.h>
typedef struct {
    podcast_key_t episode, channel;
    int position, duration, completed;
    bool dirty;
} playback_dirty_t;
static playback_dirty_t s_playback_dirty[32];
void playback_reset(void) { memset(s_playback_dirty, 0, sizeof(s_playback_dirty)); }
static void playback_save_hook(void) { (void)playback_save(); }
bool playback_init(struct PodcastApp *app) {
    (void)app;
    media_db_add_resume_hook(playback_save_hook);
    return playback_save();
}
bool playback_save(void) {
    bool ok = true;
    for (unsigned i = 0; i < 32; i++) {
        playback_dirty_t *p = &s_playback_dirty[i];
        if (!p->dirty)
            continue;
        if (podcast_store_progress_set(p->episode, p->channel, p->position, p->duration, p->completed))
            p->dirty = false;
        else
            ok = false;
    }
    return ok;
}
static bool save_change(podcast_key_t episode, podcast_key_t channel, int position, int duration,
                        int completed) {
    if (!podcast_key_is_episode(episode) || !podcast_key_is_channel(channel))
        return false;
    int slot = -1;
    for (unsigned i = 0; i < 32; i++)
        if (s_playback_dirty[i].dirty && podcast_key_equal(s_playback_dirty[i].episode, episode)) {
            slot = (int)i;
            break;
        }
    if (slot >= 0) {
        if (position < 0)
            position = s_playback_dirty[slot].position;
        if (duration <= 0)
            duration = s_playback_dirty[slot].duration;
        if (completed < 0)
            completed = s_playback_dirty[slot].completed;
    }
    if (podcast_store_progress_set(episode, channel, position, duration, completed)) {
        if (slot >= 0)
            s_playback_dirty[slot].dirty = false;
        return true;
    }
    if (slot < 0)
        for (unsigned i = 0; i < 32; i++)
            if (!s_playback_dirty[i].dirty) {
                slot = (int)i;
                break;
            }
    if (slot >= 0)
        s_playback_dirty[slot] = (playback_dirty_t){episode, channel, position, duration, completed, true};
    return false;
}
bool playback_is_completed(podcast_key_t episode) {
    bool completed = false;
    podcast_store_progress_get(episode, NULL, &completed, NULL);
    return completed;
}
int playback_get_position(podcast_key_t episode) {
    int position = 0;
    podcast_store_progress_get(episode, &position, NULL, NULL);
    return position;
}
int playback_total_sec(void) {
    int64_t seconds = play_history_total_ms() / 1000;
    return seconds > INT_MAX ? INT_MAX : (int)seconds;
}
bool playback_set_position(podcast_key_t episode, podcast_key_t channel, int position, int duration) {
    if (position < 0)
        return false;
    return save_change(episode, channel, position, duration, -1);
}
bool playback_mark_completed(podcast_key_t episode, podcast_key_t channel, bool completed) {
    return save_change(episode, channel, -1, 0, completed ? 1 : 0);
}
int playback_channel_progress_pct(podcast_key_t channel, int total) {
    return podcast_store_channel_progress(channel, total);
}
