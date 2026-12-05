#ifndef PODCAST_PLAYBACK_STORE_H
#define PODCAST_PLAYBACK_STORE_H
#include "model.h"
bool playback_init(struct PodcastApp *app);
bool playback_save(void);
void playback_reset(void);
bool playback_is_completed(podcast_key_t episode);
int playback_get_position(podcast_key_t episode);
int playback_total_sec(void);
bool playback_set_position(podcast_key_t episode, podcast_key_t channel, int position, int duration);
bool playback_mark_completed(podcast_key_t episode, podcast_key_t channel, bool completed);
int playback_channel_progress_pct(podcast_key_t channel, int total);
#endif
