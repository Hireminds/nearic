#include "voice_stream_wire.h"

#include <string.h>

#include "cJSON.h"

const char *nearic_voice_activation_mode_str(nearic_voice_activation_mode_t mode)
{
    switch (mode) {
    case NEARIC_VOICE_MODE_TAP_TO_TALK:
        return "tap_to_talk";
    case NEARIC_VOICE_MODE_LIVE_CALL:
        return "live_call";
    case NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP:
    default:
        return "spotter_followup";
    }
}

bool nearic_voice_parse_activation_mode(const char *str, nearic_voice_activation_mode_t *out_mode)
{
    if (str == NULL || out_mode == NULL) {
        return false;
    }
    if (strcmp(str, "spotter_followup") == 0) {
        *out_mode = NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP;
        return true;
    }
    if (strcmp(str, "tap_to_talk") == 0) {
        *out_mode = NEARIC_VOICE_MODE_TAP_TO_TALK;
        return true;
    }
    if (strcmp(str, "live_call") == 0) {
        *out_mode = NEARIC_VOICE_MODE_LIVE_CALL;
        return true;
    }
    return false;
}

const char *nearic_voice_trigger_str(nearic_voice_trigger_t trigger)
{
    switch (trigger) {
    case NEARIC_VOICE_TRIGGER_FOLLOW_UP:
        return "follow_up";
    case NEARIC_VOICE_TRIGGER_TAP_TO_TALK:
        return "tap_to_talk";
    case NEARIC_VOICE_TRIGGER_BARGE_IN:
        return "barge_in";
    case NEARIC_VOICE_TRIGGER_WAKE_WORD:
    default:
        return "wake_word";
    }
}

size_t nearic_voice_wire_encode_frame(uint8_t direction_flags,
                                      uint8_t codec_id,
                                      uint16_t turn_slot,
                                      uint32_t seq,
                                      const uint8_t *payload,
                                      size_t payload_len,
                                      uint8_t *out_buf,
                                      size_t out_cap)
{
    if (out_buf == NULL || out_cap < NEARIC_VOICE_WIRE_HEADER_BYTES + payload_len ||
        (payload_len > 0 && payload == NULL)) {
        return 0;
    }
    out_buf[0] = direction_flags;
    out_buf[1] = codec_id;
    out_buf[2] = (uint8_t)(turn_slot & 0xFFU);
    out_buf[3] = (uint8_t)((turn_slot >> 8) & 0xFFU);
    out_buf[4] = (uint8_t)(seq & 0xFFU);
    out_buf[5] = (uint8_t)((seq >> 8) & 0xFFU);
    out_buf[6] = (uint8_t)((seq >> 16) & 0xFFU);
    out_buf[7] = (uint8_t)((seq >> 24) & 0xFFU);
    if (payload_len > 0) {
        memcpy(out_buf + NEARIC_VOICE_WIRE_HEADER_BYTES, payload, payload_len);
    }
    return NEARIC_VOICE_WIRE_HEADER_BYTES + payload_len;
}

bool nearic_voice_wire_decode_frame(const uint8_t *raw,
                                    size_t raw_len,
                                    nearic_voice_wire_frame_t *out_frame)
{
    if (raw == NULL || out_frame == NULL || raw_len < NEARIC_VOICE_WIRE_HEADER_BYTES) {
        return false;
    }
    const uint8_t codec_id = raw[1];
    const size_t payload_len = raw_len - NEARIC_VOICE_WIRE_HEADER_BYTES;
    if (codec_id != NEARIC_VOICE_CODEC_PCM_S16LE_16K && codec_id != NEARIC_VOICE_CODEC_OPUS_16K) {
        return false;
    }
    if (codec_id == NEARIC_VOICE_CODEC_PCM_S16LE_16K &&
        payload_len != 0 && payload_len != NEARIC_VOICE_WIRE_PCM_FRAME_BYTES) {
        return false;
    }
    out_frame->direction_flags = raw[0];
    out_frame->codec_id = codec_id;
    out_frame->turn_slot = (uint16_t)raw[2] | ((uint16_t)raw[3] << 8);
    out_frame->seq = (uint32_t)raw[4] |
                     ((uint32_t)raw[5] << 8) |
                     ((uint32_t)raw[6] << 16) |
                     ((uint32_t)raw[7] << 24);
    out_frame->payload = payload_len > 0 ? (raw + NEARIC_VOICE_WIRE_HEADER_BYTES) : NULL;
    out_frame->payload_len = payload_len;
    return true;
}

