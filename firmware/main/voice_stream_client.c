#include "voice_stream_client.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_duplex.h"
#include "audio_player.h"
#include "audio_volume.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hero_store.h"
#include "service_runtime.h"
#include "voice_audio.h"
#include "voice_preroll.h"
#include "voice_tx_stats.h"
#include "voice_waiting_clips.h"
#include "wake_spotter.h"

#define VOICE_WS_PATH "/device/v1/voice/stream"
#define VOICE_RECONNECT_MIN_MS 500
#define VOICE_RECONNECT_MAX_MS 10000
#define VOICE_PING_INTERVAL_SEC 15
#define VOICE_PONG_TIMEOUT_SEC 12
#define VOICE_WS_SEND_TIMEOUT_MS 5000
#define VOICE_PROGRESS_REPORT_MS 400

#define VOICE_TX_QUEUE_CAP 96U
#define VOICE_TEXT_REASSEMBLY_MAX (NEARIC_CONVERSATION_FRAME_MAX + 1U)
#define VOICE_BIN_REASSEMBLY_MAX 1024U
#define WAKE_DOWNLOAD_RETRY_MIN_MS 5000U
#define WAKE_DOWNLOAD_RETRY_MAX_MS 30000U

typedef struct {
    bool is_binary;
    bool is_diag;
    uint16_t bin_len;
    uint32_t generation;
    uint32_t attempts;
    uint32_t epoch;
    char *json_owned;
    union {
        uint8_t bin_packet[NEARIC_VOICE_WIRE_PACKET_BYTES];
        nearic_voice_diag_t diag;
    };
} voice_tx_item_t;

static const char tag[] = "nearic_voice";

/* Lock hierarchy (never invert!):
 * 1. ws_lifecycle_lock      (guards ws_client creation/destruction & esp_websocket_client_send_*)
 * 2. spotter_lock           (guards g_spotter TFLM interpreter & weight reloads; never held inside voice_lock!)
 * 3. spotter_frontend_lock  (leaf lock guarding g_spotter live Mel ring & FSM; never nests with voice_lock!)
 * 4. voice_lock             (fast state-machine lock; NEVER calls esp_websocket_client_send_*, audio_player_stream_write, or spotter!)
 * 5. tx_queue_lock          (leaf mutex guarding PSRAM outgoing TX ring)
 */
static SemaphoreHandle_t ws_lifecycle_lock;
static SemaphoreHandle_t spotter_lock;
static SemaphoreHandle_t spotter_frontend_lock;
static SemaphoreHandle_t voice_lock;
static SemaphoreHandle_t tx_queue_lock;
static TaskHandle_t control_task;
static TaskHandle_t ws_tx_task;
static TaskHandle_t wake_dl_task;
static atomic_bool voice_available;
static atomic_bool spotter_available;
static atomic_bool store_available;
static uint64_t spotter_diag_until_ms, spotter_diag_since_us;
typedef struct {
    uint64_t queue_us, feature_us, norm_us, infer_us;
    uint32_t frames, queue_max_us, infer_calls;
} spotter_interval_t;
static spotter_interval_t spotter_interval;

static portMUX_TYPE init_status_lock = portMUX_INITIALIZER_UNLOCKED;
static nearic_voice_init_status_t g_init_status = {
    .state = "failed",
    .stage = "not_initialized",
    .err_code = -1,
    .free_internal_bytes = 0,
};

static nearic_wake_word_store_t g_store;
static nearic_wake_spotter_t *g_spotter;
static nearic_spotter_eval_job_t *g_spotter_eval_job;
static bool spotter_reset_pending;
static nearic_voice_preroll_t g_preroll;
static uint8_t *g_preroll_storage;
static uint8_t *g_preroll_drain_buf;
static nearic_presence_sm_t g_presence;

/* Also invalidate items already dequeued by the TX worker on a socket change. */
static atomic_uint socket_epoch;
static nearic_conversation_update_t inbox;
static nearic_recipient_t selected;
static nearic_answer_target_t dictation;
static char page_request[37], action_request[37];

static void reset_conversations_locked(void)
{
    cJSON_Delete(inbox.snapshot);
    cJSON_Delete(inbox.result);
    inbox = (nearic_conversation_update_t){.epoch = atomic_fetch_add(&socket_epoch, 1) + 1};
    selected = (nearic_recipient_t){0};
    dictation = (nearic_answer_target_t){0};
    page_request[0] = action_request[0] = 0;
}

static voice_tx_item_t *g_tx_queue;
static size_t g_tx_head;
static size_t g_tx_tail;
static size_t g_tx_count;

/* Producer side, protected by voice_lock. Diagnostics never count themselves. */
static uint32_t turn_generation, tx_attempts, downlink_frames;
static uint32_t ws_connects;
/* A repeated playback.start may reopen diagnostics for the same turnId. */
static uint32_t reply_turn;
static bool turn_active;

/* Writers hold both locks. TX reads under ws_lifecycle_lock, events under voice_lock.
 * ws_client_ca aliases ws_ca_pem, or holds a replaced CA until its client is destroyed. */
static esp_websocket_client_handle_t ws_client;
static char *ws_client_ca;
static char ws_host[256];
static uint16_t ws_port;
static char *ws_ca_pem;
static char ws_token[256];
static char ws_auth_header[300];
static bool ws_should_connect;
static bool ws_recreate_needed;
static int ws_backoff_ms = VOICE_RECONNECT_MIN_MS;
static int ws_start_delay_ms = VOICE_RECONNECT_MIN_MS;
static uint64_t ws_retry_at_ms;

static nearic_voice_desired_wake_t pending_wake_download;
static uint64_t next_wake_download_ms;
static uint32_t wake_download_backoff_ms = WAKE_DOWNLOAD_RETRY_MIN_MS;

static uint32_t active_player_token;
static uint32_t active_downlink_stream_id;
static uint16_t ignored_downlink_slot;
static bool downlink_eof_seen;
static bool document_work_pending = false;
static uint64_t last_progress_sent_ms;

/* Lightweight metadata tokens (no raw PCM queue, no discontinuity resets of rel_q2_history!).
 * Stage 1 updates the live Mel ring synchronously on each 20 ms frame; Stage 2 on Core 0 drains
 * metadata tokens in microseconds and evaluates the latest Mel window snapshot lock-free. */
#define SPOTTER_META_CAP 64U
#define SPOTTER_YIELD_FRAMES 8U
#define SPOTTER_STACK_BYTES 16384U
/* Core 0 below esp_websocket_client RX (+6), level with nearic_voice_tx (+5) and above
 * nearic_voice_ctl (+4) and LVGL (+4), so neither rendering nor the control loop can starve the
 * Mel-window classifier. The vTaskDelay(1) every SPOTTER_YIELD_FRAMES keeps lower tasks fed.
 * Core 1 stays dedicated to nearic_audio (+7), nearic_afe_in (+6) and ESP-AFE / nearic_afe_out (+5).
 * Must stay pinned to one core (never tskNO_AFFINITY) because wake_spotter uses ESP32-S3 FPU and
 * esp-nn PIE SIMD registers. */
#define SPOTTER_TASK_CORE 0
#define SPOTTER_TASK_PRIORITY (tskIDLE_PRIORITY + 5)

_Static_assert(NEARIC_VOICE_PREROLL_MIN_FRAMES + SPOTTER_META_CAP <= NEARIC_VOICE_PREROLL_CAPACITY_FRAMES,
               "Preroll ring must retain 500 ms across a full metadata ring");
_Static_assert(NEARIC_VOICE_PREROLL_CAPACITY_FRAMES + 4U <= VOICE_TX_QUEUE_CAP,
               "TX queue must hold turn_start, diagnostics and a full preroll drain");
typedef struct {
    uint64_t captured_ms, queued_us;
    uint32_t epoch;
    uint32_t sequence;
    uint32_t feature_us;
    uint32_t norm_us;
    uint16_t ref_rms;
    uint16_t clean_rms;
    uint8_t voice_q2;
    bool vad_speech;
    bool speaker_active;
    bool in_window;
    bool meta_gap;
    bool eval_due;
    bool has_attempt;
    nearic_spotter_attempt_t attempt;
} spotter_meta_t;

static TaskHandle_t spotter_task;
static spotter_meta_t *spotter_meta_ring;
static size_t spotter_head, spotter_count;
static uint32_t captured_frames, processed_frames, spotter_drops, spotter_pushed_epoch;
static bool spotter_clear_pending;

typedef struct {
    bool active;
    char turn_id[37];
    uint16_t turn_slot;
    uint32_t tx_seq;
    uint16_t streak;
    bool grace_used;
    bool heard; /* Nearic Service recognised real words in this background capture. */
    uint64_t cooldown_until_ms;
} soft_barge_state_t;

static soft_barge_state_t g_soft_barge;
static nearic_voice_ambient_floor_t g_ambient_floor;
static bool active_playback_is_cue;
#ifdef CONFIG_NEARIC_VOICE_SOFT_BARGE
static const bool soft_barge_enabled = true;
#else
static const bool soft_barge_enabled = false;
#endif
/* Near-end over own playback statistics for the current turn diagnostic. */
static uint32_t sb_stat_max_pct;
static uint32_t sb_stat_voice_frames;

/* RX reassembly buffers in PSRAM (owned exclusively by esp_websocket_client event task). */
static char *text_reassembly;
static size_t text_reassembly_len;
static bool text_frag_active;

static uint8_t *bin_reassembly;
static size_t bin_reassembly_len;
static bool bin_frag_active;
static uint8_t active_frag_opcode;

static void record_init_status(const char *state, const char *stage, esp_err_t err)
{
    const uint32_t free_int = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    portENTER_CRITICAL(&init_status_lock);
    g_init_status.state = state;
    g_init_status.stage = stage;
    g_init_status.err_code = (int32_t)err;
    g_init_status.free_internal_bytes = free_int;
    portEXIT_CRITICAL(&init_status_lock);
}

static uint64_t now_monotonic_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000);
}

