#pragma once

#include <stdbool.h>

typedef enum { AFE_MODE_LOW_COST, AFE_MODE_HIGH_PERF } afe_mode_t;
typedef enum { AFE_TYPE_SR = 0, AFE_TYPE_FD = 3 } afe_type_t;
enum { AFE_NS_MODE_WEBRTC, VAD_MODE_2 };
typedef enum {
    AFE_MEMORY_ALLOC_MORE_INTERNAL = 1,
    AFE_MEMORY_ALLOC_INTERNAL_PSRAM_BALANCE = 2,
    AFE_MEMORY_ALLOC_MORE_PSRAM = 3,
} afe_memory_alloc_mode_t;
typedef struct {
    afe_mode_t afe_mode;
    afe_type_t afe_type;
    bool aec_init, se_init, ns_init, vad_init, wakenet_init, agc_init;
    int afe_ns_mode, vad_mode, vad_min_speech_ms, vad_min_noise_ms;
    afe_memory_alloc_mode_t memory_alloc_mode;
    int afe_perferred_core, afe_perferred_priority;
} afe_config_t;

afe_config_t *afe_config_init(const char *format, void *models, afe_type_t type, afe_mode_t mode);
#define afe_config_check(cfg) (cfg)
#define afe_config_free(cfg) ((void)(cfg))
