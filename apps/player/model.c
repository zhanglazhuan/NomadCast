#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "model.h"
#include "app.h"
#include "esp_log.h"

static const char *TAG = "player_model";

/* Case-insensitive string compare (matches the Files page sort). */
static int str_icmp(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return (int)ca - (int)cb;
        a++; b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* Audio extensions the decoder can open (case-insensitive). */
static bool is_audio_file(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return false;
    ext++;
    static const char *aud[] = { "mp3", "aac", "m4a", "m4b", "ts" };
    for (int i = 0; i < 5; i++) {
        if (str_icmp(ext, aud[i]) == 0) return true;
    }
    return false;
}

static const char *basename_of(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* qsort comparator over a char* array — by basename, case-insensitive. */
static int path_cmp(const void *a, const void *b) {
    const char *const *pa = (const char *const *)a;
    const char *const *pb = (const char *const *)b;
    return str_icmp(basename_of(*pa), basename_of(*pb));
}

/* "/sdcard/music/a.mp3" → "/sdcard/music"; root files → "/sdcard". */
static void dirname_of(const char *path, char *out, int sz) {
    const char *s = strrchr(path, '/');
    if (!s || s == path) {
        snprintf(out, sz, "%s", PLAYER_SD_ROOT);
        return;
    }
    int len = (int)(s - path);
    if (len >= sz) len = sz - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

void player_model_init(struct PlayerApp* app) {
    app->model = (PlayerModel*)calloc(1, sizeof(PlayerModel));
    if (!app->model) {
        ESP_LOGE(TAG, "model alloc failed");
        return;
    }
    strcpy(app->model->current_dir, PLAYER_SD_ROOT);
    app->model->current_page = 0;
    app->model->queue_index = -1;
    app->model->loop_mode = PLAYER_LOOP_SEQUENTIAL;
    ESP_LOGI(TAG, "init done");
}

void player_model_deinit(struct PlayerApp* app) {
    if (app->model) {
        player_model_clear_queue(app);
        free(app->model);
        app->model = NULL;
    }
    ESP_LOGI(TAG, "deinit done");
}

void player_model_clear_queue(struct PlayerApp* app) {
    if (!app || !app->model) return;
    PlayerModel *m = app->model;
    for (int i = 0; i < m->queue_count; i++) free(m->queue[i]);
    free(m->queue);
    m->queue = NULL;
    m->queue_count = 0;
    m->queue_index = -1;
}

void player_model_build_queue(struct PlayerApp* app, const char *path) {
    if (!app || !app->model || !path) return;
    PlayerModel *m = app->model;

    player_model_clear_queue(app);

    char dir[PLAYER_PATH_MAX];
    dirname_of(path, dir, sizeof(dir));

    DIR *d = opendir(dir);
    if (!d) return;

    int cap = 32, n = 0;
    char **list = (char **)malloc(sizeof(char *) * cap);
    if (!list) { closedir(d); return; }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!is_audio_file(de->d_name)) continue;
        /* dir (≤255) + '/' + d_name (≤255) can exceed PLAYER_PATH_MAX, so size
         * the buffer for the worst case to avoid truncating long paths. */
        char full[PLAYER_PATH_MAX * 2 + 2];
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        if (n == cap) {
            cap *= 2;
            char **tmp = (char **)realloc(list, sizeof(char *) * cap);
            if (!tmp) break;
            list = tmp;
        }
        char *dup = strdup(full);
        if (!dup) continue;
        list[n++] = dup;
    }
    closedir(d);

    if (n == 0) { free(list); return; }

    qsort(list, n, sizeof(char *), path_cmp);

    m->queue = list;
    m->queue_count = n;
    m->queue_index = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(list[i], path) == 0) { m->queue_index = i; break; }
    }
    /* The tapped path should always be present; fall back to the head. */
    if (m->queue_index < 0) m->queue_index = 0;

    ESP_LOGI(TAG, "queue built: %d files in %s (index %d)", n, dir, m->queue_index);
}