static void generate_uuid_v4(char out_uuid[37])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0FU) | 0x40U);
    b[8] = (uint8_t)((b[8] & 0x3FU) | 0x80U);
    snprintf(out_uuid, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void purge_unsent_tx_pcm(void)
{
    if (tx_queue_lock == NULL || g_tx_queue == NULL) {
        return;
    }
    xSemaphoreTake(tx_queue_lock, portMAX_DELAY);
    size_t kept = 0;
    size_t write_idx = g_tx_head;
    for (size_t i = 0; i < g_tx_count; ++i) {
        const size_t idx = (g_tx_head + i) % VOICE_TX_QUEUE_CAP;
        if (!g_tx_queue[idx].is_binary) {
            if (write_idx != idx) {
                g_tx_queue[write_idx] = g_tx_queue[idx];
                memset(&g_tx_queue[idx], 0, sizeof(g_tx_queue[idx]));
            }
            write_idx = (write_idx + 1U) % VOICE_TX_QUEUE_CAP;
            ++kept;
        } else {
            memset(&g_tx_queue[idx], 0, sizeof(g_tx_queue[idx]));
        }
    }
    g_tx_tail = write_idx;
    g_tx_count = kept;
    xSemaphoreGive(tx_queue_lock);
}

static void purge_all_tx_items(void)
{
    if (tx_queue_lock == NULL || g_tx_queue == NULL) {
        return;
    }
    xSemaphoreTake(tx_queue_lock, portMAX_DELAY);
    for (size_t i = 0; i < g_tx_count; ++i) {
        const size_t idx = (g_tx_head + i) % VOICE_TX_QUEUE_CAP;
        if (g_tx_queue[idx].json_owned != NULL) {
            cJSON_free(g_tx_queue[idx].json_owned);
        }
        memset(&g_tx_queue[idx], 0, sizeof(g_tx_queue[idx]));
    }
    g_tx_head = 0;
    g_tx_tail = 0;
    g_tx_count = 0;
    xSemaphoreGive(tx_queue_lock);
}

static bool enqueue_tx_json_owned(char *json_str)
{
    if (turn_active) ++tx_attempts;
    if (json_str == NULL) {
        return false;
    }
    if (tx_queue_lock == NULL || g_tx_queue == NULL || ws_tx_task == NULL) {
        cJSON_free(json_str);
        return false;
    }
    xSemaphoreTake(tx_queue_lock, portMAX_DELAY);
    if (g_tx_count == VOICE_TX_QUEUE_CAP) {
        /* Evict oldest binary PCM packet to guarantee control JSON delivery; if full of JSON, evict oldest. */
        bool freed_slot = false;
        for (size_t i = 0; i < g_tx_count; ++i) {
            const size_t idx = (g_tx_head + i) % VOICE_TX_QUEUE_CAP;
            if (g_tx_queue[idx].is_binary) {
                for (size_t j = i; j + 1U < g_tx_count; ++j) {
                    const size_t dst = (g_tx_head + j) % VOICE_TX_QUEUE_CAP;
                    const size_t src = (g_tx_head + j + 1U) % VOICE_TX_QUEUE_CAP;
                    g_tx_queue[dst] = g_tx_queue[src];
                }
                g_tx_tail = (g_tx_tail + VOICE_TX_QUEUE_CAP - 1U) % VOICE_TX_QUEUE_CAP;
                memset(&g_tx_queue[g_tx_tail], 0, sizeof(g_tx_queue[g_tx_tail]));
                --g_tx_count;
                freed_slot = true;
                break;
            }
        }
        if (!freed_slot) {
            if (g_tx_queue[g_tx_head].json_owned != NULL) {
                cJSON_free(g_tx_queue[g_tx_head].json_owned);
            }
            memset(&g_tx_queue[g_tx_head], 0, sizeof(g_tx_queue[g_tx_head]));
            g_tx_head = (g_tx_head + 1U) % VOICE_TX_QUEUE_CAP;
            --g_tx_count;
        }
    }
    g_tx_queue[g_tx_tail] = (voice_tx_item_t){
        .generation = turn_generation,
        .epoch = inbox.epoch,
        .json_owned = json_str,
    };
    g_tx_tail = (g_tx_tail + 1U) % VOICE_TX_QUEUE_CAP;
    ++g_tx_count;
    xSemaphoreGive(tx_queue_lock);
    xTaskNotifyGive(ws_tx_task);
    return true;
}

static void enqueue_tx_pcm_frame(uint8_t flags, uint16_t turn_slot, uint32_t seq, const uint8_t pcm[640])
{
    if (tx_queue_lock == NULL || g_tx_queue == NULL || ws_tx_task == NULL) {
        return;
    }
    ++tx_attempts;
    voice_tx_item_t item = {.is_binary = true, .generation = turn_generation, .epoch = inbox.epoch};
    const size_t len = nearic_voice_wire_encode_frame(
        flags, NEARIC_VOICE_CODEC_PCM_S16LE_16K, turn_slot, seq, pcm, 640U, item.bin_packet, sizeof(item.bin_packet));
    if (len == 0) {
        return;
    }
    item.bin_len = (uint16_t)len;

    xSemaphoreTake(tx_queue_lock, portMAX_DELAY);
    /* Reserve space for audio_end and its diagnostic without evicting the tail. */
    if (g_tx_count >= VOICE_TX_QUEUE_CAP - 2U) {
        /* Drop oldest binary PCM frame on network congestion rather than blocking Core 1 AFE fetch! */
        if (g_tx_queue[g_tx_head].is_binary) {
            memset(&g_tx_queue[g_tx_head], 0, sizeof(g_tx_queue[g_tx_head]));
            g_tx_head = (g_tx_head + 1U) % VOICE_TX_QUEUE_CAP;
            --g_tx_count;
        } else {
            xSemaphoreGive(tx_queue_lock);
            return;
        }
    }
    g_tx_queue[g_tx_tail] = item;
    g_tx_tail = (g_tx_tail + 1U) % VOICE_TX_QUEUE_CAP;
    ++g_tx_count;
    xSemaphoreGive(tx_queue_lock);
    xTaskNotifyGive(ws_tx_task);
}

/* The deferred keyboard loop belongs only to the current downlink. */
static void reset_downlink_locked(void)
{
    active_player_token = 0;
    active_downlink_stream_id = 0;
    downlink_eof_seen = false;
    document_work_pending = false;
}

static void begin_diag_turn_locked(void)
{
    if (++turn_generation == 0) ++turn_generation;
    turn_active = true;
    tx_attempts = downlink_frames = 0;
    nearic_audio_duplex_take_diag_stats(NULL, true);
    (void)nearic_audio_player_take_diag_stats(true);
}

static void enqueue_diag_locked(nearic_voice_diag_t diag)
{
    diag.capture_ms = (uint32_t)now_monotonic_ms();
    diag.captured_frames = captured_frames;
    diag.processed_frames = processed_frames;
    diag.spotter_drops = spotter_drops;
    /* Best effort only. Never evict audio or control messages for telemetry. */
    xSemaphoreTake(tx_queue_lock, portMAX_DELAY);
    if (g_tx_count < VOICE_TX_QUEUE_CAP) {
        g_tx_queue[g_tx_tail] = (voice_tx_item_t){
            .is_diag = true,
            .epoch = inbox.epoch,
            .generation = turn_generation,
            .attempts = tx_attempts,
            .diag = diag,
        };
        g_tx_tail = (g_tx_tail + 1U) % VOICE_TX_QUEUE_CAP;
        ++g_tx_count;
    }
    xSemaphoreGive(tx_queue_lock);
    xTaskNotifyGive(ws_tx_task);
}

static void report_turn_locked(nearic_voice_diag_event_t event, bool spotter_hit, uint32_t played_ms)
{
    if (!turn_active || !g_presence.turn.turn_id[0]) return;
    nearic_audio_duplex_stats_t capture;
    nearic_audio_duplex_take_diag_stats(&capture, false);
    const nearic_audio_player_stats_t playback = nearic_audio_player_take_diag_stats(false);
    nearic_voice_diag_t diag = {
        .event = event,
        .hw_muted = nearic_audio_volume_is_hw_muted(),
        .mic_recoveries = nearic_audio_volume_mic_recoveries(),
        .trigger = g_presence.turn.trigger_source,
        .clean_rms = capture.clean_rms,
        .clean_peak = capture.clean_peak,
        .vad_frames = capture.vad_frames,
        .rx_frames = capture.rx_frames,
        .rx_errors = capture.rx_errors,
        .downlink_frames = downlink_frames,
        .ring_underruns = playback.ring_underruns,
        .inserted_silence_ms = playback.inserted_silence_ms,
        .dac_write_errors = playback.dac_write_errors,
        .stream_id = g_presence.turn.playback_stream_id,
        .played_ms = played_ms,
        .vad_streak = 0, /* SPEAK barge-in is spotter-only; field kept for wire compatibility */
        .spotter_hit = spotter_hit,
        .sb_max_pct = sb_stat_max_pct,
        .sb_voice_frames = sb_stat_voice_frames,
    };
    sb_stat_max_pct = 0;
    sb_stat_voice_frames = 0;
    memcpy(diag.turn_id, g_presence.turn.turn_id, sizeof(diag.turn_id));
    memcpy(diag.raw_rms, capture.raw_rms, sizeof(diag.raw_rms));
    enqueue_diag_locked(diag);
}

static void report_turn_end_locked(bool final)
{
    report_turn_locked(NEARIC_VOICE_DIAG_TURN_END, false, 0);
    if (final) turn_active = false;
}

static void voice_ws_tx_worker(void *arg)
{
    (void)arg;
    nearic_voice_tx_stats_t tx = {0};
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        while (true) {
            voice_tx_item_t item = {0};
            bool has_item = false;

            xSemaphoreTake(tx_queue_lock, portMAX_DELAY);
            if (g_tx_count > 0) {
                item = g_tx_queue[g_tx_head];
                memset(&g_tx_queue[g_tx_head], 0, sizeof(g_tx_queue[g_tx_head]));
                g_tx_head = (g_tx_head + 1U) % VOICE_TX_QUEUE_CAP;
                --g_tx_count;
                has_item = true;
            }
            xSemaphoreGive(tx_queue_lock);

            if (!has_item) {
                break;
            }

            nearic_voice_tx_select(&tx, item.generation);
            if (item.is_diag) {
                if (item.diag.event == NEARIC_VOICE_DIAG_TURN_END) {
                    item.diag.tx_sent = tx.sent;
                    item.diag.tx_errors = tx.errors;
                    item.diag.tx_dropped = nearic_voice_tx_dropped(tx, item.attempts);
                }
                item.json_owned = nearic_voice_wire_encode_diag(&item.diag);
                if (item.json_owned == NULL) continue;
            }
            const int len = item.is_binary ? item.bin_len : (int)strlen(item.json_owned);
            xSemaphoreTake(ws_lifecycle_lock, portMAX_DELAY);
            esp_websocket_client_handle_t client = ws_client;
            if (item.epoch == atomic_load(&socket_epoch) && client != NULL && esp_websocket_client_is_connected(client)) {
                /* esp_websocket_client aborts the entire TCP/TLS socket when send times out.
                 * Give the dedicated Core 0 TX worker a full network retransmit budget. */
                const TickType_t send_timeout = pdMS_TO_TICKS(VOICE_WS_SEND_TIMEOUT_MS);
                const int written = item.is_binary
                    ? esp_websocket_client_send_bin(client, (const char *)item.bin_packet, len, send_timeout)
                    : esp_websocket_client_send_text(client, item.json_owned, len, send_timeout);
                if (!item.is_diag) nearic_voice_tx_result(&tx, len, written);
            }
            xSemaphoreGive(ws_lifecycle_lock);

            if (item.json_owned != NULL) {
                cJSON_free(item.json_owned);
            }
        }
    }
}

static void clear_soft_barge_locked(bool reset_session)
{
    g_soft_barge.active = false;
    memset(g_soft_barge.turn_id, 0, sizeof(g_soft_barge.turn_id));
    g_soft_barge.turn_slot = 0;
    g_soft_barge.tx_seq = 0;
    g_soft_barge.streak = 0;
    g_soft_barge.grace_used = false;
    g_soft_barge.heard = false;
    if (reset_session) {
        g_soft_barge.cooldown_until_ms = 0;
        nearic_voice_ambient_floor_reset(&g_ambient_floor);
    }
}

/* The detector can trail capture. Keep 500 ms up to its decision frame and
 * send newer samples as live PCM in sequence before switching to direct TX. */
static size_t drain_activation_locked(uint32_t ahead, uint16_t *preroll_ms)
{
    const size_t capacity = NEARIC_VOICE_PREROLL_CAPACITY_FRAMES;
    const size_t requested = NEARIC_VOICE_PREROLL_MIN_FRAMES +
                             (ahead < capacity ? ahead : capacity);
    const size_t frames = nearic_voice_preroll_drain(&g_preroll, requested * NEARIC_VOICE_FRAME_MS,
                                                    g_preroll_drain_buf, capacity, NULL);
    *preroll_ms = frames > ahead ? (frames - ahead) * NEARIC_VOICE_FRAME_MS : 0;
    return frames;
}

static void start_soft_barge_locked(const char turn_id[37], uint32_t ahead)
{
    purge_unsent_tx_pcm();
    ++g_presence.next_turn_slot;
    if (g_presence.next_turn_slot == 0) {
        g_presence.next_turn_slot = 1;
    }
    clear_soft_barge_locked(false);
    g_soft_barge.active = true;
    memcpy(g_soft_barge.turn_id, turn_id, sizeof(g_soft_barge.turn_id) - 1U);
    g_soft_barge.turn_id[sizeof(g_soft_barge.turn_id) - 1U] = '\0';
    g_soft_barge.turn_slot = g_presence.next_turn_slot;
    g_soft_barge.tx_seq = 0;

    nearic_wake_word_model_t active_wake = {0};
    const char *wake_word_id = "nearic";
    if (atomic_load(&store_available)) {
        nearic_wake_word_store_get_active(&g_store, &active_wake);
        if (active_wake.word_id[0] != '\0') {
            wake_word_id = active_wake.word_id;
        }
    }

    uint16_t drained_ms = 0;
    const size_t buffered_frames = drain_activation_locked(ahead, &drained_ms);

    /* Omit interrupted_stream_id (= 0) so Nearic Service keeps playback active until speech is verified. */
    char *start_msg = nearic_voice_wire_encode_addressed_turn(
        g_soft_barge.turn_id,
        g_soft_barge.turn_slot,
        NEARIC_VOICE_TRIGGER_BARGE_IN,
        drained_ms,
        wake_word_id,
        0U,
        0U, inbox.supported ? &selected : NULL, NULL);
    if (!enqueue_tx_json_owned(start_msg)) {
        clear_soft_barge_locked(false);
        return;
    }

    for (size_t i = 0; i < buffered_frames; ++i) {
        enqueue_tx_pcm_frame(
            i * NEARIC_VOICE_FRAME_MS < drained_ms ? NEARIC_VOICE_FLAG_PREROLL : 0,
            g_soft_barge.turn_slot,
            g_soft_barge.tx_seq++,
            g_preroll_drain_buf + (i * NEARIC_VOICE_FRAME_BYTES));
    }
}

/* Drops an unconfirmed background barge-in probe and asks Nearic Service to forget its audio. */
static void discard_soft_barge_locked(uint64_t now_ms)
{
    if (!g_soft_barge.active) return;
    purge_unsent_tx_pcm();
    if (g_soft_barge.turn_id[0] != '\0') {
        enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_soft_barge.turn_id));
    }
    clear_soft_barge_locked(false);
    g_soft_barge.cooldown_until_ms = now_ms + VOICE_SOFT_BARGE_COOLDOWN_MS;
}

static void promote_soft_barge_to_listen_locked(uint64_t now_ms, bool spotter_hit)
{
    if (!g_soft_barge.active) {
        return;
    }
    memset(&g_presence.turn, 0, sizeof(g_presence.turn));
    memcpy(g_presence.turn.turn_id, g_soft_barge.turn_id, sizeof(g_presence.turn.turn_id));
    g_presence.turn.turn_slot = g_soft_barge.turn_slot;
    g_presence.turn.trigger_source = NEARIC_VOICE_TRIGGER_BARGE_IN;
    g_presence.turn.soft_barge = !spotter_hit;
    g_presence.turn.preroll_ms = 500U;
    g_presence.turn.tx_seq = g_soft_barge.tx_seq;
    g_presence.turn.playback_is_final = true;
    g_presence.turn.outcome = NEARIC_TURN_OUTCOME_IN_PROGRESS;

    g_presence.wait_cue_armed = false;
    g_presence.wait_cue_playing = false;
    g_presence.duck_gain_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
    g_presence.duck_restore_deadline_ms = 0;
    g_presence.follow_up_deadline_ms = 0;
    nearic_presence_enter(&g_presence, NEARIC_PRESENCE_LISTEN, now_ms);
    document_work_pending = false;
    ignored_downlink_slot = 0;
    ++reply_turn;
    begin_diag_turn_locked();
    clear_soft_barge_locked(false);
}

static uint32_t transmit_turn_start_and_preroll_locked(bool spotter_hit, uint32_t ahead)
{
    clear_soft_barge_locked(false);
    purge_unsent_tx_pcm();
    begin_diag_turn_locked();
    ++reply_turn;
    document_work_pending = false;
    ignored_downlink_slot = 0;

    nearic_wake_word_model_t active_wake = {0};
    const char *wake_word_id = "nearic";
    if (atomic_load(&store_available)) {
        nearic_wake_word_store_get_active(&g_store, &active_wake);
        if (active_wake.word_id[0] != '\0') {
            wake_word_id = active_wake.word_id;
        }
    }

    uint16_t drained_ms = 0;
    const size_t buffered_frames = drain_activation_locked(ahead, &drained_ms);
    g_presence.turn.preroll_ms = drained_ms;

    char *start_msg = nearic_voice_wire_encode_addressed_turn(
        g_presence.turn.turn_id,
        g_presence.turn.turn_slot,
        g_presence.turn.trigger_source,
        drained_ms,
        wake_word_id,
        g_presence.turn.interrupted_stream_id,
        g_presence.turn.interrupted_at_ms,
        inbox.supported ? &selected : NULL, dictation.question[0] ? &dictation : NULL);
    if (!enqueue_tx_json_owned(start_msg)) {
        dictation = (nearic_answer_target_t){0};
        nearic_presence_cancel_turn(&g_presence);
        report_turn_end_locked(true);
        return 0;
    }

    for (size_t i = 0; i < buffered_frames; ++i) {
        enqueue_tx_pcm_frame(
            i * NEARIC_VOICE_FRAME_MS < drained_ms ? NEARIC_VOICE_FLAG_PREROLL : 0,
            g_presence.turn.turn_slot,
            g_presence.turn.tx_seq++,
            g_preroll_drain_buf + (i * NEARIC_VOICE_FRAME_BYTES));
    }
    return nearic_presence_cue_listen(&g_presence, spotter_hit) ? turn_generation : 0;
}

