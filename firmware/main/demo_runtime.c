#include "demo_runtime.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "audio_player.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "service_runtime.h"

enum {
    DEMO_AUDIO_MAX_BYTES = 1024 * 1024,
};

static const char tag[] = "nearic_demo";
static SemaphoreHandle_t demo_lock;
static nearic_demo_state_t current_state;
static nearic_demo_answer_t pending_answer;
static uint32_t last_seen_revision;
static uint32_t last_played_audio_revision;

void nearic_demo_runtime_init(void)
{
    if (demo_lock == NULL) {
        demo_lock = xSemaphoreCreateMutex();
    }
}

void nearic_demo_runtime_receive(const nearic_demo_state_t *state, const nearic_update_endpoint_t *endpoint)
{
    if (demo_lock == NULL || state == NULL) {
        return;
    }

    bool should_fetch_audio = false;
    bool should_stop_audio = false;
    bool play_chime = false;
    nearic_chime_t chime = NEARIC_CHIME_LISTEN;
    char audio_path[sizeof(state->audio_path)] = {0};
    uint32_t audio_rev = 0;

    xSemaphoreTake(demo_lock, portMAX_DELAY);
    const bool rev_changed = state->active && state->revision != last_seen_revision;
    if (!state->active && current_state.active) {
        should_stop_audio = true;
    }
    current_state = *state;
    if (state->active) {
        last_seen_revision = state->revision;
        if (state->audio_revision > last_played_audio_revision && state->audio_path[0] != '\0') {
            should_fetch_audio = true;
            audio_rev = state->audio_revision;
            memcpy(audio_path, state->audio_path, sizeof(audio_path));
        } else if (rev_changed) {
            if (state->mode == NEARIC_DEMO_MODE_IDLE || state->mode == NEARIC_DEMO_MODE_OFFLINE) {
                should_stop_audio = true;
            } else if (state->mode == NEARIC_DEMO_MODE_LISTEN) {
                play_chime = true;
                chime = NEARIC_CHIME_LISTEN;
            } else if (state->mode == NEARIC_DEMO_MODE_ASK) {
                play_chime = true;
                chime = NEARIC_CHIME_ASK;
            } else if (state->mode == NEARIC_DEMO_MODE_ALERT) {
                play_chime = true;
                chime = NEARIC_CHIME_ALERT;
            }
        }
    } else {
        last_seen_revision = 0;
    }
    xSemaphoreGive(demo_lock);

    if (should_fetch_audio && endpoint != NULL) {
        uint8_t *pcm = NULL;
        size_t pcm_len = 0;
        int http_status = 0;
        esp_err_t err = nearic_https_get_binary(endpoint, audio_path, DEMO_AUDIO_MAX_BYTES, &pcm, &pcm_len, &http_status);
        if (err == ESP_OK && pcm != NULL && pcm_len >= 2) {
            xSemaphoreTake(demo_lock, portMAX_DELAY);
            last_played_audio_revision = audio_rev;
            xSemaphoreGive(demo_lock);
            ESP_LOGI(tag, "Playing demo PCM audio (%u bytes, rev=%" PRIu32 ")", (unsigned)pcm_len, audio_rev);
            nearic_audio_player_play_pcm(pcm, pcm_len);
        } else {
            ESP_LOGW(tag, "Demo audio fetch failed: %s (http=%d)", esp_err_to_name(err), http_status);
            free(pcm);
        }
    } else if (should_stop_audio) {
        nearic_audio_player_stop();
    } else if (play_chime) {
        nearic_audio_player_play_chime(chime);
    }
}

bool nearic_demo_runtime_get_state(nearic_demo_state_t *out)
{
    if (out == NULL) {
        return false;
    }
    if (demo_lock == NULL) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    xSemaphoreTake(demo_lock, portMAX_DELAY);
    *out = current_state;
    const bool active = current_state.active;
    xSemaphoreGive(demo_lock);
    return active;
}

void nearic_demo_runtime_submit_answer(const char *question_id, bool choice_yes, const char *label)
{
    if (demo_lock == NULL || question_id == NULL || question_id[0] == '\0') {
        return;
    }
    xSemaphoreTake(demo_lock, portMAX_DELAY);
    memset(&pending_answer, 0, sizeof(pending_answer));
    pending_answer.pending = true;
    pending_answer.choice_yes = choice_yes;
    strncpy(pending_answer.question_id, question_id, sizeof(pending_answer.question_id) - 1);
    if (label != NULL) {
        strncpy(pending_answer.label, label, sizeof(pending_answer.label) - 1);
    }
    xSemaphoreGive(demo_lock);
    nearic_service_runtime_wake();
}

bool nearic_demo_runtime_prepare_answer(nearic_demo_answer_t *out)
{
    if (demo_lock == NULL || out == NULL) {
        return false;
    }
    xSemaphoreTake(demo_lock, portMAX_DELAY);
    const bool pending = pending_answer.pending;
    if (pending) {
        *out = pending_answer;
    }
    xSemaphoreGive(demo_lock);
    return pending;
}

void nearic_demo_runtime_ack_answer(const char *question_id)
{
    if (demo_lock == NULL || question_id == NULL) {
        return;
    }
    xSemaphoreTake(demo_lock, portMAX_DELAY);
    if (pending_answer.pending && strcmp(pending_answer.question_id, question_id) == 0) {
        memset(&pending_answer, 0, sizeof(pending_answer));
    }
    xSemaphoreGive(demo_lock);
}
