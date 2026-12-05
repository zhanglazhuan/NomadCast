/**
 * @file backend.c
 * @brief Simple podcast backend — Apple Charts API only, sync HTTP
 *
 * No threads, no batch lookup, no filtering. Just fetches chart data
 * and converts to bk_channel_t list. Caller (controller) imports into model.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>

#include "backend.h"
#include "i_http_client.h"
#include "cJSON.h"
#include "cache.h"
#include "hal.h"

/* ── Platform-agnostic logging ────────────────────────────────────────────── */
#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_heap_caps.h"
static const char *T_BK = "podcast_bk";

#define BK_LOGI(...) ESP_LOGI(T_BK, __VA_ARGS__)
#define BK_LOGW(...) ESP_LOGW(T_BK, __VA_ARGS__)
#define BK_LOGE(...) ESP_LOGE(T_BK, __VA_ARGS__)
#else
#define BK_LOGI(...) printf(__VA_ARGS__)
#define BK_LOGW(...) fprintf(stderr, __VA_ARGS__)
#define BK_LOGE(...) fprintf(stderr, __VA_ARGS__)
#endif

#define ITUNES_SEARCH_URL   "https://itunes.apple.com/search"
#define ITUNES_LOOKUP_URL   "https://itunes.apple.com/lookup"

/* ── Helpers ──────────────────────────────────────────────────────────────── */