static void cue_listen(uint32_t generation)
{
    if (!generation) return;
    /* Never replace a newer turn or an incoming reply. */
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (generation == turn_generation && g_presence.state == NEARIC_PRESENCE_LISTEN) {
        nearic_audio_player_play_listen_earcon();
    }
    xSemaphoreGive(voice_lock);
}

static void cue_listen_end_locked(void)
{
    if (!g_presence.turn.soft_barge) nearic_audio_player_play_listen_end_earcon();
}

static void cancel_dictation_locked(void)
{
    if (!dictation.question[0]) return;
    purge_unsent_tx_pcm();
    if (nearic_presence_cancel_turn(&g_presence)) {
        enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_presence.turn.turn_id));
        report_turn_end_locked(true);
    }
    nearic_voice_preroll_reset(&g_preroll);
    dictation = (nearic_answer_target_t){0};
    inbox.changed = true;
}

/* Called with voice_lock on retirement or eviction. Frames already being examined
 * also count, so the control tick cannot close the window ahead of the last syllable. */
static void retire_detection_locked(const spotter_meta_t *meta)
{
    if (meta->epoch == g_presence.detection_epoch && meta->in_window) {
        --g_presence.followup_pending;
    }
}

static void on_duplex_frame(const int16_t pcm[320], bool vad_speech, uint32_t peak, void *ctx)
{
    (void)peak;
    (void)ctx;
    const uint64_t now = now_monotonic_ms();
    const uint16_t clean_rms = nearic_pcm320_rms(pcm);

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const uint32_t seq = ++captured_frames;
    const bool muted = nearic_audio_volume_is_hw_muted();
    if (muted && dictation.question[0]) cancel_dictation_locked();
    const nearic_presence_state_t st = g_presence.state;
    /* Maintain the PCM clock for an already open turn. A muted sample never
     * enters either the uplink, the preroll buffer or the detector. */
    static const uint8_t silence[NEARIC_VOICE_FRAME_BYTES] = {0};
    const uint8_t *live = muted ? silence : (const uint8_t *)pcm;
    if (nearic_presence_allow_uplink(&g_presence)) {
        if (st == NEARIC_PRESENCE_LISTEN) {
            enqueue_tx_pcm_frame(0, g_presence.turn.turn_slot, g_presence.turn.tx_seq++, live);
        } else if (g_soft_barge.active) {
            enqueue_tx_pcm_frame(0, g_soft_barge.turn_slot, g_soft_barge.tx_seq++, live);
        }
    }
    if (muted) {
        ++g_presence.detection_epoch;
        spotter_count = 0;
        spotter_reset_pending = true;
        nearic_voice_ambient_floor_reset(&g_ambient_floor);
        g_soft_barge.streak = 0;
        g_soft_barge.grace_used = false;
        nearic_voice_preroll_reset(&g_preroll);
        if (st == NEARIC_PRESENCE_FOLLOW_UP) {
            g_presence.follow_up_deadline_ms = 0;
            nearic_presence_enter(&g_presence, NEARIC_PRESENCE_SLEEP, now);
        }
        xSemaphoreGive(voice_lock);
        return;
    }

    /* A question owns this input exclusively. Do not save it as the next command's preroll. */
    if (dictation.question[0]) {
        spotter_clear_pending = true;
        xSemaphoreGive(voice_lock);
        return;
    }
    /* Do not put the decay of the last reply in the next utterance. */
    if (st != NEARIC_PRESENCE_FOLLOW_UP || now >= g_presence.state_entered_ms + 320U) {
        nearic_voice_preroll_push(&g_preroll, (const uint8_t *)pcm);
    }
    if (!g_presence.wss_connected || st == NEARIC_PRESENCE_LISTEN ||
        (st != NEARIC_PRESENCE_SPEAK && st != NEARIC_PRESENCE_FOLLOW_UP &&
         g_presence.activation_mode != NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP)) {
        spotter_clear_pending = true;
        xSemaphoreGive(voice_lock);
        return;
    }

    const uint32_t epoch = g_presence.detection_epoch;
    const bool need_clear = spotter_clear_pending || (epoch != spotter_pushed_epoch);
    spotter_clear_pending = false;
    spotter_pushed_epoch = epoch;
    const uint16_t ref_rms = st == NEARIC_PRESENCE_SPEAK ? nearic_audio_duplex_get_ref_rms() : 0U;
    const bool speaker_active = st == NEARIC_PRESENCE_SPEAK || g_presence.wait_cue_playing ||
                                nearic_audio_player_is_playing();
    const bool in_window = st == NEARIC_PRESENCE_FOLLOW_UP && now < g_presence.follow_up_deadline_ms;
    const uint64_t queued_us = spotter_diag_until_ms > now ? (uint64_t)esp_timer_get_time() : 0U;
    const bool need_reset = spotter_reset_pending;
    spotter_reset_pending = false;
    xSemaphoreGive(voice_lock);

    /* Stage 1: update the live Mel ring synchronously (~1.8 ms in internal SRAM) outside voice_lock.
     * No raw PCM queue stands between ESP-AFE and the Mel history, so rel_q2_history never drops
     * frames or resets its 1.28 s context during playback. */
    nearic_spotter_push_result_t pushed = {0};
    const bool spotter_ready = spotter_frontend_lock != NULL && atomic_load(&spotter_available) && g_spotter != NULL;
    if (spotter_ready) {
        xSemaphoreTake(spotter_frontend_lock, portMAX_DELAY);
        if (g_spotter != NULL) {
            if (need_reset) {
                nearic_wake_spotter_reset_frontend(g_spotter);
            } else if (need_clear) {
                nearic_wake_spotter_clear_pending(g_spotter);
            }
            nearic_wake_spotter_push_frame(
                g_spotter, pcm, vad_speech, speaker_active, ref_rms, seq, queued_us != 0U, &pushed);
        }
        xSemaphoreGive(spotter_frontend_lock);
    }

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (epoch != g_presence.detection_epoch || nearic_audio_volume_is_hw_muted()) {
        xSemaphoreGive(voice_lock);
        return;
    }
    if (spotter_count == SPOTTER_META_CAP) {
        const bool carry_eval = spotter_meta_ring[spotter_head].eval_due;
        retire_detection_locked(&spotter_meta_ring[spotter_head]);
        spotter_head = (spotter_head + 1U) % SPOTTER_META_CAP;
        --spotter_count;
        spotter_meta_ring[spotter_head].meta_gap = true;
        if (carry_eval) {
            spotter_meta_ring[spotter_head].eval_due = true;
        }
        ++spotter_drops;
    }
    spotter_meta_t *meta = &spotter_meta_ring[(spotter_head + spotter_count++) % SPOTTER_META_CAP];
    meta->captured_ms = now;
    meta->queued_us = queued_us;
    meta->epoch = epoch;
    meta->sequence = seq;
    meta->feature_us = pushed.feature_us;
    meta->norm_us = pushed.norm_us;
    meta->ref_rms = ref_rms;
    meta->clean_rms = clean_rms;
    meta->voice_q2 = pushed.voice_q2;
    meta->vad_speech = vad_speech;
    meta->speaker_active = speaker_active;
    meta->in_window = in_window;
    meta->meta_gap = false;
    meta->eval_due = pushed.eval_due;
    meta->has_attempt = pushed.has_attempt;
    meta->attempt = pushed.attempt;
    if (meta->in_window) ++g_presence.followup_pending;
    xSemaphoreGive(voice_lock);
    xTaskNotifyGive(spotter_task);
}

static uint32_t average_us(uint64_t total, uint32_t count)
{
    return count ? (uint32_t)(total / count) : 0;
}

/* Report the interval since the last attempt. DMA, AFE, PCM and TFLM calls
 * are different units and must not share a denominator. */
static void take_profile_locked(nearic_voice_diag_t *diag)
{
    const nearic_duplex_timing_t afe = nearic_audio_duplex_take_timing();
    const spotter_interval_t p = spotter_interval;
    spotter_interval = (spotter_interval_t){0};
    diag->profile_frames = p.frames;
    diag->queue_max_us = p.queue_max_us;
    diag->queue_avg_us = average_us(p.queue_us, p.frames);
    diag->feature_avg_us = average_us(p.feature_us, p.frames);
    diag->norm_avg_us = average_us(p.norm_us, p.frames);
    diag->infer_calls = p.infer_calls;
    diag->infer_avg_us = average_us(p.infer_us, p.infer_calls);
    diag->mic_read_avg_us = average_us(afe.mic_read_us, afe.feed_calls);
    diag->afe_prepare_avg_us = average_us(afe.prepare_us, afe.feed_calls);
    diag->afe_feed_calls = afe.feed_calls;
    diag->afe_feed_avg_us = average_us(afe.feed_us, afe.feed_calls);
    diag->afe_fetch_calls = afe.fetch_calls;
    diag->afe_fetch_avg_us = average_us(afe.fetch_us, afe.fetch_calls);
}

static void emit_spotter_attempt_diag_locked(const nearic_spotter_attempt_t *finished_attempt)
{
    if (spotter_diag_until_ms <= now_monotonic_ms()) {
        return;
    }
    nearic_voice_diag_t sdiag = {
        .event = NEARIC_VOICE_DIAG_SPOTTER_ATTEMPT,
        .spotter_hit = finished_attempt->triggered,
        .peak_score = finished_attempt->peak_score,
        .second_score = finished_attempt->second_score,
        .threshold_scaled = finished_attempt->threshold,
        .speech_ms = finished_attempt->speech_ms,
        .eval_frames = finished_attempt->eval_frames,
        .sust_peak_q2 = finished_attempt->sust_peak_q2,
        .clean_rms = finished_attempt->clean_rms,
        .clean_peak = finished_attempt->clean_peak,
        .speaker_active = finished_attempt->speaker_active,
    };
    take_profile_locked(&sdiag);
    enqueue_diag_locked(sdiag);
}

static uint32_t apply_spotter_hit_locked(uint32_t eval_client_seq)
{
    const uint32_t ahead = (eval_client_seq > 0U && captured_frames >= eval_client_seq)
        ? (captured_frames - eval_client_seq)
        : 0U;
    const nearic_presence_state_t cur_st = g_presence.state;
    if (cur_st == NEARIC_PRESENCE_SLEEP) {
        if (g_presence.wss_connected &&
            g_presence.activation_mode == NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP) {
            char turn_id[37];
            generate_uuid_v4(turn_id);
            if (nearic_presence_on_wake_word(&g_presence, turn_id, 500U)) {
                return transmit_turn_start_and_preroll_locked(true, ahead);
            }
        }
    } else if (cur_st == NEARIC_PRESENCE_WORK) {
        if (g_presence.wss_connected &&
            g_presence.activation_mode == NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP) {
            char turn_id[37];
            generate_uuid_v4(turn_id);
            if (nearic_presence_on_midwork_wake(&g_presence, turn_id, 500U)) {
                nearic_audio_player_stop();
                return transmit_turn_start_and_preroll_locked(true, ahead);
            }
        }
    } else if (cur_st == NEARIC_PRESENCE_FOLLOW_UP) {
        char turn_id[37];
        generate_uuid_v4(turn_id);
        if (nearic_presence_on_wake_word(&g_presence, turn_id, 500U)) {
            return transmit_turn_start_and_preroll_locked(true, ahead);
        }
    } else if (cur_st == NEARIC_PRESENCE_SPEAK) {
        if (g_presence.wss_connected) {
            uint32_t tracked_id = 0;
            const uint32_t played = nearic_audio_player_flush_barge_in(&tracked_id);
            const uint32_t exact_played_ms = nearic_voice_played_ms(
                g_presence.turn.playback_stream_id, tracked_id, played);
            report_turn_locked(NEARIC_VOICE_DIAG_BARGE_IN, true, exact_played_ms);
            reset_downlink_locked();
            if (g_soft_barge.active) {
                if (g_presence.turn.playback_stream_id != 0) {
                    enqueue_tx_json_owned(nearic_voice_wire_encode_playback_progress(
                        g_presence.turn.playback_stream_id, exact_played_ms, false));
                    g_presence.turn.playback_stream_id = 0;
                g_presence.turn.playback_is_cue = false;
                }
                promote_soft_barge_to_listen_locked(now_monotonic_ms(), true);
                return turn_generation;
            } else {
                char turn_id[37];
                generate_uuid_v4(turn_id);
                if (nearic_presence_on_barge_in(&g_presence, turn_id, exact_played_ms, 500U)) {
                    return transmit_turn_start_and_preroll_locked(true, ahead);
                }
            }
        }
    }
    return 0;
}

