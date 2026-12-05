/* Rebuildable API/artwork caches only. Durable podcast metadata belongs to
 * podcast_store and playback_store (SQLite under MEDIA_DB_ROOT). */
#include "cache.h"
#include "server_config.h"
#include <stdio.h>
#include <inttypes.h>
#include <limits.h>
#include "app.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#include <direct.h>
#define mkdir_p(p) _mkdir(p)
#elif defined(ESP_PLATFORM)
#include <unistd.h>
#include <dirent.h>
#include "esp_log.h"
#define mkdir_p(p) mkdir(p, 0755)
#else
#include <unistd.h>
#define mkdir_p(p) mkdir(p, 0755)
#endif

/* ── Platform-agnostic logging ────────────────────────────────────────────── */
#ifdef ESP_PLATFORM
static const char *T_CACHE = "cache";
#define CACHE_LOGI(...) ESP_LOGI(T_CACHE, __VA_ARGS__)
#define CACHE_LOGW(...) ESP_LOGW(T_CACHE, __VA_ARGS__)
#define CACHE_LOGE(...) ESP_LOGE(T_CACHE, __VA_ARGS__)
#else
#define CACHE_LOGI(...) printf(__VA_ARGS__)
#define CACHE_LOGW(...) fprintf(stderr, __VA_ARGS__)
#define CACHE_LOGE(...) fprintf(stderr, __VA_ARGS__)
#endif

/* forward decl — defined in the artwork section below, called from cache_init() */
#ifdef ESP_PLATFORM
static void artwork_cache_migrate(void);
#endif

#define CACHE_DIR      PODCAST_CACHE_DIR
#define META_FILE      PODCAST_CACHE_DIR "/meta.json"
#define CHART_FILE     PODCAST_CACHE_DIR "/chart.json"
#define LOOKUP_FILE    PODCAST_CACHE_DIR "/lookup.json"

/* ── per-type state ──────────────────────────────────────────────────────── */

static struct {
    bool   valid;
    time_t saved_at;
} g_entries[CACHE_COUNT];

/* Storefront code the chart cache was fetched for (persisted in meta.json). */
static char g_chart_country[8] = "";

/* ── helpers ──────────────────────────────────────────────────────────────── */

static void ensure_dir(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir_p(tmp); *p = '/'; }
    }
    mkdir_p(tmp);
}

static const char *file_for(cache_type_t type) {
    switch (type) {
        case CACHE_CHART:  return CHART_FILE;
        case CACHE_LOOKUP: return LOOKUP_FILE;
        default:           return NULL;
    }
}

static const char *key_for(cache_type_t type) {
    switch (type) {
        case CACHE_CHART:  return "chart_at";
        case CACHE_LOOKUP: return "lookup_at";
        default:           return NULL;
    }
}

/* ── Shared JSON helpers (used by download & playback sections below) ───── */

static __attribute__((unused)) bool json_get_str(const char *json, const char *key, char *out, int max) {
    char search[64]; snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char *p = strstr(json, search);
    if (!p) return false;
    p += strlen(search);
    int i = 0;
    while (*p && *p != '"' && i < max - 1) {
        if (*p == '\\') p++;
        if (*p) out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

static __attribute__((unused)) void json_write_str(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fputc('\\', f);
        fputc(*s, f);
    }
    fputc('"', f);
}

/* ── meta.json read/write ────────────────────────────────────────────────── */

static void meta_read(void) {
    FILE *f = fopen(META_FILE, "r");
    if (!f) return;

    char buf[512] = "";
    int len = (int)fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (len <= 0) return;
    buf[len] = '\0';

    time_t now = time(NULL);
    for (int t = 0; t < CACHE_COUNT; t++) {
        const char *key = key_for(t);
        if (!key) continue;

        char search[64];
        snprintf(search, sizeof(search), "\"%s\":", key);
        const char *p = strstr(buf, search);
        if (!p) continue;

        p += strlen(search);
        long long val = atoll(p);
        if (val > 0 && (now - (time_t)val) < CACHE_TTL_SECONDS) {
            g_entries[t].valid = true;
            g_entries[t].saved_at = (time_t)val;
        }
    }

    {
        const char *p = strstr(buf, "\"chart_country\":\"");
        if (p) {
            p += strlen("\"chart_country\":\"");
            int i = 0;
            while (*p && *p != '"' && i < (int)sizeof(g_chart_country) - 1)
                g_chart_country[i++] = *p++;
            g_chart_country[i] = '\0';
        }
    }
}

static void meta_write(void) {
    ensure_dir(CACHE_DIR);
    FILE *f = fopen(META_FILE, "w");
    if (!f) return;

    fprintf(f, "{\"chart_at\":%lld,\"lookup_at\":%lld,\"chart_country\":\"%s\",\"ttl\":%d}\n",
            (long long)g_entries[CACHE_CHART].saved_at,
            (long long)g_entries[CACHE_LOOKUP].saved_at,
            g_chart_country,
            CACHE_TTL_SECONDS);
    fclose(f);
}

/* ── public API ──────────────────────────────────────────────────────────── */

void cache_init(void) {
    memset(g_entries, 0, sizeof(g_entries));
    ensure_dir(CACHE_DIR);
    meta_read();
#ifdef ESP_PLATFORM
    artwork_cache_migrate();
#endif
    CACHE_LOGI("[CACHE] chart=%s lookup=%s\n",
               g_entries[CACHE_CHART].valid  ? "valid" : "stale",
               g_entries[CACHE_LOOKUP].valid ? "valid" : "stale");
}

bool cache_is_valid(cache_type_t type) {
    return (type < CACHE_COUNT) && g_entries[type].valid;
}

char *cache_load(cache_type_t type, int *out_len) {
    *out_len = 0;
    const char *path = file_for(type);
    if (!path) return NULL;

    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 10 * 1024 * 1024) { fclose(f); return NULL; }

    char *buf = (char *)malloc(sz + 1);
    if (!buf) { fclose(f); return NULL; }

    size_t read = fread(buf, 1, sz, f);
    fclose(f);
    if (read != (size_t)sz) { free(buf); return NULL; }

    buf[sz] = '\0';
    *out_len = (int)sz;
    CACHE_LOGI("[CACHE] Loaded %s: %d bytes\n", path, (int)sz);
    return buf;
}

