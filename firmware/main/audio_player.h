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

// Low-latency chunked streaming playback of 16 kHz 16-bit signed LE mono PCM.
uint32_t nearic_audio_player_stream_begin(void);
bool nearic_audio_player_stream_write(uint32_t token, const uint8_t *pcm_bytes, size_t byte_len);
void nearic_audio_player_stream_end(uint32_t token, bool ok);

void nearic_audio_player_play_chime(nearic_chime_t chime);
void nearic_audio_player_stop(void);
bool nearic_audio_player_is_playing(void);
void nearic_audio_player_get_levels(uint8_t out_levels[9]);
