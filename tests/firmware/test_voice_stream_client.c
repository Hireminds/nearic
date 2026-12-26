#define NEARIC_CUSTOM_SEMPHR_STUB
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include "audio_duplex.h"
#include "audio_player.h"
#include "audio_volume.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_codec_dev.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hero_store.h"
#include "service_runtime.h"
#include "voice_audio.h"
#include "voice_earcon.h"
#include "voice_stream_client.h"
#include "wake_spotter.h"

static int g_mutex_locked[16];
static unsigned g_mutex_count;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    assert(g_mutex_count < 16);
    g_mutex_locked[g_mutex_count] = 0;
    return &g_mutex_locked[g_mutex_count++];
}

int xSemaphoreTake(SemaphoreHandle_t lock, TickType_t ticks)
{
    (void)ticks;
    int *flag = (int *)lock;
    assert(flag != NULL && *flag == 0);
    *flag = 1;
    return pdTRUE;
}

void xSemaphoreGive(SemaphoreHandle_t lock)
{
    int *flag = (int *)lock;
    assert(flag != NULL && *flag == 1);
    *flag = 0;
}

void vSemaphoreDelete(SemaphoreHandle_t lock) { (void)lock; }

/* Drive the real WSS callback, control task and player one scheduling step at a time. */
esp_event_handler_t ws_handler;
typedef struct {
    esp_event_handler_t handler;
    void *context;
    bool started;
    bool destroyed;
} mock_websocket_t;
static mock_websocket_t ws_handles[8];
static mock_websocket_t *latest_ws;
static unsigned ws_init_count, ws_start_count, ws_stop_count, ws_destroy_count;
static bool fail_ws_registration, fail_ws_start;
static TaskFunction_t control, audio, tx, spotter_worker;
static nearic_audio_duplex_frame_cb_t capture_frame;
static bool in_spotter_worker, spotter_notified;
static unsigned spotter_calls, spotter_external, spotter_internal, preroll_sent;
static int16_t detected_sample, last_tx_sample;
static jmp_buf idle;
static bool notified, tx_notified, fail_psram, hw_muted = true;
static unsigned boot_count, turn_end_count, barge_in_diag_count, spotter_attempt_count, tx_psram_attempts, tx_internal_attempts, bin_sent_count;
static uint32_t last_diag_spotter_drops;
static unsigned hero_assign_count, hero_status_sent_count, service_wake_count, hello_sent_count;
static char last_assigned_hero[32];
static bool last_hero_voice_busy;
static bool stub_hero_ready = true;
static bool stub_hero_has_deferred;
static bool stub_hero_report_now;
static uint32_t stub_hero_ws_seq;
static nearic_hero_active_report_t stub_hero_report = {
    .hero_id = "explorer",
    .version = "1.0.0",
    .sync_status = NEARIC_HERO_SYNC_SYNCED,
};
static char last_hero_status_id[32];
static char last_hero_status_state[24];
static bool last_hello_has_hero_cap;
static char last_hello_active_hero[32];
static unsigned turn_start_count;
static bool last_turn_start_has_interrupted;
static uint32_t last_interrupted_stream, last_interrupted_ms;
static uint32_t yield_playback_at_ms;
static uint16_t last_turn_start_preroll_ms;
static char last_turn_start_id[37];
static char last_session[NEARIC_CONVERSATION_KEY], last_question[NEARIC_CONVERSATION_KEY];
static unsigned last_generation, last_revision;
static uint16_t stub_ref_rms;
static unsigned ref_reset_count;
static bool spotter_matches = true;
static bool last_spotter_speaker_active;
static nearic_spotter_attempt_t stub_attempt;
static void (*spotter_hook)(void);
static uint32_t mic_recoveries;
static uint8_t volume_level = 65;
static bool in_audio_worker;
static unsigned lead_ins_finished;
static int64_t now_ms = 1000;
static int16_t output[22000];
static size_t written, cue_samples;

int xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t bytes, void *ctx,
                            unsigned priority, TaskHandle_t *task, int core)
{
    (void)ctx; (void)priority;
    *task = &control;
    if (strcmp(name, "nearic_audio") == 0) {
        audio = fn;
        *task = &audio;
    } else if (strcmp(name, "nearic_voice_ctl") == 0) {
        control = fn;
    } else if (strcmp(name, "nearic_spotter") == 0) {
        assert(bytes == 16384 && core == 0 && priority == tskIDLE_PRIORITY + 5);
        assert(fail_psram && spotter_external == 1);
        ++spotter_internal;
        spotter_worker = fn;
        *task = &spotter_worker;
    } else if (strcmp(name, "nearic_voice_tx") == 0) {
        assert(bytes == 6144 && core == 0);
        assert(fail_psram && tx_psram_attempts == 1 && tx_internal_attempts == 0);
        ++tx_internal_attempts;
        tx = fn;
        *task = &tx;
    }
    return pdPASS;
}

int xTaskCreatePinnedToCoreWithCaps(TaskFunction_t fn, const char *name, uint32_t bytes, void *ctx,
                                    unsigned priority, TaskHandle_t *task, int core, unsigned caps)
{
    (void)ctx; (void)priority;
    if (!strcmp(name, "nearic_spotter")) {
        assert(bytes == 16384 && core == 0 && priority == tskIDLE_PRIORITY + 5);
        assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        ++spotter_external;
        if (fail_psram) return pdFAIL;
        spotter_worker = fn;
        *task = &spotter_worker;
        return pdPASS;
    }
    assert(!strcmp(name, "nearic_voice_tx") && bytes == 6144 && core == 0);
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    assert(tx_psram_attempts == 0 && tx_internal_attempts == 0);
    ++tx_psram_attempts;
    if (fail_psram) return pdFAIL;
    tx = fn;
    *task = &tx;
    return pdPASS;
}

void xTaskNotifyGive(TaskHandle_t task)
{
    if (task == &audio) notified = true;
    if (task == &spotter_worker) spotter_notified = true;
    if (task == &tx) tx_notified = true;
}
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    assert(clear && (ticks == portMAX_DELAY || ticks == pdMS_TO_TICKS(100)));
    bool *ready = in_spotter_worker ? &spotter_notified : ticks == portMAX_DELAY ? &notified : &tx_notified;
    if (!*ready) longjmp(idle, 1);
    *ready = false;
    return 1;
}

esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg)
{
    assert(cfg->buffer_size == 4096 && cfg->pingpong_timeout_sec == 12 && cfg->ping_interval_sec == 15);
    assert(cfg->task_core_id_set && cfg->task_core_id == 0 && cfg->task_prio == tskIDLE_PRIORITY + 6);
    assert(ws_init_count < sizeof(ws_handles) / sizeof(ws_handles[0]));
    latest_ws = &ws_handles[ws_init_count++];
    return latest_ws;
}

static void emit_ws_event(mock_websocket_t *client, int32_t event)
{
    esp_websocket_event_data_t data = {.client = client};
    assert(client->handler);
    client->handler(client->context, NULL, event, &data);
}

esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client, int32_t id,
                                        esp_event_handler_t fn, void *ctx)
{
    mock_websocket_t *ws = client;
    assert(id == WEBSOCKET_EVENT_ANY && !ws->handler && !ws->destroyed);
    if (fail_ws_registration) return ESP_FAIL;
    ws->handler = ws_handler = fn;
    ws->context = ctx;
    return ESP_OK;
}

esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client)
{
    mock_websocket_t *ws = client;
    assert(ws->handler && !ws->started && !ws->destroyed);
    ++ws_start_count;
    if (fail_ws_start) return ESP_FAIL;
    ws->started = true;
    return ESP_OK;
}

esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client)
{
    mock_websocket_t *ws = client;
    assert(!ws->destroyed);
    ++ws_stop_count;
    if (!ws->started) return ESP_FAIL;
    ws->started = false;
    emit_ws_event(ws, WEBSOCKET_EVENT_FINISH);
    return ESP_OK;
}

esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client)
{
    mock_websocket_t *ws = client;
    assert(!ws->started && !ws->destroyed);
    ws->destroyed = true;
    ++ws_destroy_count;
    return ESP_OK;
}

int esp_websocket_client_send_bin(esp_websocket_client_handle_t client, const char *data, int len, unsigned ticks)
{
    assert(client && data && len > 0 && ticks == pdMS_TO_TICKS(5000));
    nearic_voice_wire_frame_t frame;
    assert(nearic_voice_wire_decode_frame((const uint8_t *)data, len, &frame));
    if (frame.direction_flags & NEARIC_VOICE_FLAG_PREROLL) ++preroll_sent;
    memcpy(&last_tx_sample, frame.payload, sizeof(last_tx_sample));
    ++bin_sent_count;
    return len;
}

static unsigned audio_end_sent, turn_cancel_sent;

