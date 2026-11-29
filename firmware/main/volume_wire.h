#pragma once

#include "cJSON.h"
#include "volume_state.h"

cJSON *nearic_volume_encode_change(const nearic_volume_change_t *change);
bool nearic_volume_parse_snapshot(const cJSON *response, nearic_volume_snapshot_t *snapshot);
