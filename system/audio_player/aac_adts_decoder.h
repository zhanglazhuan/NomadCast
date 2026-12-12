/*
 * Local AAC-ADTS decoder element — decodes the remuxed `.aac` files produced by
 * apps/podcast/mp4_remux.c using the NEW esp_aac_dec codec (the same codec the
 * streaming M4A path uses), instead of ADF's precompiled `aac_decoder` element.
 *
 * Why: the precompiled Helix `aac_decoder` fails to decode HE-AAC (SBR) ADTS
 * with "AAC decoder encountered error 1 40" even with plus_enable set — the
 * same stream decodes cleanly through esp_aac_dec (aac_plus_enable=true), which
 * is proven by the streaming M4A path ("I2S synced: 44100 Hz").  Local playback
 * of HE-AAC podcasts was therefore silent while MP3 podcasts (e.g. Round Table China) worked.
 *
 * This element is a drop-in replacement for esp_decoder on the AAC-ADTS code
 * path: it reads raw ADTS bytes from the upstream reader via audio_element_input,
 * resyncs to frame boundaries, feeds complete frames to esp_aac_dec, and emits
 * PCM.  The existing reader-seek / i2s-sync / position tracking in audio_player.c
 * all keep working unchanged.
 */
#pragma once

#include "audio_element.h"
#include "audio_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the AAC-ADTS decoder element.  Tag is "decoder" so audio_player.c can
 * find it exactly like it does esp_decoder. */
audio_element_handle_t aac_adts_decoder_init(void);

#ifdef __cplusplus
}
#endif
