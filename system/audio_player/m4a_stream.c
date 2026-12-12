/* Production adapter of debug/t_m4a's validated HTTP -> MP4 -> AAC -> PCM path.
 * No WiFi initialization, SD file, codec hardware or I2S ownership here. */
#include "m4a_stream.h"
#include "esp_aac_dec.h"
#include "esp_extractor.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mp4_extractor.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "http_source.h"
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "m4a_stream";

/* ── Local file source ────────────────────────────────────────────────────
 * Mirrors http_source's callback signatures (see http_source.h) so the same
 * esp_extractor demux path can feed off an SD file instead of a socket.  This
 * is how local .m4a/.mp4/.m4b reach esp_aac_dec (aac_plus_enable) rather than
 * ADF's precompiled PVMP4 aac_decoder, which crashes on HE-AAC/SBR. */
typedef struct {
    FILE *fp;
    uint32_t position;
    uint32_t total_size;
    bool size_known;
} file_source_ctx_t;

static esp_err_t file_source_open(file_source_ctx_t *ctx, const char *path) {
    ctx->fp = fopen(path, "rb");
    if (!ctx->fp)
        return ESP_FAIL;
    if (fseek(ctx->fp, 0, SEEK_END) == 0) {
        long sz = ftell(ctx->fp);
        if (sz >= 0) {
            ctx->total_size = (uint32_t)sz;
            ctx->size_known = true;
        }
        fseek(ctx->fp, 0, SEEK_SET);
    }
    ctx->position = 0;
    return ESP_OK;
}

static void file_source_close(file_source_ctx_t *ctx) {
    if (ctx->fp) {
        fclose(ctx->fp);
        ctx->fp = NULL;
    }
}

static int file_source_read(void *buffer, uint32_t size, void *opaque) {
    file_source_ctx_t *ctx = (file_source_ctx_t *)opaque;
    if (!ctx || !ctx->fp)
        return -1;
    size_t n = fread(buffer, 1, size, ctx->fp);
    if (n == 0 && ferror(ctx->fp))
        return -1;
    ctx->position += (uint32_t)n;
    return (int)n;
}

static int file_source_seek(uint32_t position, void *opaque) {
    file_source_ctx_t *ctx = (file_source_ctx_t *)opaque;
    if (!ctx || !ctx->fp)
        return -1;
    if (fseek(ctx->fp, (long)position, SEEK_SET) != 0)
        return -1;
    ctx->position = position;
    return 0;
}

static uint32_t file_source_size(void *opaque) {
    file_source_ctx_t *ctx = (file_source_ctx_t *)opaque;
    return ctx->size_known ? ctx->total_size : 0;
}

typedef struct {
    http_source_ctx_t http;
    file_source_ctx_t file;
    bool is_file;
    esp_extractor_handle_t extractor;
    esp_extractor_stream_info_t track;
    void *decoder;
    uint8_t *pcm;
    uint32_t capacity;
    int start_sec;
    int rate, channels;
    int64_t started_us;
    bool registered, prepared, eos, first_pcm;
    atomic_bool cancelled, format_ready;
} m4a_stream_ctx_t;