int esp_websocket_client_send_text(esp_websocket_client_handle_t client, const char *data, int len, unsigned ticks)
{
    assert(client && ticks == pdMS_TO_TICKS(5000) && len == (int)strlen(data));
    cJSON *message = cJSON_Parse(data);
    assert(message);
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(message, "type"));
    if (!strcmp(type, "voice.turn.audio_end")) ++audio_end_sent;
    if (!strcmp(type, "voice.turn.cancel")) ++turn_cancel_sent;
    if (!strcmp(type, "voice.diag") && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "event")), "boot")) {
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "minFreeInt")) == 17000);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "resetReason")) == 4);
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "afeMode")), "LOW_COST"));
        assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "afeType")), "SR"));
        ++boot_count;
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "wsConnects")) == boot_count);
        assert(cJSON_IsTrue(cJSON_GetObjectItem(message, "hwMuted")) == hw_muted);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "micRecoveries")) == mic_recoveries);
    }
    if (!strcmp(type, "voice.diag") && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "event")), "turn_end")) {
        assert(!cJSON_GetObjectItem(message, "wsConnects"));
        assert(cJSON_IsFalse(cJSON_GetObjectItem(message, "hwMuted")));
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "micRecoveries")) == 1);
        ++turn_end_count;
    }
    if (!strcmp(type, "voice.diag") && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "event")), "barge_in")) {
        last_diag_spotter_drops = (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(message, "spotterDrops"));
        ++barge_in_diag_count;
    }
    if (!strcmp(type, "voice.diag") && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "event")), "spotter_attempt")) {
        assert(cJSON_IsFalse(cJSON_GetObjectItem(message, "triggered")));
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "peakScore")) == 73);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "secondScore")) == 61);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "threshold")) == 80);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "speechMs")) == 920);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "evalFrames")) == 44);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "sustPeakQ2")) == 58);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "cleanRms")) == 410);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "cleanPeak")) == 2150);
        assert(cJSON_IsFalse(cJSON_GetObjectItem(message, "speakerActive")));
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "spotterDrops")) >= 4);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "capturedFrames")) >
               cJSON_GetNumberValue(cJSON_GetObjectItem(message, "processedFrames")));
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "profileFrames")) == 2);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "queueMaxUs")) == 12000);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "queueAvgUs")) == 6000);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "featureAvgUs")) == 75);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "normAvgUs")) == 65);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "inferCalls")) == 4);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "inferAvgUs")) == 220);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "micReadAvgUs")) == 200);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "afePrepareAvgUs")) == 30);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "afeFeedCalls")) == 3);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "afeFeedAvgUs")) == 40);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "afeFetchCalls")) == 2);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "afeFetchAvgUs")) == 12000);
        ++spotter_attempt_count;
    }
    if (!strcmp(type, "voice.playback.progress") &&
        cJSON_GetNumberValue(cJSON_GetObjectItem(message, "playbackStreamId")) == 7 &&
        cJSON_IsTrue(cJSON_GetObjectItem(message, "finished"))) {
        assert(cJSON_GetNumberValue(cJSON_GetObjectItem(message, "playedMs")) == 40);
        ++lead_ins_finished;
    }
    if (!strcmp(type, "voice.hello")) {
        ++hello_sent_count;
        last_hello_has_hero_cap = false;
        last_hello_active_hero[0] = '\0';
        const cJSON *caps = cJSON_GetObjectItem(message, "capabilities");
        if (cJSON_IsArray(caps)) {
            const cJSON *cap = NULL;
            cJSON_ArrayForEach(cap, caps) {
                if (cJSON_IsString(cap) && !strcmp(cap->valuestring, "hero_pack_v1")) {
                    last_hello_has_hero_cap = true;
                }
            }
        }
        const cJSON *ah = cJSON_GetObjectItem(message, "activeHero");
        if (cJSON_IsObject(ah)) {
            const char *hid = cJSON_GetStringValue(cJSON_GetObjectItem(ah, "heroId"));
            if (hid != NULL) strncpy(last_hello_active_hero, hid, sizeof(last_hello_active_hero) - 1U);
        }
    }
    if (!strcmp(type, "hero.status")) {
        const char *hid = cJSON_GetStringValue(cJSON_GetObjectItem(message, "heroId"));
        const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(message, "status"));
        assert(hid != NULL && st != NULL);
        strncpy(last_hero_status_id, hid, sizeof(last_hero_status_id) - 1U);
        strncpy(last_hero_status_state, st, sizeof(last_hero_status_state) - 1U);
        ++hero_status_sent_count;
    }
    if (!strcmp(type, "voice.turn.start")) {
        ++turn_start_count;
        strcpy(last_session, nearic_conversation_text(message, "sessionId"));
        strcpy(last_question, nearic_conversation_text(message, "questionId"));
        last_generation = nearic_conversation_number(message, "generation");
        last_revision = nearic_conversation_number(message, "revision");
        if (last_question[0]) assert(strlen(nearic_conversation_text(message, "answerId")) == 36);
        const cJSON *interrupted = cJSON_GetObjectItem(message, "interrupted");
        last_turn_start_has_interrupted = cJSON_IsObject(interrupted);
        if (last_turn_start_has_interrupted) {
            assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(message, "trigger")), "barge_in"));
            last_interrupted_stream = (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(interrupted, "playbackStreamId"));
            last_interrupted_ms = (uint32_t)cJSON_GetNumberValue(cJSON_GetObjectItem(interrupted, "playedMs"));
        }
        last_turn_start_preroll_ms = (uint16_t)cJSON_GetNumberValue(cJSON_GetObjectItem(message, "prerollMs"));
        const char *tid = cJSON_GetStringValue(cJSON_GetObjectItem(message, "turnId"));
        memset(last_turn_start_id, 0, sizeof(last_turn_start_id));
        if (tid != NULL) strncpy(last_turn_start_id, tid, sizeof(last_turn_start_id) - 1U);
    }
    cJSON_Delete(message);
    return len;
}
bool nearic_hero_runtime_ready(void)
{
    return stub_hero_ready;
}
uint32_t nearic_hero_runtime_ws_seq(void)
{
    return stub_hero_ws_seq;
}
bool nearic_hero_runtime_has_deferred(void)
{
    return stub_hero_has_deferred;
}
bool nearic_hero_runtime_get_report(nearic_hero_active_report_t *out_report)
{
    if (!stub_hero_ready || out_report == NULL) {
        return false;
    }
    *out_report = stub_hero_report;
    return true;
}
void nearic_hero_runtime_set_desired(const nearic_hero_desired_t *desired, bool voice_busy)
{
    assert(desired != NULL && desired->present);
    strncpy(last_assigned_hero, desired->hero_id, sizeof(last_assigned_hero) - 1);
    last_hero_voice_busy = voice_busy;
    ++hero_assign_count;
}
void nearic_hero_runtime_set_desired_ws(const nearic_hero_desired_t *desired,
                                        bool voice_busy,
                                        bool *out_report_now)
{
    assert(desired != NULL && desired->present);
    strncpy(last_assigned_hero, desired->hero_id, sizeof(last_assigned_hero) - 1);
    last_hero_voice_busy = voice_busy;
    ++stub_hero_ws_seq;
    ++hero_assign_count;
    if (out_report_now != NULL) {
        *out_report_now = stub_hero_report_now;
    }
}
void nearic_service_runtime_wake(void)
{
    ++service_wake_count;
}
void vTaskDelay(TickType_t ticks)
{
    if (in_spotter_worker) {
        assert(ticks == 1);
        return;
    }
    assert(ticks == pdMS_TO_TICKS(50));
    longjmp(idle, 1);
}
TickType_t xTaskGetTickCount(void) { return (TickType_t)now_ms; }
int64_t esp_timer_get_time(void) { return now_ms * 1000; }
void esp_fill_random(void *data, size_t len) { memset(data, 1, len); }
uint32_t esp_random(void) { return 42; }
int esp_reset_reason(void) { return 4; }
size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 30000; }
size_t heap_caps_get_minimum_free_size(unsigned caps) { (void)caps; return 17000; }
const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t app = {.version = "0.1.0"};
    return &app;
}
esp_err_t nearic_https_get_binary(const nearic_update_endpoint_t *ep, const char *path, size_t max,
                                  uint8_t **data, size_t *len, int *status)
{
    (void)ep; (void)path; (void)max; (void)data; (void)len; (void)status;
    return ESP_FAIL;
}
esp_err_t nearic_audio_duplex_start(nearic_audio_duplex_frame_cb_t cb, void *ctx)
{
    (void)ctx;
    capture_frame = cb;
    return ESP_OK;
}
esp_err_t nearic_wake_spotter_init(nearic_wake_spotter_t *spotter, nearic_wake_word_store_t *store)
{
    (void)spotter; (void)store;
    return ESP_OK;
}
esp_err_t nearic_wake_spotter_reload(nearic_wake_spotter_t *spotter) { (void)spotter; return ESP_OK; }
static uint8_t stub_voice_q2 = 64;
static unsigned profiled, frontend_resets, push_calls;
static uint16_t last_spotter_ref_rms;
static bool stub_eval_pending, stub_pending_vad, stub_pending_speaker_active;
static uint32_t stub_pending_seq, stub_pending_voiced_evals;
static int16_t stub_pending_sample;

void nearic_wake_spotter_reset_frontend(nearic_wake_spotter_t *spotter)
{
    (void)spotter;
    assert(!in_spotter_worker);
    stub_eval_pending = false;
    stub_pending_vad = false;
    stub_pending_voiced_evals = 0;
    ++frontend_resets;
}

void nearic_wake_spotter_clear_pending(nearic_wake_spotter_t *spotter)
{
    (void)spotter;
    assert(!in_spotter_worker);
    stub_eval_pending = false;
    stub_pending_vad = false;
    stub_pending_voiced_evals = 0;
}

void nearic_wake_spotter_push_frame(nearic_wake_spotter_t *spotter,
                                    const int16_t pcm[320],
                                    bool vad,
                                    bool speaker_active,
                                    uint16_t ref_rms,
                                    uint32_t client_seq,
                                    bool profile,
                                    nearic_spotter_push_result_t *out)
{
    (void)spotter;
    assert(!in_spotter_worker && out != NULL);
    *out = (nearic_spotter_push_result_t){
        .voice_q2 = stub_voice_q2,
        .eval_due = true,
        .feature_us = profile ? 75U : 0U,
        .norm_us = profile ? 65U : 0U,
    };
    if (stub_attempt.ready) {
        out->has_attempt = true;
        out->attempt = stub_attempt;
        memset(&stub_attempt, 0, sizeof(stub_attempt));
    }
    ++push_calls;
    last_spotter_ref_rms = ref_rms;
    /* Latch an unevaluated voiced candidate across trailing silent frames, matching wake_spotter.c. */
    if (!stub_eval_pending || vad || !stub_pending_vad) {
        stub_pending_vad = vad;
        stub_pending_speaker_active = speaker_active;
        stub_pending_seq = client_seq;
        stub_pending_sample = pcm[0];
    }
    if (vad) {
        ++stub_pending_voiced_evals;
    }
    stub_eval_pending = true;
}

bool nearic_wake_spotter_prepare_eval(nearic_wake_spotter_t *spotter,
                                      nearic_spotter_eval_job_t *job,
                                      uint32_t *out_overrun_drops)
{
    (void)spotter;
    assert(in_spotter_worker && job != NULL);
    if (out_overrun_drops != NULL) {
        /* The newest pending frame is evaluated; up to NEARIC_SPOTTER_LOOKBACK_FRAMES older ones stay
         * eligible for lookback, matching wake_spotter.c. */
        const uint32_t kept = 1U + NEARIC_SPOTTER_LOOKBACK_FRAMES;
        *out_overrun_drops = (stub_pending_voiced_evals > kept) ? (stub_pending_voiced_evals - kept) : 0U;
    }
    if (!stub_eval_pending) {
        return false;
    }
    memset(job, 0, sizeof(*job));
    job->client_seq = stub_pending_seq;
    job->packed_mel[0] = (int8_t)(stub_pending_vad ? 1 : 0);
    job->packed_mel[1] = (int8_t)(stub_pending_speaker_active ? 1 : 0);
    memcpy(&job->packed_mel[2], &stub_pending_sample, sizeof(stub_pending_sample));
    stub_eval_pending = false;
    stub_pending_vad = false;
    stub_pending_voiced_evals = 0;
    return true;
}

