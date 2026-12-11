#include "voice_stream_client.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_duplex.h"
#include "audio_player.h"
#include "audio_volume.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "voice_preroll.h"
#include "voice_waiting_clips.h"
#include "wake_spotter.h"

#define VOICE_WS_PATH "/device/v1/voice/stream"
#define VOICE_RECONNECT_MIN_MS 500
#define VOICE_RECONNECT_MAX_MS 10000
#define VOICE_PING_INTERVAL_SEC 15
#define VOICE_PONG_TIMEOUT_SEC 5
#define VOICE_PROGRESS_REPORT_MS 200
#define VOICE_BARGE_IN_SPEECH_FRAMES 22U /* 440 ms sustained post-AEC speech triggers local <80ms barge-in */
#define VOICE_FOLLOWUP_SPEECH_FRAMES 3U  /* 60 ms post-AEC speech onset continues dialogue in follow-up */

static const char tag[] = "nearic_voice";

static SemaphoreHandle_t voice_lock;
static TaskHandle_t control_task;
static atomic_bool voice_available;

static nearic_wake_word_store_t g_store;
static nearic_wake_spotter_t g_spotter;
static nearic_voice_preroll_t g_preroll;
static uint8_t *g_preroll_storage;
static uint8_t *g_preroll_drain_buf;
static nearic_presence_sm_t g_presence;

static esp_websocket_client_handle_t ws_client;
static char ws_host[96];
static uint16_t ws_port;
static char *ws_ca_pem;
static char ws_token[256];
static char ws_auth_header[300];
static bool ws_should_connect;
static bool ws_recreate_needed;
static int ws_backoff_ms = VOICE_RECONNECT_MIN_MS;

static nearic_voice_desired_wake_t pending_wake_download;
static uint32_t active_player_token;
static uint32_t active_downlink_stream_id;
static bool downlink_eof_seen;
static uint64_t last_progress_sent_ms;
static uint16_t speak_vad_streak;
static uint16_t followup_vad_streak;

static char text_reassembly[2048];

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

static void ws_send_json_owned(char *json_str)
{
    if (json_str == NULL) {
        return;
    }
    esp_websocket_client_handle_t client = ws_client;
    if (client != NULL && esp_websocket_client_is_connected(client)) {
        (void)esp_websocket_client_send_text(client, json_str, (int)strlen(json_str), pdMS_TO_TICKS(150));
    }
    cJSON_free(json_str);
}

static void ws_send_pcm_frame(uint8_t flags, uint16_t turn_slot, uint32_t seq, const uint8_t pcm[640])
{
    esp_websocket_client_handle_t client = ws_client;
    if (client == NULL || !esp_websocket_client_is_connected(client)) {
        return;
    }
    uint8_t packet[NEARIC_VOICE_WIRE_PACKET_BYTES];
    const size_t len = nearic_voice_wire_encode_frame(
        flags, NEARIC_VOICE_CODEC_PCM_S16LE_16K, turn_slot, seq, pcm, 640U, packet, sizeof(packet));
    if (len > 0) {
        (void)esp_websocket_client_send_bin(client, (const char *)packet, (int)len, pdMS_TO_TICKS(60));
    }
}

static void transmit_turn_start_and_preroll_locked(void)
{
    nearic_wake_word_model_t active_wake;
    nearic_wake_word_store_get_active(&g_store, &active_wake);

    uint16_t drained_ms = 0;
    const size_t preroll_frames = (g_preroll_drain_buf != NULL)
        ? nearic_voice_preroll_drain(&g_preroll, 500U, g_preroll_drain_buf,
                                     NEARIC_VOICE_PREROLL_MIN_FRAMES, &drained_ms)
        : 0;
    g_presence.turn.preroll_ms = drained_ms;

    char *start_msg = nearic_voice_wire_encode_turn_start(
        g_presence.turn.turn_id,
        g_presence.turn.turn_slot,
        g_presence.turn.trigger_source,
        drained_ms,
        active_wake.word_id,
        g_presence.turn.interrupted_stream_id,
        g_presence.turn.interrupted_at_ms);
    ws_send_json_owned(start_msg);

    for (size_t i = 0; i < preroll_frames; ++i) {
        ws_send_pcm_frame(
            NEARIC_VOICE_FLAG_PREROLL,
            g_presence.turn.turn_slot,
            g_presence.turn.tx_seq++,
            g_preroll_drain_buf + (i * NEARIC_VOICE_FRAME_BYTES));
    }
}

