#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

#define NEARIC_CONVERSATION_FRAME_MAX 65536U
#define NEARIC_CONVERSATION_KEY 129
#define NEARIC_CONVERSATION_OPTIONS 24

typedef struct {
    char session[NEARIC_CONVERSATION_KEY];
    uint32_t generation;
    uint32_t revision;
} nearic_recipient_t;

/* A by-value address, never an index in a mutable list. Only questions use answer_id. */
typedef struct {
    nearic_recipient_t recipient;
    char question[NEARIC_CONVERSATION_KEY];
    char answer_id[37];
} nearic_answer_target_t;

typedef enum {
    NEARIC_CONVERSATION_GET,
    NEARIC_CONVERSATION_SELECT,
    NEARIC_CONVERSATION_READ,
    NEARIC_CONVERSATION_ANSWER
} nearic_conversation_action_t;

typedef struct {
    nearic_conversation_action_t action;
    const nearic_answer_target_t *target;
    const char *before;
    const char *through;
    int session_offset, question_offset;
    const char *option_ids[NEARIC_CONVERSATION_OPTIONS];
    unsigned option_count;
} nearic_conversation_request_t;

/* LVGL consumes an immutable page. The WebSocket worker owns no UI objects. */
typedef struct {
    uint32_t epoch;
    bool supported, changed, conflict, recording, transcribing, muted;
    bool answer_sent, empty;
    bool dictation_failed; /* The voice core dropped an answer that never got a transcript. */
    cJSON *snapshot, *result; /* ownership transferred to caller */
} nearic_conversation_update_t;

const char *nearic_conversation_text(const cJSON *object, const char *name);
uint32_t nearic_conversation_number(const cJSON *object, const char *name);
bool nearic_conversation_snapshot(const cJSON *page, nearic_recipient_t *active);
bool nearic_conversation_target(const cJSON *item, uint32_t revision, nearic_answer_target_t *target);
const cJSON *nearic_conversation_find(const cJSON *page, const nearic_answer_target_t *target);
bool nearic_conversation_answerable(const cJSON *item);
bool nearic_conversation_own_message(const cJSON *message);
char *nearic_conversation_encode(const nearic_conversation_request_t *request, const char *request_id);
