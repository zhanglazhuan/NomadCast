/*
 * NomadCast — Alarm ringtone (I2S tone generator)
 */

#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void alarm_tone_start(void);
void alarm_tone_stop(void);
/* True only after the ringtone worker has released its I2S resources. */
bool alarm_tone_is_stopped(void);

#ifdef __cplusplus
}
#endif
