#include "identity.h"
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "mbedtls/sha256.h"
#include "server_config.h"

static bool decimal_u64(const char *s, uint64_t *out)
{
    if (!s || !s[0]) return false;
    uint64_t value = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9' || value > (UINT64_MAX - (unsigned)(*s - '0')) / 10)
            return false;
        value = value * 10 + (unsigned)(*s - '0');
    }
    *out = value;
    return true;
}

uint64_t podcast_json_u64(const cJSON *object, const char *field)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(object, field);
    uint64_t value = 0;
    if (cJSON_IsString(j)) return decimal_u64(j->valuestring, &value) ? value : 0;
    if (cJSON_IsNumber(j) && isfinite(j->valuedouble) && j->valuedouble >= 0 &&
        j->valuedouble <= 9007199254740991.0 && floor(j->valuedouble) == j->valuedouble)
        return (uint64_t)j->valuedouble;
    return 0;
}

bool podcast_json_add_u64(cJSON *object, const char *field, uint64_t value)
{
    char text[21];
    snprintf(text, sizeof(text), "%" PRIu64, value);
    return cJSON_AddStringToObject(object, field, text) != NULL;
}

podcast_key_t podcast_key_apple(uint64_t value)
{
    podcast_key_t key = PODCAST_KEY_NONE;
    if (value) snprintf(key.text, sizeof(key.text), "apple-%" PRIu64, value);
    return key;
}

podcast_key_t podcast_key_parse(const char *text)
{
    podcast_key_t key = PODCAST_KEY_NONE;
    if (!text || strlen(text) >= sizeof(key.text)) return key;
    if (strncmp(text, "apple-", 6) == 0) {
        uint64_t value;
        if (!decimal_u64(text + 6, &value)) return key;
        key = podcast_key_apple(value);
        return strcmp(key.text, text) == 0 ? key : PODCAST_KEY_NONE;
    }
    size_t prefix = strncmp(text, "ep-", 3) == 0 ? 3 :
                    strncmp(text, "rss-", 4) == 0 ? 4 :
                    strncmp(text, "local-", 6) == 0 ? 6 : 0;
    if (!prefix || strlen(text + prefix) != 64) return key;
    for (const char *p = text + prefix; *p; ++p)
        if (!(*p >= '0' && *p <= '9') && !(*p >= 'a' && *p <= 'f')) return key;
    memcpy(key.text, text, strlen(text) + 1);
    return key;
}

static podcast_key_t hashed_key(const char *prefix, const char *domain,
                                 const char *channel, const char *identity)
{
    podcast_key_t key = PODCAST_KEY_NONE;
    if (!identity || !identity[0]) return key;
    mbedtls_sha256_context ctx;
    unsigned char digest[32];
    mbedtls_sha256_init(&ctx);
    int rc = mbedtls_sha256_starts(&ctx, 0);
    if (!rc) rc = mbedtls_sha256_update(&ctx, (const unsigned char *)domain, strlen(domain) + 1);
    if (!rc) rc = mbedtls_sha256_update(&ctx, (const unsigned char *)channel, strlen(channel) + 1);
    if (!rc) rc = mbedtls_sha256_update(&ctx, (const unsigned char *)identity, strlen(identity));
    if (!rc) rc = mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    if (rc) return key;
    size_t n = strlen(prefix);
    memcpy(key.text, prefix, n);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
        key.text[n + i * 2] = hex[digest[i] >> 4];
        key.text[n + i * 2 + 1] = hex[digest[i] & 15];
    }
    return key;
}

podcast_key_t podcast_key_rss(const char *url) { return hashed_key("rss-", "rss", "", url); }
podcast_key_t podcast_key_local(const char *dir) { return hashed_key("local-", "local", "", dir); }
podcast_key_t podcast_key_episode(podcast_key_t channel, const char *guid, const char *url)
{
    if (!podcast_key_is_channel(channel)) return PODCAST_KEY_NONE;
    return guid && guid[0] ? hashed_key("ep-", "guid", channel.text, guid) :
                           hashed_key("ep-", "url", channel.text, url);
}

static int hex_digit(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool podcast_identity_source_url(const char *url, char *out, size_t size)
{
    const char *prefix = NOMADCAST_SERVER_BASE "/api/raw?url=";
    if (!url || !out || !size) return false;
    bool encoded = strncmp(url, prefix, strlen(prefix)) == 0;
    const char *p = encoded ? url + strlen(prefix) : url;
    size_t n = 0;
    for (; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (encoded && c == '%') {
            if (!p[1] || !p[2]) return false;
            int hi = hex_digit((unsigned char)p[1]), lo = hex_digit((unsigned char)p[2]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) return false;
            c = (unsigned char)((hi << 4) | lo); p += 2;
        }
        if (n + 1 >= size) return false;
        out[n++] = (char)c;
    }
    out[n] = '\0';
    return true;
}

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static void *podcast_json_allocate(size_t size){return heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
#endif
void podcast_json_init(void){
#ifdef ESP_PLATFORM
    cJSON_Hooks hooks={.malloc_fn=podcast_json_allocate,.free_fn=free};cJSON_InitHooks(&hooks);
#endif
}
