#include "storage_paths.h"
#include <stdio.h>
bool podcast_storage_prepare_dir(const char *path) { return media_db_prepare_dir(path); }
bool podcast_storage_audio_path(podcast_key_t channel, podcast_key_t episode, int version, char *out,
                                int size) {
    if (!out || size < 1 || !podcast_key_is_channel(channel) || !podcast_key_is_episode(episode) ||
        version <= 0)
        return false;
    int n = snprintf(out, (size_t)size, PODCAST_AUDIO_DIR "/%s/%.2s/%s.%d.aac", channel.text,
                     episode.text + 3, episode.text, version);
    return n > 0 && n < size;
}
