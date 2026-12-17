/*
 * Streaming radio decoder element — replaces ADF's esp_decoder on the HTTP
 * radio path, routing AAC (incl. HE-AAC/SBR) away from ADF's precompiled
 * PVMP4 `aac_decoder`.
 *
 * Why: playing a live HLS radio station (TS -> AAC) crashes the device with a
 * StoreProhibited panic (NULL write) inside `trans4m_freq_2_time_fxp_2`
 * (PVMP4's SBR synthesis filterbank), reached through esp_decoder's AAC
 * decoder.  The same HE-AAC stream decodes cleanly through the NEW
 * esp_audio_codec framework's `esp_aac_dec` (aac_plus_enable=true), which is
 * already proven on this device by the local ADTS decoder (aac_adts_decoder.c)
 * and the streaming M4A path (m4a_stream.c).
 *
 * This element sniffs the incoming byte stream (MPEG-TS, ADTS AAC, or MP3) and
 * dispatches to the esp_audio_codec "simple decoder" for that container:
 *   - TS    -> ESP_AUDIO_SIMPLE_DEC_TYPE_TS   (demuxes TS, decodes AAC via esp_aac_dec)
 *   - AAC   -> ESP_AUDIO_SIMPLE_DEC_TYPE_AAC  (esp_aac_dec, aac_plus_enable)
 *   - MP3   -> ESP_AUDIO_SIMPLE_DEC_TYPE_MP3  (esp_mp3_dec)
 * The simple decoder parses frame boundaries itself, so this works on a raw
 * byte stream regardless of the radio station's free-form `codec` string.
 */
#include "stream_decoder.h"
#include "esp_audio_simple_dec_default.h" /* esp_ts_dec.h + esp_audio_dec_default.h (aac/mp3) */
#include "esp_audio_simple_dec.h"
#include "esp_log.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "stream_dec";

/* Input chunk read from the upstream reader's ring buffer each process() call. */
#define READ_BUF_SZ 4096
/* Give up sniffing after this many unclassifiable bytes. */
#define SNIFF_LIMIT 32768

typedef enum {
    STREAM_FMT_NONE = 0,
    STREAM_FMT_TS,
    STREAM_FMT_AAC,
    STREAM_FMT_MP3,
} stream_fmt_t;

typedef struct {
    esp_audio_simple_dec_handle_t dec; /* NULL until the format is classified */
    stream_fmt_t fmt;
    uint8_t *in;        /* accumulation buffer for partial / multiple frames */
    size_t in_len;
    size_t in_cap;
    uint8_t *pcm;       /* decoded PCM output buffer */
    uint32_t pcm_cap;
    uint8_t *read_buf;  /* scratch for one audio_element_input() read */
    bool opened;
    bool info_sent;     /* MUSIC_INFO reported to the listener (i2s sync) */
} stream_dec_ctx_t;

/* ── Format sniffing ────────────────────────────────────────────────────── */

/* 12-bit ADTS sync word: 0xFF 0b1111_0xxx. */
static bool is_adts_sync(const uint8_t *p) {
    return p[0] == 0xFF && (p[1] & 0xF6) == 0xF0;
}

/* MP3 frame header: 11-bit sync (0xFFE) plus a non-reserved version/layer and
 * a valid bitrate/sample-rate index.  ADTS also starts 0xFFF but always has
 * layer bits == 00 (reserved for MP3), so the layer check separates them. */
static bool is_mp3_header(const uint8_t *p) {
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
        return false;
    int version = (p[1] >> 3) & 0x3;
    int layer   = (p[1] >> 1) & 0x3;
    if (version == 0x1) return false; /* reserved version */
    if (layer   == 0x0) return false; /* reserved layer (excludes ADTS) */
    int bitrate = (p[2] >> 4) & 0xF;
    if (bitrate == 0x0 || bitrate == 0xF) return false;
    int srate = (p[2] >> 2) & 0x3;
    if (srate == 0x3) return false;   /* reserved sample rate */
    return true;
}

/* Two 0x47 sync bytes 188 bytes apart is a reliable MPEG-TS packet alignment. */
static bool is_ts(const uint8_t *p, size_t n) {
    return n >= 189 && p[0] == 0x47 && p[188] == 0x47;
}

/* Classify the buffered prefix, or return STREAM_FMT_NONE if more data is
 * needed before a confident decision can be made. */
static stream_fmt_t classify(const uint8_t *p, size_t n) {
    if (n >= 4 && is_adts_sync(p))
        return STREAM_FMT_AAC;
    if (n >= 4 && is_mp3_header(p))
        return STREAM_FMT_MP3;
    if (is_ts(p, n))
        return STREAM_FMT_TS;
    return STREAM_FMT_NONE;
}

/* ── Info reporting ─────────────────────────────────────────────────────── */

