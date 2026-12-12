/*
 * Streaming radio decoder element (see stream_decoder.c for the rationale).
 */
#pragma once

#include "audio_element.h"
#include "audio_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the streaming decoder element.  Tag is "decoder" so audio_player.c
 * can find it exactly like it does esp_decoder. */
audio_element_handle_t stream_decoder_init(void);

#ifdef __cplusplus
}
#endif
