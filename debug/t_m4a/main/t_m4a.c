/* HTTP -> ESP Extractor (MP4/M4A) -> AAC -> PCM16 -> Leisound I2S.
 * All demux/decode/output work belongs to app_main; no SD or ADF pipeline. */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "esp_extractor.h"
#include "esp_mp4_extractor.h"
#include "esp_aac_dec.h"
#include "es8156.h"
#include "nomadcast.h"
#include "http_source.h"

static const char *TAG = "t_m4a";
typedef struct {
    EventGroupHandle_t events;
    unsigned retries;
} m4a_wifi_ctx_t;
static m4a_wifi_ctx_t s_m4a_wifi_ctx;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    m4a_wifi_ctx_t *ctx = arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(ctx->events, BIT0);
    } else if (base == WIFI_EVENT &&
               (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        if (ctx->retries++ < 8) esp_wifi_connect();
        else xEventGroupSetBits(ctx->events, BIT1);
    }
}

static esp_err_t wifi_start(void)
{
    if (!strlen(CONFIG_M4A_WIFI_SSID)) {
        ESP_LOGE(TAG, "Set WiFi SSID/password and URL in menuconfig -> HTTP M4A test");
        return ESP_ERR_INVALID_ARG;
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    if (!esp_netif_create_default_wifi_sta()) return ESP_ERR_NO_MEM;
    s_m4a_wifi_ctx.events = xEventGroupCreate();
    if (!s_m4a_wifi_ctx.events) return ESP_ERR_NO_MEM;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, &s_m4a_wifi_ctx));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, &s_m4a_wifi_ctx));
    wifi_config_t cfg = {0};
    if (strlen(CONFIG_M4A_WIFI_SSID) > sizeof(cfg.sta.ssid) ||
        strlen(CONFIG_M4A_WIFI_PASSWORD) > sizeof(cfg.sta.password)) return ESP_ERR_INVALID_ARG;
    memcpy(cfg.sta.ssid, CONFIG_M4A_WIFI_SSID, strlen(CONFIG_M4A_WIFI_SSID));
    memcpy(cfg.sta.password, CONFIG_M4A_WIFI_PASSWORD, strlen(CONFIG_M4A_WIFI_PASSWORD));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    EventBits_t bits = xEventGroupWaitBits(s_m4a_wifi_ctx.events, BIT0 | BIT1,
                                         pdFALSE, pdFALSE, pdMS_TO_TICKS(45000));
    if (!(bits & BIT0)) return ESP_ERR_TIMEOUT;
    return esp_wifi_set_ps(WIFI_PS_NONE);
}

typedef struct {
    i2s_chan_handle_t tx;
    i2c_master_bus_handle_t bus;
    es8156_handle_t codec;
    uint32_t sample_rate;
} m4a_output_ctx_t;

static esp_err_t output_init(m4a_output_ctx_t *ctx)
{
    gpio_config_t pins = {
        .pin_bit_mask = BIT64(NOMADCAST_PIN_AP_POWER) | BIT64(NOMADCAST_PIN_AMP_EN),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&pins));
    gpio_set_level(NOMADCAST_PIN_AP_POWER, 1);
    gpio_set_level(NOMADCAST_PIN_AMP_EN, 0);
    gpio_config_t hp = {.pin_bit_mask = BIT64(NOMADCAST_PIN_HP_DETECT),
                        .mode = GPIO_MODE_INPUT, .pull_down_en = GPIO_PULLDOWN_ENABLE};
    ESP_ERROR_CHECK(gpio_config(&hp));
    vTaskDelay(pdMS_TO_TICKS(50));
    i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_0, .sda_io_num = NOMADCAST_PIN_I2C_SDA,
        .scl_io_num = NOMADCAST_PIN_I2C_SCL, .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = true,
    };
    esp_err_t ret = i2c_new_master_bus(&bus, &ctx->bus);
    if (ret != ESP_OK) return ret;
    es8156_config_t codec = {.i2c_bus = ctx->bus, .i2c_address = NOMADCAST_ES8156_ADDR};
    ret = es8156_initialize(&codec, &ctx->codec);
    if (ret != ESP_OK) return ret;
    ret = es8156_configure(ctx->codec);
    if (ret != ESP_OK) return ret;
    return es8156_write_reg(ctx->codec, 0x14, 0xbf);
}