static uint32_t apply_meta_token_locked(const spotter_meta_t *meta,
                                        uint64_t dequeued_us,
                                        nearic_spotter_attempt_t *deferred_attempt,
                                        bool *has_deferred_attempt)
{
    ++processed_frames;
    retire_detection_locked(meta);
    if (nearic_audio_volume_is_hw_muted()) {
        nearic_voice_ambient_floor_reset(&g_ambient_floor);
        return 0;
    }
    if (meta->epoch != g_presence.detection_epoch) return 0;

    if (meta->meta_gap) {
        g_presence.followup_vad_streak = 0;
        g_presence.followup_gap_frames = 0;
        g_soft_barge.streak = 0;
        g_soft_barge.grace_used = false;
    }

    const bool spotter_ready = atomic_load(&spotter_available) && g_spotter != NULL;
    if (dequeued_us && spotter_ready && meta->queued_us >= spotter_diag_since_us &&
        spotter_diag_until_ms > now_monotonic_ms()) {
        const uint32_t age = (uint32_t)(dequeued_us - meta->queued_us);
        spotter_interval.queue_us += age;
        if (age > spotter_interval.queue_max_us) spotter_interval.queue_max_us = age;
        ++spotter_interval.frames;
        spotter_interval.feature_us += meta->feature_us;
        spotter_interval.norm_us += meta->norm_us;
    }
    if (meta->has_attempt) {
        if (*has_deferred_attempt) {
            emit_spotter_attempt_diag_locked(deferred_attempt);
        }
        *deferred_attempt = meta->attempt;
        *has_deferred_attempt = true;
    }

    const bool vad_speech = meta->vad_speech;
    const uint16_t clean_rms = meta->clean_rms;
    const uint16_t ref_rms = meta->ref_rms;
    const bool voice_energy = !spotter_ready || meta->voice_q2 >= VOICE_FOLLOWUP_MIN_VOICE_Q2;
    const uint32_t ahead = captured_frames - meta->sequence;

    const nearic_presence_state_t cur_st = g_presence.state;
    const bool speaker_active = cur_st == NEARIC_PRESENCE_SPEAK || ref_rms >= VOICE_SOFT_BARGE_QUIET_REF_RMS;
    const uint16_t ambient_rms = nearic_voice_ambient_floor_step(&g_ambient_floor, clean_rms, speaker_active, false);
    if (cur_st == NEARIC_PRESENCE_FOLLOW_UP) {
        /* Only an onset that began inside the window can finish after its deadline. */
        if (meta->in_window || g_presence.followup_vad_streak) {
            const bool followup_voice_energy = voice_energy && clean_rms >= nearic_voice_followup_min_rms(ambient_rms);
            const uint64_t elapsed = meta->captured_ms > g_presence.state_entered_ms
                ? meta->captured_ms - g_presence.state_entered_ms : 0;
            g_presence.followup_vad_streak = nearic_voice_followup_speech_step(
                g_presence.followup_vad_streak, &g_presence.followup_gap_frames,
                vad_speech, followup_voice_energy, false, elapsed);
        }
        if (g_presence.followup_vad_streak >= VOICE_FOLLOWUP_SPEECH_FRAMES) {
            char turn_id[37];
            generate_uuid_v4(turn_id);
            if (nearic_presence_on_followup_speech(&g_presence, turn_id, 500U)) {
                return transmit_turn_start_and_preroll_locked(false, ahead);
            }
        }
    } else if (cur_st == NEARIC_PRESENCE_SPEAK) {
        if (vad_speech && voice_energy && clean_rms >= VOICE_FOLLOWUP_MIN_PCM_RMS) {
            const uint32_t pct = ref_rms > 0 ? ((uint32_t)clean_rms * 100U) / ref_rms : 999U;
            const uint32_t capped = pct > 999U ? 999U : pct;
            if (capped > sb_stat_max_pct) sb_stat_max_pct = capped;
            ++sb_stat_voice_frames;
        }
        if (soft_barge_enabled && !g_soft_barge.active &&
            g_presence.wss_connected &&
            !active_playback_is_cue &&
            g_presence.activation_mode == NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP) {
            /* Short system cues (wait reactions) are interrupted only by the wake word or tap; agent speech,
             * including progress lead-ins, accepts a voice barge-in. */
            const bool in_cooldown = meta->captured_ms < g_soft_barge.cooldown_until_ms;
            if (nearic_voice_soft_barge_step_ambient(
                    &g_soft_barge.streak,
                    &g_soft_barge.grace_used,
                    vad_speech,
                    voice_energy,
                    false,
                    clean_rms,
                    ref_rms,
                    in_cooldown,
                    ambient_rms)) {
                char turn_id[37];
                generate_uuid_v4(turn_id);
                start_soft_barge_locked(turn_id, ahead);
            }
        }
    }
    return 0;
}

static bool run_latest_spotter_eval(uint32_t target_epoch, uint64_t latest_queued_us, uint32_t *out_listen_turn)
{
    *out_listen_turn = 0;
    const bool spotter_ready = spotter_lock != NULL && spotter_frontend_lock != NULL &&
                               atomic_load(&spotter_available) && g_spotter != NULL && g_spotter_eval_job != NULL;
    if (!spotter_ready) {
        return false;
    }

    uint32_t overrun_drops = 0;
    bool prepared = false;
    bool spotter_hit = false;
    bool has_attempt = false;
    bool more_due = false;
    nearic_spotter_attempt_t finished_attempt = {0};
    nearic_spotter_timing_t timing = {0};

    const uint64_t eval_start_us = latest_queued_us ? (uint64_t)esp_timer_get_time() : 0U;
    const bool profile = eval_start_us != 0U && latest_queued_us >= spotter_diag_since_us &&
                         eval_start_us < spotter_diag_until_ms * 1000ULL;

    xSemaphoreTake(spotter_lock, portMAX_DELAY);
    if (g_spotter != NULL && g_spotter_eval_job != NULL) {
        xSemaphoreTake(spotter_frontend_lock, portMAX_DELAY);
        prepared = nearic_wake_spotter_prepare_eval(g_spotter, g_spotter_eval_job, &overrun_drops);
        xSemaphoreGive(spotter_frontend_lock);

        if (prepared) {
            (void)nearic_wake_spotter_run_eval(g_spotter, g_spotter_eval_job, profile ? &timing : NULL);

            xSemaphoreTake(spotter_frontend_lock, portMAX_DELAY);
            spotter_hit = nearic_wake_spotter_commit_eval(
                g_spotter, g_spotter_eval_job, NULL, &finished_attempt, &has_attempt, &more_due);
            xSemaphoreGive(spotter_frontend_lock);
        }
    }
    const uint32_t eval_client_seq = prepared ? g_spotter_eval_job->client_seq : 0U;
    xSemaphoreGive(spotter_lock);

    if (!prepared) {
        return false;
    }

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    spotter_drops += overrun_drops;
    if (target_epoch == g_presence.detection_epoch && !nearic_audio_volume_is_hw_muted()) {
        if (profile && spotter_diag_until_ms > now_monotonic_ms()) {
            spotter_interval.norm_us += timing.norm_us;
            spotter_interval.infer_us += timing.infer_us;
            spotter_interval.infer_calls += timing.infer_calls;
        }
        if (has_attempt) {
            emit_spotter_attempt_diag_locked(&finished_attempt);
        }
        if (spotter_hit) {
            *out_listen_turn = apply_spotter_hit_locked(eval_client_seq);
            more_due = false;
        }
    } else {
        more_due = false;
    }
    xSemaphoreGive(voice_lock);
    return more_due;
}

static void spotter_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        size_t eval_batch = 0;
        for (;;) {
            uint32_t listen_turn = 0;
            uint32_t eval_epoch = 0;
            uint64_t eval_queued_us = 0;
            bool want_eval = false;
            bool has_deferred_attempt = false;
            nearic_spotter_attempt_t deferred_attempt = {0};

            /* Drain all waiting lightweight metadata tokens in microseconds without replaying stale TFLM calls. */
            xSemaphoreTake(voice_lock, portMAX_DELAY);
            while (spotter_count > 0U && listen_turn == 0U) {
                const spotter_meta_t meta = spotter_meta_ring[spotter_head];
                spotter_head = (spotter_head + 1U) % SPOTTER_META_CAP;
                --spotter_count;
                const uint64_t dequeue = meta.queued_us ? (uint64_t)esp_timer_get_time() : 0U;
                const bool profile = dequeue != 0U && meta.queued_us >= spotter_diag_since_us &&
                                     dequeue < spotter_diag_until_ms * 1000ULL;
                if (meta.epoch == g_presence.detection_epoch) {
                    listen_turn = apply_meta_token_locked(
                        &meta, profile ? dequeue : 0U, &deferred_attempt, &has_deferred_attempt);
                    if (meta.eval_due && listen_turn == 0U && g_presence.state != NEARIC_PRESENCE_LISTEN) {
                        want_eval = true;
                        eval_epoch = meta.epoch;
                        eval_queued_us = meta.queued_us;
                    }
                }
            }
            if (listen_turn != 0U || g_presence.state == NEARIC_PRESENCE_LISTEN) {
                want_eval = false;
                spotter_clear_pending = true;
            }
            if (has_deferred_attempt && !want_eval) {
                emit_spotter_attempt_diag_locked(&deferred_attempt);
                has_deferred_attempt = false;
            }
            xSemaphoreGive(voice_lock);

            if (listen_turn != 0U) {
                cue_listen(listen_turn);
                listen_turn = 0U;
            }

            while (want_eval) {
                if (eval_batch == SPOTTER_YIELD_FRAMES) {
                    /* Give IDLE0 and the Core 0 TWDT one tick (1 ms at 1 kHz) under continuous zoom. */
                    vTaskDelay(1);
                    eval_batch = 0;
                }
                ++eval_batch;
                uint32_t hit_turn = 0;
                const bool more_due = run_latest_spotter_eval(eval_epoch, eval_queued_us, &hit_turn);
                if (hit_turn != 0U) {
                    cue_listen(hit_turn);
                    want_eval = false;
                } else {
                    want_eval = more_due;
                }
            }

            xSemaphoreTake(voice_lock, portMAX_DELAY);
            if (has_deferred_attempt) {
                emit_spotter_attempt_diag_locked(&deferred_attempt);
                has_deferred_attempt = false;
            }
            const bool more_meta = spotter_count > 0U;
            xSemaphoreGive(voice_lock);
            if (!more_meta) {
                break;
            }
        }
    }
}

/* Queue the clip while WORK is still current. A delayed enqueue after
 * unlocking could otherwise replace the first TTS frame or a new activation. */
static void queue_wait_clip_locked(const char *id)
{
    size_t len = 0;
    const nearic_waiting_clip_t *spec = nearic_waiting_clip_find(id);
    uint8_t *pcm = nearic_waiting_clip_render_pcm(id, &len);
    if (pcm) nearic_audio_player_play_wait_clip(pcm, len, spec && spec->loopable);
}

static void start_document_work_locked(void)
{
    g_presence.wait_cue_armed = false;
    g_presence.wait_cue_playing = true;
    queue_wait_clip_locked("work_keys_loop");
}

typedef struct {
    bool play_listen_end_earcon;
    bool play_error_chime;
    bool stop_player;
    uint32_t end_stream_token;
    uint32_t begin_voice_stream_id;
    uint16_t set_duck_permille;
    bool has_desired_hero;
    bool hero_voice_busy;
    nearic_hero_desired_t desired_hero;
} server_json_effects_t;

static void select_server_turn_locked(const nearic_voice_server_event_t *ev)
{
    if (!ev->turn_id[0]) {
        /* Anonymous starts normally belong to the current local turn. */
        if (!reply_turn || g_presence.state == NEARIC_PRESENCE_SLEEP ||
            g_presence.state == NEARIC_PRESENCE_FOLLOW_UP) {
            ++reply_turn;
        }
        return;
    }
    const bool changed = strcmp(g_presence.turn.turn_id, ev->turn_id) != 0;
    if (!turn_active || changed) begin_diag_turn_locked();
    if (changed) ++reply_turn;
    memcpy(g_presence.turn.turn_id, ev->turn_id, sizeof(g_presence.turn.turn_id));
}

