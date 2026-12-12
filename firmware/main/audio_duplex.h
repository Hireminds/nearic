#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef void (*nearic_audio_duplex_frame_cb_t)(const int16_t clean_pcm_320[320],
                                               bool vad_speech,
                                               uint32_t peak_amplitude,
                                               void *user_ctx);

/*
 * Initialize full-duplex 16 kHz ES7210 (2 microphones) + ES8311 playback reference
 * with ESP-AFE (AEC + 2-mic MASE/SE + moderate WebRTC NS + VAD) pinned to Core 1.
 * Moderate WebRTC NS is chosen deliberately over aggressive neural gating so soft
 * unvoiced English consonants ("mcp", "git", "branch", "ssh") survive into STT.
 */
esp_err_t nearic_audio_duplex_start(nearic_audio_duplex_frame_cb_t on_frame, void *user_ctx);

bool nearic_audio_duplex_is_running(void);

/* Push synchronous 16 kHz mono DAC reference samples from audio_player into AEC reference ring. */
void nearic_audio_duplex_push_playback_ref(const int16_t *mono_samples, size_t sample_count);

/* Latest 9-bar VoiceBar amplitude snapshot computed from clean user speech. */
void nearic_audio_duplex_get_mic_levels(uint8_t out_levels[9]);
