#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hero_pack.h"
#include "conversations.h"
#include "wake_word_store.h"

#define NEARIC_VOICE_WIRE_HEADER_BYTES 8U
#define NEARIC_VOICE_WIRE_PCM_FRAME_BYTES 640U
#define NEARIC_VOICE_WIRE_PACKET_BYTES \
    (NEARIC_VOICE_WIRE_HEADER_BYTES + NEARIC_VOICE_WIRE_PCM_FRAME_BYTES)

#define NEARIC_VOICE_FLAG_DOWNLINK 0x01U
#define NEARIC_VOICE_FLAG_PREROLL  0x02U
#define NEARIC_VOICE_FLAG_EOF      0x04U

#define NEARIC_VOICE_CODEC_PCM_S16LE_16K 0x01U
#define NEARIC_VOICE_CODEC_OPUS_16K      0x02U

typedef enum {
    NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP = 0,
    NEARIC_VOICE_MODE_TAP_TO_TALK = 1,
    NEARIC_VOICE_MODE_LIVE_CALL = 2, /* Reserved for Iteration 2 */
} nearic_voice_activation_mode_t;

typedef enum {
    NEARIC_VOICE_TRIGGER_WAKE_WORD = 0,
    NEARIC_VOICE_TRIGGER_FOLLOW_UP = 1,
    NEARIC_VOICE_TRIGGER_TAP_TO_TALK = 2,
    NEARIC_VOICE_TRIGGER_BARGE_IN = 3,
} nearic_voice_trigger_t;

typedef enum {
    NEARIC_VOICE_DIAG_BOOT,
    NEARIC_VOICE_DIAG_TURN_END,
    NEARIC_VOICE_DIAG_BARGE_IN,
    NEARIC_VOICE_DIAG_SPOTTER_ATTEMPT,
} nearic_voice_diag_event_t;

typedef struct {
    nearic_voice_diag_event_t event;
    const char *fw, *afe_format;
    uint32_t tick_hz, afe_channels, free_int;
    uint32_t min_free_int;
    int32_t reset_reason;
    bool feed_alive, fetch_alive;
    bool hw_muted;
    uint32_t mic_recoveries, ws_connects;
    char turn_id[37];
    nearic_voice_trigger_t trigger;
    uint32_t raw_rms[4], clean_rms, clean_peak;
    uint32_t vad_frames, rx_frames, rx_errors;
    uint32_t tx_sent, tx_dropped, tx_errors, downlink_frames;
    uint32_t ring_underruns, inserted_silence_ms, dac_write_errors;
    uint32_t stream_id, played_ms, vad_streak;
    bool spotter_hit;
    uint32_t peak_score, second_score, threshold_scaled;
    uint32_t speech_ms, eval_frames, sust_peak_q2;
    bool speaker_active;
    const char *afe_mode;
    uint32_t capture_ms, captured_frames, processed_frames, spotter_drops;
    uint32_t profile_frames, queue_avg_us, queue_max_us, feature_avg_us, norm_avg_us;
    uint32_t infer_avg_us, infer_calls, mic_read_avg_us, afe_prepare_avg_us;
    uint32_t afe_feed_avg_us, afe_feed_calls, afe_fetch_avg_us, afe_fetch_calls;
    const char *afe_type;       /* Boot: "FD" full-duplex AEC with residual echo suppression, or "SR". */
    uint32_t sb_max_pct;        /* Turn end: highest near-end/speaker level ratio (percent) seen while speaking. */
    uint32_t sb_voice_frames;   /* Turn end: 20 ms frames with voice energy over own playback. */
} nearic_voice_diag_t;

typedef struct {
    uint8_t direction_flags;
    uint8_t codec_id;
    uint16_t turn_slot;
    uint32_t seq;
    const uint8_t *payload;
    size_t payload_len;
} nearic_voice_wire_frame_t;

typedef struct {
    bool present;
    char word_id[32];
    char display_name[64];
    char version[24];
    uint8_t sha256[NEARIC_WAKE_SHA256_BYTES];
    uint32_t size_bytes;
    char download_path[128];
    uint8_t threshold_scaled;
} nearic_voice_desired_wake_t;

typedef enum {
    NEARIC_VOICE_SERVER_UNKNOWN = 0,
    NEARIC_VOICE_SERVER_READY,
    NEARIC_VOICE_SERVER_WAKE_ASSIGN,
    NEARIC_VOICE_SERVER_HERO_ASSIGN,
    NEARIC_VOICE_SERVER_TURN_EOU,
    NEARIC_VOICE_SERVER_TURN_WAIT_CUE,
    NEARIC_VOICE_SERVER_TURN_DOCUMENT_WORK,
    NEARIC_VOICE_SERVER_TURN_CANCELLED,
    NEARIC_VOICE_SERVER_PLAYBACK_START,
    NEARIC_VOICE_SERVER_PLAYBACK_END,
    NEARIC_VOICE_SERVER_PLAYBACK_DUCK,
    NEARIC_VOICE_SERVER_PLAYBACK_STOP,
    NEARIC_VOICE_SERVER_SPOTTER_DIAG,
    NEARIC_VOICE_SERVER_ERROR,
    NEARIC_VOICE_SERVER_TURN_HEARD,
} nearic_voice_server_event_kind_t;

