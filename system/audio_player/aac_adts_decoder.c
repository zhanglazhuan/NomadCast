/* Local AAC-ADTS decoder element (see aac_adts_decoder.h for the rationale). */
#include "aac_adts_decoder.h"
#include "esp_aac_dec.h"
#include "esp_log.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "aac_adts";

/* Input chunk read from the upstream reader's ring buffer each process() call.
 * An ADTS frame is at most 8191 bytes, so 4096 comfortably covers typical frames
 * while leaving room for the reader's own 20 KB ring buffer to stay ahead. */
#define READ_BUF_SZ 4096

typedef struct {
    void *decoder;
    uint8_t *in;        /* accumulation buffer for partial / multiple ADTS frames */
    size_t in_len;
    size_t in_cap;
    uint8_t *pcm;       /* decoded PCM output buffer */
    uint32_t pcm_cap;
    uint8_t *read_buf;  /* scratch for one audio_element_input() read */
    bool opened;
    bool info_sent;     /* MUSIC_INFO reported to the listener (i2s sync) */
    bool decoded_any;   /* at least one frame decoded — used to reset on seek */
    bool reset_pending; /* esp_aac_dec_reset already done since last clean decode */
} aac_adts_ctx_t;

/* Report the decoded stream format exactly once, so audio_player_process()
 * syncs I2S to the real (SBR-doubled, e.g. 44100 Hz) output rate. */
static void report_info_once(audio_element_handle_t self, aac_adts_ctx_t *ctx,
                             const esp_audio_dec_info_t *info) {
    if (ctx->info_sent)
        return;
    if (!info->sample_rate || info->sample_rate > 192000 || info->bits_per_sample != 16 ||
        info->channel < 1 || info->channel > 2) {
        ESP_LOGE(TAG, "bad format: %d Hz, %d ch, %d bit", (int)info->sample_rate,
                 (int)info->channel, (int)info->bits_per_sample);
        return;
    }
    ctx->info_sent = true;
    audio_element_info_t music = {0};
    music.sample_rates = info->sample_rate;
    music.channels = info->channel;
    music.bits = info->bits_per_sample;
    audio_element_setinfo(self, &music);
    audio_element_report_info(self);
    ESP_LOGI(TAG, "format %d Hz, %d ch, %d bit", (int)info->sample_rate, (int)info->channel,
             (int)info->bits_per_sample);
}

/* Decode every complete ADTS frame currently buffered in ctx->in, outputting
 * PCM.  Returns total PCM bytes written (>= 0). */
static int decode_frames(audio_element_handle_t self, aac_adts_ctx_t *ctx) {
    int produced = 0;
    for (;;) {
        if (ctx->in_len < 7)
            break; /* need a full ADTS header */

        /* Resync: drop leading bytes until a valid ADTS sync word.  This also
         * recovers cleanly from a reader byte-seek: the bytes buffered before the
         * seek (a partial frame from the old offset) are discarded here, and the
         * decoder is reset so its SBR/PS overlap state does not carry across the
         * discontinuity. */
        if (!(ctx->in[0] == 0xFF && (ctx->in[1] & 0xF6) == 0xF0)) {
            if (ctx->decoded_any && !ctx->reset_pending) {
                esp_aac_dec_reset(ctx->decoder);
                ctx->reset_pending = true;
            }
            memmove(ctx->in, ctx->in + 1, --ctx->in_len);
            continue;
        }

        /* 13-bit frame length from the ADTS header (bits 30..43). */
        int flen = ((ctx->in[3] & 0x03) << 11) | (ctx->in[4] << 3) | (ctx->in[5] >> 5);
        if (flen < 7 || flen > 8191) {
            memmove(ctx->in, ctx->in + 1, --ctx->in_len); /* implausible header */
            continue;
        }

        if ((size_t)ctx->in_len < (size_t)flen)
            break; /* incomplete frame — wait for more input */

        esp_audio_dec_in_raw_t raw = {.buffer = ctx->in, .len = (uint32_t)flen, .consumed = 0};
        esp_audio_dec_out_frame_t out = {.buffer = ctx->pcm, .len = ctx->pcm_cap};
        esp_audio_dec_info_t info = {0};
        esp_audio_err_t rc = esp_aac_dec_decode(ctx->decoder, &raw, &out, &info);

        if (rc == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (out.needed_size <= ctx->pcm_cap || out.needed_size > 65536) {
                /* Implausible size — drop the frame and resync rather than spin. */
                memmove(ctx->in, ctx->in + flen, ctx->in_len - flen);
                ctx->in_len -= flen;
                continue;
            }
            uint8_t *np = realloc(ctx->pcm, out.needed_size);
            if (!np)
                return produced;
            ctx->pcm = np;
            ctx->pcm_cap = out.needed_size;
            continue; /* retry the same frame with a larger output buffer */
        }

        if (rc != ESP_AUDIO_ERR_OK) {
            /* Decode error on a well-formed frame is unexpected with esp_aac_dec;
             * drop one byte and resync so a single bad frame cannot stall us. */
            ESP_LOGW(TAG, "decode error %d (dropping byte)", (int)rc);
            memmove(ctx->in, ctx->in + 1, --ctx->in_len);
            continue;
        }

        /* Consume the frame. */
        memmove(ctx->in, ctx->in + flen, ctx->in_len - flen);
        ctx->in_len -= flen;

        if (out.decoded_size > 0) {
            report_info_once(self, ctx, &info);
            ctx->decoded_any = true;
            ctx->reset_pending = false;
            int n = audio_element_output(self, (char *)ctx->pcm, (int)out.decoded_size);
            if (n < 0)
                return produced > 0 ? produced : n;
            produced += n;
        }
    }
    return produced;
}