static bool add_hero_report_fields(cJSON *obj, const nearic_hero_active_report_t *report)
{
    if (obj == NULL || report == NULL || !nearic_hero_valid_id(report->hero_id) ||
        !nearic_hero_valid_version(report->version)) {
        return false;
    }
    char sha_hex[65];
    nearic_hero_encode_sha256_hex(report->sha256, sha_hex);
    const bool err_ok = (report->error_code[0] != '\0' && nearic_hero_valid_error_code(report->error_code))
        ? (cJSON_AddStringToObject(obj, "errorCode", report->error_code) != NULL)
        : (cJSON_AddNullToObject(obj, "errorCode") != NULL);
    return cJSON_AddStringToObject(obj, "heroId", report->hero_id) != NULL &&
           cJSON_AddStringToObject(obj, "version", report->version) != NULL &&
           cJSON_AddStringToObject(obj, "sha256", sha_hex) != NULL &&
           cJSON_AddStringToObject(obj, "status", nearic_hero_sync_status_str(report->sync_status)) != NULL &&
           err_ok;
}

char *nearic_voice_wire_encode_hello_full(const nearic_wake_word_model_t *active_wake,
                                          bool spotter_available,
                                          bool hero_available,
                                          const nearic_hero_active_report_t *active_hero,
                                          nearic_voice_activation_mode_t mode,
                                          uint8_t volume_percent)
{
    if (spotter_available && active_wake == NULL) {
        return NULL;
    }
    const char *caps[8];
    int cap_count = 0;
    caps[cap_count++] = "voice_duplex_v1";
    caps[cap_count++] = "afe_aec_2mic_es7210";
    if (spotter_available) {
        caps[cap_count++] = "wake_word_hotswap_tflite_v1";
    }
    caps[cap_count++] = "barge_in_80ms";
    caps[cap_count++] = "local_wait_cues_v1";
    caps[cap_count++] = "server_wait_cue_v1";
    caps[cap_count++] = "conversations_v1";
    if (hero_available) {
        caps[cap_count++] = "hero_pack_v1";
    }
    static const char *const codecs[] = {"pcm_s16le_16k"};

    cJSON *root = cJSON_CreateObject();
    cJSON *caps_arr = cJSON_CreateStringArray(caps, cap_count);
    cJSON *codecs_arr = cJSON_CreateStringArray(codecs, 1);
    if (root == NULL || caps_arr == NULL || codecs_arr == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(caps_arr);
        cJSON_Delete(codecs_arr);
        return NULL;
    }
    if (cJSON_AddStringToObject(root, "type", "voice.hello") == NULL ||
        cJSON_AddNumberToObject(root, "protocolVersion", 1) == NULL ||
        !cJSON_AddItemToObject(root, "capabilities", caps_arr) ||
        !cJSON_AddItemToObject(root, "codecs", codecs_arr) ||
        cJSON_AddStringToObject(root, "activationMode", nearic_voice_activation_mode_str(mode)) == NULL ||
        cJSON_AddNumberToObject(root, "volumePercent", volume_percent) == NULL) {
        cJSON_Delete(root);
        return NULL;
    }
    if (spotter_available && active_wake != NULL) {
        char sha_hex[65];
        nearic_wake_word_encode_sha256_hex(active_wake->sha256, sha_hex);
        cJSON *wake = cJSON_CreateObject();
        if (wake == NULL ||
            cJSON_AddStringToObject(wake, "wordId", active_wake->word_id) == NULL ||
            cJSON_AddStringToObject(wake, "version", active_wake->version) == NULL ||
            cJSON_AddStringToObject(wake, "sha256", sha_hex) == NULL ||
            !cJSON_AddItemToObject(root, "activeWakeWord", wake)) {
            cJSON_Delete(wake);
            cJSON_Delete(root);
            return NULL;
        }
    } else if (cJSON_AddNullToObject(root, "activeWakeWord") == NULL) {
        cJSON_Delete(root);
        return NULL;
    }
    if (hero_available && active_hero != NULL &&
        nearic_hero_valid_id(active_hero->hero_id) &&
        nearic_hero_valid_version(active_hero->version)) {
        cJSON *hero = cJSON_CreateObject();
        if (hero == NULL || !add_hero_report_fields(hero, active_hero) ||
            !cJSON_AddItemToObject(root, "activeHero", hero)) {
            cJSON_Delete(hero);
            cJSON_Delete(root);
            return NULL;
        }
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *nearic_voice_wire_encode_hello_ex(const nearic_wake_word_model_t *active_wake,
                                        bool spotter_available,
                                        nearic_voice_activation_mode_t mode,
                                        uint8_t volume_percent)
{
    return nearic_voice_wire_encode_hello_full(
        active_wake, spotter_available, true, NULL, mode, volume_percent);
}

char *nearic_voice_wire_encode_hello(const nearic_wake_word_model_t *active_wake,
                                     nearic_voice_activation_mode_t mode,
                                     uint8_t volume_percent)
{
    if (active_wake == NULL) {
        return NULL;
    }
    return nearic_voice_wire_encode_hello_ex(active_wake, true, mode, volume_percent);
}

char *nearic_voice_wire_encode_turn_start(const char *turn_id,
                                          uint16_t turn_slot,
                                          nearic_voice_trigger_t trigger,
                                          uint16_t preroll_ms,
                                          const char *wake_word_id,
                                          uint32_t interrupted_stream_id,
                                          uint32_t interrupted_played_ms)
{
    return nearic_voice_wire_encode_addressed_turn(turn_id, turn_slot, trigger, preroll_ms, wake_word_id,
                                                    interrupted_stream_id, interrupted_played_ms, NULL, NULL);
}

char *nearic_voice_wire_encode_addressed_turn(const char *turn_id, uint16_t turn_slot,
                                              nearic_voice_trigger_t trigger, uint16_t preroll_ms,
                                              const char *wake_word_id, uint32_t interrupted_stream_id,
                                              uint32_t interrupted_played_ms,
                                              const nearic_recipient_t *recipient,
                                              const nearic_answer_target_t *target)
{
    if (turn_id == NULL || turn_id[0] == '\0') {
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    if (!cJSON_AddStringToObject(root, "type", "voice.turn.start") ||
        !cJSON_AddStringToObject(root, "turnId", turn_id) ||
        !cJSON_AddNumberToObject(root, "turnSlot", turn_slot) ||
        !cJSON_AddStringToObject(root, "trigger", nearic_voice_trigger_str(trigger)) ||
        !cJSON_AddNumberToObject(root, "prerollMs", preroll_ms) ||
        (wake_word_id && *wake_word_id && !cJSON_AddStringToObject(root, "wakeWordId", wake_word_id))) {
        cJSON_Delete(root);
        return NULL;
    }
    /* A failed allocation must never downgrade a dictated answer to an ordinary turn. */
    if (target) {
        recipient = &target->recipient;
        if (trigger != NEARIC_VOICE_TRIGGER_TAP_TO_TALK || !recipient->session[0] ||
            !target->question[0] || !target->answer_id[0] ||
            !cJSON_AddStringToObject(root, "questionId", target->question) ||
            !cJSON_AddStringToObject(root, "answerId", target->answer_id)) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    if (recipient) {
        const bool ok = recipient->session[0]
            ? cJSON_AddStringToObject(root, "sessionId", recipient->session) &&
              cJSON_AddNumberToObject(root, "generation", recipient->generation)
            : cJSON_AddNullToObject(root, "sessionId") != NULL;
        if (!ok || (!target && !cJSON_AddNumberToObject(root, "revision", recipient->revision))) {
            cJSON_Delete(root);
            return NULL;
        }
    }
    if (interrupted_stream_id > 0) {
        cJSON *intr = cJSON_CreateObject();
        if (intr == NULL ||
            cJSON_AddNumberToObject(intr, "playbackStreamId", (double)interrupted_stream_id) == NULL ||
            cJSON_AddNumberToObject(intr, "playedMs", (double)interrupted_played_ms) == NULL ||
            !cJSON_AddItemToObject(root, "interrupted", intr)) {
            cJSON_Delete(intr);
            cJSON_Delete(root);
            return NULL;
        }
    } else {
        cJSON_AddNullToObject(root, "interrupted");
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *nearic_voice_wire_encode_diag(const nearic_voice_diag_t *diag)
{
    if (diag == NULL) return NULL;
    const char *event;
    switch (diag->event) {
    case NEARIC_VOICE_DIAG_BOOT: event = "boot"; break;
    case NEARIC_VOICE_DIAG_TURN_END: event = "turn_end"; break;
    case NEARIC_VOICE_DIAG_BARGE_IN: event = "barge_in"; break;
    case NEARIC_VOICE_DIAG_SPOTTER_ATTEMPT: event = "spotter_attempt"; break;
    default: return NULL;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return NULL;
    bool ok = cJSON_AddStringToObject(root, "type", "voice.diag") &&
              cJSON_AddStringToObject(root, "event", event);
    if (diag->event == NEARIC_VOICE_DIAG_BOOT || diag->event == NEARIC_VOICE_DIAG_TURN_END) {
        ok = ok && cJSON_AddBoolToObject(root, "hwMuted", diag->hw_muted) &&
            cJSON_AddNumberToObject(root, "micRecoveries", diag->mic_recoveries);
    }
    if (diag->event == NEARIC_VOICE_DIAG_BOOT) {
        ok = ok && diag->fw && diag->afe_format &&
            cJSON_AddNumberToObject(root, "wsConnects", diag->ws_connects) &&
            cJSON_AddStringToObject(root, "fw", diag->fw) &&
            cJSON_AddNumberToObject(root, "tickHz", diag->tick_hz) &&
            cJSON_AddStringToObject(root, "afeFormat", diag->afe_format) &&
            cJSON_AddNumberToObject(root, "afeChannels", diag->afe_channels) &&
            cJSON_AddNumberToObject(root, "freeInt", diag->free_int) &&
            cJSON_AddNumberToObject(root, "minFreeInt", diag->min_free_int) &&
            cJSON_AddNumberToObject(root, "resetReason", diag->reset_reason) &&
            cJSON_AddBoolToObject(root, "feedAlive", diag->feed_alive) &&
            cJSON_AddBoolToObject(root, "fetchAlive", diag->fetch_alive);
        if (ok && diag->afe_type != NULL) {
            ok = cJSON_AddStringToObject(root, "afeType", diag->afe_type) != NULL;
        }
        if (ok && diag->afe_mode != NULL) {
            ok = cJSON_AddStringToObject(root, "afeMode", diag->afe_mode) != NULL;
        }
    } else if (diag->event == NEARIC_VOICE_DIAG_SPOTTER_ATTEMPT) {
        ok = ok &&
            cJSON_AddBoolToObject(root, "triggered", diag->spotter_hit) &&
            cJSON_AddNumberToObject(root, "peakScore", diag->peak_score) &&
            cJSON_AddNumberToObject(root, "secondScore", diag->second_score) &&
            cJSON_AddNumberToObject(root, "threshold", diag->threshold_scaled) &&
            cJSON_AddNumberToObject(root, "speechMs", diag->speech_ms) &&
            cJSON_AddNumberToObject(root, "evalFrames", diag->eval_frames) &&
            cJSON_AddNumberToObject(root, "sustPeakQ2", diag->sust_peak_q2) &&
            cJSON_AddNumberToObject(root, "cleanRms", diag->clean_rms) &&
            cJSON_AddNumberToObject(root, "cleanPeak", diag->clean_peak) &&
            cJSON_AddBoolToObject(root, "speakerActive", diag->speaker_active);
        if (diag->profile_frames) {
            ok = ok &&
                cJSON_AddNumberToObject(root, "profileFrames", diag->profile_frames) &&
                cJSON_AddNumberToObject(root, "queueAvgUs", diag->queue_avg_us) &&
                cJSON_AddNumberToObject(root, "queueMaxUs", diag->queue_max_us) &&
                cJSON_AddNumberToObject(root, "featureAvgUs", diag->feature_avg_us) &&
                cJSON_AddNumberToObject(root, "normAvgUs", diag->norm_avg_us) &&
                cJSON_AddNumberToObject(root, "inferAvgUs", diag->infer_avg_us) &&
                cJSON_AddNumberToObject(root, "inferCalls", diag->infer_calls) &&
                cJSON_AddNumberToObject(root, "micReadAvgUs", diag->mic_read_avg_us) &&
                cJSON_AddNumberToObject(root, "afePrepareAvgUs", diag->afe_prepare_avg_us) &&
                cJSON_AddNumberToObject(root, "afeFeedAvgUs", diag->afe_feed_avg_us) &&
                cJSON_AddNumberToObject(root, "afeFeedCalls", diag->afe_feed_calls) &&
                cJSON_AddNumberToObject(root, "afeFetchAvgUs", diag->afe_fetch_avg_us) &&
                cJSON_AddNumberToObject(root, "afeFetchCalls", diag->afe_fetch_calls);
        }
    } else {
        ok = ok && diag->turn_id[0] &&
            cJSON_AddStringToObject(root, "turnId", diag->turn_id) &&
            cJSON_AddNumberToObject(root, "rawRms0", diag->raw_rms[0]) &&
            cJSON_AddNumberToObject(root, "rawRms1", diag->raw_rms[1]) &&
            cJSON_AddNumberToObject(root, "rawRms2", diag->raw_rms[2]) &&
            cJSON_AddNumberToObject(root, "rawRms3", diag->raw_rms[3]) &&
            cJSON_AddNumberToObject(root, "cleanRms", diag->clean_rms) &&
            cJSON_AddNumberToObject(root, "cleanPeak", diag->clean_peak) &&
            cJSON_AddNumberToObject(root, "ringUnderruns", diag->ring_underruns);
        if (diag->event == NEARIC_VOICE_DIAG_TURN_END) {
            ok = ok &&
                cJSON_AddStringToObject(root, "trigger", nearic_voice_trigger_str(diag->trigger)) &&
                cJSON_AddNumberToObject(root, "vadFrames", diag->vad_frames) &&
                cJSON_AddNumberToObject(root, "rxFrames", diag->rx_frames) &&
                cJSON_AddNumberToObject(root, "rxErrors", diag->rx_errors) &&
                cJSON_AddNumberToObject(root, "txSent", diag->tx_sent) &&
                cJSON_AddNumberToObject(root, "txDropped", diag->tx_dropped) &&
                cJSON_AddNumberToObject(root, "txErrors", diag->tx_errors) &&
                cJSON_AddNumberToObject(root, "downlinkFrames", diag->downlink_frames) &&
                cJSON_AddNumberToObject(root, "insertedSilenceMs", diag->inserted_silence_ms) &&
                cJSON_AddNumberToObject(root, "dacWriteErrors", diag->dac_write_errors) &&
                cJSON_AddNumberToObject(root, "sbMaxPct", diag->sb_max_pct) &&
                cJSON_AddNumberToObject(root, "sbVoiceFrames", diag->sb_voice_frames);
        } else {
            ok = ok &&
                cJSON_AddNumberToObject(root, "streamId", diag->stream_id) &&
                cJSON_AddStringToObject(root, "reason", diag->spotter_hit ? "spotter" : "vad_streak") &&
                cJSON_AddNumberToObject(root, "playedMs", diag->played_ms) &&
                cJSON_AddNumberToObject(root, "vadStreak", diag->vad_streak);
        }
    }
    if (diag->event != NEARIC_VOICE_DIAG_BOOT) {
        ok = ok && cJSON_AddNumberToObject(root, "captureMs", diag->capture_ms) &&
            cJSON_AddNumberToObject(root, "capturedFrames", diag->captured_frames) &&
            cJSON_AddNumberToObject(root, "processedFrames", diag->processed_frames) &&
            cJSON_AddNumberToObject(root, "spotterDrops", diag->spotter_drops);
    }
    char *out = ok ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    return out;
}

char *nearic_voice_wire_encode_turn_audio_end(const char *turn_id)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "type", "voice.turn.audio_end");
    if (turn_id != NULL && turn_id[0] != '\0') {
        cJSON_AddStringToObject(root, "turnId", turn_id);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *nearic_voice_wire_encode_turn_cancel(const char *turn_id)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "type", "voice.turn.cancel");
    if (turn_id != NULL && turn_id[0] != '\0') {
        cJSON_AddStringToObject(root, "turnId", turn_id);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *nearic_voice_wire_encode_playback_progress(uint32_t playback_stream_id,
                                                 uint32_t played_ms,
                                                 bool finished)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "type", "voice.playback.progress");
    cJSON_AddNumberToObject(root, "playbackStreamId", (double)playback_stream_id);
    cJSON_AddNumberToObject(root, "playedMs", (double)played_ms);
    cJSON_AddBoolToObject(root, "finished", finished);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

char *nearic_voice_wire_encode_wake_word_activated(const nearic_wake_word_model_t *active_wake)
{
    if (active_wake == NULL) {
        return NULL;
    }
    char sha_hex[65];
    nearic_wake_word_encode_sha256_hex(active_wake->sha256, sha_hex);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "type", "voice.wake_word.activated");
    cJSON_AddStringToObject(root, "wordId", active_wake->word_id);
    cJSON_AddStringToObject(root, "version", active_wake->version);
    cJSON_AddStringToObject(root, "sha256", sha_hex);
    cJSON_AddNumberToObject(root, "slotIndex", active_wake->slot_index);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = '\0';
    const char *val = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, key));
    if (val != NULL) {
        strncpy(dst, val, cap - 1U);
        dst[cap - 1U] = '\0';
    }
}

static void parse_desired_wake(const cJSON *obj, nearic_voice_desired_wake_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(obj)) {
        return;
    }
    copy_json_str(obj, "wordId", out->word_id, sizeof(out->word_id));
    copy_json_str(obj, "displayName", out->display_name, sizeof(out->display_name));
    copy_json_str(obj, "version", out->version, sizeof(out->version));
    copy_json_str(obj, "downloadPath", out->download_path, sizeof(out->download_path));
    const char *sha_str = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, "sha256"));
    const cJSON *sz = cJSON_GetObjectItemCaseSensitive(obj, "sizeBytes");
    const cJSON *thr = cJSON_GetObjectItemCaseSensitive(obj, "thresholdScaled");
    if (!nearic_wake_word_valid_id(out->word_id) ||
        out->version[0] == '\0' ||
        out->download_path[0] != '/' ||
        !nearic_wake_word_decode_sha256_hex(sha_str, out->sha256) ||
        !cJSON_IsNumber(sz) ||
        sz->valuedouble < NEARIC_WAKE_MIN_WEIGHTS_BYTES ||
        sz->valuedouble > NEARIC_WAKE_MAX_WEIGHTS_BYTES) {
        memset(out, 0, sizeof(*out));
        return;
    }
    out->size_bytes = (uint32_t)sz->valuedouble;
    if (cJSON_IsNumber(thr) && thr->valuedouble >= NEARIC_WAKE_THRESHOLD_MIN &&
        thr->valuedouble <= NEARIC_WAKE_THRESHOLD_MAX) {
        out->threshold_scaled = (uint8_t)thr->valuedouble;
    } else {
        out->threshold_scaled = NEARIC_WAKE_THRESHOLD_DEFAULT;
    }
    out->present = true;
}