typedef struct {
    nearic_voice_server_event_kind_t kind;
    char turn_id[37];
    uint32_t playback_stream_id;
    uint16_t follow_up_window_ms;
    bool has_follow_up_window;
    uint16_t wait_cue_delay_ms;
    bool has_wait_cue_delay;
    bool server_wait_cue;
    nearic_voice_activation_mode_t activation_mode;
    bool has_activation_mode;
    bool conversations;
    uint16_t gain_permille;
    uint16_t hold_ms;
    bool is_final_playback;
    bool has_final_playback;
    bool is_cue_playback; /* Short system cue (wait reaction) rather than agent speech. */
    char clip_id[24];
    char reason[48];
    nearic_voice_desired_wake_t desired_wake;
    nearic_hero_desired_t desired_hero;
    bool has_spotter_diag;
    bool spotter_diag_enabled;
    uint16_t spotter_diag_ttl_sec;
} nearic_voice_server_event_t;

const char *nearic_voice_activation_mode_str(nearic_voice_activation_mode_t mode);
bool nearic_voice_parse_activation_mode(const char *str, nearic_voice_activation_mode_t *out_mode);
const char *nearic_voice_trigger_str(nearic_voice_trigger_t trigger);

/* Encode 8-byte <BBHI little-endian header + 20 ms payload (up to 648 bytes). */
size_t nearic_voice_wire_encode_frame(uint8_t direction_flags,
                                      uint8_t codec_id,
                                      uint16_t turn_slot,
                                      uint32_t seq,
                                      const uint8_t *payload,
                                      size_t payload_len,
                                      uint8_t *out_buf,
                                      size_t out_cap);

/* Decode 8-byte <BBHI little-endian header + payload view. */
bool nearic_voice_wire_decode_frame(const uint8_t *raw,
                                    size_t raw_len,
                                    nearic_voice_wire_frame_t *out_frame);

/* Outbound JSON control messages (returned strings are allocated via cJSON and freed with cJSON_free/free). */
char *nearic_voice_wire_encode_hello(const nearic_wake_word_model_t *active_wake,
                                     nearic_voice_activation_mode_t mode,
                                     uint8_t volume_percent);

char *nearic_voice_wire_encode_hello_ex(const nearic_wake_word_model_t *active_wake,
                                        bool spotter_available,
                                        nearic_voice_activation_mode_t mode,
                                        uint8_t volume_percent);

char *nearic_voice_wire_encode_hello_full(const nearic_wake_word_model_t *active_wake,
                                          bool spotter_available,
                                          bool hero_available,
                                          const nearic_hero_active_report_t *active_hero,
                                          nearic_voice_activation_mode_t mode,
                                          uint8_t volume_percent);

char *nearic_voice_wire_encode_turn_start(const char *turn_id,
                                          uint16_t turn_slot,
                                          nearic_voice_trigger_t trigger,
                                          uint16_t preroll_ms,
                                          const char *wake_word_id,
                                          uint32_t interrupted_stream_id,
                                          uint32_t interrupted_played_ms);

/* Non-NULL recipient pins a normal turn. A non-NULL target is always an addressed answer. */
char *nearic_voice_wire_encode_addressed_turn(const char *turn_id, uint16_t turn_slot,
                                              nearic_voice_trigger_t trigger, uint16_t preroll_ms,
                                              const char *wake_word_id, uint32_t interrupted_stream_id,
                                              uint32_t interrupted_played_ms,
                                              const nearic_recipient_t *recipient,
                                              const nearic_answer_target_t *target);

char *nearic_voice_wire_encode_diag(const nearic_voice_diag_t *diag);
char *nearic_voice_wire_encode_turn_audio_end(const char *turn_id);
char *nearic_voice_wire_encode_turn_cancel(const char *turn_id);

char *nearic_voice_wire_encode_playback_progress(uint32_t playback_stream_id,
                                                 uint32_t played_ms,
                                                 bool finished);

char *nearic_voice_wire_encode_wake_word_activated(const nearic_wake_word_model_t *active_wake);
char *nearic_voice_wire_encode_hero_status(const nearic_hero_active_report_t *report);

/* Parse inbound Service -> BOX JSON control event. */
bool nearic_voice_wire_parse_server_event(const char *json_text,
                                          nearic_voice_server_event_t *out_event);
