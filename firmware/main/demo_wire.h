#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

enum {
    NEARIC_DEMO_MAX_CHAT = 4,
};

typedef enum {
    NEARIC_DEMO_MODE_IDLE = 0,
    NEARIC_DEMO_MODE_LISTEN,
    NEARIC_DEMO_MODE_WORK,
    NEARIC_DEMO_MODE_SPEAK,
    NEARIC_DEMO_MODE_ASK,
    NEARIC_DEMO_MODE_BUSY,
    NEARIC_DEMO_MODE_ALERT,
    NEARIC_DEMO_MODE_OFFLINE,
} nearic_demo_mode_t;

typedef enum {
    NEARIC_DEMO_SCREEN_UNCHANGED = 0,
    NEARIC_DEMO_SCREEN_HOME,
    NEARIC_DEMO_SCREEN_SESSIONS,
    NEARIC_DEMO_SCREEN_QUESTIONS,
    NEARIC_DEMO_SCREEN_CHAT,
    NEARIC_DEMO_SCREEN_REQUEST,
    NEARIC_DEMO_SCREEN_SETTINGS,
} nearic_demo_screen_t;

typedef struct {
    char id[65];
    char title[161];
    char detail[241];
    char yes[65];
    char no[65];
    char positive[141];
    char negative[141];
} nearic_demo_question_t;

typedef struct {
    bool from_user;
    char text[161];
} nearic_demo_message_t;

typedef struct {
    bool active;
    uint32_t revision;
    nearic_demo_mode_t mode;
    nearic_demo_screen_t screen;
    char work_text[161];
    char speak_text[257];
    char audio_path[97];
    uint32_t audio_revision;
    bool has_audio;
    bool has_question;
    nearic_demo_question_t question;
    uint8_t chat_count;
    nearic_demo_message_t chat[NEARIC_DEMO_MAX_CHAT];
    uint8_t unread_count;
    uint8_t question_count;
} nearic_demo_state_t;

typedef struct {
    bool pending;
    char question_id[65];
    bool choice_yes;
    char label[129];
} nearic_demo_answer_t;

// Parse optional "demoState" object from /device/v1/sync JSON.
// Returns true when an active demoState object was parsed.
bool nearic_demo_parse_snapshot(const cJSON *snapshot, nearic_demo_state_t *out);

// Encode a pending demoAnswer object for /device/v1/sync. Caller owns returned cJSON.
cJSON *nearic_demo_encode_answer(const nearic_demo_answer_t *answer);