static void parse_desired_hero(const cJSON *obj, nearic_hero_desired_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(obj)) {
        return;
    }
    copy_json_str(obj, "heroId", out->hero_id, sizeof(out->hero_id));
    copy_json_str(obj, "displayName", out->display_name, sizeof(out->display_name));
    copy_json_str(obj, "version", out->version, sizeof(out->version));
    copy_json_str(obj, "downloadPath", out->download_path, sizeof(out->download_path));
    const char *sha_str = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, "sha256"));
    const cJSON *sz = cJSON_GetObjectItemCaseSensitive(obj, "sizeBytes");
    const cJSON *builtin = cJSON_GetObjectItemCaseSensitive(obj, "isBuiltinFallback");
    if (!nearic_hero_valid_id(out->hero_id) ||
        !nearic_hero_valid_version(out->version) ||
        out->download_path[0] != '/' ||
        !nearic_hero_decode_sha256_hex(sha_str, out->sha256) ||
        !cJSON_IsNumber(sz) ||
        sz->valuedouble < (double)NEARIC_HERO_MIN_PACK_BYTES ||
        sz->valuedouble > (double)NEARIC_HERO_MAX_PACK_BYTES) {
        memset(out, 0, sizeof(*out));
        return;
    }
    out->size_bytes = (uint32_t)sz->valuedouble;
    out->is_builtin_fallback = cJSON_IsTrue(builtin);
    out->present = true;
}

