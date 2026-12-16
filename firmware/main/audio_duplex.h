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
 * with ESP-AFE (one active capsule + reference, LOW_COST AEC, WebRTC NS and VAD) on Core 1.
 * Moderate WebRTC NS is chosen deliberately over aggressive neural gating so soft
 * unvoiced English consonants ("mcp", "git", "branch", "ssh") survive into STT.
 */
esp_err_t nearic_audio_duplex_start(nearic_audio_duplex_frame_cb_t on_frame, void *user_ctx);

bool nearic_audio_duplex_is_running(void);

/* Push synchronous 16 kHz mono DAC reference samples from audio_player into AEC reference ring. */
void nearic_audio_duplex_push_playback_ref(const int16_t *mono_samples, size_t sample_count, bool earcon);

/* Latest 9-bar VoiceBar amplitude snapshot computed from clean user speech. */
void nearic_audio_duplex_get_mic_levels(uint8_t out_levels[9]);

void nearic_audio_duplex_reset_playback_ref(void);

/* Latest 16-bit RMS of the AEC playback reference channel (MIC3 hardware loopback or sw_ref). */
uint16_t nearic_audio_duplex_get_ref_rms(void);

typedef struct {
    uint32_t raw_rms[4], raw_peak[4];
    uint32_t clean_rms, clean_peak, vad_frames;
    uint32_t rx_frames, rx_errors, afe_frames, afe_errors;
} nearic_audio_duplex_stats_t;

typedef struct {
    const char *afe_format;
    const char *afe_mode;
    const char *afe_type;
    unsigned afe_channels;
    bool feed_alive, fetch_alive;
} nearic_audio_duplex_metadata_t;

/* Raw frames count DMA blocks, clean frames count 20 ms output frames. NULL discards the interval. */
void nearic_audio_duplex_take_diag_stats(nearic_audio_duplex_stats_t *out, bool reset);
nearic_audio_duplex_metadata_t nearic_audio_duplex_get_metadata(void);

/* Elapsed microseconds, including blocking inside the codec and AFE calls.
 * The measurement interval is independent of voice turns. Zero deadline disables it. */
typedef struct {
    uint64_t mic_read_us, prepare_us, feed_us, fetch_us;
    uint32_t feed_calls, fetch_calls;
} nearic_duplex_timing_t;
void nearic_audio_duplex_profile_until(uint64_t until_ms);
nearic_duplex_timing_t nearic_audio_duplex_take_timing(void);
