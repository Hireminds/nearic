#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "conversations.h"
#include "device_https.h"
#include "esp_err.h"
#include "hero_pack.h"
#include "voice_presence.h"
#include "wake_word_store.h"

/* Initialize local wake-word store, TFLite Micro spotter, 500 ms PSRAM pre-roll, ESP-AFE duplex, and WSS workers. */
esp_err_t nearic_voice_stream_client_init(void);

/* Update authenticated Nearic Service endpoint & registration readiness from service_runtime.c. */
void nearic_voice_stream_client_configure(const nearic_update_endpoint_t *endpoint, bool registered_online);

/* Drop active WSS link immediately when device grant is revoked or Wi-Fi goes offline. */
void nearic_voice_stream_client_disconnect(void);

/* Snapshot active WakeWordModel for /device/v1/sync and UI display. */
bool nearic_voice_stream_client_get_active_wake(nearic_wake_word_model_t *out_model);

/* Snapshot live presence state, WSS reachability, and 9-bar VoiceBar levels for demo_ui / hero_player. */
bool nearic_voice_stream_client_get_ui_state(nearic_presence_state_t *out_state,
                                             nearic_demo_mode_t *out_hero_mode,
                                             bool *out_wss_connected,
                                             uint8_t out_mic_levels[9]);

/* Trigger Tap-to-Talk start / EOU / playback stop from the 3D hero screen. */
bool nearic_voice_stream_client_tap_to_talk(void);

/* Explicitly cancel any active LISTEN / WORK / SPEAK / FOLLOW_UP voice turn (VoiceBar stop button). */
bool nearic_voice_stream_client_cancel_turn(void);

/* Push a hero.status update over the active voice WSS session when connected. */
void nearic_voice_stream_client_notify_hero_status(const nearic_hero_active_report_t *report);

/* Notifications are drained on the LVGL thread. Never retain an address across epochs. */
void nearic_voice_conversation_poll(nearic_conversation_update_t *out);
bool nearic_voice_conversation_send(uint32_t epoch, const nearic_conversation_request_t *request,
                                    char request_id[37]);
bool nearic_voice_conversation_dictate(uint32_t epoch, const nearic_answer_target_t *target);
bool nearic_voice_conversation_finish(bool cancel);