bool nearic_wake_spotter_run_eval(const nearic_wake_spotter_t *spotter,
                                  nearic_spotter_eval_job_t *job,
                                  nearic_spotter_timing_t *timing)
{
    (void)spotter;
    assert(in_spotter_worker && job != NULL);
    if (timing != NULL) {
        ++profiled;
        *timing = (nearic_spotter_timing_t){.norm_us = 0, .infer_us = 440, .infer_calls = 2};
    }
    ++spotter_calls;
    memcpy(&detected_sample, &job->packed_mel[2], sizeof(detected_sample));
    last_spotter_speaker_active = (job->packed_mel[1] != 0);
    if (spotter_hook != NULL) {
        void (*fn)(void) = spotter_hook;
        spotter_hook = NULL;
        fn();
    }
    job->ok = true;
    job->triggered = spotter_matches && (job->packed_mel[0] != 0);
    return true;
}

bool nearic_wake_spotter_commit_eval(nearic_wake_spotter_t *spotter,
                                     const nearic_spotter_eval_job_t *job,
                                     uint8_t *out_score_scaled,
                                     nearic_spotter_attempt_t *out_attempt,
                                     bool *out_has_attempt,
                                     bool *out_more_due)
{
    (void)spotter; (void)out_attempt;
    assert(in_spotter_worker && job != NULL);
    if (out_score_scaled != NULL) *out_score_scaled = job->triggered ? 90U : 0U;
    if (out_has_attempt != NULL) *out_has_attempt = false;
    if (out_more_due != NULL) *out_more_due = false;
    return job->ok && job->triggered;
}

uint8_t nearic_wake_spotter_current_voice_q2(const nearic_wake_spotter_t *spotter)
{
    (void)spotter;
    return stub_voice_q2;
}
nearic_audio_duplex_metadata_t nearic_audio_duplex_get_metadata(void)
{
    return (nearic_audio_duplex_metadata_t){.afe_format = "RMNN", .afe_channels = 4,
                                             .afe_type = "SR", .afe_mode = "LOW_COST"};
}
void nearic_audio_duplex_profile_until(uint64_t until_ms) { (void)until_ms; }
nearic_duplex_timing_t nearic_audio_duplex_take_timing(void)
{
    return (nearic_duplex_timing_t){
        .feed_calls = 3, .mic_read_us = 600, .prepare_us = 90, .feed_us = 120,
        .fetch_calls = 2, .fetch_us = 24000,
    };
}
void nearic_audio_duplex_take_diag_stats(nearic_audio_duplex_stats_t *out, bool reset)
{
    (void)reset;
    if (out) *out = (nearic_audio_duplex_stats_t){0};
}
void nearic_audio_duplex_get_mic_levels(uint8_t levels[9]) { (void)levels; }
void nearic_audio_duplex_reset_playback_ref(void) { stub_ref_rms = 0; ++ref_reset_count; }
uint16_t nearic_audio_duplex_get_ref_rms(void) { return stub_ref_rms; }
void nearic_audio_duplex_push_playback_ref(const int16_t *pcm, size_t n, bool cue)
{
    (void)pcm;
    if (cue) cue_samples += n;
}
bool nearic_audio_volume_is_hw_muted(void) { return hw_muted; }
uint32_t nearic_audio_volume_mic_recoveries(void) { return mic_recoveries; }
bool nearic_audio_volume_available(void) { return true; }
uint8_t nearic_audio_volume_level(void) { return volume_level; }
uint8_t nearic_audio_volume_adjust(int step)
{
    assert(in_audio_worker && step == 20 && volume_level == 0);
    volume_level = 20;
    return volume_level;
}
void *nearic_audio_volume_speaker_handle(void) { return output; }
int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t speaker, int volume)
{
    assert(speaker == output && volume == volume_level);
    return ESP_CODEC_DEV_OK;
}
int esp_codec_dev_write(esp_codec_dev_handle_t speaker, void *data, int bytes)
{
    assert(speaker == output && written * 2 + bytes <= sizeof(output));
    /* Yield before the next DAC write so the spotter can interrupt an active stream. */
    if (yield_playback_at_ms && nearic_audio_player_get_played_ms(NULL) == yield_playback_at_ms) {
        yield_playback_at_ms = 0;
        longjmp(idle, 1);
    }
    memcpy(output + written, data, bytes);
    written += bytes / 2;
    if (written == 1200 * 16) nearic_audio_player_stop(); /* One keyboard loop. */
    return ESP_CODEC_DEV_OK;
}

static void tick(void)
{
    if (setjmp(idle) == 0) control(NULL);
    if (setjmp(idle) == 0) tx(NULL);
}

static void drain_spotter(void)
{
    in_spotter_worker = true;
    if (setjmp(idle) == 0) spotter_worker(NULL);
    in_spotter_worker = false;
}

static void on_frame(const int16_t pcm[320], bool vad, uint32_t peak, void *ctx)
{
    capture_frame(pcm, vad, peak, ctx);
    drain_spotter();
}

static void drain(void)
{
    written = cue_samples = 0;
    in_audio_worker = true;
    if (setjmp(idle) == 0) audio(NULL);
    in_audio_worker = false;
}

static void expect_cue(nearic_earcon_t cue)
{
    int16_t expected[3760];
    size_t samples = nearic_earcon_render(cue, 0, expected, 3760);
    drain();
    assert(cue_samples == samples && !memcmp(output, expected, samples * 2));
}

static void receive(int opcode, const void *data, size_t len)
{
    esp_websocket_event_data_t ev = {
        .op_code = opcode, .data_ptr = data, .data_len = len, .payload_len = len, .fin = true,
    };
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DATA, &ev);
}

static void json(const char *text) { receive(1, text, strlen(text)); }

static void frame(uint16_t stream, uint8_t value, bool eof)
{
    uint8_t pcm[640], packet[NEARIC_VOICE_WIRE_PACKET_BYTES];
    memset(pcm, value, sizeof(pcm));
    const size_t len = nearic_voice_wire_encode_frame(
        NEARIC_VOICE_FLAG_DOWNLINK | (eof ? NEARIC_VOICE_FLAG_EOF : 0),
        NEARIC_VOICE_CODEC_PCM_S16LE_16K, stream, value, pcm, sizeof(pcm), packet, sizeof(packet));
    assert(len == sizeof(packet));
    receive(2, packet, len);
}

static void capture_during_spotter(void)
{
    const bool prev = in_spotter_worker;
    in_spotter_worker = false;
    capture_frame((int16_t[320]){64}, false, 0, NULL);
    capture_frame((int16_t[320]){65}, false, 0, NULL);
    in_spotter_worker = prev;
}

static void inject_concurrent_downlink_during_spotter(void)
{
    /* Must succeed without deadlocking on voice_lock while spotter_lock is held! */
    frame(12, 7, true);
}

static nearic_presence_state_t state(void)
{
    nearic_presence_state_t current;
    assert(nearic_voice_stream_client_get_ui_state(&current, NULL, NULL, NULL));
    return current;
}

static void test_server_wait_cue(void)
{
    /* Service takes control either at EOU or after a manual end of capture. */
    for (unsigned tap = 0; tap <= 1; ++tap) {
        assert(nearic_voice_stream_client_tap_to_talk());
        tick();
        expect_cue(NEARIC_EARCON_LISTEN);
        char eou[160], fallback[160];
        snprintf(eou, sizeof(eou), "{\"type\":\"voice.turn.eou\",\"turnId\":\"%s\",\"serverWaitCue\":true}",
                 last_turn_start_id);
        snprintf(fallback, sizeof(fallback), "{\"type\":\"voice.wait.cue\",\"turnId\":\"%s\",\"clipId\":\"hmm_soft_01\"}",
                 last_turn_start_id);
        json("{\"type\":\"voice.turn.eou\",\"turnId\":\"previous\",\"serverWaitCue\":true,\"waitCueDelayMs\":1300}");
        json("{\"type\":\"voice.turn.eou\",\"serverWaitCue\":true}");
        assert(state() == NEARIC_PRESENCE_LISTEN);
        if (tap) assert(nearic_voice_stream_client_tap_to_talk());
        json(eou);
        expect_cue(NEARIC_EARCON_LISTEN_END);
        now_ms += 1600;
        tick();
        json("{\"type\":\"voice.wait.cue\",\"turnId\":\"previous\"}");
        drain();
        assert(!written && state() == NEARIC_PRESENCE_WORK);
        json(fallback);
        drain();
        assert(!cue_samples && written >= 420 * 16);
        json(fallback);
        drain();
        assert(!written);
        assert(nearic_voice_stream_client_cancel_turn());
    }

    /* The next ordinary EOU still arms the default timer. */
    assert(nearic_voice_stream_client_tap_to_talk());
    tick();
    json("{\"type\":\"voice.turn.eou\",\"serverWaitCue\":false}");
    expect_cue(NEARIC_EARCON_LISTEN_END);
    json("{\"type\":\"voice.turn.eou\",\"turnId\":\"previous\",\"serverWaitCue\":true}");
    /* The synced 300 ms default (was 350 ms) arms the local clip, never earlier. */
    assert(NEARIC_VOICE_WAIT_CUE_DEFAULT_MS == 300U);
    now_ms += NEARIC_VOICE_WAIT_CUE_DEFAULT_MS - 1U;
    tick();
    drain();
    assert(!written && state() == NEARIC_PRESENCE_WORK);
    now_ms += 1;
    tick();
    drain();
    assert(!cue_samples && written >= 420 * 16);
    assert(nearic_voice_stream_client_cancel_turn());
}