bool m4a_stream_is_url(const char *url) {
    if (!url || (strncmp(url, "https://", 8) && strncmp(url, "http://", 7)))
        return false;
    size_t length = strcspn(url, "?#");
    if (length < 4)
        return false;
    const char *ext = url + length - 4;
    return !strncasecmp(ext, ".m4a", 4) || !strncasecmp(ext, ".m4b", 4) || !strncasecmp(ext, ".mp4", 4);
}
static bool cancelled(void *arg) { return atomic_load(&((m4a_stream_ctx_t *)arg)->cancelled); }
void m4a_stream_cancel(audio_element_handle_t element) {
    if (element) {
        m4a_stream_ctx_t *ctx = audio_element_getdata(element);
        atomic_store(&ctx->cancelled, true);
    }
}
void m4a_stream_format_ready(audio_element_handle_t element, bool ready) {
    m4a_stream_ctx_t *ctx = audio_element_getdata(element);
    if (ready)
        atomic_store(&ctx->format_ready, true);
    else
        atomic_store(&ctx->cancelled, true);
}
static esp_err_t stream_open(audio_element_handle_t element) {
    /* ADF waits for open() on the caller. All network/parse work must instead
     * happen in process(), after pipeline_run() has returned to the UI. */
    (void)element;
    return ESP_OK;
}
static int prepare(audio_element_handle_t element, m4a_stream_ctx_t *ctx) {
    ctx->started_us = esp_timer_get_time();
    if (cancelled(ctx))
        return AEL_IO_ABORT;
    const char *uri = audio_element_get_uri(element);
    ctx->is_file = strncmp(uri, "http", 4) != 0;
    if (ctx->is_file) {
        if (file_source_open(&ctx->file, uri) != ESP_OK)
            return AEL_IO_FAIL;
    } else if (http_source_open_ex(&ctx->http, uri, cancelled, ctx) != ESP_OK) {
        return cancelled(ctx) ? AEL_IO_ABORT : AEL_IO_FAIL;
    }
    if (esp_mp4_extractor_register() != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "extractor register failed");
        return AEL_IO_FAIL;
    }
    ctx->registered = true;
    esp_extractor_config_t config = {
        .type = ESP_EXTRACTOR_TYPE_MP4,
        .extract_mask = ESP_EXTRACT_MASK_AUDIO,
        .in_read_cb = ctx->is_file ? file_source_read : http_source_read,
        .in_seek_cb = ctx->is_file ? file_source_seek : http_source_seek,
        .in_size_cb = ctx->is_file ? file_source_size : (ctx->http.size_known ? http_source_size : NULL),
        .in_ctx = ctx->is_file ? (void *)&ctx->file : (void *)&ctx->http,
        .out_pool_size = 64 * 1024,
    };
    esp_extractor_err_t xret = esp_extractor_open(&config, &ctx->extractor);
    if (xret != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "extractor_open failed: %d (internal_free=%u largest=%u)", (int)xret,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        return cancelled(ctx) ? AEL_IO_ABORT : AEL_IO_FAIL;
    }
    xret = esp_extractor_parse_stream(ctx->extractor);
    if (xret != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "extractor_parse failed: %d (http_failed=%d)", (int)xret, ctx->http.failed);
        return cancelled(ctx) ? AEL_IO_ABORT : AEL_IO_FAIL;
    }
    xret = esp_extractor_get_stream_info(ctx->extractor, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, 0, &ctx->track);
    if (xret != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "get_stream_info failed: %d", (int)xret);
        return cancelled(ctx) ? AEL_IO_ABORT : AEL_IO_FAIL;
    }
    if (ctx->track.audio_info.format != ESP_EXTRACTOR_AUDIO_FORMAT_AAC) {
        ESP_LOGE(TAG, "Only AAC in MP4 is supported (no ALAC/DRM)");
        return AEL_IO_FAIL;
    }
    if (ctx->start_sec > 0 &&
        esp_extractor_seek(ctx->extractor, (uint32_t)ctx->start_sec * 1000) != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "Cannot seek M4A to %ds", ctx->start_sec);
        return AEL_IO_FAIL;
    }
    ctx->capacity = 16384;
    ctx->pcm = malloc(ctx->capacity);
    if (!ctx->pcm)
        return AEL_IO_FAIL;
    ctx->prepared = true;
    if (ctx->is_file)
        ESP_LOGI(TAG, "Parsed duration=%u ms; file_size=%u bytes; resume=%ds", (unsigned)ctx->track.duration,
                 (unsigned)ctx->file.total_size, ctx->start_sec);
    else
        ESP_LOGI(TAG, "Parsed duration=%u ms; received=%llu/%u bytes; resume=%ds", (unsigned)ctx->track.duration,
                 (unsigned long long)ctx->http.bytes_read, (unsigned)ctx->http.total_size, ctx->start_sec);
    return 1;
}
static int output_pcm(audio_element_handle_t element, m4a_stream_ctx_t *ctx, esp_audio_dec_info_t *info,
                      uint32_t size) {
    if (!info->sample_rate || info->sample_rate > 192000 || info->bits_per_sample != 16 ||
        info->channel < 1 || info->channel > 2 || size % (info->channel * 2))
        return AEL_IO_FAIL;
    if (ctx->rate != (int)info->sample_rate || ctx->channels != info->channel) {
        atomic_store(&ctx->format_ready, false);
        audio_element_info_t music = {0};
        audio_element_getinfo(element, &music);
        music.sample_rates = info->sample_rate;
        music.channels = info->channel;
        music.bits = 16;
        music.duration = ctx->track.duration > INT_MAX ? INT_MAX : (int)ctx->track.duration;
        audio_element_setinfo(element, &music);
        ctx->rate = info->sample_rate;
        ctx->channels = info->channel;
        if (audio_element_report_info(element) != ESP_OK)
            return AEL_IO_FAIL;
    }
    /* Never send the first PCM at the old I2S clock, including HE-AAC's actual
     * output format. Cancellation also unblocks this acknowledgement wait. */
    while (!atomic_load(&ctx->format_ready)) {
        if (cancelled(ctx))
            return AEL_IO_ABORT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    uint32_t offset = 0;
    while (offset < size) {
        if (cancelled(ctx))
            return AEL_IO_ABORT;
        int n = audio_element_output(element, (char *)ctx->pcm + offset, (int)(size - offset));
        if (n == AEL_IO_TIMEOUT)
            continue;
        if (n <= 0 || (uint32_t)n > size - offset)
            return n < 0 ? n : AEL_IO_FAIL;
        offset += (uint32_t)n;
    }
    if (!ctx->first_pcm) {
        ctx->first_pcm = true;
        if (ctx->is_file)
            ESP_LOGI(TAG, "FIRST_PCM %lld ms; file pos=%u/%u",
                     (long long)((esp_timer_get_time() - ctx->started_us) / 1000),
                     (unsigned)ctx->file.position, (unsigned)ctx->file.total_size);
        else
            ESP_LOGI(TAG, "FIRST_PCM %lld ms; HTTP bytes=%llu/%u requests=%u",
                     (long long)((esp_timer_get_time() - ctx->started_us) / 1000),
                     (unsigned long long)ctx->http.bytes_read, (unsigned)ctx->http.total_size,
                     (unsigned)ctx->http.requests);
    }
    return (int)size;
}
static int stream_process(audio_element_handle_t element, char *buffer, int size) {
    (void)buffer;
    (void)size;
    m4a_stream_ctx_t *ctx = audio_element_getdata(element);
    if (cancelled(ctx))
        return AEL_IO_ABORT;
    if (!ctx->prepared) {
        int rc = prepare(element, ctx);
        if (rc < 0)
            return rc;
    }
    if (ctx->eos)
        return ctx->first_pcm ? AEL_IO_DONE : AEL_IO_FAIL;
    esp_extractor_frame_info_t frame = {0};
    int rc = esp_extractor_read_frame(ctx->extractor, &frame);
    if (rc == ESP_EXTRACTOR_ERR_EOS)
        return ctx->first_pcm ? AEL_IO_DONE : AEL_IO_FAIL;
    if (rc != ESP_EXTRACTOR_ERR_OK)
        return cancelled(ctx) ? AEL_IO_ABORT : AEL_IO_FAIL;
    int result = 1;
    if (frame.stream_type == ESP_EXTRACTOR_STREAM_TYPE_AUDIO && frame.frame_size) {
        if (!frame.frame_buffer) {
            result = AEL_IO_FAIL;
            goto release;
        }
        if (!ctx->decoder) {
            bool adts = frame.frame_size >= 7 && frame.frame_buffer[0] == 0xff &&
                        (frame.frame_buffer[1] & 0xf6) == 0xf0;
            esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
            aac.sample_rate = ctx->track.audio_info.sample_rate;
            aac.channel = ctx->track.audio_info.channel;
            aac.bits_per_sample = 16;
            aac.no_adts_header = !adts;
            aac.aac_plus_enable = true;
            if (esp_aac_dec_open(&aac, sizeof(aac), &ctx->decoder) != ESP_AUDIO_ERR_OK) {
                result = AEL_IO_FAIL;
                goto release;
            }
        }
        esp_audio_dec_in_raw_t raw = {.buffer = frame.frame_buffer, .len = frame.frame_size};
        bool retry = false;
        unsigned steps = 0;
        while (raw.len || retry) {
            if (cancelled(ctx)) {
                result = AEL_IO_ABORT;
                break;
            }
            if (++steps > 32) {
                result = AEL_IO_FAIL;
                break;
            }
            retry = false;
            raw.consumed = 0;
            esp_audio_dec_out_frame_t decoded = {.buffer = ctx->pcm, .len = ctx->capacity};
            esp_audio_dec_info_t info = {0};
            rc = esp_aac_dec_decode(ctx->decoder, &raw, &decoded, &info);
            if (raw.consumed > raw.len) {
                result = AEL_IO_FAIL;
                break;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (rc == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                if (decoded.needed_size <= ctx->capacity || decoded.needed_size > 65536) {
                    result = AEL_IO_FAIL;
                    break;
                }
                uint8_t *larger = realloc(ctx->pcm, decoded.needed_size);
                if (!larger) {
                    result = AEL_IO_FAIL;
                    break;
                }
                ctx->pcm = larger;
                ctx->capacity = decoded.needed_size;
                retry = true;
                continue;
            }
            if (rc != ESP_AUDIO_ERR_OK || (!raw.consumed && !decoded.decoded_size) ||
                decoded.decoded_size > ctx->capacity) {
                result = AEL_IO_FAIL;
                break;
            }
            if (decoded.decoded_size) {
                result = output_pcm(element, ctx, &info, decoded.decoded_size);
                if (result < 0)
                    break;
            }
        }
    }
release:
    ctx->eos = EXTRACTOR_IS_EOS(frame.frame_flag);
    esp_extractor_release_frame(ctx->extractor, &frame);
    if (!ctx->is_file && ctx->http.failed)
        return AEL_IO_FAIL;
    return result;
}
static esp_err_t stream_close(audio_element_handle_t element) {
    m4a_stream_ctx_t *ctx = audio_element_getdata(element);
    if (ctx->decoder)
        esp_aac_dec_close(ctx->decoder);
    ctx->decoder = NULL;
    if (ctx->extractor)
        esp_extractor_close(ctx->extractor);
    ctx->extractor = NULL;
    if (ctx->registered)
        esp_mp4_extractor_unregister();
    ctx->registered = false;
    if (ctx->is_file)
        file_source_close(&ctx->file);
    else
        http_source_close(&ctx->http);
    free(ctx->pcm);
    ctx->pcm = NULL;
    ctx->prepared = false;
    return ESP_OK;
}
static esp_err_t stream_destroy(audio_element_handle_t element) {
    /* ADF calls this only after worker stop/termination acknowledgement. */
    stream_close(element);
    free(audio_element_getdata(element));
    audio_element_setdata(element, NULL);
    return ESP_OK;
}
audio_element_handle_t m4a_stream_create(int start_sec) {
    if (start_sec < 0 || (uint64_t)start_sec * 1000 > UINT32_MAX)
        return NULL;
    m4a_stream_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;
    ctx->start_sec = start_sec;
    atomic_init(&ctx->cancelled, false);
    atomic_init(&ctx->format_ready, false);
    audio_element_cfg_t config = DEFAULT_AUDIO_ELEMENT_CONFIG();
    config.open = stream_open;
    config.process = stream_process;
    config.close = stream_close;
    config.destroy = stream_destroy;
    config.tag = "m4a_pcm";
    config.task_stack = 12 * 1024;
    config.stack_in_ext = true;
    config.task_core = 1;
    config.buffer_len = 256;
    config.out_rb_size = 32 * 1024;
    audio_element_handle_t element = audio_element_init(&config);
    if (!element) {
        free(ctx);
        return NULL;
    }
    audio_element_setdata(element, ctx);
    audio_element_set_output_timeout(element, pdMS_TO_TICKS(100));
    return element;
}