static esp_err_t aac_adts_open(audio_element_handle_t self) {
    aac_adts_ctx_t *ctx = audio_element_getdata(self);
    esp_aac_dec_cfg_t cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    cfg.no_adts_header = false;   /* the remuxed .aac carries 7-byte ADTS headers */
    cfg.aac_plus_enable = true;   /* HE-AAC (SBR/PS) — e.g. Chinese-language podcasts */
    if (esp_aac_dec_open(&cfg, sizeof(cfg), &ctx->decoder) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "esp_aac_dec_open failed");
        return ESP_FAIL;
    }
    ctx->opened = true;
    return ESP_OK;
}

static audio_element_err_t aac_adts_process(audio_element_handle_t self, char *buf, int buf_sz) {
    (void)buf;
    (void)buf_sz;
    aac_adts_ctx_t *ctx = audio_element_getdata(self);

    int r = audio_element_input(self, (char *)ctx->read_buf, READ_BUF_SZ);
    if (r < 0) {
        /* Upstream finished (or aborted): flush any complete frames still buffered,
         * then propagate the terminal status so the pipeline drains and finishes. */
        decode_frames(self, ctx);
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

    int produced = decode_frames(self, ctx);
    /* Return input bytes as progress when a partial frame is still buffering, so
     * the element does not treat 0 output as end-of-stream. */
    return produced > 0 ? produced : r;
}

static esp_err_t aac_adts_close(audio_element_handle_t self) {
    aac_adts_ctx_t *ctx = audio_element_getdata(self);
    if (ctx->decoder) {
        esp_aac_dec_close(ctx->decoder);
        ctx->decoder = NULL;
    }
    ctx->opened = false;
    ctx->info_sent = false;
    ctx->decoded_any = false;
    ctx->reset_pending = false;
    ctx->in_len = 0;
    return ESP_OK;
}

static esp_err_t aac_adts_destroy(audio_element_handle_t self) {
    aac_adts_ctx_t *ctx = audio_element_getdata(self);
    aac_adts_close(self);
    free(ctx->in);
    free(ctx->pcm);
    free(ctx->read_buf);
    free(ctx);
    audio_element_setdata(self, NULL);
    return ESP_OK;
}

audio_element_handle_t aac_adts_decoder_init(void) {
    aac_adts_ctx_t *ctx = calloc(1, sizeof(*ctx));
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
    config.open = aac_adts_open;
    config.process = aac_adts_process;
    config.close = aac_adts_close;
    config.destroy = aac_adts_destroy;
    config.tag = "decoder";
    config.task_stack = 8 * 1024;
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