static void test_listen_end(void)
{
    assert(nearic_voice_stream_client_tap_to_talk());
    expect_cue(NEARIC_EARCON_LISTEN);
    assert(nearic_voice_stream_client_tap_to_talk());
    expect_cue(NEARIC_EARCON_LISTEN_END);
    json("{\"type\":\"voice.turn.eou\"}");
    drain();
    assert(!written && state() == NEARIC_PRESENCE_WORK);
    assert(nearic_voice_stream_client_cancel_turn());

    assert(nearic_voice_stream_client_tap_to_talk());
    json("{\"type\":\"voice.turn.cancelled\",\"reason\":\"empty_cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);
    assert(state() == NEARIC_PRESENCE_SLEEP);

    /* Long dictation: three minutes of LISTEN never trip anything; the emergency fuse delivers the speech. */
    assert(nearic_voice_stream_client_tap_to_talk());
    tick();
    now_ms += 180000;
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN);
    const unsigned audio_end_before = audio_end_sent, cancel_before = turn_cancel_sent;
    now_ms += NEARIC_VOICE_LISTEN_WATCHDOG_MS;
    tick();
    expect_cue(NEARIC_EARCON_LISTEN_END);
    assert(state() == NEARIC_PRESENCE_WORK);
    assert(audio_end_sent == audio_end_before + 1 && turn_cancel_sent == cancel_before);
    json("{\"type\":\"voice.turn.cancelled\"}");
    drain();
    assert(state() == NEARIC_PRESENCE_SLEEP);

    assert(nearic_voice_stream_client_tap_to_talk());
    json("{\"type\":\"voice.error\"}");
    drain();
    assert(written && !cue_samples && state() == NEARIC_PRESENCE_SLEEP);

    assert(nearic_voice_stream_client_tap_to_talk());
    json("{\"type\":\"voice.turn.eou\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);
}

/* Exercise the 64-frame metadata ring independently of the uplink policy: Stage 1 updates the
 * live Mel ring synchronously on every frame with ZERO discontinuity resets, while Core 0 drains
 * metadata in microseconds and coalesces onto a single latest-window evaluation. */
static void stall_spotter(bool expect_uplink)
{
    const unsigned sent = bin_sent_count, pushed = push_calls, calls = spotter_calls, resets = frontend_resets;
    for (int f = 1; f <= 68; ++f) capture_frame((int16_t[320]){f}, false, 0, NULL);
    tick();
    assert(bin_sent_count == sent + (expect_uplink ? 68U : 0U));
    if (expect_uplink) assert(last_tx_sample == 68);
    assert(push_calls == pushed + 68U && spotter_calls == calls);
    drain_spotter();
    assert(spotter_calls == calls + 1U && detected_sample == 68);
    assert(frontend_resets == resets);
}

static void feed_rms(uint16_t rms, bool vad, unsigned frames)
{
    int16_t pcm[320];
    for (size_t i = 0; i < 320; ++i) pcm[i] = (i & 1U) ? rms : -rms;
    for (unsigned i = 0; i < frames; ++i) {
        now_ms += 20;
        on_frame(pcm, vad, rms, NULL);
    }
    tick();
}

static void test_ambient_gates(void)
{
    spotter_matches = false;
    stub_voice_q2 = 44;
    const unsigned initial_starts = turn_start_count, initial_sent = bin_sent_count;
    feed_rms(1100, true, 25);
    assert(state() == NEARIC_PRESENCE_SLEEP);
    assert(turn_start_count == initial_starts && bin_sent_count == initial_sent);

    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":38}");
    frame(38, 5, false);
    /* Both references would admit the noise under the fixed thresholds alone. */
    for (unsigned active = 0; active <= 1; ++active) {
        stub_ref_rms = active ? 1500 : 0;
        const unsigned starts = turn_start_count, sent = bin_sent_count;
        const unsigned needed = active ? VOICE_SOFT_BARGE_ACTIVE_FRAMES : VOICE_SOFT_BARGE_QUIET_FRAMES;
        now_ms += VOICE_SOFT_BARGE_COOLDOWN_MS;
        feed_rms(1100, true, 25);
        feed_rms(1924, true, needed); /* Above the follow-up threshold, below the barge threshold. */
        stub_voice_q2 = 43;
        feed_rms(2000, true, needed);
        stub_voice_q2 = 44;
        feed_rms(2000, true, needed - 1);
        assert(turn_start_count == starts && bin_sent_count == sent);
        feed_rms(2000, true, 1);
#ifdef CONFIG_NEARIC_VOICE_SOFT_BARGE
        assert(turn_start_count == starts + 1 && !last_turn_start_has_interrupted);
        assert(last_turn_start_preroll_ms == 500 && bin_sent_count == sent + 25);
        json("{\"type\":\"voice.turn.cancelled\"}");
#else
        assert(turn_start_count == starts && bin_sent_count == sent);
#endif
        assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(38));
    }

    frame(38, 6, true);
    drain();
    tick();
    const unsigned starts = turn_start_count, sent = bin_sent_count;
    now_ms += VOICE_FOLLOWUP_ECHO_HOLDOFF_MS;
    feed_rms(1100, true, 25);
    feed_rms(1814, true, VOICE_FOLLOWUP_SPEECH_FRAMES);
    feed_rms(2000, true, VOICE_FOLLOWUP_SPEECH_FRAMES - 1);
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP && turn_start_count == starts && bin_sent_count == sent);
    feed_rms(2000, true, 1);
    assert(state() == NEARIC_PRESENCE_LISTEN && turn_start_count == starts + 1);
    json("{\"type\":\"voice.turn.cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);

    /* After the vacuum stops, quiet speech works again without waiting for four buckets. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":39}");
    frame(39, 5, true);
    drain();
    tick();
    feed_rms(1100, true, 25);
    feed_rms(60, false, 8);
    feed_rms(110, true, VOICE_FOLLOWUP_SPEECH_FRAMES);
    assert(state() == NEARIC_PRESENCE_LISTEN && turn_start_count == starts + 2);
    json("{\"type\":\"voice.turn.cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);

    /* Mute and reconnect each discard the loud history. Neither playback nor its pauses
     * may then teach the detector a new floor from residual echo. */
    for (unsigned reconnect = 0; reconnect <= 1; ++reconnect) {
        feed_rms(1100, true, 125);
        if (reconnect) {
            ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);
            ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
            tick();
        } else {
            hw_muted = true;
            feed_rms(0, false, 1);
            hw_muted = false;
        }
        json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":40}");
        frame(40, 5, true);
        stub_ref_rms = 3600;
        feed_rms(900, true, 100);
        stub_ref_rms = 0;
        feed_rms(900, false, 25);
        drain();
        tick();
        assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
        now_ms += VOICE_FOLLOWUP_ECHO_HOLDOFF_MS;
        feed_rms(110, true, VOICE_FOLLOWUP_SPEECH_FRAMES);
        assert(state() == NEARIC_PRESENCE_LISTEN);
        json("{\"type\":\"voice.turn.cancelled\"}");
        expect_cue(NEARIC_EARCON_LISTEN_END);
    }
    stub_voice_q2 = 64;
    spotter_matches = true;
}

#ifdef CONFIG_NEARIC_VOICE_SOFT_BARGE
static void open_soft_barge(const int16_t pcm[320])
{
    const unsigned starts = turn_start_count;
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":20}");
    frame(20, 5, false);
    stub_ref_rms = 3600;
    now_ms += VOICE_SOFT_BARGE_COOLDOWN_MS;
    for (unsigned i = 0; i < VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++i) {
        on_frame(pcm, true, 2900, NULL);
    }
    tick();
    assert(turn_start_count == starts + 1 && !last_turn_start_has_interrupted);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(20));
}