static void handle_server_json_locked(const char *json_text, server_json_effects_t *fx)
{
    nearic_voice_server_event_t ev;
    if (!nearic_voice_wire_parse_server_event(json_text, &ev)) {
        return;
    }
    const uint64_t now_ms = now_monotonic_ms();

    /* Reject late turn controls before applying any timers. Legacy EOU can
     * omit the id. Delegating the wait cue always requires a matching id. */
    const bool capturing = g_soft_barge.active || g_presence.state == NEARIC_PRESENCE_LISTEN;
    if (ev.kind == NEARIC_VOICE_SERVER_TURN_EOU || ev.kind == NEARIC_VOICE_SERVER_TURN_WAIT_CUE ||
        (capturing && ev.kind == NEARIC_VOICE_SERVER_TURN_CANCELLED)) {
        const char *turn_id = g_soft_barge.active ? g_soft_barge.turn_id : g_presence.turn.turn_id;
        if (ev.server_wait_cue && !ev.turn_id[0]) return;
        if (ev.turn_id[0] && strcmp(ev.turn_id, turn_id)) return;
    }

    if (ev.has_follow_up_window) {
        nearic_presence_set_follow_up_window(&g_presence, ev.follow_up_window_ms);
    }
    if (ev.has_wait_cue_delay && !ev.server_wait_cue) {
        nearic_presence_set_wait_cue_delay(&g_presence, ev.wait_cue_delay_ms);
    }
    if (ev.has_activation_mode) {
        (void)nearic_presence_set_activation_mode(&g_presence, ev.activation_mode);
    }
    if (ev.has_spotter_diag) {
        spotter_diag_until_ms = ev.spotter_diag_enabled
            ? (now_ms + (uint64_t)ev.spotter_diag_ttl_sec * 1000ULL)
            : 0ULL;
        spotter_diag_since_us = (uint64_t)esp_timer_get_time();
        spotter_interval = (spotter_interval_t){0};
        nearic_audio_duplex_profile_until(spotter_diag_until_ms);
    }
    if (ev.desired_wake.present &&
        atomic_load(&store_available) &&
        atomic_load(&spotter_available) &&
        !nearic_wake_word_store_matches(&g_store, ev.desired_wake.word_id, ev.desired_wake.sha256)) {
        pending_wake_download = ev.desired_wake;
        next_wake_download_ms = 0;
        wake_download_backoff_ms = WAKE_DOWNLOAD_RETRY_MIN_MS;
        if (wake_dl_task != NULL) {
            xTaskNotifyGive(wake_dl_task);
        }
    }

    if (dictation.question[0]) {
        if (ev.kind == NEARIC_VOICE_SERVER_PLAYBACK_START || ev.kind == NEARIC_VOICE_SERVER_TURN_DOCUMENT_WORK ||
            ev.kind == NEARIC_VOICE_SERVER_TURN_WAIT_CUE) return;
        if (ev.kind == NEARIC_VOICE_SERVER_TURN_CANCELLED || ev.kind == NEARIC_VOICE_SERVER_ERROR) {
            if (ev.turn_id[0] && strcmp(g_presence.turn.turn_id, ev.turn_id)) return;
            inbox.answer_sent = !strcmp(ev.reason, "answer_sent");
            inbox.empty = !strcmp(ev.reason, "empty_cancelled");
            dictation = (nearic_answer_target_t){0};
            inbox.changed = true;
        }
    }
    if (!strcmp(ev.reason, "conversation_conflict")) inbox.conflict = inbox.changed = true;
    switch (ev.kind) {
    case NEARIC_VOICE_SERVER_READY:
        if (!ev.conversations && inbox.supported) {
            cancel_dictation_locked();
            reset_conversations_locked();
        }
        inbox.supported = ev.conversations;
        inbox.changed = true;
        if (ev.desired_hero.present) {
            fx->has_desired_hero = true;
            fx->hero_voice_busy = g_presence.ota_locked;
            fx->desired_hero = ev.desired_hero;
        }
        break;
    case NEARIC_VOICE_SERVER_HERO_ASSIGN:
        if (ev.desired_hero.present) {
            fx->has_desired_hero = true;
            fx->hero_voice_busy = g_presence.ota_locked;
            fx->desired_hero = ev.desired_hero;
        }
        break;
    case NEARIC_VOICE_SERVER_TURN_EOU:
        if (g_soft_barge.active && g_presence.state == NEARIC_PRESENCE_SPEAK) {
            fx->stop_player = true;
            fx->set_duck_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
            reset_downlink_locked();
            if (g_presence.turn.playback_stream_id != 0) {
                uint32_t sid = 0;
                const uint32_t played = nearic_audio_player_get_played_ms(&sid);
                const uint32_t stream_id = g_presence.turn.playback_stream_id;
                enqueue_tx_json_owned(nearic_voice_wire_encode_playback_progress(
                    stream_id, nearic_voice_played_ms(stream_id, sid, played), false));
                g_presence.turn.playback_stream_id = 0;
                g_presence.turn.playback_is_cue = false;
            }
            promote_soft_barge_to_listen_locked(now_ms, false);
        }
        if (nearic_presence_on_eou(&g_presence, g_presence.wait_cue_delay_ms, now_ms)) {
            purge_unsent_tx_pcm();
            report_turn_end_locked(false);
            fx->play_listen_end_earcon = true;
        }
        /* A tap may already have ended LISTEN and armed this turn's local timer. */
        if (ev.server_wait_cue && g_presence.state == NEARIC_PRESENCE_WORK) {
            g_presence.wait_cue_armed = false;
        }
        break;

    case NEARIC_VOICE_SERVER_TURN_WAIT_CUE:
        if (g_presence.state == NEARIC_PRESENCE_WORK && !g_presence.wait_cue_playing) {
            g_presence.wait_cue_armed = false;
            g_presence.wait_cue_playing = true;
            const char *cid = (ev.clip_id[0] != '\0') ? ev.clip_id : "hmm_soft_01";
            queue_wait_clip_locked(cid);
        }
        break;

    case NEARIC_VOICE_SERVER_TURN_CANCELLED:
        if (g_soft_barge.active && g_presence.state == NEARIC_PRESENCE_SPEAK) {
            purge_unsent_tx_pcm();
            clear_soft_barge_locked(false);
            g_soft_barge.cooldown_until_ms = now_ms + VOICE_SOFT_BARGE_COOLDOWN_MS;
            break;
        }
        clear_soft_barge_locked(false);
        purge_unsent_tx_pcm();
        reset_downlink_locked();
        fx->play_listen_end_earcon = g_presence.state == NEARIC_PRESENCE_LISTEN;
        /* A late cancellation acknowledgement must not silence the watchdog cue. */
        fx->stop_player = !fx->play_listen_end_earcon && g_presence.state != NEARIC_PRESENCE_SLEEP;
        nearic_presence_on_turn_cancelled(&g_presence);
        report_turn_end_locked(true);
        break;

    case NEARIC_VOICE_SERVER_ERROR:
        if (g_soft_barge.active && g_presence.state == NEARIC_PRESENCE_SPEAK &&
            ev.turn_id[0] != '\0' && strcmp(ev.turn_id, g_soft_barge.turn_id) == 0) {
            purge_unsent_tx_pcm();
            clear_soft_barge_locked(false);
            g_soft_barge.cooldown_until_ms = now_ms + VOICE_SOFT_BARGE_COOLDOWN_MS;
            break;
        }
        clear_soft_barge_locked(false);
        document_work_pending = false;
        purge_unsent_tx_pcm();
        if (g_presence.state == NEARIC_PRESENCE_LISTEN || g_presence.state == NEARIC_PRESENCE_WORK) {
            reset_downlink_locked();
            nearic_presence_on_turn_cancelled(&g_presence);
            report_turn_end_locked(true);
            fx->play_error_chime = true;
        }
        break;

    case NEARIC_VOICE_SERVER_TURN_DOCUMENT_WORK:
        if (g_presence.state == NEARIC_PRESENCE_OFFLINE) break;
        select_server_turn_locked(&ev);
        if (g_presence.state == NEARIC_PRESENCE_SPEAK && g_presence.turn.playback_stream_id != 0) {
            /* A wait clip replaces the speech ring. Keep accepting the lead-in through EOF. */
            g_presence.turn.playback_is_final = false;
            document_work_pending = true;
            break;
        }
        if (active_downlink_stream_id != 0) {
            ignored_downlink_slot = (uint16_t)(active_downlink_stream_id & 0xFFFFU);
        }
        fx->end_stream_token = active_player_token;
        reset_downlink_locked();
        g_presence.turn.playback_stream_id = 0;
        nearic_presence_enter(&g_presence, NEARIC_PRESENCE_WORK, now_ms);
        start_document_work_locked();
        break;

    case NEARIC_VOICE_SERVER_TURN_HEARD:
        if (g_soft_barge.active && (ev.turn_id[0] == '\0' || strcmp(ev.turn_id, g_soft_barge.turn_id) == 0)) {
            g_soft_barge.heard = true;
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_START:
        if (ev.playback_stream_id != 0 && g_presence.state == NEARIC_PRESENCE_LISTEN) {
            /* The person is talking right now: an older answer must not take the microphone away. */
            ignored_downlink_slot = (uint16_t)(ev.playback_stream_id & 0xFFFFU);
            break;
        }
        if (ev.playback_stream_id != 0) {
            if (ev.playback_stream_id != active_downlink_stream_id) {
                g_soft_barge.streak = 0;
                g_soft_barge.grace_used = false;
            }
            active_playback_is_cue = ev.is_cue_playback;
            document_work_pending = false;
            select_server_turn_locked(&ev);
            bool stop_wait = false;
            (void)nearic_presence_on_playback_audio_start_ex(
                &g_presence, ev.playback_stream_id, ev.is_final_playback, &stop_wait);
            nearic_presence_set_playback_cue(&g_presence, ev.is_cue_playback);
            active_downlink_stream_id = ev.playback_stream_id;
            if (ignored_downlink_slot == (uint16_t)(ev.playback_stream_id & 0xFFFFU)) {
                ignored_downlink_slot = 0;
            }
            downlink_eof_seen = false;
            fx->begin_voice_stream_id = ev.playback_stream_id;
            last_progress_sent_ms = now_ms;
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_END:
        if (active_player_token != 0 &&
            (ev.playback_stream_id == 0 || ev.playback_stream_id == active_downlink_stream_id)) {
            if (ev.has_final_playback && !document_work_pending) {
                g_presence.turn.playback_is_final = ev.is_final_playback;
            }
            downlink_eof_seen = true;
            fx->end_stream_token = active_player_token;
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_DUCK:
        if (!g_soft_barge.active &&
            nearic_presence_on_duck(&g_presence, ev.playback_stream_id, ev.gain_permille, ev.hold_ms, now_ms)) {
            fx->set_duck_permille = g_presence.duck_gain_permille;
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_STOP:
        if (ev.playback_stream_id == 0 || ev.playback_stream_id == g_presence.turn.playback_stream_id) {
            fx->stop_player = true;
            fx->set_duck_permille = NEARIC_VOICE_DUCK_GAIN_FULL;
            reset_downlink_locked();
            if (g_presence.turn.playback_stream_id != 0) {
                uint32_t sid = 0;
                const uint32_t played = nearic_audio_player_get_played_ms(&sid);
                const uint32_t stream_id = g_presence.turn.playback_stream_id;
                enqueue_tx_json_owned(nearic_voice_wire_encode_playback_progress(
                    stream_id, nearic_voice_played_ms(stream_id, sid, played), false));
                g_presence.turn.playback_stream_id = 0;
                g_presence.turn.playback_is_cue = false;
            }
            if (g_presence.state == NEARIC_PRESENCE_SPEAK) {
                if (g_soft_barge.active) {
                    promote_soft_barge_to_listen_locked(now_ms, false);
                } else {
                    clear_soft_barge_locked(false);
                    nearic_presence_enter(&g_presence, NEARIC_PRESENCE_WORK, now_ms);
                }
            }
        }
        break;

    default:
        break;
    }
}

static void apply_server_json_effects(const server_json_effects_t *fx)
{
    if (fx->stop_player) {
        nearic_audio_player_stop();
    }
    if (fx->end_stream_token != 0) {
        nearic_audio_player_stream_end(fx->end_stream_token, true);
    }
    if (fx->begin_voice_stream_id != 0) {
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        if (active_downlink_stream_id == fx->begin_voice_stream_id) {
            active_player_token = nearic_audio_player_voice_stream_begin(
                fx->begin_voice_stream_id, active_playback_is_cue ? 0U : reply_turn);
            if (downlink_eof_seen) nearic_audio_player_stream_end(active_player_token, true);
        }
        xSemaphoreGive(voice_lock);
    }
    if (fx->set_duck_permille != 0) {
        nearic_audio_player_set_duck_gain(fx->set_duck_permille);
    }
    if (fx->play_error_chime) {
        nearic_audio_player_play_chime(NEARIC_CHIME_ALERT);
    }
    if (fx->has_desired_hero) {
        bool report_now = false;
        nearic_hero_runtime_set_desired_ws(&fx->desired_hero, fx->hero_voice_busy, &report_now);
        if (report_now) {
            nearic_hero_active_report_t report = {0};
            if (nearic_hero_runtime_get_report(&report)) {
                nearic_voice_stream_client_notify_hero_status(&report);
            }
        }
        nearic_service_runtime_wake();
    }
}

static void handle_server_binary(const uint8_t *raw, size_t raw_len)
{
    nearic_voice_wire_frame_t frame;
    if (!nearic_voice_wire_decode_frame(raw, raw_len, &frame)) {
        return;
    }
    if ((frame.direction_flags & NEARIC_VOICE_FLAG_DOWNLINK) == 0) {
        return;
    }

    const bool mark_eof = (frame.direction_flags & NEARIC_VOICE_FLAG_EOF) != 0;

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (dictation.question[0] || (ignored_downlink_slot != 0 && frame.turn_slot == ignored_downlink_slot)) {
        xSemaphoreGive(voice_lock);
        return;
    }
    if (g_presence.state == NEARIC_PRESENCE_WORK &&
        g_presence.turn.playback_stream_id == 0 &&
        frame.turn_slot != 0) {
        const uint32_t inferred_id = (active_downlink_stream_id != 0 &&
                                      (uint16_t)(active_downlink_stream_id & 0xFFFFU) == frame.turn_slot)
            ? active_downlink_stream_id
            : (uint32_t)frame.turn_slot;
        bool stop_wait = false;
        (void)nearic_presence_on_playback_audio_start(&g_presence, inferred_id, &stop_wait);
        active_downlink_stream_id = inferred_id;
        downlink_eof_seen = false;
        last_progress_sent_ms = now_monotonic_ms();
    }

    if (!nearic_presence_accept_downlink_frame(&g_presence, frame.turn_slot)) {
        xSemaphoreGive(voice_lock);
        return;
    }
    if (frame.payload_len > 0) ++downlink_frames;
    if (active_player_token == 0) {
        active_player_token = nearic_audio_player_voice_stream_begin(g_presence.turn.playback_stream_id, reply_turn);
    }
    const uint32_t token_to_write = active_player_token;
    xSemaphoreGive(voice_lock);

    /* Write PCM outside voice_lock so ring backpressure never blocks Core 1 AFE duplex callback! */
    if (token_to_write == 0) return;
    const bool ok = frame.payload_len == 0 ||
        nearic_audio_player_stream_write(token_to_write, frame.payload, frame.payload_len);
    if (!ok || mark_eof) {
        /* A failed final write must never be reported as finished. A tap or a new turn
         * may already have invalidated this token while the RX task was waiting. */
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        if (active_player_token == token_to_write) {
            if (ok) {
                downlink_eof_seen = true;
            } else {
                ESP_LOGW(tag, "Downlink write failed, cancelling playback");
                purge_unsent_tx_pcm();
                reset_downlink_locked();
                nearic_presence_on_turn_cancelled(&g_presence);
                enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_presence.turn.turn_id));
                report_turn_end_locked(true);
            }
        }
        xSemaphoreGive(voice_lock);
        nearic_audio_player_stream_end(token_to_write, ok);
    }
}

/* Parse potentially large pages outside the audio lock. A response can only fulfil its own
 * outstanding request on this connection. No unread increments or optimistic selection here. */
static bool receive_conversation(const char *text)
{
    if (!strstr(text, "\"conversation.")) return false;
    cJSON *root = cJSON_Parse(text);
    const char *type = nearic_conversation_text(root, "type");
    if (strncmp(type, "conversation.", 13)) {
        cJSON_Delete(root);
        return false;
    }
    const char *id = nearic_conversation_text(root, "requestId");
    nearic_recipient_t active;
    const bool snapshot = nearic_conversation_snapshot(root, &active);
    cJSON *retired = NULL;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (inbox.supported && g_presence.wss_connected) {
        if (!strcmp(type, "conversation.changed")) {
            inbox.changed = true;
        } else if (snapshot && *id && !strcmp(id, page_request)) {
            selected = active;
            page_request[0] = 0;
            if (dictation.question[0]) {
                const cJSON *q = nearic_conversation_find(root, &dictation);
                if (!nearic_conversation_answerable(q) ||
                    !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(q, "allowText"))) cancel_dictation_locked();
            }
            retired = inbox.snapshot;
            inbox.snapshot = root;
            root = NULL;
        } else if (!strcmp(type, "conversation.result") && *id) {
            if (!strcmp(id, action_request) || !strcmp(id, page_request)) {
                if (!strcmp(id, page_request)) page_request[0] = 0;
                else action_request[0] = 0;
                retired = inbox.result;
                inbox.result = root;
                root = NULL;
                inbox.changed = true;
            }
        }
    }
    xSemaphoreGive(voice_lock);
    cJSON_Delete(retired);
    cJSON_Delete(root);
    return true;
}

/* Ordinary disconnects are retried by the SDK. Only retry a failed or finished task here. */
static void schedule_ws_retry_locked(void)
{
    ws_retry_at_ms = now_monotonic_ms() + ws_start_delay_ms;
    ws_start_delay_ms *= 2;
    if (ws_start_delay_ms > VOICE_RECONNECT_MAX_MS) {
        ws_start_delay_ms = VOICE_RECONNECT_MAX_MS;
    }
}

static void on_ws_event(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    const esp_websocket_event_data_t *data = (const esp_websocket_event_data_t *)event_data;
    if (voice_lock == NULL) {
        return;
    }

    /* Snapshot hero state outside voice_lock so SPI flash work in hero_store never stalls Core 1 audio. */
    bool hero_ready = false;
    bool has_hero = false;
    nearic_hero_active_report_t active_hero = {0};
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        hero_ready = nearic_hero_runtime_ready();
        has_hero = hero_ready && nearic_hero_runtime_get_report(&active_hero);
    }

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (!ws_should_connect || ws_recreate_needed || ws_client == NULL ||
        (data != NULL && data->client != NULL && data->client != ws_client)) {
        xSemaphoreGive(voice_lock);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        text_reassembly_len = 0;
        text_frag_active = false;
        bin_reassembly_len = 0;
        bin_frag_active = false;
        active_frag_opcode = 0;

        reset_conversations_locked();
        ++ws_connects;
        ws_retry_at_ms = 0;
        ws_start_delay_ms = VOICE_RECONNECT_MIN_MS;
        ws_backoff_ms = VOICE_RECONNECT_MIN_MS;
        if (ws_client != NULL) {
            (void)esp_websocket_client_set_reconnect_timeout(ws_client, ws_backoff_ms);
        }
        nearic_presence_set_wss_connected(&g_presence, true);
        clear_soft_barge_locked(true);
        nearic_wake_word_model_t active_wake = {0};
        const bool has_spotter = atomic_load(&spotter_available) && atomic_load(&store_available);
        if (has_spotter) {
            nearic_wake_word_store_get_active(&g_store, &active_wake);
        }
        char *hello = nearic_voice_wire_encode_hello_full(
            has_spotter ? &active_wake : NULL,
            has_spotter,
            hero_ready,
            has_hero ? &active_hero : NULL,
            g_presence.activation_mode,
            nearic_audio_volume_level());
        turn_active = false;
        enqueue_tx_json_owned(hello);
        const nearic_audio_duplex_metadata_t meta = nearic_audio_duplex_get_metadata();
        enqueue_diag_locked((nearic_voice_diag_t){
            .event = NEARIC_VOICE_DIAG_BOOT,
            .hw_muted = nearic_audio_volume_is_hw_muted(),
            .mic_recoveries = nearic_audio_volume_mic_recoveries(),
            .ws_connects = ws_connects,
            .fw = esp_app_get_description()->version,
            .tick_hz = CONFIG_FREERTOS_HZ,
            .afe_format = meta.afe_format,
            .afe_channels = meta.afe_channels,
            .free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            .min_free_int = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            .reset_reason = (int32_t)esp_reset_reason(),
            .feed_alive = meta.feed_alive,
            .fetch_alive = meta.fetch_alive,
            .afe_type = meta.afe_type,
            .afe_mode = meta.afe_mode,
        });
        xSemaphoreGive(voice_lock);
        return;
    }

    if (event_id == WEBSOCKET_EVENT_FINISH) {
        /* FINISH runs on the client task. Only the control task may join and destroy it. */
        ws_recreate_needed = true;
        schedule_ws_retry_locked();
    }
    xSemaphoreGive(voice_lock);

    if (event_id == WEBSOCKET_EVENT_DISCONNECTED || event_id == WEBSOCKET_EVENT_CLOSED ||
        event_id == WEBSOCKET_EVENT_ERROR || event_id == WEBSOCKET_EVENT_FINISH) {
        text_reassembly_len = 0;
        text_frag_active = false;
        bin_reassembly_len = 0;
        bin_frag_active = false;
        active_frag_opcode = 0;
        purge_all_tx_items();

        xSemaphoreTake(voice_lock, portMAX_DELAY);
        /* If the entire speech stream already arrived in PSRAM (EOF seen), let the player
         * finish speaking the buffered tail smoothly while the socket reconnects in background. */
        const bool drain_completed_speech = downlink_eof_seen && active_player_token != 0;
        reset_conversations_locked();
        nearic_presence_set_wss_connected(&g_presence, false);
        spotter_clear_pending = true;
        clear_soft_barge_locked(true);
        reset_downlink_locked();
        if (event_id == WEBSOCKET_EVENT_DISCONNECTED) {
            const int jitter = (int)(esp_random() % 250U);
            int next_backoff = ws_backoff_ms * 2;
            if (next_backoff > VOICE_RECONNECT_MAX_MS) {
                next_backoff = VOICE_RECONNECT_MAX_MS;
            }
            ws_backoff_ms = next_backoff;
            if (ws_client != NULL) {
                (void)esp_websocket_client_set_reconnect_timeout(
                    ws_client, next_backoff + jitter > VOICE_RECONNECT_MAX_MS ? VOICE_RECONNECT_MAX_MS : next_backoff + jitter);
            }
        }
        xSemaphoreGive(voice_lock);
        if (!drain_completed_speech) {
            nearic_audio_player_stop();
        }
        return;
    }

    if (event_id == WEBSOCKET_EVENT_DATA && data != NULL && data->data_ptr != NULL &&
        data->data_len > 0 && data->payload_offset >= 0 && data->payload_len >= 0) {
        uint8_t eff_op = data->op_code;
        if (eff_op == 0x00) {
            eff_op = active_frag_opcode;
        } else if (eff_op == 0x01 || eff_op == 0x02) {
            if (!data->fin) {
                active_frag_opcode = eff_op;
            } else {
                active_frag_opcode = 0;
            }
        }

        if (eff_op == 0x02) {
            /* Reassemble split TCP chunks AND RFC 6455 continuation fragments for 648-byte PCM frames. */
            if (data->op_code == 0x02 && data->payload_offset == 0) {
                bin_reassembly_len = 0;
                bin_frag_active = true;
            }
            if (bin_reassembly == NULL || !bin_frag_active) {
                return;
            }
            if (bin_reassembly_len + (size_t)data->data_len > VOICE_BIN_REASSEMBLY_MAX) {
                bin_reassembly_len = 0;
                bin_frag_active = false;
                return;
            }
            memcpy(bin_reassembly + bin_reassembly_len, data->data_ptr, (size_t)data->data_len);
            bin_reassembly_len += (size_t)data->data_len;
            const bool frame_chunk_complete = (data->payload_offset + data->data_len == data->payload_len);
            if (frame_chunk_complete && data->fin) {
                const size_t completed_len = bin_reassembly_len;
                bin_reassembly_len = 0;
                bin_frag_active = false;
                active_frag_opcode = 0;
                handle_server_binary(bin_reassembly, completed_len);
            }
        } else if (eff_op == 0x01) {
            /* Reassemble split TCP chunks AND RFC 6455 continuation fragments for JSON control events. */
            if (data->op_code == 0x01 && data->payload_offset == 0) {
                text_reassembly_len = 0;
                text_frag_active = true;
            }
            if (text_reassembly == NULL || !text_frag_active) {
                return;
            }
            if (text_reassembly_len + (size_t)data->data_len >= VOICE_TEXT_REASSEMBLY_MAX) {
                text_reassembly_len = 0;
                text_frag_active = false;
                return;
            }
            memcpy(text_reassembly + text_reassembly_len, data->data_ptr, (size_t)data->data_len);
            text_reassembly_len += (size_t)data->data_len;
            const bool frame_chunk_complete = (data->payload_offset + data->data_len == data->payload_len);
            if (frame_chunk_complete && data->fin) {
                text_reassembly[text_reassembly_len] = '\0';
                text_reassembly_len = 0;
                text_frag_active = false;
                active_frag_opcode = 0;

                if (receive_conversation(text_reassembly)) return;
                server_json_effects_t fx = {0};
                xSemaphoreTake(voice_lock, portMAX_DELAY);
                handle_server_json_locked(text_reassembly, &fx);
                /* Queue before unlocking so a new turn cannot be replaced by a stale cue. */
                if (fx.play_listen_end_earcon) cue_listen_end_locked();
                xSemaphoreGive(voice_lock);
                apply_server_json_effects(&fx);
            }
        }
    }
}

