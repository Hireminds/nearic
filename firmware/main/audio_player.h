#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    NEARIC_CHIME_LISTEN = 0,
    NEARIC_CHIME_ASK,
    NEARIC_CHIME_CONFIRM,
    NEARIC_CHIME_ALERT,
} nearic_chime_t;

esp_err_t nearic_audio_player_init(void);

// Takes ownership of a heap/PSRAM buffer containing 16 kHz, 16-bit signed LE mono PCM.
void nearic_audio_player_play_pcm(uint8_t *pcm_bytes, size_t byte_len);

// Plays a non-speech WaitingClip (keeps 3D hero in WORK pose; optionally loops until stopped or stream begins).
void nearic_audio_player_play_wait_clip(uint8_t *pcm_bytes, size_t byte_len, bool loop_until_stopped);

// Queue locally synthesized microphone cues without a PCM allocation.
void nearic_audio_player_play_listen_earcon(void);
void nearic_audio_player_play_listen_end_earcon(void);

// Low-latency chunked streaming playback of 16 kHz 16-bit signed LE mono PCM.
uint32_t nearic_audio_player_stream_begin(void);
// Multiple streams in the same turn share one reply cue.
uint32_t nearic_audio_player_voice_stream_begin(uint32_t playback_stream_id, uint32_t turn_generation);
bool nearic_audio_player_stream_write(uint32_t token, const uint8_t *pcm_bytes, size_t byte_len);
void nearic_audio_player_stream_end(uint32_t token, bool ok);

// Real-time full-duplex controls: smooth ducking (200..1000 permille), < 80 ms barge-in flush & playedMs counter.
void nearic_audio_player_set_duck_gain(uint16_t gain_permille);
uint32_t nearic_audio_player_get_played_ms(uint32_t *out_playback_stream_id);
uint32_t nearic_audio_player_flush_barge_in(uint32_t *out_playback_stream_id);

void nearic_audio_player_play_chime(nearic_chime_t chime);
void nearic_audio_player_stop(void);
bool nearic_audio_player_is_playing(void);
bool nearic_audio_player_voice_stream_busy(uint32_t playback_stream_id);
void nearic_audio_player_get_levels(uint8_t out_levels[9]);

typedef struct {
    uint32_t ring_underruns;
    uint32_t inserted_silence_ms;
    uint32_t dac_write_errors;
} nearic_audio_player_stats_t;

nearic_audio_player_stats_t nearic_audio_player_take_diag_stats(bool reset);
