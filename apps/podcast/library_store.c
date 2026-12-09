#include "library_store.h"
#include "app.h"
#include "mp4_remux.h"
#include "podcast_store.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static bool read_u32_at(FILE *f, long off, uint32_t *out) {
    unsigned char b[4];
    if (fseek(f, off, SEEK_SET) != 0)
        return false;
    if (fread(b, 1, 4, f) != 4)
        return false;
    *out = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
    return true;
}

static bool read_u64_at(FILE *f, long off, uint64_t *out) {
    unsigned char b[8];
    if (fseek(f, off, SEEK_SET) != 0)
        return false;
    if (fread(b, 1, 8, f) != 8)
        return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v = (v << 8) | b[i];
    *out = v;
    return true;
}

/* Probe a local .m4a: is it a COMPLETE, playable file, and (optionally) how
 * long is it?  "Complete" means the top-level boxes tile cleanly to EOF — a
 * truncated download has its trailing (mdat) box cut short, so the walk stops
 * before EOF.  Merely finding a moov atom is NOT enough: some encoders put
 * moov at the END (a truncated file then lacks moov), but "fast-start" files
 * put moov at the FRONT, so a partial download of those still has a valid moov
 * and would otherwise look complete.  Walking the box headers is a handful of
 * 8-byte reads + seeks, O(top-level boxes), not O(file size).  duration_sec,
 * when non-NULL, is filled from moov→mvhd (timescale/duration); left 0 if
 * unknown. */
static bool mp4_probe(const char *path, int *duration_sec) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long file_size = ftell(f);
    if (file_size < 8) {
        fclose(f);
        return false;
    }
    if (duration_sec)
        *duration_sec = 0;

    /* Pass 1 — walk the top-level boxes. Find moov (for the duration below)
     * and verify the file is COMPLETE: every box must tile cleanly to EOF.
     * A partial download has its last (mdat) box truncated, so the walk stops
     * short of EOF. Merely "has a moov atom" is not enough — fast-start M4A
     * files put moov at the front, so a partial file still contains moov. */
    long moov_payload = -1, moov_len = 0;
    bool complete = false;
    long off = 0;
    while (off >= 0 && file_size - off >= 8) {
        if (fseek(f, off, SEEK_SET) != 0)
            break;
        unsigned char hdr[8];
        if (fread(hdr, 1, 8, f) != 8)
            break;

        unsigned long size = ((unsigned long)hdr[0] << 24) | ((unsigned long)hdr[1] << 16) |
                             ((unsigned long)hdr[2] << 8) | ((unsigned long)hdr[3]);
        char type[5] = {hdr[4], hdr[5], hdr[6], hdr[7], 0};
        unsigned long hdr_sz = 8;
        if (size == 1) { /* 64-bit extended size */
            unsigned char ext[8];
            if (fread(ext, 1, 8, f) != 8)
                break;
            size = 0;
            for (int i = 0; i < 8; i++)
                size = (size << 8) | ext[i];
            hdr_sz = 16;
        } else if (size == 0) { /* box runs to EOF */
            size = (unsigned long)(file_size - off);
        }
        if (size < hdr_sz)
            break; /* corrupt box header */
        if (size > (unsigned long)(file_size - off))
            break; /* past EOF → truncated */

        if (strcmp(type, "moov") == 0) {
            moov_payload = off + (long)hdr_sz;
            moov_len = (long)(size - hdr_sz);
        }
        off += (long)size;
        if (off == file_size) {
            complete = true;
            break;
        }
    }
    bool has_moov = (moov_payload >= 0) && complete;

    /* Pass 2 — inside moov, find mvhd and read the duration. */
    if (has_moov && duration_sec && moov_len >= 8) {
        long moov_end = moov_payload + moov_len;
        if (moov_end > file_size)
            moov_end = file_size;
        long p = moov_payload;
        while (p >= 0 && moov_end - p >= 8) {
            if (fseek(f, p, SEEK_SET) != 0)
                break;
            unsigned char hdr[8];
            if (fread(hdr, 1, 8, f) != 8)
                break;
            unsigned long size = ((unsigned long)hdr[0] << 24) | ((unsigned long)hdr[1] << 16) |
                                 ((unsigned long)hdr[2] << 8) | ((unsigned long)hdr[3]);
            char type[5] = {hdr[4], hdr[5], hdr[6], hdr[7], 0};
            unsigned long hdr_sz = 8;
            if (size == 1) {
                unsigned char ext[8];
                if (fread(ext, 1, 8, f) != 8)
                    break;
                size = 0;
                for (int i = 0; i < 8; i++)
                    size = (size << 8) | ext[i];
                hdr_sz = 16;
            } else if (size == 0) {
                size = (unsigned long)(moov_end - p);
            }
            if (size < hdr_sz)
                break;
            if (size > (unsigned long)(moov_end - p))
                break;

            if (strcmp(type, "mvhd") == 0) {
                unsigned char ver;
                if (fseek(f, p + 8, SEEK_SET) == 0 && fread(&ver, 1, 1, f) == 1) {
                    uint32_t timescale = 0;
                    uint64_t duration = 0;
                    if (ver == 1) {
                        read_u32_at(f, p + 28, &timescale);
                        read_u64_at(f, p + 32, &duration);
                    } else {
                        uint32_t dur32 = 0;
                        read_u32_at(f, p + 20, &timescale);
                        read_u32_at(f, p + 24, &dur32);
                        duration = dur32;
                    }
                    if (timescale > 0)
                        *duration_sec = (int)(duration / timescale);
                }
                break;
            }
            p += (long)size;
        }
    }

    fclose(f);
    return has_moov;
}