char *nearic_voice_wire_encode_hero_status(const nearic_hero_active_report_t *report)
{
    if (report == NULL || !nearic_hero_valid_id(report->hero_id) ||
        !nearic_hero_valid_version(report->version)) {
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    if (!cJSON_AddStringToObject(root, "type", "hero.status") ||
        !add_hero_report_fields(root, report)) {
        cJSON_Delete(root);
        return NULL;
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

bool nearic_voice_wire_parse_server_event(const char *json_text,
                                          nearic_voice_server_event_t *out_event)
{
    if (json_text == NULL || out_event == NULL) {
        return false;
    }
    memset(out_event, 0, sizeof(*out_event));
    cJSON *root = cJSON_Parse(json_text);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return false;
    }

    const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "type"));
    if (type == NULL) {
        cJSON_Delete(root);
        return false;
    }

    copy_json_str(root, "turnId", out_event->turn_id, sizeof(out_event->turn_id));
    const cJSON *stream_id = cJSON_GetObjectItemCaseSensitive(root, "playbackStreamId");
    if (cJSON_IsNumber(stream_id) && stream_id->valuedouble >= 0 && stream_id->valuedouble <= UINT32_MAX) {
        out_event->playback_stream_id = (uint32_t)stream_id->valuedouble;
    }

    const cJSON *fuw = cJSON_GetObjectItemCaseSensitive(root, "followUpWindowMs");
    if (cJSON_IsNumber(fuw) && fuw->valuedouble >= 2000 && fuw->valuedouble <= 10000) {
        out_event->follow_up_window_ms = (uint16_t)fuw->valuedouble;
        out_event->has_follow_up_window = true;
    }
    const cJSON *wcd = cJSON_GetObjectItemCaseSensitive(root, "waitCueDelayMs");
    if (cJSON_IsNumber(wcd) && wcd->valuedouble >= 200 && wcd->valuedouble <= 1500) {
        out_event->wait_cue_delay_ms = (uint16_t)wcd->valuedouble;
        out_event->has_wait_cue_delay = true;
    }
    const char *mode_str = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "activationMode"));
    if (nearic_voice_parse_activation_mode(mode_str, &out_event->activation_mode)) {
        out_event->has_activation_mode = true;
    }

    out_event->is_cue_playback = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "cue"));
    out_event->is_final_playback = true;
    const cJSON *final_item = cJSON_GetObjectItemCaseSensitive(root, "final");
    if (cJSON_IsBool(final_item)) {
        out_event->is_final_playback = cJSON_IsTrue(final_item);
        out_event->has_final_playback = true;
    }

    if (strcmp(type, "voice.ready") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_READY;
        out_event->conversations = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "conversations"));
        parse_desired_wake(cJSON_GetObjectItemCaseSensitive(root, "desiredWakeWord"), &out_event->desired_wake);
        parse_desired_hero(cJSON_GetObjectItemCaseSensitive(root, "desiredHero"), &out_event->desired_hero);
        const cJSON *sdt = cJSON_GetObjectItemCaseSensitive(root, "spotterDiagTtlSec");
        if (cJSON_IsNumber(sdt) && sdt->valuedouble > 0) {
            out_event->has_spotter_diag = true;
            out_event->spotter_diag_enabled = true;
            out_event->spotter_diag_ttl_sec = sdt->valuedouble > 3600 ? 3600U : (uint16_t)sdt->valuedouble;
        }
    } else if (strcmp(type, "voice.spotter.diag") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_SPOTTER_DIAG;
        const cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "enabled");
        const cJSON *ttl = cJSON_GetObjectItemCaseSensitive(root, "ttlSec");
        out_event->has_spotter_diag = true;
        out_event->spotter_diag_enabled = cJSON_IsTrue(en);
        if (out_event->spotter_diag_enabled) {
            out_event->spotter_diag_ttl_sec =
                (cJSON_IsNumber(ttl) && ttl->valuedouble >= 1 && ttl->valuedouble <= 3600)
                    ? (uint16_t)ttl->valuedouble
                    : 900U;
        } else {
            out_event->spotter_diag_ttl_sec = 0U;
        }
    } else if (strcmp(type, "voice.wake_word.assign") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_WAKE_ASSIGN;
        parse_desired_wake(cJSON_GetObjectItemCaseSensitive(root, "desiredWakeWord"), &out_event->desired_wake);
    } else if (strcmp(type, "hero.assign") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_HERO_ASSIGN;
        parse_desired_hero(cJSON_GetObjectItemCaseSensitive(root, "desiredHero"), &out_event->desired_hero);
    } else if (strcmp(type, "voice.turn.eou") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_TURN_EOU;
        out_event->server_wait_cue = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "serverWaitCue"));
    } else if (strcmp(type, "voice.turn.wait_cue") == 0 || strcmp(type, "voice.wait.cue") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_TURN_WAIT_CUE;
        copy_json_str(root, "clipId", out_event->clip_id, sizeof(out_event->clip_id));
    } else if (strcmp(type, "voice.turn.document_work") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_TURN_DOCUMENT_WORK;
    } else if (strcmp(type, "voice.turn.cancelled") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_TURN_CANCELLED;
        copy_json_str(root, "reason", out_event->reason, sizeof(out_event->reason));
    } else if (strcmp(type, "voice.turn.heard") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_TURN_HEARD;
    } else if (strcmp(type, "voice.playback.start") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_PLAYBACK_START;
    } else if (strcmp(type, "voice.playback.end") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_PLAYBACK_END;
    } else if (strcmp(type, "voice.playback.duck") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_PLAYBACK_DUCK;
        const cJSON *gain = cJSON_GetObjectItemCaseSensitive(root, "gainPermille");
        const cJSON *hold = cJSON_GetObjectItemCaseSensitive(root, "holdMs");
        out_event->gain_permille = (cJSON_IsNumber(gain) && gain->valuedouble >= 200 && gain->valuedouble <= 1000)
            ? (uint16_t)gain->valuedouble : 280U;
        out_event->hold_ms = (cJSON_IsNumber(hold) && hold->valuedouble >= 100 && hold->valuedouble <= 3000)
            ? (uint16_t)hold->valuedouble : 450U;
    } else if (strcmp(type, "voice.playback.stop") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_PLAYBACK_STOP;
        copy_json_str(root, "reason", out_event->reason, sizeof(out_event->reason));
    } else if (strcmp(type, "voice.error") == 0 || strcmp(type, "voice.turn.error") == 0) {
        out_event->kind = NEARIC_VOICE_SERVER_ERROR;
        copy_json_str(root, "code", out_event->reason, sizeof(out_event->reason));
    } else {
        out_event->kind = NEARIC_VOICE_SERVER_UNKNOWN;
    }

    cJSON_Delete(root);
    return out_event->kind != NEARIC_VOICE_SERVER_UNKNOWN;
}