bool cache_save(cache_type_t type, const char *data, int len) {
    if (!data || len <= 0) return false;
    const char *path = file_for(type);
    if (!path) return false;

    ensure_dir(CACHE_DIR);

    FILE *f = fopen(path, "wb");
    if (!f) { CACHE_LOGE("[CACHE] Cannot write %s\n", path); return false; }

    size_t written = fwrite(data, 1, len, f);
    fclose(f);
    if (written != (size_t)len) { CACHE_LOGE("[CACHE] Write incomplete %s\n", path); return false; }

    if (type < CACHE_COUNT) {
        g_entries[type].valid = true;
        g_entries[type].saved_at = time(NULL);
    }
    meta_write();
    CACHE_LOGI("[CACHE] Saved %s: %d bytes\n", path, len);
    return true;
}

void cache_invalidate(cache_type_t type) {
    if (type >= CACHE_COUNT) return;
    g_entries[type].valid = false;
    g_entries[type].saved_at = 0;
    if (type == CACHE_CHART) g_chart_country[0] = '\0';
    meta_write();
    CACHE_LOGW("[CACHE] Invalidated type %d\n", (int)type);
}

void cache_purge(cache_type_t type) {
    const char *path = file_for(type);
    if (!path) return;
    cache_invalidate(type);
    unlink(path);
    CACHE_LOGW("[CACHE] Purged %s\n", path);
}

/* ── Chart cache country tracking ─────────────────────────────────────────── */

void cache_chart_set_country(const char *country) {
    if (!country) { g_chart_country[0] = '\0'; return; }
    snprintf(g_chart_country, sizeof(g_chart_country), "%s", country);
}

bool cache_chart_matches(const char *country) {
    if (!country || !g_chart_country[0]) return false;
    return strcmp(g_chart_country, country) == 0;
}

/* ── Lookup KV cache ─────────────────────────────────────────────────────── */

#define LOOKUP_ITEMS_DIR CACHE_DIR "/lookup_items"

char *cache_load_lookup_item(uint64_t cid, int *out_len) {
    *out_len = 0;
    char path[256];
    snprintf(path, sizeof(path), LOOKUP_ITEMS_DIR "/%" PRIu64 ".json", cid);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long size = ftell(f); rewind(f);
    if (size <= 0 || size > 65536) { fclose(f); return NULL; }
    char *body = malloc((size_t)size + 1);
    if (!body) { fclose(f); return NULL; }
    bool ok = fread(body, 1, (size_t)size, f) == (size_t)size;
    fclose(f); body[size] = 0;
    cJSON *item = ok ? cJSON_Parse(body) : NULL;
    ok = item && podcast_json_u64(item, "collectionId") == cid;
    cJSON_Delete(item);
    if (!ok) { free(body); return NULL; }
    *out_len = (int)size;
    return body;
}

bool cache_save_lookup_item(uint64_t cid, const char *data, int len) {
    if (!cid || !data || len <= 0 || len > 65536) return false;
    cJSON *item = cJSON_ParseWithLength(data, (size_t)len);
    bool valid = item && podcast_json_u64(item, "collectionId") == cid;
    cJSON_Delete(item);
    if (!valid) return false;
    ensure_dir(LOOKUP_ITEMS_DIR);
    char path[256];
    snprintf(path, sizeof(path), LOOKUP_ITEMS_DIR "/%" PRIu64 ".json", cid);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, (size_t)len, f) == (size_t)len;
    if (fclose(f) != 0) ok = false;
    return ok;
}

/* ── Artwork cache ────────────────────────────────────────────────────────── */

#define ARTWORK_DIR PODCAST_CACHE_DIR "/artwork"
#define ARTWORK_VERSION 2