static esp_err_t output_pcm(m4a_output_ctx_t *ctx, esp_audio_dec_info_t *info,
                            uint8_t *data, uint32_t length)
{
    if (info->bits_per_sample != 16 || (info->channel != 1 && info->channel != 2) ||
        info->sample_rate == 0 || length % (info->channel * sizeof(int16_t))) return ESP_ERR_NOT_SUPPORTED;
    if (!ctx->tx) {
        i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
        esp_err_t ret = i2s_new_channel(&chan, &ctx->tx, NULL);
        if (ret != ESP_OK) return ret;
        i2s_std_config_t cfg = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(info->sample_rate),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {.mclk = NOMADCAST_PIN_I2S_MCLK, .bclk = NOMADCAST_PIN_I2S_BCLK,
                         .ws = NOMADCAST_PIN_I2S_WS, .dout = NOMADCAST_PIN_I2S_DOUT,
                         .din = I2S_GPIO_UNUSED},
        };
        ret = i2s_channel_init_std_mode(ctx->tx, &cfg);
        if (ret != ESP_OK) return ret;
        ret = i2s_channel_enable(ctx->tx);
        if (ret != ESP_OK) return ret;
        ctx->sample_rate = info->sample_rate;
        ESP_LOGI(TAG, "PCM: %" PRIu32 " Hz, %u channels, 16 bit", info->sample_rate, info->channel);
    }
    if (ctx->sample_rate != info->sample_rate) return ESP_ERR_NOT_SUPPORTED;
    /* Fixed stereo I2S slots, duplicate mono explicitly. Small bounded chunks. */
    int16_t stereo[512];
    int16_t *input = (int16_t *)data;
    uint32_t frames = length / (sizeof(int16_t) * info->channel);
    while (frames) {
        uint32_t count = frames > 256 ? 256 : frames;
        for (uint32_t i = 0; i < count; ++i) {
            stereo[2 * i] = (int32_t)input[i * info->channel] * CONFIG_M4A_VOLUME_PERCENT / 100;
            stereo[2 * i + 1] = (int32_t)input[i * info->channel + info->channel - 1] * CONFIG_M4A_VOLUME_PERCENT / 100;
        }
        gpio_set_level(NOMADCAST_PIN_AMP_EN, !gpio_get_level(NOMADCAST_PIN_HP_DETECT));
        size_t written = 0;
        esp_err_t ret = i2s_channel_write(ctx->tx, stereo, count * 4, &written, 2000);
        if (ret != ESP_OK || written != count * 4) return ESP_FAIL;
        input += count * info->channel;
        frames -= count;
    }
    return ESP_OK;
}

