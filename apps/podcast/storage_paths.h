#ifndef PODCAST_STORAGE_PATHS_H
#define PODCAST_STORAGE_PATHS_H
#include <stdbool.h>
#include "identity.h"
#include "media_db.h"

/* Pre-release format: no reads/migration from the rank-based v1 namespace. */
#ifndef PODCAST_STORAGE_ROOT
#define PODCAST_STORAGE_ROOT MEDIA_DB_ROOT
#endif
#define PODCAST_AUDIO_DIR PODCAST_STORAGE_ROOT "/audio"
#define PODCAST_CACHE_DIR PODCAST_STORAGE_ROOT "/cache"
bool podcast_storage_prepare_dir(const char *path);
bool podcast_storage_audio_path(podcast_key_t channel, podcast_key_t episode,
                                int version, char *out, int size);
#endif