static void try_activate_staged_wake_word(void)
{
    if (spotter_lock == NULL || voice_lock == NULL ||
        !atomic_load(&store_available) || !atomic_load(&spotter_available)) {
        return;
    }
    bool should_commit = false;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    should_commit = (g_presence.state == NEARIC_PRESENCE_SLEEP || g_presence.state == NEARIC_PRESENCE_OFFLINE) &&
                    g_spotter != NULL && g_store.staged.staged_pending;
    xSemaphoreGive(voice_lock);
    if (!should_commit) {
        return;
    }

    xSemaphoreTake(spotter_lock, portMAX_DELAY);
    bool committed = false;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if ((g_presence.state == NEARIC_PRESENCE_SLEEP || g_presence.state == NEARIC_PRESENCE_OFFLINE) &&
        g_spotter != NULL && nearic_wake_word_store_commit_staged(&g_store)) {
        ++g_presence.detection_epoch;
        committed = true;
    }
    xSemaphoreGive(voice_lock);

    esp_err_t reload_err = ESP_FAIL;
    if (committed && g_spotter != NULL && spotter_frontend_lock != NULL) {
        xSemaphoreTake(spotter_frontend_lock, portMAX_DELAY);
        reload_err = nearic_wake_spotter_reload(g_spotter);
        xSemaphoreGive(spotter_frontend_lock);
    }
    xSemaphoreGive(spotter_lock);

    if (committed && reload_err == ESP_OK) {
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        nearic_wake_word_model_t active_wake;
        nearic_wake_word_store_get_active(&g_store, &active_wake);
        enqueue_tx_json_owned(nearic_voice_wire_encode_wake_word_activated(&active_wake));
        xSemaphoreGive(voice_lock);
    }
}

static void wake_download_worker(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));

        nearic_voice_desired_wake_t job = {0};
        nearic_update_endpoint_t ep = {0};
        char host_copy[sizeof(ws_host)] = {0};
        char token_copy[sizeof(ws_token)] = {0};
        char *ca_copy = NULL;
        const uint64_t now_ms = now_monotonic_ms();

        xSemaphoreTake(voice_lock, portMAX_DELAY);
        if (pending_wake_download.present &&
            now_ms >= next_wake_download_ms &&
            ws_should_connect && ws_token[0] != '\0' && ws_host[0] != '\0') {
            if (nearic_wake_word_store_matches(&g_store, pending_wake_download.word_id, pending_wake_download.sha256)) {
                memset(&pending_wake_download, 0, sizeof(pending_wake_download));
            } else {
                job = pending_wake_download;
                strcpy(host_copy, ws_host);
                strcpy(token_copy, ws_token);
                if (ws_ca_pem != NULL) {
                    ca_copy = strdup(ws_ca_pem);
                }
                ep.host = host_copy;
                ep.port = ws_port;
                ep.ca_pem = ca_copy;
                ep.access_token = token_copy;
                ep.timeout_ms = 10000;
            }
        }
        xSemaphoreGive(voice_lock);

        if (!job.present) {
            free(ca_copy);
            continue;
        }

        uint8_t *weights = NULL;
        size_t weights_len = 0;
        int http_status = 0;
        esp_err_t dl_err = nearic_https_get_binary(
            &ep, job.download_path, NEARIC_WAKE_MAX_WEIGHTS_BYTES, &weights, &weights_len, &http_status);
        free(ca_copy);

        if (dl_err != ESP_OK || http_status != 200 || weights == NULL || weights_len != job.size_bytes) {
            ESP_LOGW(tag, "Wake-word download %s failed (err=0x%x http=%d len=%u), scheduling retry",
                     job.word_id, (unsigned)dl_err, http_status, (unsigned)weights_len);
            free(weights);
            xSemaphoreTake(voice_lock, portMAX_DELAY);
            next_wake_download_ms = now_monotonic_ms() + wake_download_backoff_ms;
            wake_download_backoff_ms *= 2U;
            if (wake_download_backoff_ms > WAKE_DOWNLOAD_RETRY_MAX_MS) {
                wake_download_backoff_ms = WAKE_DOWNLOAD_RETRY_MAX_MS;
            }
            xSemaphoreGive(voice_lock);
            continue;
        }

        /* Stage into inactive Flash A/B slot + verify SHA-256 WITHOUT holding voice_lock across Flash erase!
         * Since wake_download_worker is the sole writer of inactive slots and active inference runs from PSRAM
         * weights_buf, staging with defer_until_sleep=true never contends with the spotter. */
        esp_err_t stage_err = nearic_wake_word_store_stage_and_apply(
            &g_store,
            job.word_id,
            job.display_name,
            job.version,
            job.sha256,
            job.threshold_scaled,
            weights,
            weights_len,
            true,
            NULL);
        free(weights);

        xSemaphoreTake(voice_lock, portMAX_DELAY);
        if (stage_err == ESP_OK) {
            if (strcmp(pending_wake_download.word_id, job.word_id) == 0 &&
                memcmp(pending_wake_download.sha256, job.sha256, NEARIC_WAKE_SHA256_BYTES) == 0) {
                memset(&pending_wake_download, 0, sizeof(pending_wake_download));
            }
            wake_download_backoff_ms = WAKE_DOWNLOAD_RETRY_MIN_MS;
        } else {
            next_wake_download_ms = now_monotonic_ms() + wake_download_backoff_ms;
            wake_download_backoff_ms *= 2U;
            if (wake_download_backoff_ms > WAKE_DOWNLOAD_RETRY_MAX_MS) {
                wake_download_backoff_ms = WAKE_DOWNLOAD_RETRY_MAX_MS;
            }
        }
        xSemaphoreGive(voice_lock);
        if (stage_err == ESP_OK) {
            try_activate_staged_wake_word();
        }
    }
}