#ifdef ESP_PLATFORM
/* iTunes artwork URLs carry a size/format token as the final path segment,
 * e.g. ".../600x600bb.jpg" (artworkUrl600) or ".../100x100bb.png"
 * (artworkUrl100). Served as-is, both break our 60×60 card cover:
 *   - the .png variant is PNG bytes, but we save it under a ".jpg" name, so the
 *     filename lies about the content;
 *   - 600×600 (and even 100×100 PNG decoded to ARGB8888) exceeds the LVGL image
 *     cache, so the decoded image can't be cached and LVGL re-decodes it on
 *     every scroll frame → lag + placeholder flicker.
 * iTunes serves the same art at any size/format; rewrite the final token to
 * "60x60bb.jpg" (== CARD_COVER_SZ) so TJPGD decodes a ~7 KB RGB565 image that
 * stays cached and scrolls smoothly. */
static void artwork_url_rewrite(char *url) {
    char *dot = strrchr(url, '.');
    if (!dot) return;

    /* Expect the "{W}x{H}bb.{ext}" token: "bb" sits just before the extension. */
    if (dot - url < 3 || dot[-1] != 'b' || dot[-2] != 'b') return;

    /* Walk back over the height digits to the token's 'x' separator. */
    char *h = dot - 3;                        /* last height digit */
    while (h > url && h[-1] >= '0' && h[-1] <= '9') h--;
    if (h == url || h[-1] != 'x') return;

    /* Walk back over the width digits to the token start. */
    char *w = h - 2;
    while (w > url && w[-1] >= '0' && w[-1] <= '9') w--;

    /* "60x60bb.jpg" is never longer than any "{W}x{H}bb.{ext}" token. */
    snprintf(w, strlen(w) + 1, "60x60bb.jpg");
}

/* Wipe artwork cached by an older firmware (different size/format) so it is
 * re-fetched with the current small-JPEG URL. Runs once per version bump. */
static void artwork_cache_migrate(void) {
    char ver_path[256];
    snprintf(ver_path, sizeof(ver_path), ARTWORK_DIR "/version");

    int ver = 0;
    FILE *f = fopen(ver_path, "rb");
    if (f) {
        char line[16] = "";
        if (fgets(line, sizeof(line), f)) ver = atoi(line);
        fclose(f);
    }
    if (ver == ARTWORK_VERSION) return;

    ensure_dir(ARTWORK_DIR);

    DIR *d = opendir(ARTWORK_DIR);
    if (d) {
        struct dirent *de;
        char path[320];
        while ((de = readdir(d)) != NULL) {
            size_t len = strlen(de->d_name);
            if (len < 5 || strcmp(de->d_name + len - 4, ".jpg") != 0) continue;
            snprintf(path, sizeof(path), ARTWORK_DIR "/%s", de->d_name);
            unlink(path);
        }
        closedir(d);
    }

    f = fopen(ver_path, "wb");
    if (f) { fprintf(f, "%d\n", ARTWORK_VERSION); fclose(f); }
    CACHE_LOGI("[CACHE] Artwork cache migrated to v%d\n", ARTWORK_VERSION);
}
#endif /* ESP_PLATFORM */

bool cache_artwork_exists(uint64_t collection_id) {
    char path[256];
    snprintf(path, sizeof(path), ARTWORK_DIR "/%" PRIu64 ".jpg", collection_id);
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return true; }
    return false;
}

bool cache_artwork_download(uint64_t collection_id, const char *url) {
    if (!url || !url[0]) return false;
    if (cache_artwork_exists(collection_id)) return true;

    char path[256];
    snprintf(path, sizeof(path), ARTWORK_DIR "/%" PRIu64 ".jpg", collection_id);
    ensure_dir(ARTWORK_DIR);

#ifdef ESP_PLATFORM
    extern bool http_download_to_file(const char *download_url, const char *file_path,
                                      bool (*progress_cb)(int, int, int));

    /* Fetch a small JPEG (not the raw iTunes token) so the saved ".jpg" is real
     * JPEG that TJPGD decodes cheaply into the image cache. */
    char art_url[512];
    snprintf(art_url, sizeof(art_url), "%s", url);
    artwork_url_rewrite(art_url);

    /* Artwork is an image → use /api/raw (raw byte passthrough). /api/play
     * transcodes its input as audio and returns an empty body for images. */
    char proxy_url[1536];
    char *w = proxy_url;
    const char *base = NOMADCAST_SERVER_BASE "/api/raw?url=";
    while (*base) *w++ = *base++;
    for (const char *p = art_url; *p && (w - proxy_url) < (int)sizeof(proxy_url) - 4; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '%' || c == '#' || c == '?' || c == '&' || c == ' ' || c == '+')
            w += snprintf(w, 4, "%%%02X", c);
        else
            *w++ = c;
    }
    *w = '\0';
    bool ok = http_download_to_file(proxy_url, path, NULL);
    if (ok) {
        CACHE_LOGI("[CACHE] Artwork saved: %s", path);
    } else {
        CACHE_LOGE("[CACHE] Artwork download failed: %s → %s", url, path);
    }
    return ok;
#else
    return false;
#endif
}