static void on_duplex_frame(const int16_t clean_pcm_320[320],
                            bool vad_speech,
                            uint32_t peak_amplitude,
                            void *user_ctx)
{
    (void)peak_amplitude;
    (void)user_ctx;
    if (voice_lock == NULL) {
        return;
    }

    xSemaphoreTake(voice_lock, portMAX_DELAY);

    /* Always maintain local 500..1000 ms circular pre-roll in PSRAM (0 bytes leave device in sleep!). */
    (void)nearic_voice_preroll_push(&g_preroll, (const uint8_t *)clean_pcm_320);

    const nearic_presence_state_t st = g_presence.state;

    if (st == NEARIC_PRESENCE_SLEEP) {
        speak_vad_streak = 0;
        followup_vad_streak = 0;
        if (g_presence.wss_connected &&
            g_presence.activation_mode == NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP &&
            nearic_wake_spotter_process_frame(&g_spotter, clean_pcm_320, vad_speech, NULL)) {
            char turn_id[37];
            generate_uuid_v4(turn_id);
            if (nearic_presence_on_wake_word(&g_presence, turn_id, 500U)) {
                transmit_turn_start_and_preroll_locked();
            }
        }
        xSemaphoreGive(voice_lock);
        return;
    }

    if (st == NEARIC_PRESENCE_FOLLOW_UP) {
        speak_vad_streak = 0;
        const bool spotter_hit = nearic_wake_spotter_process_frame(&g_spotter, clean_pcm_320, vad_speech, NULL);
        if (vad_speech) {
            ++followup_vad_streak;
        } else {
            followup_vad_streak = 0;
        }
        if (g_presence.wss_connected && (spotter_hit || followup_vad_streak >= VOICE_FOLLOWUP_SPEECH_FRAMES)) {
            followup_vad_streak = 0;
            char turn_id[37];
            generate_uuid_v4(turn_id);
            if (nearic_presence_on_followup_speech(&g_presence, turn_id, 500U)) {
                transmit_turn_start_and_preroll_locked();
            }
        }
        xSemaphoreGive(voice_lock);
        return;
    }

    if (st == NEARIC_PRESENCE_LISTEN) {
        speak_vad_streak = 0;
        followup_vad_streak = 0;
        if (nearic_presence_allow_uplink(&g_presence)) {
            const uint16_t slot = g_presence.turn.turn_slot;
            const uint32_t seq = g_presence.turn.tx_seq++;
            xSemaphoreGive(voice_lock);
            ws_send_pcm_frame(0, slot, seq, (const uint8_t *)clean_pcm_320);
            return;
        }
        xSemaphoreGive(voice_lock);
        return;
    }

    if (st == NEARIC_PRESENCE_SPEAK) {
        followup_vad_streak = 0;
        const bool spotter_hit = nearic_wake_spotter_process_frame(&g_spotter, clean_pcm_320, vad_speech, NULL);
        if (vad_speech) {
            ++speak_vad_streak;
        } else {
            speak_vad_streak = 0;
        }
        if (g_presence.wss_connected && (spotter_hit || speak_vad_streak >= VOICE_BARGE_IN_SPEECH_FRAMES)) {
            speak_vad_streak = 0;
            uint32_t flushed_stream = 0;
            const uint32_t exact_played_ms = nearic_audio_player_flush_barge_in(&flushed_stream);
            active_player_token = 0;
            downlink_eof_seen = false;
            char turn_id[37];
            generate_uuid_v4(turn_id);
            if (nearic_presence_on_barge_in(&g_presence, turn_id, exact_played_ms, 500U)) {
                transmit_turn_start_and_preroll_locked();
            }
        }
        xSemaphoreGive(voice_lock);
        return;
    }

    xSemaphoreGive(voice_lock);
}