static void test_soft_barge_cues(const int16_t pcm[320])
{
    /* A stale acknowledgement must not discard this probe or its promoted turn. */
    open_soft_barge(pcm);
    json("{\"type\":\"voice.turn.cancelled\",\"turnId\":\"previous\"}");
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(20));
    json("{\"type\":\"voice.playback.stop\",\"playbackStreamId\":20,\"reason\":\"barge_in\"}");
    drain();
    assert(!cue_samples && state() == NEARIC_PRESENCE_LISTEN);
    json("{\"type\":\"voice.turn.cancelled\",\"turnId\":\"previous\"}");
    json("{\"type\":\"voice.turn.eou\",\"turnId\":\"previous\"}");
    assert(state() == NEARIC_PRESENCE_LISTEN);
    json("{\"type\":\"voice.turn.cancelled\",\"reason\":\"empty_cancelled\"}");
    drain();
    assert(!cue_samples && state() == NEARIC_PRESENCE_SLEEP);

    /* EOU can reach the device before playback.stop. */
    open_soft_barge(pcm);
    json("{\"type\":\"voice.turn.eou\"}");
    drain();
    assert(!cue_samples && state() == NEARIC_PRESENCE_WORK);
    assert(nearic_voice_stream_client_cancel_turn());

    /* A manual close keeps the same cue policy as the soft voice start. */
    open_soft_barge(pcm);
    json("{\"type\":\"voice.playback.stop\",\"playbackStreamId\":20}");
    assert(nearic_voice_stream_client_tap_to_talk());
    drain();
    assert(!cue_samples && state() == NEARIC_PRESENCE_WORK);
    assert(nearic_voice_stream_client_cancel_turn());
    open_soft_barge(pcm);
    json("{\"type\":\"voice.playback.stop\",\"playbackStreamId\":20}");
    assert(nearic_voice_stream_client_cancel_turn());
    drain();
    assert(!cue_samples && state() == NEARIC_PRESENCE_SLEEP);

    /* A hard wake takes over the probe without opening a new turn. */
    open_soft_barge(pcm);
    const unsigned starts = turn_start_count;
    spotter_matches = true;
    last_spotter_speaker_active = false;
    on_frame(pcm, true, 2900, NULL);
    spotter_matches = false;
    assert(last_spotter_speaker_active); /* the name is heard over the speaker reference */
    tick();
    assert(turn_start_count == starts && state() == NEARIC_PRESENCE_LISTEN);
    expect_cue(NEARIC_EARCON_LISTEN);
    json("{\"type\":\"voice.turn.cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);

    /* Legacy duck requests during a probe keep the answer at its original level. */
    open_soft_barge(pcm);
    json("{\"type\":\"voice.playback.duck\",\"playbackStreamId\":20,\"gainPermille\":280,\"holdMs\":450}");
    json("{\"type\":\"voice.turn.cancelled\"}");
    frame(20, 6, true);
    drain();
    assert(written >= cue_samples + 640 && nearic_audio_player_get_played_ms(NULL) == 40);
    for (size_t i = 0; i < 640; ++i) {
        assert(output[cue_samples + i] == (i < 320 ? 0x505 : 0x606));
    }
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
}
#else
static void test_wake_only(const int16_t pcm[320])
{
    const unsigned starts = turn_start_count, sent = bin_sent_count, pre = preroll_sent;
    const uint8_t volume = volume_level;
    stall_spotter(false);
    /* Strong speech both over the voice and in a quiet gap must stay local. */
    for (unsigned i = 0; i < 2 * VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++i)
        on_frame(pcm, true, 2900, NULL);
    tick();
    assert(turn_start_count == starts && bin_sent_count == sent);
    stub_ref_rms = 0;
    for (unsigned i = 0; i < 2 * VOICE_SOFT_BARGE_QUIET_FRAMES; ++i)
        on_frame(pcm, true, 2900, NULL);
    tick();
    assert(turn_start_count == starts && bin_sent_count == sent);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(15));
    frame(15, 6, false);
    frame(15, 7, true);
    yield_playback_at_ms = 40;
    drain();
    assert(!yield_playback_at_ms && nearic_audio_player_voice_stream_busy(15));
    assert(volume_level == volume && written == cue_samples + 640);
    for (size_t i = 0; i < 640; ++i)
        assert(output[cue_samples + i] == (i < 320 ? 0x505 : 0x606));

    /* The next frame matches the name: loud near-end voice over the speaker reference reaches the
     * spotter with speaker_active == true. Stop locally before any server round trip. */
    stub_ref_rms = 3600;
    spotter_matches = true;
    last_spotter_speaker_active = false;
    on_frame(pcm, true, 2900, NULL);
    spotter_matches = false;
    assert(last_spotter_speaker_active && last_spotter_ref_rms == 3600U);
    assert(state() == NEARIC_PRESENCE_LISTEN && !nearic_audio_player_voice_stream_busy(15));
    tick();
    assert(turn_start_count == starts + 1 && last_turn_start_has_interrupted);
    assert(last_interrupted_stream == 15 && last_interrupted_ms == 40);
    assert(last_turn_start_preroll_ms == 500 && preroll_sent == pre + 25);
    assert(bin_sent_count == sent + 25 && last_tx_sample == pcm[0]);
    expect_cue(NEARIC_EARCON_LISTEN);
    json("{\"type\":\"voice.turn.eou\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);

    /* Speech without a name still opens a turn after the final response drains. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":16}");
    frame(16, 8, true);
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    now_ms += 520;
    for (unsigned i = 0; i < VOICE_FOLLOWUP_SPEECH_FRAMES; ++i)
        on_frame(pcm, true, 2900, NULL);
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN && turn_start_count == starts + 2);
    assert(!last_turn_start_has_interrupted);
    drain();
    assert(!cue_samples);
    json("{\"type\":\"voice.turn.cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);
}
#endif

static void test_document_work(bool after_eof)
{
    const unsigned finished_before = lead_ins_finished;
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":7}");
    frame(7, 1, false);
    if (after_eof) frame(7, 2, true);
    json("{\"type\":\"voice.turn.document_work\"}");
    tick();
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(7));
    if (!after_eof) {
        frame(7, 2, false);
        json("{\"type\":\"voice.playback.end\",\"playbackStreamId\":7,\"final\":true}");
    }
    tick();
    assert(state() == NEARIC_PRESENCE_SPEAK && lead_ins_finished == finished_before);
    drain();
    assert(cue_samples == 1600 && output[1600] == 0x101 && output[2239] == 0x202);
    assert(nearic_audio_player_get_played_ms(NULL) == 40);
    tick();
    assert(lead_ins_finished == finished_before + 1);
    assert(state() == NEARIC_PRESENCE_WORK && nearic_voice_presence_ota_locked());
    drain();
    assert(!cue_samples && written > 1200 * 16);
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":8}");
    frame(8, 3, true);
    drain();
    assert(!cue_samples && output[0] == 0x303);
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
}

static void test_conversations(const int16_t speech[320])
{
    nearic_conversation_update_t update;
    const nearic_answer_target_t question = {.recipient = {.generation = 3, .session = "B"}, .question = "q2"};
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    json("{\"type\":\"voice.ready\"}");
    nearic_voice_conversation_poll(&update);
    unsigned starts = turn_start_count;
    assert(!update.supported && !nearic_voice_conversation_dictate(update.epoch, &question));
    assert(state() == NEARIC_PRESENCE_SLEEP && turn_start_count == starts);
    json("{\"type\":\"voice.ready\",\"conversations\":true}");
    nearic_voice_conversation_poll(&update);
    assert(update.supported && update.changed);
    const uint32_t epoch = update.epoch;
    char id[37], page[640];
    assert(nearic_voice_conversation_send(epoch, &(nearic_conversation_request_t){0}, id));
    json("{\"type\":\"conversation.snapshot\",\"requestId\":\"late\",\"revision\":1,\"activeSessionId\":null,"
         "\"messages\":[],\"questions\":[],\"sessions\":[]}");
    nearic_voice_conversation_poll(&update);
    assert(!update.snapshot);

    snprintf(page, sizeof(page), "{\"type\":\"conversation.snapshot\",\"requestId\":\"%s\","
             "\"revision\":9,\"activeSessionId\":\"A\",\"activeGeneration\":1,"
             "\"messages\":[],\"sessions\":[],\"questions\":[{\"sessionId\":\"B\",\"generation\":3,"
             "\"questionId\":\"q2\",\"state\":\"open\",\"canAnswer\":true,\"allowText\":true}]}", id);
    /* Fragmented WSS messages include at least 64 KiB of payload space, plus the terminator.
     * A one-byte overflow must discard the entire document, not a valid prefix. */
    char *large = malloc(NEARIC_CONVERSATION_FRAME_MAX + 1);
    assert(large);
    memset(large, ' ', NEARIC_CONVERSATION_FRAME_MAX + 1);
    memcpy(large, page, strlen(page));
    receive(1, large, NEARIC_CONVERSATION_FRAME_MAX + 1);
    nearic_voice_conversation_poll(&update);
    assert(!update.snapshot);
    for (int offset = 0; offset < (int)NEARIC_CONVERSATION_FRAME_MAX; offset += 1024) {
        esp_websocket_event_data_t part = {.op_code = 1, .data_ptr = large + offset, .data_len = 1024,
            .payload_len = NEARIC_CONVERSATION_FRAME_MAX, .payload_offset = offset, .fin = true};
        ws_handler(NULL, NULL, WEBSOCKET_EVENT_DATA, &part);
    }
    free(large);
    nearic_voice_conversation_poll(&update);
    assert(update.snapshot);
    cJSON_Delete(update.snapshot);

    hw_muted = true;
    assert(!nearic_voice_conversation_dictate(epoch, &question));
    hw_muted = false;

    /* Ordinary speech during playback must not be included in a later answer to B. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":22,\"final\":false}");
    frame(22, 9, false);
#ifndef CONFIG_NEARIC_VOICE_SOFT_BARGE
    const unsigned before_answer = bin_sent_count;
    spotter_matches = false;
    for (unsigned f = 0; f < 2 * VOICE_SOFT_BARGE_QUIET_FRAMES; ++f)
        on_frame(speech, true, 2900, NULL);
    tick();
    assert(turn_start_count == starts && bin_sent_count == before_answer);
#else
    (void)speech;
#endif
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(22));
    assert(nearic_voice_conversation_dictate(epoch, &question));
    assert(!nearic_audio_player_voice_stream_busy(22));
    assert(!nearic_voice_conversation_dictate(epoch, &question));
    assert(!nearic_voice_stream_client_tap_to_talk());
    tick();
    assert(turn_start_count == starts + 1 && last_turn_start_preroll_ms == 0);
    assert(!strcmp(last_session, "B") && !strcmp(last_question, "q2") && last_generation == 3);
    const unsigned sent = bin_sent_count, cancellations = turn_cancel_sent;
    capture_frame((int16_t[320]){12}, true, 20, NULL);
    assert(nearic_voice_conversation_finish(true));
    tick();
    assert(state() == NEARIC_PRESENCE_SLEEP && bin_sent_count == sent && turn_cancel_sent == cancellations + 1);
    assert(!nearic_voice_conversation_finish(false));

    assert(nearic_voice_conversation_dictate(epoch, &question));
    tick();
    capture_frame((int16_t[320]){33}, true, 20, NULL);
    const unsigned ended = audio_end_sent;
    assert(nearic_voice_conversation_finish(false));
    tick();
    assert(audio_end_sent == ended + 1 && last_tx_sample == 33);
    nearic_voice_conversation_poll(&update);
    assert(update.transcribing && !update.recording);
    json("{\"type\":\"voice.turn.cancelled\",\"reason\":\"answer_sent\"}");
    nearic_voice_conversation_poll(&update);
    assert(!update.transcribing && update.answer_sent && update.changed && state() == NEARIC_PRESENCE_SLEEP);

    /* A transcription that never ends is dropped with a visible retry notice, not silently. */
    assert(nearic_voice_conversation_dictate(epoch, &question));
    tick();
    capture_frame((int16_t[320]){34}, true, 20, NULL);
    assert(nearic_voice_conversation_finish(false));
    tick();
    nearic_voice_conversation_poll(&update);
    assert(update.transcribing && !update.dictation_failed);
    now_ms += NEARIC_VOICE_WORK_WATCHDOG_MS;
    tick();
    nearic_voice_conversation_poll(&update);
    assert(update.dictation_failed && update.changed && !update.transcribing && !update.recording);
    assert(state() == NEARIC_PRESENCE_SLEEP);
    nearic_voice_conversation_poll(&update);
    assert(!update.dictation_failed);

    /* Answering a background question never switches the target of regular speech. */
    assert(nearic_voice_stream_client_tap_to_talk());
    tick();
    assert(!strcmp(last_session, "A") && !*last_question && last_generation == 1 && last_revision == 9);
    json("{\"type\":\"voice.turn.cancelled\",\"reason\":\"conversation_conflict\"}");
    nearic_voice_conversation_poll(&update);
    assert(update.conflict);
    assert(nearic_voice_conversation_dictate(epoch, &question));
    assert(nearic_voice_conversation_send(epoch, &(nearic_conversation_request_t){0}, id));
    snprintf(page, sizeof(page), "{\"type\":\"conversation.snapshot\",\"requestId\":\"%s\","
             "\"revision\":10,\"activeSessionId\":null,\"messages\":[],\"sessions\":[],\"questions\":[]}", id);
    json(page);
    tick();
    assert(state() == NEARIC_PRESENCE_SLEEP);
    /* Disconnect before the TX worker runs. A legacy service must receive no stale start or PCM. */
    const unsigned sent_starts = turn_start_count, sent_audio = bin_sent_count;
    assert(nearic_voice_conversation_dictate(epoch, &question));
    capture_frame((int16_t[320]){56}, true, 20, NULL);
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    json("{\"type\":\"voice.ready\"}");
    tick();
    assert(turn_start_count == sent_starts && bin_sent_count == sent_audio);
    nearic_voice_conversation_poll(&update);
    assert(update.epoch != epoch && !update.supported && !update.snapshot);
    assert(!nearic_voice_conversation_dictate(epoch, &question));
}

