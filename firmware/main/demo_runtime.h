#pragma once

#include <stdbool.h>

#include "demo_wire.h"
#include "device_https.h"

void nearic_demo_runtime_init(void);
void nearic_demo_runtime_receive(const nearic_demo_state_t *state, const nearic_update_endpoint_t *endpoint);
bool nearic_demo_runtime_get_state(nearic_demo_state_t *out);
void nearic_demo_runtime_submit_answer(const char *question_id, bool choice_yes, const char *label);
bool nearic_demo_runtime_prepare_answer(nearic_demo_answer_t *out);
void nearic_demo_runtime_ack_answer(const char *question_id);