static void safe_str(char *dst, const char *src, int max)
{
    if (!dst || !src || max <= 0) return;
    int i;
    for (i = 0; i < max - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static void js_str(cJSON *obj, const char *key, char *dst, int max)
{
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (item && item->type == cJSON_String && item->valuestring)
        safe_str(dst, item->valuestring, max);
    else dst[0] = '\0';
}

static int js_int(cJSON *obj, const char *key, int def)
{
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (!item) return def;
    if (item->type == cJSON_Number) return (int)item->valuedouble;
    if (item->type == cJSON_String && item->valuestring) return atoi(item->valuestring);
    return def;
}

static int snprintf_safe(char *buf, int sz, const char *fmt, ...)
{
    int r; va_list a; va_start(a, fmt);
    r = vsnprintf(buf, sz, fmt, a); va_end(a);
    if (sz > 0) buf[sz - 1] = '\0';
    return r;
}

static char *url_encode(const char *str)
{
    int len = (int)strlen(str);
    char *out = (char *)malloc(len * 3 + 1);
    if (!out) return NULL;
    int j = 0;
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)str[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            out[j++] = (char)c;
        else if (c == ' ') out[j++] = '+';
        else { out[j++] = '%'; out[j++] = "0123456789ABCDEF"[c >> 4];
               out[j++] = "0123456789ABCDEF"[c & 0xF]; }
    }
    out[j] = '\0';
    return out;
}

/* ── Init ─────────────────────────────────────────────────────────────────── */

void backend_init(void) {
    http_client_init();
}
void backend_deinit(void) { http_client_deinit(); }

/* ── Chart API: get top podcasts via iTunes Search ──────────────────── */

int backend_fetch_chart(bk_channel_t **out_channels, const char *country, int limit, int genre_id)
{
    *out_channels = NULL;

    int body_len = 0;
    char *body = NULL;

    for (int attempt = 0; attempt < 2; attempt++) {
        if (!body) {
            if (attempt == 0 && cache_is_valid(CACHE_CHART) && cache_chart_matches(country)) {
                body = cache_load(CACHE_CHART, &body_len);
                if (body) {
                    BK_LOGI("[BACKEND] chart from cache: %d bytes\n", body_len);
                }
            }
        }

        if (!body) {
            if (limit <= 0) limit = 50;
            char url[1024];
            int status = 0;
            if (genre_id > 0)
                snprintf_safe(url, sizeof(url),
                         "%s/api/charts/full?country=%s&limit=%d&genre=%d",
                         PODCAST_SERVER, country ? country : "cn", limit, genre_id);
            else
                snprintf_safe(url, sizeof(url),
                         "%s/api/charts/full?country=%s&limit=%d",
                         PODCAST_SERVER, country ? country : "cn", limit);
            body = http_get_sync(url, &status, &body_len);
            if (status == 0) {
                BK_LOGW("[BACKEND] chart: server unreachable\n");
            } else {
                BK_LOGI("[BACKEND] chart HTTP status=%d body_len=%d\n", status, body_len);
            }
            if (!body || status != 200) {
                if (body) http_free_response_body(body);
                return 0;
            }
            cache_chart_set_country(country);
            cache_save(CACHE_CHART, body, body_len);
        }

        cJSON *root = cJSON_Parse(body);
        if (!root) {
            const char *err = cJSON_GetErrorPtr();
            BK_LOGE("cJSON fail at offset %d/%d, ctx='%.4s' — purging cache\n",
                    err ? (int)(err - body) : -1, body_len, body ? body : "(nil)");
            cache_purge(CACHE_CHART);  /* delete file + invalidate in-memory */
            http_free_response_body(body);
            body = NULL;
            continue;  /* retry → will go to HTTP */
        }

        /* ── Parse succeeded ──────────────────────────────────────────── */
        cJSON *feed   = cJSON_GetObjectItem(root, "feed");
        cJSON *results = feed ? cJSON_GetObjectItem(feed, "results") : NULL;
        int count = results ? cJSON_GetArraySize(results) : 0;
        if (count <= 0) { cJSON_Delete(root); http_free_response_body(body); return 0; }

        BK_LOGI("alloc %d channels, struct size=%u, total=%u\n",
                 count, (unsigned)sizeof(bk_channel_t), (unsigned)(count * sizeof(bk_channel_t)));
#ifdef ESP_PLATFORM
        BK_LOGI("free heap: internal=%u PSRAM=%u\n",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        bk_channel_t *albums = (bk_channel_t *)heap_caps_calloc(count, sizeof(bk_channel_t), MALLOC_CAP_SPIRAM);
#else
        bk_channel_t *albums = calloc((size_t)count, sizeof(*albums));
#endif
        if (!albums) {
            BK_LOGE("calloc failed!\n");
            cJSON_Delete(root);
            http_free_response_body(body);
            return 0;
        }
        int valid_count = 0;
        for (int i = 0; i < count; i++) {
            cJSON *item = cJSON_GetArrayItem(results, i);
            uint64_t collection_id = podcast_json_u64(item, "id");
            if (!collection_id) continue;
            bk_channel_t *a = &albums[valid_count++];
            a->collection_id = collection_id;
            js_str(item, "name", a->title, BK_MAX_TITLE);
            js_str(item, "artistName", a->artist, BK_MAX_ARTIST);
            js_str(item, "artworkUrl100", a->artwork_url, BK_MAX_URL);
            js_str(item, "feedUrl", a->feed_url, BK_MAX_URL);
            if (!a->feed_url[0]) js_str(item, "url", a->feed_url, BK_MAX_URL);
            js_str(item, "primaryGenreName", a->genre, 64);
            if (!a->genre[0]) {
                cJSON *genres = cJSON_GetObjectItem(item, "genres");
                if (genres && cJSON_IsArray(genres)) {
                    cJSON *g0 = cJSON_GetArrayItem(genres, 0);
                    js_str(g0, "name", a->genre, 64);
                }
            }
            a->episode_count = js_int(item, "trackCount", 0);
            js_str(item, "releaseDate", a->release_date, sizeof(a->release_date));
        }

        *out_channels = albums;
        cJSON_Delete(root);
        http_free_response_body(body);
        return valid_count;
    }

    return 0;  /* both attempts exhausted */
}

/* ── Search API ───────────────────────────────────────────────────────────── */

int backend_search_podcasts_sync(bk_channel_t **out_channels, const char *keyword,
                                  const char *country, int limit)
{
    *out_channels = NULL;
    char *enc = url_encode(keyword);
    if (!enc) return 0;

    char url[2048];
    if (limit <= 0) limit = 10;
    snprintf_safe(url, sizeof(url),
             "%s?term=%s&media=podcast&entity=podcast&country=%s&limit=%d",
             ITUNES_SEARCH_URL, enc, country ? country : "cn", limit);
    free(enc);

    int status, body_len;
    char *body = http_get_sync(url, &status, &body_len);
    if (!body || status != 200) { if (body) http_free_response_body(body); return 0; }

    cJSON *root = cJSON_ParseWithLength(body, (size_t)body_len);
    http_free_response_body(body);
    cJSON *results = root ? cJSON_GetObjectItemCaseSensitive(root, "results") : NULL;
    int capacity = cJSON_IsArray(results) ? cJSON_GetArraySize(results) : 0;
    if (capacity > limit) capacity = limit;
    bk_channel_t *albums = capacity > 0 ? calloc((size_t)capacity, sizeof(*albums)) : NULL;
    if (!albums) { cJSON_Delete(root); return 0; }
    int count = 0;
    for (int i = 0; i < capacity; ++i) {
        cJSON *item = cJSON_GetArrayItem(results, i);
        uint64_t collection_id = podcast_json_u64(item, "collectionId");
        if (!collection_id) continue; /* no position-based substitute */
        bk_channel_t *channel = &albums[count++];
        channel->collection_id = collection_id;
        js_str(item, "collectionName", channel->title, sizeof(channel->title));
        js_str(item, "artistName", channel->artist, sizeof(channel->artist));
        js_str(item, "feedUrl", channel->feed_url, sizeof(channel->feed_url));
        js_str(item, "artworkUrl600", channel->artwork_url, sizeof(channel->artwork_url));
        js_str(item, "primaryGenreName", channel->genre, sizeof(channel->genre));
        js_str(item, "releaseDate", channel->release_date, sizeof(channel->release_date));
        channel->episode_count = js_int(item, "trackCount", 0);
    }
    cJSON_Delete(root);
    *out_channels = albums;
    return count;
}

/* ── Batch Lookup (adds trackCount to chart data) ──────────────────────── */

int backend_lookup_batch_sync(const uint64_t *ids, int count, const char *country,
                               bk_channel_t **out_channels)
{
    *out_channels = NULL;
    if (!ids || count <= 0 || count > 50) return 0;
    /* Assemble cached objects structurally: no estimated buffer sizes, JSON
     * string splicing or implicit ID conversion through a double. */
    cJSON *root = cJSON_CreateObject();
    cJSON *results = root ? cJSON_AddArrayToObject(root, "results") : NULL;
    if (!results) { cJSON_Delete(root); return 0; }
    bool all_cached = true;
    for (int i = 0; i < count; ++i) {
        int length;
        char *text = cache_load_lookup_item(ids[i], &length);
        cJSON *item = text ? cJSON_ParseWithLength(text, (size_t)length) : NULL;
        free(text);
        if (!item || !cJSON_AddItemToArray(results, item)) {
            cJSON_Delete(item); all_cached = false; break;
        }
    }
    if (!all_cached) {
        cJSON_Delete(root);
        struct { char ids[1100]; char url[1280]; } *request = calloc(1, sizeof(*request));
        if (!request) return 0;
        int pos = 0;
        for (int i = 0; i < count; ++i)
            pos += snprintf(request->ids + pos, sizeof(request->ids) - (size_t)pos,
                            "%s%" PRIu64, i ? "," : "", ids[i]);
        int written = snprintf(request->url, sizeof(request->url), "%s?id=%s&country=%s",
                               ITUNES_LOOKUP_URL, request->ids, country ? country : "cn");
        if (written < 0 || written >= (int)sizeof(request->url)) { free(request); return 0; }
        int status, length;
        char *body = http_get_sync(request->url, &status, &length);
        free(request);
        root = body && status == 200 ? cJSON_ParseWithLength(body, (size_t)length) : NULL;
        if (body) http_free_response_body(body);
        if (!root) return 0;
        results = cJSON_GetObjectItemCaseSensitive(root, "results");
    }
    int n = cJSON_IsArray(results) ? cJSON_GetArraySize(results) : 0;
    if (n <= 0 || n > 50) { cJSON_Delete(root); return 0; }
    bk_channel_t *albums = calloc((size_t)n, sizeof(*albums));
    if (!albums) { cJSON_Delete(root); return 0; }
    int used = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, results) {
        uint64_t cid = podcast_json_u64(item, "collectionId");
        bool requested = false;
        for (int i = 0; i < count; ++i) if (ids[i] == cid) requested = true;
        if (!cid || !requested) continue;
        bk_channel_t *a = &albums[used++];
        a->collection_id = cid;
        js_str((cJSON *)item, "collectionName", a->title, BK_MAX_TITLE);
        js_str((cJSON *)item, "artistName", a->artist, BK_MAX_ARTIST);
        js_str((cJSON *)item, "feedUrl", a->feed_url, BK_MAX_URL);
        js_str((cJSON *)item, "artworkUrl600", a->artwork_url, BK_MAX_URL);
        if (!a->artwork_url[0]) js_str((cJSON *)item, "artworkUrl100", a->artwork_url, BK_MAX_URL);
        js_str((cJSON *)item, "primaryGenreName", a->genre, sizeof(a->genre));
        a->episode_count = js_int((cJSON *)item, "trackCount", 0);
        js_str((cJSON *)item, "releaseDate", a->release_date, sizeof(a->release_date));
        if (!all_cached) {
            char *text = cJSON_PrintUnformatted(item);
            if (text) { cache_save_lookup_item(cid, text, (int)strlen(text)); free(text); }
        }
    }
    cJSON_Delete(root);
    if (!used) { free(albums); return 0; }
    *out_channels = albums;
    return used;
}

/* ── Stubs for old async API ──────────────────────────────────────────────── */

void backend_search_podcasts(const char *kw, const char *cc, int lim,
                              bk_search_cb_t cb, bk_error_cb_t err, void *ud) { (void)kw; (void)cc; (void)lim; (void)cb; (void)err; (void)ud; }
void backend_get_top_podcasts(const char *cc, int lim, int gid,
                               bk_chart_cb_t cb, bk_error_cb_t err, void *ud) { (void)cc; (void)lim; (void)gid; (void)cb; (void)err; (void)ud; }
void backend_lookup_podcasts_batch(const uint64_t *ids, int n, const char *cc,
                                    bk_channels_cb_t cb, bk_error_cb_t err, void *ud) { (void)ids; (void)n; (void)cc; (void)cb; (void)err; (void)ud; }
