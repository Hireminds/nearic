#pragma once

#include <stdbool.h>

#include "cJSON.h"

bool nearic_json_unique_keys(const cJSON *object);
const char *nearic_json_ascii_token(const cJSON *item, size_t max_length);
