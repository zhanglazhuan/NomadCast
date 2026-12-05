#ifndef PODCAST_LIBRARY_STORE_H
#define PODCAST_LIBRARY_STORE_H
#include "model.h"
bool library_init(struct PodcastApp *app);
bool library_file_complete(const char *path);
int library_file_duration(const char *path);
int library_duration_for_path(struct PodcastApp *app, const char *path);
void library_update_duration(struct PodcastApp *app, podcast_key_t id, int duration);
void library_update_pub_date(struct PodcastApp *app, podcast_key_t id, const char *date);
bool library_remove_episode(struct PodcastApp *app, podcast_key_t id);
#endif