static void test_hero_sync_ws(void)
{
    const unsigned hellos_before = hello_sent_count;
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    assert(hello_sent_count == hellos_before + 1);
    assert(last_hello_has_hero_cap && strcmp(last_hello_active_hero, "explorer") == 0);

    /* voice.ready carrying desiredHero routes directly to hero_store and wakes service_runtime. */
    const unsigned assigns_before = hero_assign_count;
    const unsigned wakes_before = service_wake_count;
    const unsigned statuses_before = hero_status_sent_count;
    stub_hero_report_now = true;
    json("{\"type\":\"voice.ready\",\"desiredHero\":{\"heroId\":\"sberkot\",\"displayName\":\"Sberkot\","
         "\"version\":\"1.0.0\","
         "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
         "\"sizeBytes\":700000,\"isBuiltinFallback\":false,"
         "\"downloadPath\":\"/device/v1/assets/hero_pack/sberkot/1.0.0.nhp\"}}");
    assert(hero_assign_count == assigns_before + 1 && service_wake_count == wakes_before + 1);
    assert(strcmp(last_assigned_hero, "sberkot") == 0 && !last_hero_voice_busy);
    tick();
    /* Immediate hero.status confirmation sent when report_now is set. */
    assert(hero_status_sent_count == statuses_before + 1);
    assert(strcmp(last_hero_status_id, "explorer") == 0 && strcmp(last_hero_status_state, "synced") == 0);
    stub_hero_report_now = false;

    /* Deferred hero.assign during an active turn wakes service_runtime once when the turn finishes. */
    json("{\"type\":\"voice.turn.document_work\",\"turnId\":\"turn-hero-defer\"}");
    assert(nearic_voice_presence_ota_locked());
    stub_hero_has_deferred = true;
    json("{\"type\":\"hero.assign\",\"desiredHero\":{\"heroId\":\"gyrobot\",\"displayName\":\"Gyrobot\","
         "\"version\":\"1.0.0\","
         "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
         "\"sizeBytes\":681454,\"isBuiltinFallback\":false,"
         "\"downloadPath\":\"/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp\"}}");
    assert(last_hero_voice_busy && service_wake_count == wakes_before + 2);
    tick();
    assert(service_wake_count == wakes_before + 2);

    json("{\"type\":\"voice.turn.cancelled\",\"turnId\":\"turn-hero-defer\"}");
    assert(!nearic_voice_presence_ota_locked());
    tick();
    assert(service_wake_count == wakes_before + 3);
    /* Calling tick() again while deferred work is still in flight must not spam wakes. */
    tick();
    assert(service_wake_count == wakes_before + 3);
    stub_hero_has_deferred = false;

    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);
    drain();
}

static void test_websocket_recovery(void)
{
    /* A rapid offline/online transition may happen between two control ticks. */
    const nearic_update_endpoint_t endpoint = {.host = "fixture.invalid", .access_token = "fixture"};
    mock_websocket_t *interrupted = latest_ws;
    nearic_voice_stream_client_configure(&endpoint, false);
    interrupted->started = false;
    emit_ws_event(interrupted, WEBSOCKET_EVENT_FINISH);
    nearic_voice_stream_client_configure(&endpoint, true);
    tick();
    assert(interrupted->destroyed && latest_ws != interrupted && latest_ws->started);
    emit_ws_event(latest_ws, WEBSOCKET_EVENT_CONNECTED);
    tick();

    mock_websocket_t *initial = latest_ws;
    const unsigned initial_starts = ws_start_count;
    const unsigned initial_destroys = ws_destroy_count;

    emit_ws_event(initial, WEBSOCKET_EVENT_DISCONNECTED);
    now_ms += 15000;
    tick();
    assert(ws_start_count == initial_starts && latest_ws == initial);
    emit_ws_event(initial, WEBSOCKET_EVENT_CONNECTED);
    tick();
    assert(ws_start_count == initial_starts && state() == NEARIC_PRESENCE_SLEEP);

    initial->started = false;
    emit_ws_event(initial, WEBSOCKET_EVENT_FINISH);
    tick();
    assert(ws_start_count == initial_starts && state() == NEARIC_PRESENCE_OFFLINE);

    fail_ws_registration = true;
    now_ms += 500;
    tick();
    assert(ws_start_count == initial_starts && ws_destroy_count == initial_destroys + 2);
    assert(latest_ws->destroyed);

    fail_ws_registration = false;
    fail_ws_start = true;
    now_ms += 999;
    nearic_voice_stream_client_configure(&endpoint, true);
    tick();
    assert(ws_start_count == initial_starts);
    now_ms++;
    tick();
    assert(ws_start_count == initial_starts + 1 && latest_ws->destroyed);

    fail_ws_start = false;
    now_ms += 10000;
    tick();
    mock_websocket_t *replacement = latest_ws;
    assert(ws_start_count == initial_starts + 2 && replacement->started && replacement != initial);
    emit_ws_event(replacement, WEBSOCKET_EVENT_CONNECTED);
    tick();

    emit_ws_event(initial, WEBSOCKET_EVENT_DISCONNECTED);
    emit_ws_event(initial, WEBSOCKET_EVENT_FINISH);
    const char stale_payload[] = "{\"type\":\"voice.turn.document_work\"}";
    esp_websocket_event_data_t stale_frame = {
        .client = initial, .op_code = 1, .data_ptr = stale_payload,
        .data_len = sizeof(stale_payload) - 1, .payload_len = sizeof(stale_payload) - 1, .fin = true,
    };
    initial->handler(initial->context, NULL, WEBSOCKET_EVENT_DATA, &stale_frame);
    assert(state() == NEARIC_PRESENCE_SLEEP);
    now_ms += 15000;
    tick();
    assert(ws_start_count == initial_starts + 2 && latest_ws == replacement);

    /* OTA disables the desired connection before the current client is stopped. */
    const unsigned stops_before_disable = ws_stop_count;
    nearic_voice_stream_client_disconnect();
    tick();
    assert(ws_stop_count == stops_before_disable + 1 && replacement->destroyed);
    assert(state() == NEARIC_PRESENCE_OFFLINE);
    now_ms += 15000;
    tick();
    assert(ws_start_count == initial_starts + 2 && latest_ws == replacement);
}

