#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "volume_state.h"

esp_err_t nearic_audio_volume_init(void);
bool nearic_audio_volume_available(void);
uint8_t nearic_audio_volume_level(void);
uint8_t nearic_audio_volume_adjust(int step);
bool nearic_audio_volume_prepare(nearic_volume_change_t *change);
void nearic_audio_volume_receive(const nearic_volume_snapshot_t *snapshot);
void *nearic_audio_volume_speaker_handle(void);
void *nearic_audio_volume_microphone_handle(void);
bool nearic_audio_volume_is_hw_muted(void);
bool nearic_audio_volume_mic_init_deferred(void);
esp_err_t nearic_audio_volume_recover_microphone(void);
uint32_t nearic_audio_volume_mic_recoveries(void);