static void handle_server_json_locked(const char *json_text)
{
    nearic_voice_server_event_t ev;
    if (!nearic_voice_wire_parse_server_event(json_text, &ev)) {
        return;
    }
    const uint64_t now_ms = now_monotonic_ms();

    if (ev.has_follow_up_window) {
        nearic_presence_set_follow_up_window(&g_presence, ev.follow_up_window_ms);
    }
    if (ev.has_wait_cue_delay) {
        nearic_presence_set_wait_cue_delay(&g_presence, ev.wait_cue_delay_ms);
    }
    if (ev.has_activation_mode) {
        (void)nearic_presence_set_activation_mode(&g_presence, ev.activation_mode);
    }
    if (ev.desired_wake.present &&
        !nearic_wake_word_store_matches(&g_store, ev.desired_wake.word_id, ev.desired_wake.sha256)) {
        pending_wake_download = ev.desired_wake;
    }

    switch (ev.kind) {
    case NEARIC_VOICE_SERVER_TURN_EOU:
        (void)nearic_presence_on_eou(&g_presence,
                                     ev.has_wait_cue_delay ? ev.wait_cue_delay_ms : g_presence.wait_cue_delay_ms,
                                     now_ms);
        break;

    case NEARIC_VOICE_SERVER_TURN_WAIT_CUE:
        if (g_presence.state == NEARIC_PRESENCE_WORK && !g_presence.wait_cue_playing) {
            g_presence.wait_cue_armed = false;
            g_presence.wait_cue_playing = true;
            size_t clip_len = 0;
            uint8_t *pcm = nearic_waiting_clip_render_pcm(ev.clip_id, &clip_len);
            if (pcm != NULL && clip_len > 0) {
                nearic_audio_player_play_pcm(pcm, clip_len);
            } else {
                free(pcm);
            }
        }
        break;

    case NEARIC_VOICE_SERVER_TURN_CANCELLED:
        nearic_presence_on_turn_cancelled(&g_presence);
        break;

    case NEARIC_VOICE_SERVER_TURN_DOCUMENT_WORK:
        /* 6-page document mode: keep calm laptop WORK pose after intro until final ~180 ms digest arrives. */
        if (g_presence.state == NEARIC_PRESENCE_LISTEN || g_presence.state == NEARIC_PRESENCE_SPEAK) {
            if (active_player_token != 0) {
                nearic_audio_player_stream_end(active_player_token, true);
                active_player_token = 0;
            }
            g_presence.wait_cue_armed = false;
            g_presence.state = NEARIC_PRESENCE_WORK;
            g_presence.ota_locked = true;
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_START:
        if (ev.playback_stream_id != 0) {
            bool stop_wait = false;
            (void)nearic_presence_on_playback_audio_start(&g_presence, ev.playback_stream_id, &stop_wait);
            active_downlink_stream_id = ev.playback_stream_id;
            downlink_eof_seen = false;
            active_player_token = nearic_audio_player_voice_stream_begin(ev.playback_stream_id);
            last_progress_sent_ms = now_ms;
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_END:
        if (active_player_token != 0 &&
            (ev.playback_stream_id == 0 || ev.playback_stream_id == active_downlink_stream_id)) {
            downlink_eof_seen = true;
            nearic_audio_player_stream_end(active_player_token, true);
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_DUCK:
        if (nearic_presence_on_duck(&g_presence, ev.playback_stream_id, ev.gain_permille, ev.hold_ms, now_ms)) {
            nearic_audio_player_set_duck_gain(g_presence.duck_gain_permille);
        }
        break;

    case NEARIC_VOICE_SERVER_PLAYBACK_STOP:
        if (ev.playback_stream_id == 0 || ev.playback_stream_id == g_presence.turn.playback_stream_id) {
            uint32_t stream_id = 0;
            const uint32_t played = nearic_audio_player_flush_barge_in(&stream_id);
            active_player_token = 0;
            downlink_eof_seen = false;
            if (g_presence.turn.playback_stream_id != 0) {
                ws_send_json_owned(nearic_voice_wire_encode_playback_progress(
                    g_presence.turn.playback_stream_id, played, false));
            }
        }
        break;

    default:
        break;
    }
}

static void handle_server_binary_locked(const uint8_t *raw, size_t raw_len)
{
    nearic_voice_wire_frame_t frame;
    if (!nearic_voice_wire_decode_frame(raw, raw_len, &frame)) {
        return;
    }
    if ((frame.direction_flags & NEARIC_VOICE_FLAG_DOWNLINK) == 0) {
        return;
    }

    if (g_presence.state == NEARIC_PRESENCE_WORK && frame.turn_slot != 0) {
        bool stop_wait = false;
        (void)nearic_presence_on_playback_audio_start(&g_presence, frame.turn_slot, &stop_wait);
        active_downlink_stream_id = frame.turn_slot;
        downlink_eof_seen = false;
        active_player_token = nearic_audio_player_voice_stream_begin(frame.turn_slot);
        last_progress_sent_ms = now_monotonic_ms();
    }

    if (!nearic_presence_accept_downlink_frame(&g_presence, frame.turn_slot)) {
        return;
    }
    if (active_player_token == 0) {
        active_player_token = nearic_audio_player_voice_stream_begin(g_presence.turn.playback_stream_id);
    }
    if (frame.payload != NULL && frame.payload_len > 0) {
        (void)nearic_audio_player_stream_write(active_player_token, frame.payload, frame.payload_len);
    }
    if ((frame.direction_flags & NEARIC_VOICE_FLAG_EOF) != 0) {
        downlink_eof_seen = true;
        nearic_audio_player_stream_end(active_player_token, true);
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

    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        ws_backoff_ms = VOICE_RECONNECT_MIN_MS;
        if (ws_client != NULL) {
            (void)esp_websocket_client_set_reconnect_timeout(ws_client, ws_backoff_ms);
        }
        nearic_presence_set_wss_connected(&g_presence, true);
        nearic_wake_word_model_t active_wake;
        nearic_wake_word_store_get_active(&g_store, &active_wake);
        char *hello = nearic_voice_wire_encode_hello(
            &active_wake, g_presence.activation_mode, nearic_audio_volume_level());
        xSemaphoreGive(voice_lock);
        ws_send_json_owned(hello);
        return;
    }

    if (event_id == WEBSOCKET_EVENT_DISCONNECTED || event_id == WEBSOCKET_EVENT_CLOSED ||
        event_id == WEBSOCKET_EVENT_ERROR) {
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        nearic_presence_set_wss_connected(&g_presence, false);
        active_player_token = 0;
        downlink_eof_seen = false;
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
        xSemaphoreGive(voice_lock);
        nearic_audio_player_stop();
        return;
    }

    if (event_id == WEBSOCKET_EVENT_DATA && data != NULL && data->data_ptr != NULL && data->data_len > 0) {
        if (data->op_code == 0x02) {
            if (data->payload_offset == 0 && data->data_len == data->payload_len) {
                xSemaphoreTake(voice_lock, portMAX_DELAY);
                handle_server_binary_locked((const uint8_t *)data->data_ptr, (size_t)data->data_len);
                xSemaphoreGive(voice_lock);
            }
        } else if (data->op_code == 0x01) {
            if (data->payload_len > 0 && (size_t)data->payload_len < sizeof(text_reassembly)) {
                if (data->payload_offset + data->data_len <= data->payload_len) {
                    memcpy(text_reassembly + data->payload_offset, data->data_ptr, (size_t)data->data_len);
                }
                if (data->payload_offset + data->data_len == data->payload_len) {
                    text_reassembly[data->payload_len] = '\0';
                    xSemaphoreTake(voice_lock, portMAX_DELAY);
                    handle_server_json_locked(text_reassembly);
                    xSemaphoreGive(voice_lock);
                }
            }
        }
    }
}

static void perform_wake_download_if_pending(void)
{
    nearic_voice_desired_wake_t job = {0};
    nearic_update_endpoint_t ep = {0};
    char host_copy[sizeof(ws_host)] = {0};
    char token_copy[sizeof(ws_token)] = {0};

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    if (pending_wake_download.present && ws_should_connect && ws_token[0] != '\0' && ws_host[0] != '\0') {
        job = pending_wake_download;
        memset(&pending_wake_download, 0, sizeof(pending_wake_download));
        strcpy(host_copy, ws_host);
        strcpy(token_copy, ws_token);
        ep.host = host_copy;
        ep.port = ws_port;
        ep.ca_pem = ws_ca_pem;
        ep.access_token = token_copy;
        ep.timeout_ms = 8000;
    }
    xSemaphoreGive(voice_lock);

    if (!job.present) {
        return;
    }

    uint8_t *weights = NULL;
    size_t weights_len = 0;
    int http_status = 0;
    esp_err_t dl_err = nearic_https_get_binary(
        &ep, job.download_path, NEARIC_WAKE_MAX_WEIGHTS_BYTES, &weights, &weights_len, &http_status);
    if (dl_err != ESP_OK || http_status != 200 || weights == NULL || weights_len != job.size_bytes) {
        ESP_LOGW(tag, "Wake-word download %s failed (err=0x%x http=%d len=%u)",
                 job.word_id, (unsigned)dl_err, http_status, (unsigned)weights_len);
        free(weights);
        return;
    }

    char *activated_json = NULL;
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool defer = (g_presence.state != NEARIC_PRESENCE_SLEEP &&
                        g_presence.state != NEARIC_PRESENCE_OFFLINE);
    bool activated_now = false;
    esp_err_t apply_err = nearic_wake_word_store_stage_and_apply(
        &g_store,
        job.word_id,
        job.display_name,
        job.version,
        job.sha256,
        job.threshold_scaled,
        weights,
        weights_len,
        defer,
        &activated_now);
    if (apply_err == ESP_OK && activated_now) {
        (void)nearic_wake_spotter_reload(&g_spotter);
        nearic_wake_word_model_t active_wake;
        nearic_wake_word_store_get_active(&g_store, &active_wake);
        activated_json = nearic_voice_wire_encode_wake_word_activated(&active_wake);
    }
    xSemaphoreGive(voice_lock);
    free(weights);

    ws_send_json_owned(activated_json);
}

static void manage_ws_lifecycle(void)
{
    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool want = ws_should_connect && ws_host[0] != '\0' && ws_token[0] != '\0';
    const bool recreate = ws_recreate_needed;
    ws_recreate_needed = false;
    xSemaphoreGive(voice_lock);

    if ((!want || recreate) && ws_client != NULL) {
        esp_websocket_client_handle_t old = ws_client;
        ws_client = NULL;
        (void)esp_websocket_client_stop(old);
        (void)esp_websocket_client_destroy(old);
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        nearic_presence_set_wss_connected(&g_presence, false);
        xSemaphoreGive(voice_lock);
    }

    if (want && ws_client == NULL) {
        xSemaphoreTake(voice_lock, portMAX_DELAY);
        snprintf(ws_auth_header, sizeof(ws_auth_header), "Authorization: Bearer %s\r\n", ws_token);
        esp_websocket_client_config_t cfg = {
            .host = ws_host,
            .port = ws_port,
            .path = VOICE_WS_PATH,
            .transport = WEBSOCKET_TRANSPORT_OVER_SSL,
            .cert_pem = ws_ca_pem,
            .headers = ws_auth_header,
            .buffer_size = 2048,
            .task_stack = 8192,
            .task_prio = tskIDLE_PRIORITY + 4,
            .ping_interval_sec = VOICE_PING_INTERVAL_SEC,
            .pingpong_timeout_sec = VOICE_PONG_TIMEOUT_SEC,
            .reconnect_timeout_ms = VOICE_RECONNECT_MIN_MS,
            .enable_close_reconnect = true,
        };
        ws_client = esp_websocket_client_init(&cfg);
        xSemaphoreGive(voice_lock);

        if (ws_client != NULL) {
            (void)esp_websocket_register_events(ws_client, WEBSOCKET_EVENT_ANY, on_ws_event, NULL);
            (void)esp_websocket_client_start(ws_client);
        }
    }
}

static void voice_control_worker(void *arg)
{
    (void)arg;
    while (true) {
        manage_ws_lifecycle();
        perform_wake_download_if_pending();

        char *outbound_json = NULL;
        uint8_t *wait_clip_pcm = NULL;
        size_t wait_clip_len = 0;

        xSemaphoreTake(voice_lock, portMAX_DELAY);
        const uint64_t now_ms = now_monotonic_ms();
        nearic_presence_tick_actions_t act = {0};
        nearic_presence_tick(&g_presence, now_ms, &act);

        if (act.trigger_wait_cue) {
            wait_clip_pcm = nearic_waiting_clip_render_pcm("hmm_soft_01", &wait_clip_len);
        }
        if (act.restore_duck_gain) {
            nearic_audio_player_set_duck_gain(NEARIC_VOICE_DUCK_GAIN_FULL);
        }

        if (g_presence.state == NEARIC_PRESENCE_SPEAK && g_presence.turn.playback_stream_id != 0) {
            uint32_t tracked_id = 0;
            const uint32_t played_ms = nearic_audio_player_get_played_ms(&tracked_id);
            if (tracked_id == g_presence.turn.playback_stream_id) {
                nearic_presence_update_played_ms(&g_presence, played_ms);
            }
            if (downlink_eof_seen && !nearic_audio_player_is_playing()) {
                const uint32_t finished_id = g_presence.turn.playback_stream_id;
                const uint32_t final_ms = g_presence.turn.played_ms;
                downlink_eof_seen = false;
                active_player_token = 0;
                (void)nearic_presence_on_playback_finished(&g_presence, finished_id, final_ms, now_ms);
                outbound_json = nearic_voice_wire_encode_playback_progress(finished_id, final_ms, true);
            } else if (now_ms >= last_progress_sent_ms + VOICE_PROGRESS_REPORT_MS) {
                last_progress_sent_ms = now_ms;
                outbound_json = nearic_voice_wire_encode_playback_progress(
                    g_presence.turn.playback_stream_id, g_presence.turn.played_ms, false);
            }
        }

        if ((g_presence.state == NEARIC_PRESENCE_SLEEP || g_presence.state == NEARIC_PRESENCE_OFFLINE) &&
            outbound_json == NULL && nearic_wake_word_store_commit_staged(&g_store)) {
            (void)nearic_wake_spotter_reload(&g_spotter);
            nearic_wake_word_model_t active_wake;
            nearic_wake_word_store_get_active(&g_store, &active_wake);
            outbound_json = nearic_voice_wire_encode_wake_word_activated(&active_wake);
        }
        xSemaphoreGive(voice_lock);

        if (wait_clip_pcm != NULL && wait_clip_len > 0) {
            nearic_audio_player_play_pcm(wait_clip_pcm, wait_clip_len);
        } else {
            free(wait_clip_pcm);
        }
        ws_send_json_owned(outbound_json);

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t nearic_voice_stream_client_init(void)
{
    if (atomic_load(&voice_available)) {
        return ESP_OK;
    }
    voice_lock = xSemaphoreCreateMutex();
    if (voice_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    g_preroll_storage = heap_caps_malloc(NEARIC_VOICE_PREROLL_STORAGE_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    g_preroll_drain_buf = heap_caps_malloc(
        NEARIC_VOICE_PREROLL_MIN_FRAMES * NEARIC_VOICE_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (g_preroll_storage == NULL || g_preroll_drain_buf == NULL) {
        return ESP_ERR_NO_MEM;
    }
    nearic_voice_preroll_init(&g_preroll, g_preroll_storage, NEARIC_VOICE_PREROLL_CAPACITY_FRAMES);
    nearic_presence_init(&g_presence);

    esp_err_t err = nearic_wake_word_store_init(&g_store, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(tag, "Wake-word store init failed: %s", esp_err_to_name(err));
        return err;
    }
    err = nearic_wake_spotter_init(&g_spotter, &g_store);
    if (err != ESP_OK) {
        ESP_LOGW(tag, "Wake-word spotter init failed: %s", esp_err_to_name(err));
        return err;
    }
    err = nearic_audio_duplex_start(on_duplex_frame, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(tag, "Full-duplex AFE unavailable: %s", esp_err_to_name(err));
        return err;
    }
    if (xTaskCreatePinnedToCore(voice_control_worker, "nearic_voice_ctl", 8192,
                                NULL, tskIDLE_PRIORITY + 4, &control_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    atomic_store(&voice_available, true);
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
        ws_should_connect = false;
        xSemaphoreGive(voice_lock);
        return;
    }
    const bool changed = (strcmp(ws_host, endpoint->host) != 0) ||
                         (ws_port != endpoint->port) ||
                         (strcmp(ws_token, endpoint->access_token) != 0);
    if (changed) {
        strncpy(ws_host, endpoint->host, sizeof(ws_host) - 1U);
        ws_host[sizeof(ws_host) - 1U] = '\0';
        ws_port = endpoint->port > 0 ? endpoint->port : 443U;
        strncpy(ws_token, endpoint->access_token, sizeof(ws_token) - 1U);
        ws_token[sizeof(ws_token) - 1U] = '\0';
        if (endpoint->ca_pem != NULL && ws_ca_pem == NULL) {
            ws_ca_pem = strdup(endpoint->ca_pem);
        }
        ws_recreate_needed = true;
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
    memset(ws_token, 0, sizeof(ws_token));
    ws_recreate_needed = true;
    nearic_presence_set_wss_connected(&g_presence, false);
    xSemaphoreGive(voice_lock);
}

bool nearic_voice_stream_client_get_active_wake(nearic_wake_word_model_t *out_model)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL || out_model == NULL) {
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
    if (out_state != NULL) *out_state = g_presence.state;
    if (out_hero_mode != NULL) *out_hero_mode = nearic_presence_to_hero_mode(&g_presence);
    if (out_wss_connected != NULL) *out_wss_connected = g_presence.wss_connected;
    xSemaphoreGive(voice_lock);
    if (out_mic_levels != NULL) {
        nearic_audio_duplex_get_mic_levels(out_mic_levels);
    }
    return true;
}

bool nearic_voice_stream_client_tap_to_talk(void)
{
    if (!atomic_load(&voice_available) || voice_lock == NULL) {
        return false;
    }
    char turn_id[37];
    generate_uuid_v4(turn_id);
    bool started = false, ended = false, stopped = false;
    char *outbound_json = NULL;

    xSemaphoreTake(voice_lock, portMAX_DELAY);
    const bool connected = g_presence.wss_connected;
    if (connected) {
        nearic_presence_on_tap(&g_presence, turn_id, nearic_voice_preroll_available_ms(&g_preroll),
                               now_monotonic_ms(), &started, &ended, &stopped);
        if (started) {
            transmit_turn_start_and_preroll_locked();
        } else if (ended) {
            outbound_json = nearic_voice_wire_encode_turn_audio_end(g_presence.turn.turn_id);
        } else if (stopped) {
            outbound_json = nearic_voice_wire_encode_turn_cancel(g_presence.turn.turn_id);
        }
    }
    xSemaphoreGive(voice_lock);

    if (stopped) {
        nearic_audio_player_stop();
    }
    ws_send_json_owned(outbound_json);
    return connected && (started || ended || stopped);
}

bool nearic_voice_core_available(void)
{
    return atomic_load(&voice_available);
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