int main(int argc, char **argv)
{
    fail_psram = argc == 2 && !strcmp(argv[1], "--fail-psram");
    assert(nearic_audio_player_init() == ESP_OK);
    assert(nearic_voice_stream_client_init() == ESP_OK);
    nearic_voice_stream_client_configure(&(nearic_update_endpoint_t){
        .host = "fixture.invalid", .access_token = "fixture"}, true);
    tick();
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    assert(boot_count == 1 && tx_psram_attempts == 1 && tx_internal_attempts == (unsigned)fail_psram);
    assert(spotter_worker && spotter_external == 1 && spotter_internal == (unsigned)fail_psram);
    hw_muted = false;
    mic_recoveries = 1;
    test_server_wait_cue();
    test_listen_end();
    test_document_work(false);
    test_document_work(true);

    json("{\"type\":\"voice.turn.document_work\"}");
    assert(state() == NEARIC_PRESENCE_WORK);
    drain();
    assert(!cue_samples && written > 1200 * 16);
    volume_level = 0;
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":9}");
    json("{\"type\":\"voice.turn.document_work\"}");
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":10,\"final\":false}");
    frame(10, 4, true);
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_WORK && !notified && volume_level == 20);
    now_ms += NEARIC_VOICE_WORK_WATCHDOG_MS;
    tick();
    drain();
    assert(state() == NEARIC_PRESENCE_SLEEP && !written);

    /* A spotter barge-in discards the old lead-in and must not start the keys. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":11}");
    frame(11, 5, true);
    json("{\"type\":\"voice.turn.document_work\"}");
    volume_level = 0;
    on_frame((int16_t[320]){0}, true, 0, NULL);
    assert(volume_level == 0); /* No NVS write on the PSRAM-backed callback stack. */
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN);
    expect_cue(NEARIC_EARCON_LISTEN);
    assert(written == 3760 + 320 && volume_level == 20);
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);
    assert(turn_end_count > 0 && state() == NEARIC_PRESENCE_OFFLINE);
    for (unsigned n = 2; n <= 3; ++n) {
        ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
        tick();
        assert(boot_count == n);
        ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);
    }

    /* Silent FOLLOW_UP: opens only after 500 ms echo holdoff + 200 ms human voice energy (no ON chime),
     * closes with one OFF chime on empty turn, and exits immediately if Hardware Mute is pressed. */
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    test_ambient_gates();
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":13}");
    frame(13, 9, true);
    /* Frames pushed during SPEAK must be scrubbed from g_preroll on SPEAK -> FOLLOW_UP! */
    for (unsigned f = 0; f < 25; ++f) {
        on_frame((int16_t[320]){0}, false, 0, NULL);
    }
    const unsigned resets_before_fu = ref_reset_count;
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP && ref_reset_count >= resets_before_fu + 2);
    int16_t voiced_frame[320];
    for (size_t i = 0; i < 320U; ++i) voiced_frame[i] = (i & 1U) ? 240 : -240;
    /* Frames during the initial 320 ms post-speaker decay must NOT enter g_preroll. */
    spotter_matches = false;
    now_ms += 120;
    for (unsigned f = 0; f < 5; ++f) {
        on_frame(voiced_frame, true, 240, NULL);
    }
    now_ms += 400;
    stub_voice_q2 = 12;
    for (unsigned f = 0; f < 2; ++f) {
        on_frame(voiced_frame, true, 240, NULL);
    }
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    stub_voice_q2 = 64;
    for (unsigned f = 0; f < VOICE_FOLLOWUP_SPEECH_FRAMES; ++f) {
        on_frame(voiced_frame, true, 240, NULL);
    }
    assert(state() == NEARIC_PRESENCE_LISTEN);
    tick();
    /* Only the 2 + 10 post-320ms frames (240 ms) survive into preroll; 0 ms from SPEAK or <320ms decay! */
    assert(last_turn_start_preroll_ms == 240U);
    drain();
    assert(cue_samples == 0);
    /* An automatic follow-up that heard no words now closes audibly, so silence never looks like a hang. */
    json("{\"type\":\"voice.turn.cancelled\",\"reason\":\"empty_cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);
    assert(state() == NEARIC_PRESENCE_SLEEP);

    /* Voice starts 100 ms before the 4 s default deadline. Even if the control tick wins, in-window
     * PCM owns the onset. A 60 ms consonant gap spans the deadline without another timeout. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":33}");
    frame(33, 9, true);
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    const unsigned starts_before_edge = turn_start_count;
    assert(NEARIC_VOICE_FOLLOWUP_DEFAULT_MS == 4000U);
    now_ms += 3000;
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP); /* the former 3 s default no longer closes the window */
    now_ms += NEARIC_VOICE_FOLLOWUP_DEFAULT_MS - 3000U - 100U;
    for (unsigned i = 0; i < 5; ++i, now_ms += 20) capture_frame(voiced_frame, true, 240, NULL);
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    drain_spotter();
    for (unsigned i = 0; i < 3; ++i, now_ms += 20) {
        on_frame((int16_t[320]){0}, false, 0, NULL);
        tick();
        assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    }
    const unsigned before_edge = bin_sent_count, preroll_edge = preroll_sent;
    for (unsigned i = 0; i < 5; ++i) capture_frame(voiced_frame, true, 240, NULL);
    for (int i = 1; i <= 6; ++i) capture_frame((int16_t[320]){i}, false, 0, NULL);
    drain_spotter();
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN && turn_start_count == starts_before_edge + 1);
    assert(last_turn_start_preroll_ms == 260 && preroll_sent == preroll_edge + 13);
    assert(bin_sent_count == before_edge + 19 && last_tx_sample == 6);
    drain();
    assert(!cue_samples);
    json("{\"type\":\"voice.turn.cancelled\",\"reason\":\"empty_cancelled\"}");
    expect_cue(NEARIC_EARCON_LISTEN_END);

    /* Unconfirmed noise cannot start another window. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":34}");
    frame(34, 9, true);
    drain();
    tick();
    now_ms += NEARIC_VOICE_FOLLOWUP_DEFAULT_MS - 20U;
    on_frame(voiced_frame, true, 240, NULL);
    now_ms += 20;
    on_frame((int16_t[320]){0}, false, 0, NULL);
    tick();
    assert(state() == NEARIC_PRESENCE_SLEEP && turn_start_count == starts_before_edge + 1);
    expect_cue(NEARIC_EARCON_LISTEN_END);
    tick();
    drain();
    assert(!cue_samples);

    /* VoiceBar Stop during FOLLOW_UP closes immediately to SLEEP with one listen_end cue,
     * drops queued follow-up frames, sends no spurious turn.cancel, and never re-fires on old deadline. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":36}");
    frame(36, 9, true);
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP && nearic_voice_presence_ota_locked());
    now_ms += 600;
    for (unsigned i = 0; i < VOICE_FOLLOWUP_SPEECH_FRAMES; ++i) {
        capture_frame(voiced_frame, true, 240, NULL);
    }
    const unsigned cancels_before_fu_stop = turn_cancel_sent;
    const unsigned starts_before_fu_stop = turn_start_count;
    assert(nearic_voice_stream_client_cancel_turn());
    assert(state() == NEARIC_PRESENCE_SLEEP && !nearic_voice_presence_ota_locked());
    expect_cue(NEARIC_EARCON_LISTEN_END);
    drain_spotter();
    now_ms += NEARIC_VOICE_FOLLOWUP_MAX_MS;
    tick();
    drain();
    assert(state() == NEARIC_PRESENCE_SLEEP && !cue_samples && !written);
    assert(turn_cancel_sent == cancels_before_fu_stop && turn_start_count == starts_before_fu_stop);

    /* VoiceBar Stop during an automatic FOLLOW_UP speech turn cancels the turn and plays listen_end once. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":37}");
    frame(37, 9, true);
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    now_ms += 520;
    for (unsigned i = 0; i < VOICE_FOLLOWUP_SPEECH_FRAMES; ++i) {
        on_frame(voiced_frame, true, 240, NULL);
    }
    assert(state() == NEARIC_PRESENCE_LISTEN);
    tick();
    drain();
    assert(!cue_samples);
    const unsigned cancels_before_fu_listen = turn_cancel_sent;
    assert(nearic_voice_stream_client_cancel_turn());
    assert(state() == NEARIC_PRESENCE_SLEEP && !nearic_voice_presence_ota_locked());
    expect_cue(NEARIC_EARCON_LISTEN_END);
    tick();
    assert(turn_cancel_sent == cancels_before_fu_listen + 1);

    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":14}");
    frame(14, 6, true);
    drain();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    const unsigned resets_before_mute = frontend_resets;
    hw_muted = true;
    on_frame((int16_t[320]){0}, false, 0, NULL);
    assert(state() == NEARIC_PRESENCE_SLEEP && frontend_resets == resets_before_mute);
    hw_muted = false;
    spotter_matches = false;
    on_frame((int16_t[320]){0}, false, 0, NULL);
    assert(frontend_resets == resets_before_mute + 1U);
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);

    /* A 40-frame burst during SPEAK (> old 16 cap, <= 64 cap) drains with zero drops,
     * zero discontinuity resets, and preserves the full 500 ms pre-roll on mid-burst wake barge-in. */
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    json("{\"type\":\"voice.playback.start\",\"turnId\":\"turn-burst-35\",\"playbackStreamId\":35}");
    frame(35, 5, false);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(35));
    spotter_matches = false;
    const unsigned pushed_before_burst = push_calls, calls_before_burst = spotter_calls, resets_before_burst = frontend_resets;
    for (int i = 1; i <= 40; ++i) capture_frame((int16_t[320]){i}, false, 0, NULL);
    drain_spotter();
    assert(push_calls == pushed_before_burst + 40U && spotter_calls == calls_before_burst + 1U);
    assert(frontend_resets == resets_before_burst);
    const unsigned starts_before_burst = turn_start_count, barge_diags_before = barge_in_diag_count;
    const unsigned sent_before_burst = bin_sent_count, pre_before_burst = preroll_sent;
    for (int i = 1; i <= 10; ++i) capture_frame((int16_t[320]){1000 + i}, false, 0, NULL);
    capture_frame((int16_t[320]){1011}, true, 240, NULL);
    for (int i = 12; i <= 40; ++i) capture_frame((int16_t[320]){1000 + i}, false, 0, NULL);
    spotter_matches = true;
    drain_spotter();
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN && !nearic_audio_player_voice_stream_busy(35));
    assert(turn_start_count == starts_before_burst + 1 && last_turn_start_has_interrupted);
    assert(last_interrupted_stream == 35);
    assert(last_turn_start_preroll_ms == 500 && preroll_sent == pre_before_burst + 25);
    assert(bin_sent_count == sent_before_burst + 54 && last_tx_sample == 1040);
    assert(frontend_resets == resets_before_burst);
    /* The earlier 5-voiced-frame (100 ms > 80 ms) stall in FOLLOW_UP stays within the 5-frame lookback
     * (an 80 ms stride plus one 32 ms AFE burst), so it is no longer an overrun per FR-006; both 40-frame
     * SPEAK bursts added 0 spotterDrops and 0 frontend resets. */
    assert(barge_in_diag_count == barge_diags_before + 1 && last_diag_spotter_drops == 0U);
    expect_cue(NEARIC_EARCON_LISTEN);
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);

    /* A full 64-frame detector ring and concurrent fetch must not lose an in-flight
     * wake or truncate the 500 ms preceding it (25 + 65 = 90 <= PREROLL_CAP < TX_CAP). */
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    for (int i = 0; i < 25; ++i) on_frame((int16_t[320]){0}, false, 0, NULL);
    spotter_matches = true;
    spotter_hook = capture_during_spotter;
    const unsigned before_overlap = bin_sent_count, pre_overlap = preroll_sent;
    capture_frame(voiced_frame, true, 240, NULL);
    for (int i = 1; i <= 63; ++i) capture_frame((int16_t[320]){i}, false, 0, NULL);
    drain_spotter();
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN && last_turn_start_preroll_ms == 500);
    assert(bin_sent_count == before_overlap + 90 && preroll_sent == pre_overlap + 25);
    assert(last_tx_sample == 65);
    expect_cue(NEARIC_EARCON_LISTEN);
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);

    /* Pure speaker echo sends no uplink frames in either build. */
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":15}");
    frame(15, 5, false);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(15));
    spotter_matches = false;
    stub_voice_q2 = 64;
    stub_ref_rms = 3600;
    int16_t echo_only[320], double_talk[320];
    for (size_t i = 0; i < 320U; ++i) {
        echo_only[i] = (i & 1U) ? 240 : -240;
        double_talk[i] = (i & 1U) ? 450 : -450;
    }
    const unsigned bin_echo_before = bin_sent_count;
    const unsigned starts_echo_before = turn_start_count;
    for (unsigned f = 0; f < 14; ++f) {
        on_frame(echo_only, true, 240, NULL);
    }
    tick();
    assert(bin_sent_count == bin_echo_before && turn_start_count == starts_echo_before);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(15));

