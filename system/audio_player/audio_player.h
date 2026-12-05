/*
 * NomadCast Audio Player — thin wrapper around ESP-ADF pipeline
 *
 * Network M4A: HTTPS Range + MP4 extractor + AAC PCM source → volume → I2S.
 * Other formats retain the ADF HTTP/file reader and auto-detect decoder.
 *
 * Control/getter APIs run on the main/LVGL owner task. Only the release-request
 * and memory-logging APIs may be called by workers.
 *
 * Usage:
 *   audio_player_play("https://example.com/podcast.m4a");
 *   audio_player_stop();
 *   audio_player_set_volume(80);
 */
#ifndef AUDIO_PLAYER_H
#define AUDIO_PLAYER_H

#include <stdbool.h>
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize audio hardware (I2C, ES8156, I2S). Call once at boot. */
bool audio_player_init(void);

/** Attach the ES8156 codec on the shared hardware I2C bus (created by main)
 *  and apply the saved volume. Call once at boot, after shared bus initialization. */
void audio_player_codec_init(i2c_master_bus_handle_t i2c_bus);
/* Owner-thread boot diagnostic: codec initialization/configuration succeeded. */
bool audio_player_codec_ready(void);

/** Start headphone jack-detect monitoring (AMP_EN GPIO18 → AP_EN GPIO44).
 *  Call once at boot (audio_player_codec_init does it). Inserting a headphone
 *  mutes the speaker amp; unplugging restores it. */
void audio_player_headphone_detect_init(void);

/** Current volume 0-100. */
int audio_player_get_volume(void);

/** Current playback position in seconds (wall-clock, pause-aware; 0 when idle). */
int audio_player_get_position_sec(void);

/** True total duration in seconds of the currently playing stream, once the
 *  decoder has reported its music info (from the M4A moov/mvhd or MP3 frame
 *  scan).  0 until then, and 0 for streams whose duration is unknown.  This is
 *  the authoritative duration — the feed's itunes:duration can be wrong. */
int audio_player_get_duration_sec(void);

/** Process decoder events and synchronize the I2S format. Call from main loop. */
void audio_player_process(void);

/** Start streaming from URL. Non-blocking — runs in a FreeRTOS task. */
bool audio_player_play(const char *url);

/** Stop playback and free pipeline resources after worker acknowledgement.
 *  A pending M4A HTTPS call can delay this until its network timeout. */
void audio_player_stop(void);

/** Pause / resume current playback. */
void audio_player_pause(bool pause);

/** Seek the currently-playing source to an absolute position (seconds).
 *  Remote M4A uses extractor time seek + HTTP Range, preserving signed URLs.
 *  Local files resolve the target to a compressed byte offset (side-car index
 *  for remuxed ADTS, else a linear estimate) and rebuild-seek. Other network
 *  streams retain the legacy `start=` query behavior. No-op (false) for
 *  local MP4/M4A (no byte-seek) or unknown duration.
 *  `duration_hint` (seconds, 0 = unknown) is used for the linear estimate when
 *  the decoder has not yet reported a duration (ADTS carries none in-band). */
bool audio_player_seek_to_sec(int target_sec, int duration_hint);

/** Set volume 0-100. */
void audio_player_set_volume(int vol);

/** Is audio currently playing? */
bool audio_player_is_playing(void);

/** Is the audio pipeline alive (playing OR paused OR mid-teardown)?
 *  True from play() until the pipeline is fully torn down and its memory freed.
 *  Use this (not is_playing) to decide when the internal DRAM is actually free
 *  again — is_playing goes false on pause/at natural end before teardown. */
bool audio_player_is_active(void);
/** True when internal DRAM is too fragmented/low to safely start a download. */
bool audio_player_memory_pressure(void);
bool audio_player_is_local_source(void);
void audio_player_log_memory(const char *where);

/** Thread-safe request: owner releases a paused pipeline if appropriate. */
void audio_player_request_release_paused(void);

/** Release pipeline memory without losing position (owner task only).
 *  After this, pause(false) will rebuild and seek to the saved position.
 *  Safe to call even when not playing — no-op if pipeline is already gone. */
void audio_player_release(void);

#ifdef __cplusplus
}
#endif

#endif