static bool ws_wanted_locked(void)
{
    return ws_should_connect && ws_host[0] != '\0' && ws_token[0] != '\0';
}

/* Forget the CA lent to a destroyed client. Returns the copy to free outside the lock, or NULL
 * while it is still the configured CA. */
static char *release_client_ca_locked(void)
{
    char *retired = ws_client_ca != ws_ca_pem ? ws_client_ca : NULL;
    ws_client_ca = NULL;
    return retired;
}

static void manage_ws_lifecycle(void)
{
    /* Fast path: skip ws_lifecycle_lock during steady-state turns so a retransmit
     * inside voice_ws_tx_worker never stalls the 50 ms local presence tick. */
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool want_now = ws_wanted_locked();
    const bool pending = ws_recreate_needed ||
        (want_now ? ws_client == NULL && now_monotonic_ms() >= ws_retry_at_ms : ws_client != NULL);
    xSemaphoreGive(voice_lock);
    if (!pending) {
        return;
    }

    xSemaphoreTake(ws_lifecycle_lock, portMAX_DELAY);

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool want = ws_wanted_locked();
    esp_websocket_client_handle_t old = NULL;
    if (!want || ws_recreate_needed) {
        old = ws_client;
        ws_client = NULL;
    }
    ws_recreate_needed = false;
    xSemaphoreGive(voice_lock);

    if (old != NULL) {
        (void)esp_websocket_client_stop(old);
        (void)esp_websocket_client_destroy(old);
        purge_all_tx_items();
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        char *retired_ca = release_client_ca_locked();
        reset_conversations_locked();
        nearic_presence_set_wss_connected(&g_presence, false);
        spotter_clear_pending = true;
        clear_soft_barge_locked(true);
        reset_downlink_locked();
        xSemaphoreGive(voice_lock);
        free(retired_ca);
        if (!want) {
            nearic_audio_player_stop();
        }
    }

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (ws_wanted_locked() && ws_client == NULL && !ws_recreate_needed && now_monotonic_ms() >= ws_retry_at_ms) {
        char host_snapshot[sizeof(ws_host)];
        strcpy(host_snapshot, ws_host);
        const uint16_t port_snapshot = ws_port;
        /* The SDK borrows cert_pem until destroy. Lend it the configured copy; a CA change
         * while the client runs leaves that copy to release_client_ca_locked(). */
        char *ca_snapshot = ws_client_ca = ws_ca_pem;
        snprintf(ws_auth_header, sizeof(ws_auth_header), "Authorization: Bearer %s\r\n", ws_token);
        xSemaphoreGive(voice_lock);

        esp_websocket_client_config_t cfg = {
            .host = host_snapshot,
            .port = port_snapshot,
            .path = VOICE_WS_PATH,
            .transport = WEBSOCKET_TRANSPORT_OVER_SSL,
            .cert_pem = ca_snapshot,
            .headers = ws_auth_header,
            .buffer_size = 4096,
            .task_stack = 8192,
            .task_prio = tskIDLE_PRIORITY + 6,
            .task_core_id = 0,
            .task_core_id_set = true,
            .ping_interval_sec = VOICE_PING_INTERVAL_SEC,
            .pingpong_timeout_sec = VOICE_PONG_TIMEOUT_SEC,
            .reconnect_timeout_ms = VOICE_RECONNECT_MIN_MS,
            .enable_close_reconnect = true,
        };
        esp_websocket_client_handle_t candidate = esp_websocket_client_init(&cfg);
        const bool registered = candidate != NULL &&
            esp_websocket_register_events(candidate, WEBSOCKET_EVENT_ANY, on_ws_event, NULL) == ESP_OK;
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        const bool start = registered && ws_wanted_locked() && !ws_recreate_needed;
        if (start) {
            /* The SDK may dispatch events before start() returns. */
            ws_client = candidate;
        }
        xSemaphoreGive(voice_lock);
        if (!start || esp_websocket_client_start(candidate) != ESP_OK) {
            xSemaphoreTake(voice_lock, portMAX_DELAY);
            ws_client = NULL;
            if (ws_wanted_locked() && !ws_recreate_needed) {
                schedule_ws_retry_locked();
            }
            xSemaphoreGive(voice_lock);
            if (candidate != NULL) {
                (void)esp_websocket_client_destroy(candidate);
            }
            xSemaphoreTake(voice_lock, portMAX_DELAY);
            char *retired_ca = release_client_ca_locked();
            xSemaphoreGive(voice_lock);
            free(retired_ca);
        }
    } else {
        xSemaphoreGive(voice_lock);
    }

    xSemaphoreGive(ws_lifecycle_lock);
}

static bool hero_deferred_woken;
static uint32_t hero_deferred_woken_seq;

static void voice_control_worker(void *arg)
{
    (void)arg;
    while (true) {
        manage_ws_lifecycle();

        bool restore_duck = false;

        xSemaphoreTake(voice_lock, portMAX_DELAY);
        const uint64_t now_ms = now_monotonic_ms();
        nearic_presence_tick_actions_t act = {0};
        const bool was_listening = g_presence.state == NEARIC_PRESENCE_LISTEN;
        nearic_presence_tick(&g_presence, now_ms, &act);

        if (act.follow_up_expired) {
            /* Audible end of the listening window after a reply, so silence never looks like a hang. */
            nearic_audio_player_play_listen_end_earcon();
        }
        if (act.listen_cap_reached) {
            document_work_pending = false;
            enqueue_tx_json_owned(nearic_voice_wire_encode_turn_audio_end(g_presence.turn.turn_id));
            report_turn_end_locked(false);
            cue_listen_end_locked();
        }
        if (act.watchdog_timed_out) {
            if (dictation.question[0]) {
                /* No transcript arrived. Tell the question screen instead of dropping it silently. */
                dictation = (nearic_answer_target_t){0};
                inbox.dictation_failed = true;
                inbox.changed = true;
            }
            purge_unsent_tx_pcm();
            reset_downlink_locked();
            enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_presence.turn.turn_id));
            report_turn_end_locked(true);
            nearic_audio_player_stop();
            if (was_listening) cue_listen_end_locked();
        }
        if (act.trigger_wait_cue && !dictation.question[0]) {
            queue_wait_clip_locked("hmm_soft_01");
        }
        if (act.restore_duck_gain) {
            restore_duck = true;
        }

        if (g_presence.state == NEARIC_PRESENCE_SPEAK && g_presence.turn.playback_stream_id != 0) {
            const uint32_t current_stream_id = g_presence.turn.playback_stream_id;
            uint32_t tracked_id = 0;
            const uint32_t played_ms = nearic_audio_player_get_played_ms(&tracked_id);
            if (tracked_id == current_stream_id) {
                nearic_presence_update_played_ms(&g_presence, played_ms);
            }
            if (downlink_eof_seen && !nearic_audio_player_voice_stream_busy(current_stream_id)) {
                const uint32_t final_ms = g_presence.turn.played_ms;
                const bool finished_was_final = g_presence.turn.playback_is_final;
                const bool finished_was_cue = g_presence.turn.playback_is_cue;
                const bool start_keyboard =
                    (document_work_pending || (finished_was_cue && !finished_was_final)) && !dictation.question[0];
                const bool had_soft_barge = g_soft_barge.active;
                reset_downlink_locked();
                (void)nearic_presence_on_playback_finished(&g_presence, current_stream_id, final_ms, now_ms);
                enqueue_tx_json_owned(nearic_voice_wire_encode_playback_progress(current_stream_id, final_ms, true));
                if (finished_was_final) report_turn_end_locked(true);
                /* Nearic Service never confirmed speech in the background probe while the reply was playing,
                 * so it must not surface as a visible LISTEN with an already half-spent silence timer. */
                if (had_soft_barge && g_soft_barge.heard) {
                    /* The person is already talking: keep the capture as a visible LISTEN turn. */
                    promote_soft_barge_to_listen_locked(now_ms, false);
                } else if (had_soft_barge) {
                    discard_soft_barge_locked(now_ms);
                }
                if (g_presence.state == NEARIC_PRESENCE_LISTEN) {
                    /* Promoted above. */
                } else if (start_keyboard && g_presence.state == NEARIC_PRESENCE_WORK) {
                    start_document_work_locked();
                } else if (g_presence.state == NEARIC_PRESENCE_FOLLOW_UP) {
                    nearic_audio_duplex_reset_playback_ref();
                    nearic_voice_preroll_reset(&g_preroll);
                    if (nearic_audio_volume_is_hw_muted()) {
                        g_presence.follow_up_deadline_ms = 0;
                        nearic_presence_enter(&g_presence, NEARIC_PRESENCE_SLEEP, now_ms);
                    } else {
                        g_presence.state_entered_ms = now_ms;
                    }

                }
            } else if (now_ms >= last_progress_sent_ms + VOICE_PROGRESS_REPORT_MS) {
                last_progress_sent_ms = now_ms;
                enqueue_tx_json_owned(nearic_voice_wire_encode_playback_progress(
                    current_stream_id, g_presence.turn.played_ms, false));
            }
        }

        const bool cur_ota_locked = g_presence.ota_locked;
        xSemaphoreGive(voice_lock);

        try_activate_staged_wake_word();
        if (!cur_ota_locked) {
            if (nearic_hero_runtime_has_deferred()) {
                const uint32_t cur_seq = nearic_hero_runtime_ws_seq();
                if (!hero_deferred_woken || cur_seq != hero_deferred_woken_seq) {
                    hero_deferred_woken = true;
                    hero_deferred_woken_seq = cur_seq;
                    nearic_service_runtime_wake();
                }
            } else {
                hero_deferred_woken = false;
            }
        } else {
            hero_deferred_woken = false;
        }

        if (restore_duck) {
            nearic_audio_player_set_duck_gain(NEARIC_VOICE_DUCK_GAIN_FULL);
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t nearic_voice_stream_client_init(void)
{
    if (atomic_load(&voice_available)) {
        return ESP_OK;
    }
    ws_lifecycle_lock = xSemaphoreCreateMutex();
    spotter_lock = xSemaphoreCreateMutex();
    spotter_frontend_lock = xSemaphoreCreateMutex();
    voice_lock = xSemaphoreCreateMutex();
    tx_queue_lock = xSemaphoreCreateMutex();
    if (ws_lifecycle_lock == NULL || spotter_lock == NULL || spotter_frontend_lock == NULL ||
        voice_lock == NULL || tx_queue_lock == NULL) {
        record_init_status("failed", "locks", ESP_ERR_NO_MEM);
        return ESP_ERR_NO_MEM;
    }
    spotter_meta_ring = heap_caps_calloc(SPOTTER_META_CAP, sizeof(*spotter_meta_ring), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_tx_queue = heap_caps_calloc(VOICE_TX_QUEUE_CAP, sizeof(voice_tx_item_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_preroll_storage = heap_caps_malloc(NEARIC_VOICE_PREROLL_STORAGE_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_preroll_drain_buf = heap_caps_malloc(
        NEARIC_VOICE_PREROLL_STORAGE_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    text_reassembly = heap_caps_calloc(VOICE_TEXT_REASSEMBLY_MAX, 1U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bin_reassembly = heap_caps_calloc(VOICE_BIN_REASSEMBLY_MAX, 1U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (spotter_meta_ring == NULL || g_tx_queue == NULL || g_preroll_storage == NULL || g_preroll_drain_buf == NULL ||
        text_reassembly == NULL || bin_reassembly == NULL) {
        record_init_status("failed", "psram_buffers", ESP_ERR_NO_MEM);
        return ESP_ERR_NO_MEM;
    }
    nearic_voice_preroll_init(&g_preroll, g_preroll_storage, NEARIC_VOICE_PREROLL_CAPACITY_FRAMES);
    nearic_presence_init(&g_presence);
    nearic_voice_ambient_floor_reset(&g_ambient_floor);

    /* Reserve the shared VAD worker before allocating optional wake-word weights. */
    if (xTaskCreatePinnedToCoreWithCaps(spotter_worker, "nearic_spotter", SPOTTER_STACK_BYTES,
            NULL, SPOTTER_TASK_PRIORITY, &spotter_task, SPOTTER_TASK_CORE,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS &&
        xTaskCreatePinnedToCore(spotter_worker, "nearic_spotter", SPOTTER_STACK_BYTES,
            NULL, SPOTTER_TASK_PRIORITY, &spotter_task, SPOTTER_TASK_CORE) != pdPASS) {
        record_init_status("failed", "spotter_task", ESP_ERR_NO_MEM);
        return ESP_ERR_NO_MEM;
    }

    /* Decouple local TFLite Micro wake-word spotter so any weights/TFLM error degrades gracefully
     * without ever blocking ESP-AFE duplex, WSS streaming, Tap-to-Talk, or Follow-up (FR-004, FR-012). */
    const char *spotter_degraded_stage = NULL;
    esp_err_t spotter_err = nearic_wake_word_store_init(&g_store, NULL);
    if (spotter_err != ESP_OK) {
        ESP_LOGW(tag, "Wake-word store unavailable (degrading to tap/follow-up): %s", esp_err_to_name(spotter_err));
        spotter_degraded_stage = "wake_store";
    } else {
        atomic_store(&store_available, true);
        g_spotter = heap_caps_calloc(1U, sizeof(*g_spotter), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        g_spotter_eval_job = heap_caps_calloc(1U, sizeof(*g_spotter_eval_job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (g_spotter == NULL || g_spotter_eval_job == NULL) {
            free(g_spotter);
            free(g_spotter_eval_job);
            g_spotter = NULL;
            g_spotter_eval_job = NULL;
            spotter_err = ESP_ERR_NO_MEM;
            spotter_degraded_stage = "wake_spotter_alloc";
        } else {
            spotter_err = nearic_wake_spotter_init(g_spotter, &g_store);
            if (spotter_err != ESP_OK) {
                ESP_LOGW(tag, "Wake-word spotter unavailable (degrading to tap/follow-up): %s",
                         esp_err_to_name(spotter_err));
                free(g_spotter);
                free(g_spotter_eval_job);
                g_spotter = NULL;
                g_spotter_eval_job = NULL;
                spotter_degraded_stage = "wake_spotter";
            } else {
                atomic_store(&spotter_available, true);
            }
        }
    }

    BaseType_t tx_ok = xTaskCreatePinnedToCoreWithCaps(
        voice_ws_tx_worker, "nearic_voice_tx", 6144, NULL, tskIDLE_PRIORITY + 5, &ws_tx_task, 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tx_ok != pdPASS) {
        tx_ok = xTaskCreatePinnedToCore(
            voice_ws_tx_worker, "nearic_voice_tx", 6144, NULL, tskIDLE_PRIORITY + 5, &ws_tx_task, 0);
    }
    if (tx_ok != pdPASS) {
        record_init_status("failed", "tx_task", ESP_ERR_NO_MEM);
        return ESP_ERR_NO_MEM;
    }
    if (atomic_load(&spotter_available)) {
        if (xTaskCreatePinnedToCore(wake_download_worker, "nearic_wake_dl", 6144,
                                    NULL, tskIDLE_PRIORITY + 2, &wake_dl_task, 0) != pdPASS) {
            ESP_LOGW(tag, "Wake-word background downloader task skipped under low internal SRAM");
        }
    }

    esp_err_t err = nearic_audio_duplex_start(on_duplex_frame, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(tag, "Full-duplex AFE unavailable: %s", esp_err_to_name(err));
        record_init_status("failed", "audio_duplex", err);
        return err;
    }
    if (xTaskCreatePinnedToCore(voice_control_worker, "nearic_voice_ctl", 6144,
                                NULL, tskIDLE_PRIORITY + 4, &control_task, 0) != pdPASS) {
        record_init_status("failed", "control_task", ESP_ERR_NO_MEM);
        return ESP_ERR_NO_MEM;
    }

    atomic_store(&voice_available, true);
    if (atomic_load(&spotter_available)) {
        record_init_status("ready", "complete", ESP_OK);
    } else {
        record_init_status("spotter_degraded",
                           spotter_degraded_stage != NULL ? spotter_degraded_stage : "wake_spotter",
                           spotter_err);
    }
    return ESP_OK;
}

void nearic_voice_stream_client_configure(const nearic_update_endpoint_t *endpoint, bool registered_online)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return;
    }
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (!registered_online || endpoint == NULL || endpoint->host == NULL ||
        endpoint->access_token == NULL || endpoint->access_token[0] == '\0') {
        if (ws_should_connect || inbox.supported) {
            cancel_dictation_locked();
            reset_conversations_locked();
            nearic_presence_set_wss_connected(&g_presence, false);
            /* Keep the stop request even if the same endpoint comes back before the next tick. */
            ws_recreate_needed = true;
        }
        ws_should_connect = false;
        xSemaphoreGive(voice_lock);
        return;
    }
    const uint16_t target_port = endpoint->port > 0 ? endpoint->port : 443U;
    const bool ca_changed = (endpoint->ca_pem != NULL &&
                             (ws_ca_pem == NULL || strcmp(ws_ca_pem, endpoint->ca_pem) != 0));
    const bool changed = (strcmp(ws_host, endpoint->host) != 0) ||
                         (ws_port != target_port) ||
                         (strcmp(ws_token, endpoint->access_token) != 0) ||
                         ca_changed;
    if (changed) {
        cancel_dictation_locked();
        reset_conversations_locked();
        nearic_presence_set_wss_connected(&g_presence, false);
        spotter_clear_pending = true;
        ws_recreate_needed = true;
        if (ca_changed) {
            char *dup_ca = strdup(endpoint->ca_pem);
            if (dup_ca == NULL) {
                ws_should_connect = false;
                xSemaphoreGive(voice_lock);
                return;
            }
            /* A running client may still borrow the previous copy. */
            if (ws_ca_pem != ws_client_ca) free(ws_ca_pem);
            ws_ca_pem = dup_ca;
        }
        strncpy(ws_host, endpoint->host, sizeof(ws_host) - 1U);
        ws_host[sizeof(ws_host) - 1U] = '\0';
        ws_port = target_port;
        strncpy(ws_token, endpoint->access_token, sizeof(ws_token) - 1U);
        ws_token[sizeof(ws_token) - 1U] = '\0';
        ws_retry_at_ms = 0;
        ws_start_delay_ms = VOICE_RECONNECT_MIN_MS;
    }
    ws_should_connect = true;
    xSemaphoreGive(voice_lock);
}

void nearic_voice_stream_client_disconnect(void)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return;
    }
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    ws_should_connect = false;
    cancel_dictation_locked();
    reset_conversations_locked();
    memset(ws_token, 0, sizeof(ws_token));
    ws_recreate_needed = true;
    nearic_presence_set_wss_connected(&g_presence, false);
    reset_downlink_locked();
    xSemaphoreGive(voice_lock);
}

bool nearic_voice_stream_client_get_active_wake(nearic_wake_word_model_t *out_model)
{
    if (!atomic_load(&voice_available) || !atomic_load(&spotter_available) ||
        !atomic_load(&store_available) || voice_lock == NULL || out_model == NULL) {
        return false;
    }
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    nearic_wake_word_store_get_active(&g_store, out_model);
    xSemaphoreGive(voice_lock);
    return true;
}

bool nearic_voice_stream_client_get_ui_state(nearic_presence_state_t *out_state,
                                             nearic_demo_mode_t *out_hero_mode,
                                             bool *out_wss_connected,
                                             uint8_t out_mic_levels[9])
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return false;
    }
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const nearic_presence_state_t st = g_presence.state;
    nearic_demo_mode_t hero = nearic_presence_to_hero_mode(&g_presence);
    if (out_state != NULL) *out_state = st;
    if (out_wss_connected != NULL) *out_wss_connected = g_presence.wss_connected;
    xSemaphoreGive(voice_lock);
    if (out_hero_mode != NULL) {
        if ((st == NEARIC_PRESENCE_OFFLINE || st == NEARIC_PRESENCE_SLEEP) &&
            nearic_audio_player_is_playing()) {
            hero = NEARIC_DEMO_MODE_SPEAK;
        }
        *out_hero_mode = hero;
    }
    if (out_mic_levels != NULL) {
        nearic_audio_duplex_get_mic_levels(out_mic_levels);
    }
    return true;
}

static void stop_playback_turn_locked(void)
{
    if (g_soft_barge.active && g_soft_barge.turn_id[0] != '\0') {
        enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_soft_barge.turn_id));
    }
    clear_soft_barge_locked(false);
    purge_unsent_tx_pcm();
    reset_downlink_locked();
    enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_presence.turn.turn_id));
    report_turn_end_locked(true);
}

bool nearic_voice_stream_client_tap_to_talk(void)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return false;
    }
    char turn_id[37];
    generate_uuid_v4(turn_id);
    bool started = false, ended = false, stopped = false;
    uint32_t listen_turn = 0;

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool connected = g_presence.wss_connected && !dictation.question[0];
    const bool draining_tail = (g_presence.state == NEARIC_PRESENCE_OFFLINE ||
                                g_presence.state == NEARIC_PRESENCE_SLEEP) &&
                               nearic_audio_player_is_playing();
    if (draining_tail) {
        stopped = true;
    } else if (connected) {
        nearic_presence_on_tap(&g_presence, turn_id, nearic_voice_preroll_available_ms(&g_preroll),
                               now_monotonic_ms(), &started, &ended, &stopped);
        if (started) {
            listen_turn = transmit_turn_start_and_preroll_locked(false, 0);
        } else if (ended) {
            /* Preserve queued speech and let the FIFO place audio_end after the last frame. */
            document_work_pending = false;
            enqueue_tx_json_owned(nearic_voice_wire_encode_turn_audio_end(g_presence.turn.turn_id));
            report_turn_end_locked(false);
            cue_listen_end_locked();
        } else if (stopped) {
            stop_playback_turn_locked();
        }
    }
    xSemaphoreGive(voice_lock);

    cue_listen(listen_turn);
    if (stopped) {
        nearic_audio_player_stop();
    }
    return stopped || (connected && (started || ended));
}

