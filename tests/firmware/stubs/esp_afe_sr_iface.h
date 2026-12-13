#pragma once

#include <stdint.h>
#include "esp_afe_config.h"

enum { VAD_SPEECH = 1 };
typedef struct { int ret_value, data_size, vad_state; int16_t *data; } afe_fetch_result_t;
typedef void esp_afe_sr_data_t;
typedef struct {
    esp_afe_sr_data_t *(*create_from_config)(afe_config_t *cfg);
    int (*get_feed_chunksize)(esp_afe_sr_data_t *data);
    int (*feed)(esp_afe_sr_data_t *data, const int16_t *pcm);
    afe_fetch_result_t *(*fetch)(esp_afe_sr_data_t *data);
    void (*destroy)(esp_afe_sr_data_t *data);
} esp_afe_sr_iface_t;