static void play_http(void)
{
    http_source_ctx_t source = {0};
    m4a_output_ctx_t output = {0};
    esp_extractor_handle_t extractor = NULL;
    void *decoder = NULL;
    uint8_t *pcm = NULL;
    uint32_t pcm_capacity = 16384;
    uint32_t frames = 0;
    bool eos = false, limited = false, failed = true;
    int64_t started = esp_timer_get_time();
    if (http_source_open(&source, CONFIG_M4A_URL) != ESP_OK) goto cleanup;
    if (esp_mp4_extractor_register() != ESP_EXTRACTOR_ERR_OK) goto cleanup;
    esp_extractor_config_t cfg = {
        .type = ESP_EXTRACTOR_TYPE_MP4,
        .extract_mask = ESP_EXTRACT_MASK_AUDIO,
        .in_read_cb = http_source_read,
#if CONFIG_M4A_HTTP_RANGE
        .in_seek_cb = http_source_seek,
#endif
        .in_size_cb = source.size_known ? http_source_size : NULL,
        .in_ctx = &source, .out_pool_size = 64 * 1024,
    };
    int ret = esp_extractor_open(&cfg, &extractor);
    if (ret != ESP_EXTRACTOR_ERR_OK) goto cleanup;
    ret = esp_extractor_parse_stream(extractor);
    if (ret != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "Parse failed: %d (check moov layout and Range support)", ret);
        goto cleanup;
    }
    ESP_LOGI(TAG, "Parsed in %" PRId64 " ms; received=%" PRIu64 "/%" PRIu32 " bytes",
             (esp_timer_get_time() - started) / 1000, source.bytes_read, source.total_size);
    esp_extractor_stream_info_t track = {0};
    ret = esp_extractor_get_stream_info(extractor, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, 0, &track);
    if (ret != ESP_EXTRACTOR_ERR_OK || track.audio_info.format != ESP_EXTRACTOR_AUDIO_FORMAT_AAC) {
        ESP_LOGE(TAG, "Test supports AAC in M4A only (not ALAC/DRM)");
        goto cleanup;
    }
    ESP_LOGI(TAG, "Track: %" PRIu32 " Hz, %u channels, duration=%" PRIu32 " ms, ASC=%" PRIu32 " bytes",
             track.audio_info.sample_rate, track.audio_info.channel, track.duration, track.spec_info_len);
    if (output_init(&output) != ESP_OK) goto cleanup;
    pcm = malloc(pcm_capacity);
    if (!pcm) goto cleanup;
    int64_t last_log = started;
    for (;;) {
        if (CONFIG_M4A_MAX_SECONDS && esp_timer_get_time() - started >= (int64_t)CONFIG_M4A_MAX_SECONDS * 1000000) {
            limited = true;
            break;
        }
        esp_extractor_frame_info_t frame = {0};
        ret = esp_extractor_read_frame(extractor, &frame);
        if (ret == ESP_EXTRACTOR_ERR_EOS) { eos = true; break; }
        if (ret != ESP_EXTRACTOR_ERR_OK) { ESP_LOGE(TAG, "Extract failed: %d", ret); goto cleanup; }
        bool frame_ok = true;
        if (frame.stream_type == ESP_EXTRACTOR_STREAM_TYPE_AUDIO && frame.frame_size) {
            if (!decoder) {
                /* MP4 extractor may prepend ADTS; configure from the actual
                 * first frame instead of assuming raw AAC from the container. */
                bool adts = frame.frame_size >= 7 && frame.frame_buffer[0] == 0xff &&
                            (frame.frame_buffer[1] & 0xf6) == 0xf0;
                esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
                aac.sample_rate = track.audio_info.sample_rate;
                aac.channel = track.audio_info.channel;
                aac.bits_per_sample = 16;
                aac.no_adts_header = !adts;
                aac.aac_plus_enable = true;
                ESP_LOGI(TAG, "Extractor AAC framing: %s", adts ? "ADTS" : "raw");
                ret = esp_aac_dec_open(&aac, sizeof(aac), &decoder);
                if (ret != ESP_AUDIO_ERR_OK) {
                    esp_extractor_release_frame(extractor, &frame);
                    ESP_LOGE(TAG, "AAC open failed: %d", ret);
                    goto cleanup;
                }
            }
            esp_audio_dec_in_raw_t raw = {.buffer = frame.frame_buffer, .len = frame.frame_size};
            bool retry_output = false;
            unsigned decode_steps = 0;
            while (raw.len || retry_output) {
                if (++decode_steps > 32) { frame_ok = false; break; }
                retry_output = false;
                raw.consumed = 0;
                esp_audio_dec_out_frame_t decoded = {.buffer = pcm, .len = pcm_capacity};
                esp_audio_dec_info_t info = {0};
                ret = esp_aac_dec_decode(decoder, &raw, &decoded, &info);
                if (raw.consumed > raw.len) { frame_ok = false; break; }
                raw.buffer += raw.consumed;
                raw.len -= raw.consumed;
                if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    if (decoded.needed_size <= pcm_capacity || decoded.needed_size > 65536) { frame_ok = false; break; }
                    uint8_t *larger = realloc(pcm, decoded.needed_size);
                    if (!larger) { frame_ok = false; break; }
                    pcm = larger;
                    pcm_capacity = decoded.needed_size;
                    retry_output = true;
                    continue;
                }
                if (ret != ESP_AUDIO_ERR_OK || (!raw.consumed && !decoded.decoded_size)) {
                    ESP_LOGE(TAG, "AAC decode failed/stalled: %d", ret);
                    frame_ok = false;
                    break;
                }
                if (decoded.decoded_size) {
                    if (decoded.decoded_size > pcm_capacity) { frame_ok = false; break; }
                    if (output_pcm(&output, &info, pcm, decoded.decoded_size) != ESP_OK) { frame_ok = false; break; }
                    if (frames++ == 0) {
                        ESP_LOGI(TAG, "FIRST_PCM: %" PRId64 " ms, HTTP bytes=%" PRIu64 "/%" PRIu32 ", requests=%" PRIu32,
                                 (esp_timer_get_time() - started) / 1000, source.bytes_read, source.total_size, source.requests);
                    }
                }
            }
        }
        bool frame_eos = EXTRACTOR_IS_EOS(frame.frame_flag);
        esp_extractor_release_frame(extractor, &frame);
        if (!frame_ok) goto cleanup;
        if (frame_eos) { eos = true; break; }
        if (esp_timer_get_time() - last_log > 5000000) {
            ESP_LOGI(TAG, "frames=%" PRIu32 " bytes=%" PRIu64 " seeks=%" PRIu32 " heap=%" PRIu32 " stack_min=%u",
                     frames, source.bytes_read, source.seeks, esp_get_free_heap_size(), (unsigned)uxTaskGetStackHighWaterMark(NULL));
            last_log = esp_timer_get_time();
        }
    }
    failed = source.failed || frames == 0;
cleanup:
    if (frames) vTaskDelay(pdMS_TO_TICKS(150)); /* Let the final DMA block drain. */
    gpio_set_level(NOMADCAST_PIN_AMP_EN, 0);
    if (output.tx) { i2s_channel_disable(output.tx); i2s_del_channel(output.tx); }
    if (output.codec) { es8156_standby_nopop(output.codec); es8156_deinitialize(output.codec); }
    if (output.bus) i2c_del_master_bus(output.bus);
    if (decoder) esp_aac_dec_close(decoder);
    free(pcm);
    if (extractor) esp_extractor_close(extractor);
    esp_mp4_extractor_unregister();
    http_source_close(&source);
    ESP_LOGI(TAG, "RESULT=%s reason=%s frames=%" PRIu32 " bytes=%" PRIu64 " requests=%" PRIu32 " seeks=%" PRIu32,
             failed ? "FAIL" : "PASS", eos ? "EOS" : limited ? "time_limit" : "error",
             frames, source.bytes_read, source.requests, source.seeks);
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    if (wifi_start() != ESP_OK) { ESP_LOGE(TAG, "WiFi failed; playback not started"); return; }
#if CONFIG_M4A_HTTP_RANGE
    ESP_LOGI(TAG, "HTTP M4A test: Range=on, no SD cache");
#else
    ESP_LOGI(TAG, "HTTP M4A test: Range=off, no SD cache");
#endif
    play_http();
    /* Keep WiFi callback context alive; this is a single-shot diagnostic. */
}
