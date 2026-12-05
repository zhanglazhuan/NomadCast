"""Compile the production PCM source against controlled extractor/codec/ADF IO.

Tests ownership, format acknowledgement and errors; does not emulate AAC audio.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HEADERS = {
    "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n",
    "esp_http_client.h": "#pragma once\ntypedef void *esp_http_client_handle_t;\n",
    "esp_log.h": "#define ESP_LOGI(tag,...) ((void)(tag))\n#define ESP_LOGE(tag,...) ((void)(tag))\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "freertos/FreeRTOS.h": "#pragma once\n#define pdMS_TO_TICKS(x) (x)\n",
    "freertos/task.h": "void vTaskDelay(int);\n",
    "audio_element.h": r"""
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
enum { AEL_IO_ABORT=-3,AEL_IO_FAIL=-1,AEL_IO_TIMEOUT=-4,AEL_IO_DONE=-2 };
typedef struct audio_element *audio_element_handle_t;
typedef struct {int sample_rates,channels,bits,duration;char *uri;} audio_element_info_t;
typedef struct {
 esp_err_t (*open)(audio_element_handle_t),(*close)(audio_element_handle_t),(*destroy)(audio_element_handle_t);
 int (*process)(audio_element_handle_t,char *,int);
 const char *tag;int task_stack,task_core,buffer_len,out_rb_size;bool stack_in_ext;
} audio_element_cfg_t;
#define DEFAULT_AUDIO_ELEMENT_CONFIG() {0}
audio_element_handle_t audio_element_init(audio_element_cfg_t *);
void *audio_element_getdata(audio_element_handle_t);
void audio_element_setdata(audio_element_handle_t,void *);
const char *audio_element_get_uri(audio_element_handle_t);
int audio_element_getinfo(audio_element_handle_t,audio_element_info_t *);
int audio_element_setinfo(audio_element_handle_t,audio_element_info_t *);
int audio_element_report_info(audio_element_handle_t);
int audio_element_output(audio_element_handle_t,char *,int);
void audio_element_set_output_timeout(audio_element_handle_t,int);
""",
    "esp_extractor.h": r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
typedef void *esp_extractor_handle_t;
enum {ESP_EXTRACTOR_ERR_OK=0,ESP_EXTRACTOR_ERR_EOS=4,ESP_EXTRACTOR_STREAM_TYPE_AUDIO=1,
ESP_EXTRACTOR_TYPE_MP4=5,ESP_EXTRACT_MASK_AUDIO=1,ESP_EXTRACTOR_AUDIO_FORMAT_AAC=9};
#define EXTRACTOR_IS_EOS(x) ((x)&1)
typedef struct {int format;uint32_t sample_rate;uint8_t channel;} audio_track_t;
typedef struct {audio_track_t audio_info;uint32_t duration;} esp_extractor_stream_info_t;
typedef struct {int stream_type;uint32_t frame_size;uint8_t *frame_buffer;uint8_t frame_flag;} esp_extractor_frame_info_t;
typedef struct {int type,extract_mask;int (*in_read_cb)(void *,uint32_t,void *);
int (*in_seek_cb)(uint32_t,void *);uint32_t (*in_size_cb)(void *);void *in_ctx;uint32_t out_pool_size;} esp_extractor_config_t;
int esp_extractor_open(esp_extractor_config_t *,esp_extractor_handle_t *);
int esp_extractor_parse_stream(esp_extractor_handle_t);
int esp_extractor_get_stream_info(esp_extractor_handle_t,int,int,esp_extractor_stream_info_t *);
int esp_extractor_seek(esp_extractor_handle_t,uint32_t);
int esp_extractor_read_frame(esp_extractor_handle_t,esp_extractor_frame_info_t *);
void esp_extractor_release_frame(esp_extractor_handle_t,esp_extractor_frame_info_t *);
void esp_extractor_close(esp_extractor_handle_t);
""",
    "esp_mp4_extractor.h": "int esp_mp4_extractor_register(void);\nint esp_mp4_extractor_unregister(void);\n",
    "esp_aac_dec.h": r"""
#pragma once
#include <stdbool.h>
#include <stdint.h>
enum {ESP_AUDIO_ERR_OK=0,ESP_AUDIO_ERR_BUFF_NOT_ENOUGH=-10};
typedef struct {int sample_rate,channel,bits_per_sample;bool no_adts_header,aac_plus_enable;} esp_aac_dec_cfg_t;
#define ESP_AAC_DEC_CONFIG_DEFAULT() {0}
typedef struct {uint8_t *buffer;uint32_t len,consumed;} esp_audio_dec_in_raw_t;
typedef struct {uint8_t *buffer;uint32_t len,needed_size,decoded_size;} esp_audio_dec_out_frame_t;
typedef struct {uint32_t sample_rate;uint8_t bits_per_sample,channel;} esp_audio_dec_info_t;
int esp_aac_dec_open(esp_aac_dec_cfg_t *,int,void **);
int esp_aac_dec_decode(void *,esp_audio_dec_in_raw_t *,esp_audio_dec_out_frame_t *,esp_audio_dec_info_t *);
void esp_aac_dec_close(void *);
""",
}
HARNESS = r"""
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "m4a_stream.h"
#include "http_source.h"
#include "esp_extractor.h"
#include "esp_aac_dec.h"
static int http_live,extractors,decoders,registrations,frames_released,outputs,reports,decode_calls;
static int mode; /* 1 bad codec, 2 stalled decoder, 3 invalid PCM, 4 parse fail, 5 seek fail, 6 output abort */
static bool cancel_on_format;static uint32_t seek_ms;
static esp_aac_dec_cfg_t actual_aac;
struct audio_element {audio_element_cfg_t cfg;void *data;audio_element_info_t info;};
static audio_element_handle_t active;
audio_element_handle_t audio_element_init(audio_element_cfg_t *cfg) {
 struct audio_element *el=calloc(1,sizeof(*el));el->cfg=*cfg;return el;
}
void *audio_element_getdata(audio_element_handle_t el){return el->data;}
void audio_element_setdata(audio_element_handle_t el,void *data){el->data=data;}
const char *audio_element_get_uri(audio_element_handle_t el){(void)el;return "https://cdn/episode.m4a?signature=keep";}
int audio_element_getinfo(audio_element_handle_t el,audio_element_info_t *info){*info=el->info;return 0;}
int audio_element_setinfo(audio_element_handle_t el,audio_element_info_t *info){el->info=*info;return 0;}
int audio_element_report_info(audio_element_handle_t el){(void)el;reports++;return 0;}
int audio_element_output(audio_element_handle_t el,char *buf,int n){
 (void)el;(void)buf;assert(reports>0);if(mode==6)return AEL_IO_ABORT;outputs++;return n>3?3:n;
}
void audio_element_set_output_timeout(audio_element_handle_t el,int t){(void)el;(void)t;}
int64_t esp_timer_get_time(void){return 100000;}
void vTaskDelay(int n){(void)n;assert(reports>0);if(cancel_on_format)m4a_stream_cancel(active);else m4a_stream_format_ready(active,true);}
esp_err_t http_source_open_ex(http_source_ctx_t *ctx,const char *url,bool (*cb)(void *),void *arg){
 assert(strstr(url,"?signature=keep"));assert(!cb(arg));http_live++;ctx->client=(void *)1;ctx->size_known=true;ctx->total_size=100000;return 0;
}
void http_source_close(http_source_ctx_t *ctx){if(ctx->client)http_live--;ctx->client=NULL;}
int http_source_read(void *b,uint32_t n,void *c){(void)b;(void)n;(void)c;return 0;}
int http_source_seek(uint32_t p,void *c){(void)p;(void)c;return 0;}
uint32_t http_source_size(void *c){(void)c;return 100000;}
int esp_mp4_extractor_register(void){registrations++;return 0;}
int esp_mp4_extractor_unregister(void){registrations--;return 0;}
int esp_extractor_open(esp_extractor_config_t *cfg,esp_extractor_handle_t *ex){assert(cfg->in_seek_cb&&cfg->out_pool_size==65536);extractors++;*ex=(void *)1;return 0;}
int esp_extractor_parse_stream(esp_extractor_handle_t ex){(void)ex;return mode==4?-1:0;}
int esp_extractor_get_stream_info(esp_extractor_handle_t ex,int type,int i,esp_extractor_stream_info_t *track){
 (void)ex;(void)type;(void)i;*track=(esp_extractor_stream_info_t){.audio_info={mode==1?0:ESP_EXTRACTOR_AUDIO_FORMAT_AAC,24000,2},.duration=120000};return 0;
}
int esp_extractor_seek(esp_extractor_handle_t ex,uint32_t ms){(void)ex;seek_ms=ms;return mode==5?-1:0;}
int esp_extractor_read_frame(esp_extractor_handle_t ex,esp_extractor_frame_info_t *frame){
 (void)ex;static uint8_t adts[12]={0xff,0xf1};*frame=(esp_extractor_frame_info_t){ESP_EXTRACTOR_STREAM_TYPE_AUDIO,12,adts,1};return 0;
}
void esp_extractor_release_frame(esp_extractor_handle_t ex,esp_extractor_frame_info_t *frame){(void)ex;(void)frame;frames_released++;}
void esp_extractor_close(esp_extractor_handle_t ex){(void)ex;extractors--;}
int esp_aac_dec_open(esp_aac_dec_cfg_t *cfg,int len,void **dec){(void)len;actual_aac=*cfg;decoders++;*dec=(void *)1;return 0;}
int esp_aac_dec_decode(void *dec,esp_audio_dec_in_raw_t *raw,esp_audio_dec_out_frame_t *out,esp_audio_dec_info_t *info){
 (void)dec;decode_calls++;if(mode==2)return 0;
 if(out->len<32768){out->needed_size=32768;return ESP_AUDIO_ERR_BUFF_NOT_ENOUGH;}
 raw->consumed=raw->len;out->decoded_size=8;*info=(esp_audio_dec_info_t){48000,mode==3?24:16,2};memset(out->buffer,0,8);return 0;
}
void esp_aac_dec_close(void *dec){(void)dec;decoders--;}
static void finish(audio_element_handle_t el){
 el->cfg.close(el);assert(http_live==0&&extractors==0&&decoders==0&&registrations==0);
 el->cfg.destroy(el);free(el);
}
int main(void){
 assert(m4a_stream_is_url("https://a/e.M4A?token=x"));assert(m4a_stream_is_url("http://a/e.mp4#x"));
 assert(!m4a_stream_is_url("/sdcard/e.m4a"));assert(!m4a_stream_is_url("https://a/e.mp3?type=.m4a"));
 assert(!m4a_stream_create(-1));assert(!m4a_stream_create(5000000));
 active=m4a_stream_create(45);assert(active&&active->cfg.open(active)==0);
 assert(http_live==0); /* Pipeline run/open cannot perform synchronous HTTPS. */
 assert(active->cfg.process(active,NULL,0)>0);assert(seek_ms==45000);
 assert(outputs==3&&reports==1&&frames_released==1&&decode_calls==2);
 assert(!actual_aac.no_adts_header&&actual_aac.aac_plus_enable);
 assert(active->info.sample_rates==48000&&active->info.duration==120000);
 assert(active->cfg.process(active,NULL,0)==AEL_IO_DONE);finish(active);
 for(mode=1;mode<=6;mode++){
  outputs=reports=0;active=m4a_stream_create(45);active->cfg.open(active);
  int before=frames_released;
  assert(active->cfg.process(active,NULL,0)<0);
  if(mode==2||mode==3||mode==6)assert(frames_released==before+1);
  finish(active);
 }
 mode=0;outputs=reports=0;cancel_on_format=true;active=m4a_stream_create(0);active->cfg.open(active);
 assert(active->cfg.process(active,NULL,0)==AEL_IO_ABORT);assert(outputs==0);finish(active);
 active=m4a_stream_create(0);m4a_stream_cancel(active);
 assert(active->cfg.process(active,NULL,0)==AEL_IO_ABORT);finish(active);
 puts("M4A PCM source passed: asynchronous open, Range seek, actual HE-AAC format ack, partial output, PCM growth, EOS, failures, cancellation and ownership");
}
"""

with tempfile.TemporaryDirectory(prefix="nomadcast-m4a-stream-") as directory:
    work = Path(directory)
    for name, text in HEADERS.items():
        dest = work / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(text, encoding="utf-8")
    (work / "test.c").write_text(HARNESS, encoding="utf-8")
    source = ROOT / "system/audio_player"
    # Production quoted includes search their own directory before -I; copy
    # only this source and its two own headers into the harness workspace.
    for name in ("m4a_stream.c", "m4a_stream.h", "http_source.h"):
        shutil.copyfile(source / name, work / name)
    exe = work / "test.exe"
    subprocess.run([shutil.which("gcc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(work), str(work / "m4a_stream.c"), str(work / "test.c"),
                    "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