bool nearic_voice_stream_client_cancel_turn(void)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return false;
    }
    bool cancelled = false;
    bool play_close_cue = false;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (g_presence.wss_connected) {
        dictation = (nearic_answer_target_t){0};
        char prev_turn_id[37];
        memcpy(prev_turn_id, g_presence.turn.turn_id, sizeof(prev_turn_id));
        const bool was_cued_listen = (g_presence.state == NEARIC_PRESENCE_LISTEN &&
                                      !g_presence.turn.soft_barge) ||
                                     g_presence.state == NEARIC_PRESENCE_FOLLOW_UP;
        const bool send_cancel = nearic_presence_cancel_turn(&g_presence);
        cancelled = true;
        play_close_cue = was_cued_listen;
        if (g_soft_barge.active && g_soft_barge.turn_id[0] != '\0') {
            enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(g_soft_barge.turn_id));
        }
        clear_soft_barge_locked(false);
        purge_unsent_tx_pcm();
        reset_downlink_locked();
        if (send_cancel && prev_turn_id[0] != '\0') {
            enqueue_tx_json_owned(nearic_voice_wire_encode_turn_cancel(prev_turn_id));
            report_turn_end_locked(true);
        }
    }
    xSemaphoreGive(voice_lock);

    if (cancelled) {
        nearic_audio_player_stop();
        if (play_close_cue) {
            nearic_audio_player_play_listen_end_earcon();
        }
    }
    return cancelled;
}

bool nearic_voice_core_available(void)
{
    return atomic_load(&voice_available);
}

bool nearic_voice_spotter_available(void)
{
    return atomic_load(&voice_available) && atomic_load(&spotter_available);
}

void nearic_voice_get_init_status(nearic_voice_init_status_t *out_status)
{
    if (out_status == NULL) {
        return;
    }
    portENTER_CRITICAL(&init_status_lock);
    *out_status = g_init_status;
    portEXIT_CRITICAL(&init_status_lock);
}

bool nearic_voice_presence_ota_locked(void)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return false;
    }
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool locked = g_presence.ota_locked;
    xSemaphoreGive(voice_lock);
    return locked;
}

void nearic_voice_stream_client_notify_hero_status(const nearic_hero_active_report_t *report)
{
    if (report == NULL || !atomic_load(&voice_available) || voice_lock == NULL) {
        return;
    }
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (g_presence.wss_connected) {
        char *msg = nearic_voice_wire_encode_hero_status(report);
        enqueue_tx_json_owned(msg);
    }
    xSemaphoreGive(voice_lock);
}

void nearic_voice_conversation_poll(nearic_conversation_update_t *out)
{
    *out = (nearic_conversation_update_t){0};
    if (!atomic_load(&voice_available)) return;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    *out = inbox;
    out->muted = nearic_audio_volume_is_hw_muted();
    out->recording = dictation.question[0] && g_presence.state == NEARIC_PRESENCE_LISTEN;
    out->transcribing = dictation.question[0] && g_presence.state == NEARIC_PRESENCE_WORK;
    inbox.changed = inbox.conflict = inbox.answer_sent = inbox.empty = inbox.dictation_failed = false;
    inbox.snapshot = inbox.result = NULL;
    xSemaphoreGive(voice_lock);
}

bool nearic_voice_conversation_send(uint32_t epoch, const nearic_conversation_request_t *request,
                                    char request_id[37])
{
    if (!atomic_load(&voice_available)) return false;
    char id[37];
    generate_uuid_v4(id);
    nearic_answer_target_t target;
    nearic_conversation_request_t req = *request;
    if (req.action == NEARIC_CONVERSATION_ANSWER && req.target) {
        target = *req.target;
        generate_uuid_v4(target.answer_id);
        req.target = &target;
    }
    char *json = nearic_conversation_encode(&req, id);
    if (!json) return false;
    bool sent = false;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (epoch == inbox.epoch && inbox.supported && g_presence.wss_connected) {
        sent = enqueue_tx_json_owned(json);
        if (sent) {
            strcpy(request->action == NEARIC_CONVERSATION_GET ? page_request : action_request, id);
            strcpy(request_id, id);
        }
    } else cJSON_free(json);
    xSemaphoreGive(voice_lock);
    return sent;
}

bool nearic_voice_conversation_dictate(uint32_t epoch, const nearic_answer_target_t *target)
{
    if (!atomic_load(&voice_available) || !target || !target->question[0] ||
        !target->recipient.session[0]) return false;
    char turn_id[37];
    generate_uuid_v4(turn_id);
    uint32_t cue = 0;
    bool started = false, stopped = false;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (epoch == inbox.epoch && inbox.supported && g_presence.wss_connected &&
        !nearic_audio_volume_is_hw_muted() && !dictation.question[0] &&
        g_presence.state != NEARIC_PRESENCE_LISTEN) {
        /* An explicit answer may interrupt playback, never an existing recording. */
        if (g_presence.state == NEARIC_PRESENCE_SPEAK || g_presence.state == NEARIC_PRESENCE_WORK) {
            nearic_presence_on_tap(&g_presence, turn_id, 0, now_monotonic_ms(), NULL, NULL, &stopped);
            if (stopped) stop_playback_turn_locked();
        }
        nearic_presence_on_tap(&g_presence, turn_id, 0, now_monotonic_ms(), &started, NULL, NULL);
        if (started) {
            dictation = *target;
            generate_uuid_v4(dictation.answer_id);
            nearic_voice_preroll_reset(&g_preroll);
            cue = transmit_turn_start_and_preroll_locked(false, 0);
            started = dictation.question[0] != 0;
        }
    }
    xSemaphoreGive(voice_lock);
    if (stopped) nearic_audio_player_stop();
    cue_listen(cue);
    return started;
}

bool nearic_voice_conversation_finish(bool cancel)
{
    if (!atomic_load(&voice_available)) return false;
    bool ok = false;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (dictation.question[0]) {
        if (cancel || nearic_audio_volume_is_hw_muted()) {
            cancel_dictation_locked();
            ok = cancel;
        } else if (nearic_presence_on_eou(&g_presence, g_presence.wait_cue_delay_ms, now_monotonic_ms())) {
            ok = enqueue_tx_json_owned(nearic_voice_wire_encode_turn_audio_end(g_presence.turn.turn_id));
            if (ok) {
                report_turn_end_locked(false);
                cue_listen_end_locked();
            } else cancel_dictation_locked();
        }
    }
    xSemaphoreGive(voice_lock);
    return ok;
}