#ifdef CONFIG_NEARIC_VOICE_SOFT_BARGE
    /* Double-talk opens a background turn. Server cancellation leaves the speaker playing. */
    for (unsigned f = 0; f < VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++f) {
        on_frame(double_talk, true, 2900, NULL);
    }
    tick();
    assert(turn_start_count == starts_echo_before + 1 && !last_turn_start_has_interrupted);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(15));
    /* Stall inference beyond ring capacity. Active uplink continues independently. */
    stall_spotter(true);

    char cancel_soft_msg[128];
    snprintf(cancel_soft_msg, sizeof(cancel_soft_msg),
             "{\"type\":\"voice.turn.cancelled\",\"turnId\":\"%s\",\"reason\":\"empty_cancelled\"}",
             last_turn_start_id);
    json(cancel_soft_msg);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(15));

    /* Cooldown blocks immediate re-trigger within 1200 ms. */
    now_ms += 400;
    for (unsigned f = 0; f < 12; ++f) {
        on_frame(double_talk, true, 2900, NULL);
    }
    tick();
    assert(turn_start_count == starts_echo_before + 1);

    /* Past cooldown, confirmed barge-in (`voice.playback.stop`) promotes soft turn to LISTEN -> WORK on EOU. */
    now_ms += 1000;
    for (unsigned f = 0; f < VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++f) {
        on_frame(double_talk, true, 2900, NULL);
    }
    tick();
    assert(turn_start_count == starts_echo_before + 2 && !last_turn_start_has_interrupted);
    assert(state() == NEARIC_PRESENCE_SPEAK);
    json("{\"type\":\"voice.playback.stop\",\"playbackStreamId\":15,\"reason\":\"barge_in\"}");
    assert(state() == NEARIC_PRESENCE_LISTEN && !nearic_audio_player_voice_stream_busy(15));
    const unsigned bin_in_listen = bin_sent_count;
    on_frame(double_talk, true, 2900, NULL);
    tick();
    assert(bin_sent_count == bin_in_listen + 1);
    hw_muted = true;
    capture_frame(double_talk, true, 2900, NULL);
    tick();
    assert(bin_sent_count == bin_in_listen + 2 && !last_tx_sample && !spotter_notified);
    hw_muted = false;
    char eou_soft_msg[128];
    snprintf(eou_soft_msg, sizeof(eou_soft_msg), "{\"type\":\"voice.turn.eou\",\"turnId\":\"%s\"}", last_turn_start_id);
    json(eou_soft_msg);
    drain();
    assert(!cue_samples);
    assert(state() == NEARIC_PRESENCE_WORK);
    assert(nearic_voice_stream_client_cancel_turn());
    drain();

    /* An unconfirmed background probe never surfaces as LISTEN when the reply simply ends: the BOX cancels
     * it and enters an ordinary FOLLOW_UP with a fresh window. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":16}");
    frame(16, 7, false);
    assert(state() == NEARIC_PRESENCE_SPEAK);
    now_ms += 2000;
    for (unsigned f = 0; f < VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++f) {
        on_frame(double_talk, true, 2900, NULL);
    }
    tick();
    assert(turn_start_count == starts_echo_before + 3 && !last_turn_start_has_interrupted);
    const unsigned cancels_before_end = turn_cancel_sent;
    frame(16, 8, true);
    drain();
    tick();
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    assert(turn_cancel_sent == cancels_before_end + 1);

    /* A background capture in which Nearic Service already heard words survives the natural end of the
     * reply and becomes a visible LISTEN turn instead of being discarded. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":18,\"final\":false}");
    frame(18, 10, false);
    assert(state() == NEARIC_PRESENCE_SPEAK);
    now_ms += 2000;
    for (unsigned f = 0; f < VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++f) {
        on_frame(double_talk, true, 2900, NULL);
    }
    tick();
    assert(turn_start_count == starts_echo_before + 4);
    char heard_msg[128];
    snprintf(heard_msg, sizeof(heard_msg), "{\"type\":\"voice.turn.heard\",\"turnId\":\"%s\"}", last_turn_start_id);
    json(heard_msg);
    const unsigned cancels_before_heard_end = turn_cancel_sent;
    frame(18, 11, true);
    drain();
    tick();
    tick();
    assert(state() == NEARIC_PRESENCE_LISTEN);
    assert(turn_cancel_sent == cancels_before_heard_end);
    /* While the person talks, an older answer starting to play never takes the microphone away. */
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":19}");
    frame(19, 12, false);
    assert(state() == NEARIC_PRESENCE_LISTEN && !nearic_audio_player_voice_stream_busy(19));
    char eou_heard_msg[128];
    snprintf(eou_heard_msg, sizeof(eou_heard_msg), "{\"type\":\"voice.turn.eou\",\"turnId\":\"%s\"}", last_turn_start_id);
    json(eou_heard_msg);
    drain();
    assert(!cue_samples);
    assert(state() == NEARIC_PRESENCE_WORK);
    assert(nearic_voice_stream_client_cancel_turn());
    drain();

    test_soft_barge_cues(double_talk);
#else
    test_wake_only(double_talk);
#endif

    /* A tap stops a progress message without starting a microphone turn. */
    const unsigned starts_before_tap = turn_start_count;
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":21,\"final\":false}");
    frame(21, 9, false);
    assert(state() == NEARIC_PRESENCE_SPEAK && nearic_audio_player_voice_stream_busy(21));
#ifndef CONFIG_NEARIC_VOICE_SOFT_BARGE
    const unsigned sent_before_tap = bin_sent_count;
    for (unsigned f = 0; f < 2 * VOICE_SOFT_BARGE_QUIET_FRAMES; ++f)
        on_frame(double_talk, true, 2900, NULL);
    tick();
    assert(bin_sent_count == sent_before_tap && state() == NEARIC_PRESENCE_SPEAK);
#endif
    assert(nearic_voice_stream_client_tap_to_talk());
    tick();
    assert(state() == NEARIC_PRESENCE_SLEEP && !nearic_audio_player_voice_stream_busy(21));
    assert(turn_start_count == starts_before_tap);

    /* Short system cues (cue=true) never open a voice barge-in, keep hero in WORK, skip EARCON_REPLY,
     * and automatically start work_keys_loop upon finishing while the agent continues working. */
    json("{\"type\":\"voice.playback.start\",\"turnId\":\"turn-cue-keys-17\",\"playbackStreamId\":17,\"final\":false,\"cue\":true}");
    frame(17, 9, false);
    assert(state() == NEARIC_PRESENCE_SPEAK);
    nearic_demo_mode_t cue_hero_mode = NEARIC_DEMO_MODE_IDLE;
    assert(nearic_voice_stream_client_get_ui_state(NULL, &cue_hero_mode, NULL, NULL));
    assert(cue_hero_mode == NEARIC_DEMO_MODE_WORK);
    now_ms += 2000;
    const unsigned starts_before_cue = turn_start_count;
    for (unsigned f = 0; f < 3U * VOICE_SOFT_BARGE_ACTIVE_FRAMES; ++f) {
        on_frame(double_talk, true, 450, NULL);
    }
    tick();
    assert(turn_start_count == starts_before_cue);
    frame(17, 10, true);
    drain();
    assert(!cue_samples && output[0] == 0x909);
    tick();
    assert(state() == NEARIC_PRESENCE_WORK);
    drain();
    assert(!cue_samples && written > 1200 * 16);
    /* First real speech stream of the same turn replaces work_keys_loop, plays EARCON_REPLY once, and enters SPEAK. */
    json("{\"type\":\"voice.playback.start\",\"turnId\":\"turn-cue-keys-17\",\"playbackStreamId\":18,\"final\":true}");
    frame(18, 11, true);
    assert(nearic_voice_stream_client_get_ui_state(NULL, &cue_hero_mode, NULL, NULL) && cue_hero_mode == NEARIC_DEMO_MODE_SPEAK);
    drain();
    assert(cue_samples == 1600 && output[1600] == 0xB0B);
    tick();
    assert(state() == NEARIC_PRESENCE_FOLLOW_UP);
    stub_ref_rms = 0;
    spotter_matches = true;
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);

    /* During SPEAK, non-spotter VAD frames must not emit orphan uplink packets, and a
     * completed speech buffer (EOF already received) must finish playing across WS disconnect. */
    ws_handler(NULL, NULL, WEBSOCKET_EVENT_CONNECTED, NULL);
    tick();
    json("{\"type\":\"voice.playback.start\",\"playbackStreamId\":12}");
    frame(12, 6, false);
    const unsigned bin_before = bin_sent_count;
    spotter_matches = false;
    spotter_hook = inject_concurrent_downlink_during_spotter;
    on_frame((int16_t[320]){0}, true, 1200, NULL);
    assert(last_spotter_speaker_active);
    spotter_matches = true;
    tick();
    assert(bin_sent_count == bin_before && state() == NEARIC_PRESENCE_SPEAK);

    /* Per-attempt spotter diagnostics stay silent by default, emit when armed via WSS, and auto-expire by TTL. */
    spotter_matches = false;
    const nearic_spotter_attempt_t sample_attempt = {
        .ready = true,
        .triggered = false,
        .speaker_active = false,
        .peak_score = 73,
        .second_score = 61,
        .threshold = 80,
        .sust_peak_q2 = 58,
        .speech_ms = 920,
        .eval_frames = 44,
        .clean_rms = 410,
        .clean_peak = 2150,
    };
    stub_attempt = sample_attempt;
    on_frame((int16_t[320]){0}, false, 0, NULL);
    tick();
    assert(spotter_attempt_count == 0 && profiled == 0);

    const char *arm = "{\"type\":\"voice.spotter.diag\",\"enabled\":true,\"ttlSec\":5}";
    json(arm);
    on_frame((int16_t[320]){0}, false, 0, NULL);
    capture_frame((int16_t[320]){0}, false, 0, NULL);
    json("{\"type\":\"voice.spotter.diag\",\"enabled\":false}");
    drain_spotter();
    assert(profiled == 1); /* An already queued frame cannot extend profiling after disable. */

    json(arm);
    for (unsigned i = 1; i <= 2; ++i) {
        capture_frame((int16_t[320]){0}, false, 0, NULL);
        now_ms += 12;
        drain_spotter();
        stub_attempt = sample_attempt;
        on_frame((int16_t[320]){0}, false, 0, NULL);
        tick();
        assert(spotter_attempt_count == i && profiled == 1 + 2 * i);
    }

    now_ms += 6000;
    stub_attempt = sample_attempt;
    on_frame((int16_t[320]){0}, false, 0, NULL);
    tick();
    assert(spotter_attempt_count == 2 && profiled == 5);
    spotter_matches = true;

    /* Inbound hero.assign routes to hero_store and wakes service_runtime; outbound hero.status transmits over WSS. */
    json("{\"type\":\"hero.assign\",\"desiredHero\":{\"heroId\":\"gyrobot\",\"displayName\":\"Gyrobot\","
         "\"version\":\"1.0.0\","
         "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
         "\"sizeBytes\":681454,\"isBuiltinFallback\":false,"
         "\"downloadPath\":\"/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp\"}}");
    assert(hero_assign_count == 1 && service_wake_count == 1 && strcmp(last_assigned_hero, "gyrobot") == 0);
    nearic_hero_active_report_t hero_rep = {
        .hero_id = "gyrobot",
        .version = "1.0.0",
        .sync_status = NEARIC_HERO_SYNC_SYNCED,
    };
    assert(nearic_hero_decode_sha256_hex(
        "d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca", hero_rep.sha256));
    nearic_voice_stream_client_notify_hero_status(&hero_rep);
    tick();
    assert(hero_status_sent_count == 1);
    assert(strcmp(last_hero_status_id, "gyrobot") == 0 && strcmp(last_hero_status_state, "synced") == 0);

    ws_handler(NULL, NULL, WEBSOCKET_EVENT_DISCONNECTED, NULL);
    assert(state() == NEARIC_PRESENCE_OFFLINE);
    drain();
    assert(cue_samples == 1600 && output[1600] == 0x606);
    test_conversations(double_talk);
    test_hero_sync_ws();
    test_websocket_recovery();
    return 0;
}
