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
static uint32_t last_audio_state_revision;
static char last_played_audio_path[sizeof(((nearic_demo_state_t *)0)->audio_path)];

void nearic_demo_runtime_init(void)
{
    if (demo_lock == NULL) {
        demo_lock = xSemaphoreCreateMutex();
    }
}

typedef struct {
    uint32_t token;
    bool started;
    size_t total_bytes;
} stream_ctx_t;

static esp_err_t on_audio_chunk(const uint8_t *data, size_t len, void *context)
{
    stream_ctx_t *ctx = context;
    if (!ctx->started) {
        ctx->token = nearic_audio_player_stream_begin();
        if (ctx->token == 0) {
            return ESP_ERR_NO_MEM;
        }
        ctx->started = true;
    }
    if (!nearic_audio_player_stream_write(ctx->token, data, len)) {
        return ESP_ERR_INVALID_STATE;
    }
    ctx->total_bytes += len;
    return ESP_OK;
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
    uint32_t prev_audio_rev = 0;
    uint32_t prev_audio_state_rev = 0;
    char prev_audio_path[sizeof(state->audio_path)] = {0};

    xSemaphoreTake(demo_lock, portMAX_DELAY);
    const bool rev_changed = state->active && state->revision != last_seen_revision;
    const bool has_new_audio = state->active &&
        state->audio_revision != 0 &&
        state->audio_path[0] != '\0' &&
        (state->audio_revision != last_played_audio_revision ||
         strcmp(state->audio_path, last_played_audio_path) != 0);

    if (has_new_audio && endpoint != NULL) {
        // Publish state with has_audio=true immediately so UI navigates if needed, while
        // demo_ui keeps the voice wave hidden until audio_worker begins actual playback.
        prev_audio_rev = last_played_audio_revision;
        prev_audio_state_rev = last_audio_state_revision;
        memcpy(prev_audio_path, last_played_audio_path, sizeof(prev_audio_path));
        should_fetch_audio = true;
        audio_rev = state->audio_revision;
        memcpy(audio_path, state->audio_path, sizeof(audio_path));
        last_played_audio_revision = audio_rev;
        last_audio_state_revision = state->revision;
        memcpy(last_played_audio_path, audio_path, sizeof(last_played_audio_path));
        last_seen_revision = state->revision;
        current_state = *state;
        current_state.has_audio = true;
    } else {
        if (!state->active && current_state.active) {
            should_stop_audio = true;
        }
        nearic_demo_state_t published = *state;
        published.has_audio = state->active &&
            state->audio_revision != 0 &&
            state->audio_revision == last_played_audio_revision &&
            state->revision == last_audio_state_revision;
        current_state = published;
        if (state->active) {
            last_seen_revision = state->revision;
            if (rev_changed) {
                if (state->mode == NEARIC_DEMO_MODE_LISTEN) {
                    play_chime = true;
                    chime = NEARIC_CHIME_LISTEN;
                } else if (state->mode == NEARIC_DEMO_MODE_ASK) {
                    play_chime = true;
                    chime = NEARIC_CHIME_ASK;
                } else if (state->mode == NEARIC_DEMO_MODE_ALERT) {
                    play_chime = true;
                    chime = NEARIC_CHIME_ALERT;
                } else if (state->mode != NEARIC_DEMO_MODE_SPEAK) {
                    should_stop_audio = true;
                }
            }
        } else {
            last_seen_revision = 0;
            last_played_audio_revision = 0;
            last_audio_state_revision = 0;
            last_played_audio_path[0] = '\0';
        }
    }
    xSemaphoreGive(demo_lock);

    if (should_fetch_audio && endpoint != NULL) {
        int http_status = 0;
        stream_ctx_t stream = {0};
        esp_err_t err = nearic_https_stream_binary(endpoint, audio_path, DEMO_AUDIO_MAX_BYTES,
                                                   on_audio_chunk, &stream, &http_status);
        if (stream.started) {
            nearic_audio_player_stream_end(stream.token, err == ESP_OK);
        }
        if (err == ESP_OK) {
            ESP_LOGI(tag, "Streamed demo PCM audio (%u bytes, rev=%" PRIu32 ")",
                     (unsigned)stream.total_bytes, audio_rev);
        } else if (err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(tag, "Demo audio stream failed: %s (http=%d)", esp_err_to_name(err), http_status);
            if (!stream.started && http_status != 404) {
                xSemaphoreTake(demo_lock, portMAX_DELAY);
                last_played_audio_revision = prev_audio_rev;
                last_audio_state_revision = prev_audio_state_rev;
                memcpy(last_played_audio_path, prev_audio_path, sizeof(last_played_audio_path));
                xSemaphoreGive(demo_lock);
            }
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
