#pragma once
#include "audio_element.h"
#include <stdbool.h>

/* One worker owns HTTP, extractor, AAC and PCM. The main owner controls the
 * existing volume/I2S pipeline and acknowledges each decoded format change. */
bool m4a_stream_is_url(const char *url);
audio_element_handle_t m4a_stream_create(int start_sec);
void m4a_stream_cancel(audio_element_handle_t element);
void m4a_stream_format_ready(audio_element_handle_t element, bool ready);
