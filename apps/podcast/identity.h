/* Stable, source-namespaced identities. Never encode list positions in keys. */
#ifndef PODCAST_IDENTITY_H
#define PODCAST_IDENTITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "cJSON.h"

#define PODCAST_KEY_BYTES 72
typedef struct { char text[PODCAST_KEY_BYTES]; } podcast_key_t;
#define PODCAST_KEY_NONE ((podcast_key_t){{0}})

static inline bool podcast_key_valid(podcast_key_t key) { return key.text[0] != '\0'; }
static inline bool podcast_key_is_episode(podcast_key_t key) { return strncmp(key.text, "ep-", 3) == 0; }
static inline bool podcast_key_is_channel(podcast_key_t key)
{ return strncmp(key.text, "apple-", 6) == 0 || strncmp(key.text, "rss-", 4) == 0 || strncmp(key.text, "local-", 6) == 0; }
static inline bool podcast_key_equal(podcast_key_t a, podcast_key_t b)
{ return strcmp(a.text, b.text) == 0; }

/* Apple IDs stay exact uint64 values. JSON numbers are accepted only within
 * the exact-integer range of cJSON's double; new writes use decimal strings. */
void podcast_json_init(void);
uint64_t podcast_json_u64(const cJSON *object, const char *field);
bool podcast_json_add_u64(cJSON *object, const char *field, uint64_t value);
podcast_key_t podcast_key_parse(const char *text);
podcast_key_t podcast_key_apple(uint64_t collection_id);
podcast_key_t podcast_key_rss(const char *feed_url);
podcast_key_t podcast_key_local(const char *directory);
/* GUID is opaque and is hashed in full, without truncation/normalization.
 * With no GUID, use the exact enclosure URL; URL changes need a real alias,
 * not a title-based guess. All hashes retain all 256 bits. */
podcast_key_t podcast_key_episode(podcast_key_t channel, const char *guid,
                                  const char *audio_url);
/* Unwrap this firmware's /api/raw?url=... URLs to identify the enclosure. */
bool podcast_identity_source_url(const char *url, char *out, size_t size);

#endif