/* Public complete-file check — lets the controller mark a network episode as
 * "downloaded" (green check) without exposing the box parser. Handles both the
 * MP4/M4A container (moov sample table) and the remuxed AAC-ADTS stream. */

bool library_file_complete(const char *path) {
    int committed = audio_file_commit_status(path);
    return committed > 0;
}

int library_file_duration(const char *path) {
    int dur = 0;
    if (mp4_probe(path, &dur))
        return dur;
    if (aac_file_probe(path, &dur))
        return dur;
    return 0;
}

bool library_init(PodcastApp *app) {
    if (!app || !app->model)
        return false;
    app->model->local_sd_mounted = true;
    Channel *channels = calloc(PODCAST_STORE_PAGE, sizeof(*channels));
    if (!channels)
        return false;
    int count = 0, total = 0;
    bool ok = podcast_store_channels_page(-1, 0, PODCAST_STORE_PAGE, channels, &count, &total);
    printf("[library] init: local_channels=%d total=%d needs_rescan=%d\n", count, total,
           media_db_needs_rescan() ? 1 : 0);
    if (ok) {
        free(app->model->local_channels);
        app->model->local_channels = channels;
        app->model->local_channel_count = count;
        app->model->local_has_content = total > 0;
    } else
        free(channels);
    return ok;
}
int library_duration_for_path(PodcastApp *app, const char *path) {
    if (!app || !app->model || !path)
        return 0;
    for (int i = 0; i < app->model->current_channel_episode_count; i++) {
        Episode *e = &app->model->current_channel_episodes[i];
        if (!strcmp(e->file_path, path))
            return e->duration_sec;
    }
    return 0;
}
void library_update_duration(PodcastApp *app, podcast_key_t id, int duration) {
    (void)app;
    podcast_store_update_metadata(id, duration, NULL);
}
void library_update_pub_date(PodcastApp *app, podcast_key_t id, const char *date) {
    (void)app;
    podcast_store_update_metadata(id, 0, date);
}
bool library_remove_episode(PodcastApp *app, podcast_key_t id) {
    return podcast_store_remove_episode(id) && library_init(app);
}