static void report_info_once(audio_element_handle_t self, stream_dec_ctx_t *ctx) {
    if (ctx->info_sent)
        return;
    esp_audio_simple_dec_info_t info = {0};
    if (esp_audio_simple_dec_get_info(ctx->dec, &info) != ESP_AUDIO_ERR_OK)
        return;
    if (!info.sample_rate || info.sample_rate > 192000 || info.bits_per_sample != 16 ||
        info.channel < 1 || info.channel > 2) {
        ESP_LOGE(TAG, "bad format: %lu Hz, %u ch, %u bit", (unsigned long)info.sample_rate,
                 (unsigned)info.channel, (unsigned)info.bits_per_sample);
        return;
    }
    ctx->info_sent = true;
    audio_element_info_t music = {0};
    music.sample_rates = info.sample_rate;
    music.channels = info.channel;
    music.bits = info.bits_per_sample;
    audio_element_setinfo(self, &music);
    audio_element_report_info(self);
    ESP_LOGI(TAG, "format %lu Hz, %u ch, %u bit", (unsigned long)info.sample_rate,
             (unsigned)info.channel, (unsigned)info.bits_per_sample);
}

/* ── Decoder open (lazy, after the format is known) ─────────────────────── */

static esp_err_t open_decoder(stream_dec_ctx_t *ctx) {
    esp_audio_simple_dec_cfg_t cfg = {0};
    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    esp_ts_dec_cfg_t ts_cfg = {0};

    switch (ctx->fmt) {
    case STREAM_FMT_AAC:
        aac_cfg.aac_plus_enable = true; /* HE-AAC (SBR/PS) */
        cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
        cfg.dec_cfg = &aac_cfg;
        cfg.cfg_size = sizeof(aac_cfg);
        break;
    case STREAM_FMT_TS:
        ts_cfg.aac_plus_enable = true;  /* HE-AAC inside the TS segments */
        cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_TS;
        cfg.dec_cfg = &ts_cfg;
        cfg.cfg_size = sizeof(ts_cfg);
        break;
    case STREAM_FMT_MP3:
        cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
        break;
    default:
        return ESP_FAIL;
    }
    cfg.use_frame_dec = false; /* streaming: let the parser find frame boundaries */

    if (esp_audio_simple_dec_open(&cfg, &ctx->dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "esp_audio_simple_dec_open failed (fmt %d)", (int)ctx->fmt);
        ctx->dec = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* ── Feed loop ──────────────────────────────────────────────────────────── */

/* Decode as many complete frames as the buffered bytes allow, advancing past
 * consumed input and outputting PCM.  Leftover (unconsumed) bytes are compacted
 * to the front of ctx->in and ctx->in_len updated.  Returns total PCM bytes
 * written (>= 0). */
static int feed_decode(audio_element_handle_t self, stream_dec_ctx_t *ctx) {
    int produced = 0;
    int drops = 0;   /* bytes dropped this call while resyncing a bad stream */
    esp_audio_simple_dec_raw_t raw = {
        .buffer = ctx->in,
        .len = (uint32_t)ctx->in_len,
    };

    while (raw.len > 0) {
        esp_audio_simple_dec_out_t out = {
            .buffer = ctx->pcm,
            .len = ctx->pcm_cap,
        };
        esp_audio_err_t rc = esp_audio_simple_dec_process(ctx->dec, &raw, &out);

        if (rc == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (out.needed_size <= ctx->pcm_cap || out.needed_size > 65536) {
                /* Implausible size — drop one byte and resync rather than spin. */
                raw.buffer++;
                raw.len--;
                continue;
            }
            uint8_t *np = realloc(ctx->pcm, out.needed_size);
            if (!np)
                break;
            ctx->pcm = np;
            ctx->pcm_cap = out.needed_size;
            continue;
        }

        if (rc != ESP_AUDIO_ERR_OK) {
            /* Parse/decode error on a noisy stream — drop one byte and let the
             * parser resync, so a single bad chunk cannot stall us.  Bound the
             * per-call drop count and log only once: an unparseable stream (or
             * an HTTP error body fed as if it were audio) would otherwise spin
             * here dropping one byte + logging every iteration, starving the
             * decoder task and tripping the task watchdog. */
            if (drops == 0)
                ESP_LOGW(TAG, "decode error %d (resyncing by dropping bytes)", (int)rc);
            if (++drops >= 64)
                break;  /* give up this pass — caller reads more, watchdog is fed */
            raw.buffer++;
            raw.len--;
            continue;
        }

        if (out.decoded_size > 0) {
            report_info_once(self, ctx);
            int n = audio_element_output(self, (char *)ctx->pcm, (int)out.decoded_size);
            if (n < 0)
                return produced > 0 ? produced : n;
            produced += n;
        }

        if (raw.consumed == 0) {
            /* Partial frame still buffering inside the parser — read more. */
            break;
        }
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
    }

    /* Compact the unconsumed tail back to the front.  The simple decoder copies
     * whatever it accepts into its own cache, so relocating the remainder is
     * safe. */
    size_t remaining = raw.len;
    if (remaining > 0 && raw.buffer != ctx->in)
        memmove(ctx->in, raw.buffer, remaining);
    ctx->in_len = remaining;
    return produced;
}

/* ── Element callbacks ──────────────────────────────────────────────────── */

static esp_err_t stream_dec_open(audio_element_handle_t self) {
    (void)self;
    return ESP_OK;
}

static audio_element_err_t stream_dec_process(audio_element_handle_t self, char *buf, int buf_sz) {
    (void)buf;
    (void)buf_sz;
    stream_dec_ctx_t *ctx = audio_element_getdata(self);

    int r = audio_element_input(self, (char *)ctx->read_buf, READ_BUF_SZ);
    if (r < 0) {
        /* Upstream finished (or aborted): flush any complete frames still
         * buffered, then propagate the terminal status. */
        if (ctx->dec)
            feed_decode(self, ctx);
        return r;
    }
    if (r == 0)
        return AEL_IO_TIMEOUT;

    if (ctx->in_len + (size_t)r > ctx->in_cap) {
        size_t nc = ctx->in_cap ? ctx->in_cap : 8192;
        while (nc < ctx->in_len + (size_t)r)
            nc *= 2;
        uint8_t *ni = realloc(ctx->in, nc);
        if (!ni)
            return AEL_IO_FAIL;
        ctx->in = ni;
        ctx->in_cap = nc;
    }
    memcpy(ctx->in + ctx->in_len, ctx->read_buf, r);
    ctx->in_len += r;

    if (ctx->dec == NULL) {
        ctx->fmt = classify(ctx->in, ctx->in_len);
        if (ctx->fmt == STREAM_FMT_NONE) {
            if (ctx->in_len >= SNIFF_LIMIT) {
                ESP_LOGE(TAG, "cannot classify stream after %u bytes", (unsigned)ctx->in_len);
                return AEL_IO_FAIL;
            }
            /* Need more bytes to decide the container. */
            return r;
        }
        if (open_decoder(ctx) != ESP_OK)
            return AEL_IO_FAIL;
        ESP_LOGI(TAG, "detected %s",
                 ctx->fmt == STREAM_FMT_TS ? "TS" :
                 ctx->fmt == STREAM_FMT_AAC ? "AAC" : "MP3");
    }

    int produced = feed_decode(self, ctx);
    /* Return input bytes as progress when a partial frame is still buffering,
     * so the element does not treat 0 output as end-of-stream. */
    return produced > 0 ? produced : r;
}

static esp_err_t stream_dec_close(audio_element_handle_t self) {
    stream_dec_ctx_t *ctx = audio_element_getdata(self);
    if (ctx->dec) {
        esp_audio_simple_dec_close(ctx->dec);
        ctx->dec = NULL;
    }
    ctx->opened = false;
    ctx->info_sent = false;
    ctx->fmt = STREAM_FMT_NONE;
    ctx->in_len = 0;
    return ESP_OK;
}

static esp_err_t stream_dec_destroy(audio_element_handle_t self) {
    stream_dec_ctx_t *ctx = audio_element_getdata(self);
    stream_dec_close(self);
    free(ctx->in);
    free(ctx->pcm);
    free(ctx->read_buf);
    free(ctx);
    audio_element_setdata(self, NULL);
    return ESP_OK;
}

/* Register the esp_audio_codec decoders this element needs, exactly once.  The
 * registration tables are global and shared with the esp_audio_dec registry
 * (separate from ADF's classic audio_decoder registry), so this does not affect
 * the esp_decoder path still used for local MP3/MP4. */
static void ensure_registered(void) {
    static bool done = false;
    if (done)
        return;
    done = true;
    esp_aac_dec_register();
    esp_mp3_dec_register();
    esp_ts_dec_register();
}

audio_element_handle_t stream_decoder_init(void) {
    ensure_registered();

    stream_dec_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;
    ctx->pcm_cap = 16384;
    ctx->pcm = malloc(ctx->pcm_cap);
    ctx->read_buf = malloc(READ_BUF_SZ);
    ctx->in_cap = 16384;
    ctx->in = malloc(ctx->in_cap);
    if (!ctx->pcm || !ctx->read_buf || !ctx->in) {
        free(ctx->pcm);
        free(ctx->read_buf);
        free(ctx->in);
        free(ctx);
        return NULL;
    }

    audio_element_cfg_t config = DEFAULT_AUDIO_ELEMENT_CONFIG();
    config.open = stream_dec_open;
    config.process = stream_dec_process;
    config.close = stream_dec_close;
    config.destroy = stream_dec_destroy;
    config.tag = "decoder";
    /* SBR (HE-AAC) decoding runs inline on this element's task; give it a
     * generous stack (in PSRAM, so no internal-DRAM cost) — see the same note
     * next to create_decoder() in audio_player.c. */
    config.task_stack = 16 * 1024;
    config.stack_in_ext = true;
    config.task_core = 1;
    config.buffer_len = 512;
    config.out_rb_size = 32 * 1024;

    audio_element_handle_t element = audio_element_init(&config);
    if (!element) {
        free(ctx->pcm);
        free(ctx->read_buf);
        free(ctx->in);
        free(ctx);
        return NULL;
    }
    audio_element_setdata(element, ctx);
    return element;
}
