#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "voice_stream_wire.h"

static void check_diag(const nearic_voice_diag_t *diag, const char *expected)
{
    char *encoded = nearic_voice_wire_encode_diag(diag);
    assert(encoded && !strchr(encoded, '\n'));
    cJSON *actual = cJSON_Parse(encoded);
    cJSON *reference = cJSON_Parse(expected);
    assert(actual && reference && cJSON_Compare(actual, reference, true));
    cJSON_Delete(reference);
    cJSON_Delete(actual);
    cJSON_free(encoded);
}

static void test_diag(void)
{
    nearic_voice_diag_t d = {
        .event = NEARIC_VOICE_DIAG_BOOT, .fw = "0.1.0", .tick_hz = 100,
        .afe_format = "RMNN", .afe_channels = 4, .free_int = 54817, .feed_alive = true,
        .min_free_int = 17824, .reset_reason = 4,
        .hw_muted = true, .mic_recoveries = 7, .ws_connects = 3,
        .turn_id = "test-turn", .trigger = NEARIC_VOICE_TRIGGER_TAP_TO_TALK,
        .raw_rms = {10, 11, 12, 13}, .clean_rms = 14, .clean_peak = 32768,
        .vad_frames = 16, .rx_frames = 17, .rx_errors = 18, .tx_sent = 19,
        .tx_dropped = 20, .tx_errors = 21, .downlink_frames = 22, .ring_underruns = 23,
        .inserted_silence_ms = 240, .dac_write_errors = 25, .stream_id = 70001,
        .played_ms = 4200, .vad_streak = 22, .afe_type = "FD", .afe_mode = "LOW_COST", .sb_max_pct = 83, .sb_voice_frames = 41,
    };
    check_diag(&d,
        "{\"type\":\"voice.diag\",\"event\":\"boot\",\"fw\":\"0.1.0\",\"tickHz\":100,"
        "\"afeFormat\":\"RMNN\",\"afeChannels\":4,\"freeInt\":54817,\"feedAlive\":true,"
        "\"minFreeInt\":17824,\"resetReason\":4,\"fetchAlive\":false,\"afeType\":\"FD\",\"afeMode\":\"LOW_COST\","
        "\"hwMuted\":true,\"micRecoveries\":7,\"wsConnects\":3}");
    d.capture_ms = 1200;
    d.captured_frames = 60;
    d.processed_frames = 55;
    d.spotter_drops = 2;
    d.hw_muted = false;
    d.event = NEARIC_VOICE_DIAG_TURN_END;
    check_diag(&d,
        "{\"type\":\"voice.diag\",\"event\":\"turn_end\",\"turnId\":\"test-turn\",\"rawRms0\":10,"
        "\"rawRms1\":11,\"rawRms2\":12,\"rawRms3\":13,\"cleanRms\":14,"
        "\"cleanPeak\":32768,\"ringUnderruns\":23,\"trigger\":\"tap_to_talk\",\"vadFrames\":16,"
        "\"rxFrames\":17,\"rxErrors\":18,\"txSent\":19,\"txDropped\":20,"
        "\"txErrors\":21,\"downlinkFrames\":22,\"insertedSilenceMs\":240,\"dacWriteErrors\":25,"
        "\"sbMaxPct\":83,\"sbVoiceFrames\":41,\"hwMuted\":false,\"micRecoveries\":7,"
        "\"captureMs\":1200,\"capturedFrames\":60,\"processedFrames\":55,\"spotterDrops\":2}");
    d.event = NEARIC_VOICE_DIAG_BARGE_IN;
    check_diag(&d,
        "{\"type\":\"voice.diag\",\"event\":\"barge_in\",\"turnId\":\"test-turn\",\"rawRms0\":10,"
        "\"rawRms1\":11,\"rawRms2\":12,\"rawRms3\":13,\"cleanRms\":14,"
        "\"cleanPeak\":32768,\"ringUnderruns\":23,\"streamId\":70001,\"reason\":\"vad_streak\","
        "\"playedMs\":4200,\"vadStreak\":22,"
        "\"captureMs\":1200,\"capturedFrames\":60,\"processedFrames\":55,\"spotterDrops\":2}");
    d.spotter_hit = true;
    check_diag(&d,
        "{\"type\":\"voice.diag\",\"event\":\"barge_in\",\"turnId\":\"test-turn\",\"rawRms0\":10,"
        "\"rawRms1\":11,\"rawRms2\":12,\"rawRms3\":13,\"cleanRms\":14,"
        "\"cleanPeak\":32768,\"ringUnderruns\":23,\"streamId\":70001,\"reason\":\"spotter\","
        "\"playedMs\":4200,\"vadStreak\":22,"
        "\"captureMs\":1200,\"capturedFrames\":60,\"processedFrames\":55,\"spotterDrops\":2}");
    d.turn_id[0] = '\0';
    assert(nearic_voice_wire_encode_diag(&d) == NULL);
    d.event = (nearic_voice_diag_event_t)99;
    assert(nearic_voice_wire_encode_diag(&d) == NULL);
    assert(nearic_voice_wire_encode_diag(NULL) == NULL);
}

int main(void)
{
    test_diag();

    /* 1. Binary 20 ms frame <BBHI little-endian contract round-trip. */
    uint8_t pcm[NEARIC_VOICE_WIRE_PCM_FRAME_BYTES];
    for (size_t i = 0; i < sizeof(pcm); ++i) {
        pcm[i] = (uint8_t)(i & 0xFFU);
    }
    uint8_t packet[NEARIC_VOICE_WIRE_PACKET_BYTES];
    const size_t n = nearic_voice_wire_encode_frame(
        NEARIC_VOICE_FLAG_PREROLL,
        NEARIC_VOICE_CODEC_PCM_S16LE_16K,
        0x1234U,
        0x89ABCDEFU,
        pcm,
        sizeof(pcm),
        packet,
        sizeof(packet));
    assert(n == 648);
    assert(packet[0] == NEARIC_VOICE_FLAG_PREROLL);
    assert(packet[1] == NEARIC_VOICE_CODEC_PCM_S16LE_16K);
    /* Verify little-endian turn_slot and seq bytes. */
    assert(packet[2] == 0x34 && packet[3] == 0x12);
    assert(packet[4] == 0xEF && packet[5] == 0xCD && packet[6] == 0xAB && packet[7] == 0x89);

    nearic_voice_wire_frame_t decoded = {0};
    assert(nearic_voice_wire_decode_frame(packet, n, &decoded));
    assert(decoded.direction_flags == NEARIC_VOICE_FLAG_PREROLL);
    assert(decoded.codec_id == NEARIC_VOICE_CODEC_PCM_S16LE_16K);
    assert(decoded.turn_slot == 0x1234U);
    assert(decoded.seq == 0x89ABCDEFU);
    assert(decoded.payload_len == 640);
    assert(memcmp(decoded.payload, pcm, 640) == 0);

    /* Reject malformed PCM payload lengths. */
    assert(!nearic_voice_wire_decode_frame(packet, 100, &decoded));

    /* 2. Outbound voice.hello + voice.turn.start (Barge-in with playedMs) + voice.playback.progress. */
    nearic_wake_word_model_t wake = {0};
    strcpy(wake.word_id, "tamagent");
    strcpy(wake.display_name, "Тамагент");
    strcpy(wake.version, "1.0.0");
    assert(nearic_wake_word_decode_sha256_hex(
        "e4b2a6c7ae860e8b8fb7c600c43e58ac4cf4cc7a851af47089e0092b79afc530", wake.sha256));

    char *hello = nearic_voice_wire_encode_hello(&wake, NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP, 65);
    assert(hello != NULL);
    cJSON *hello_json = cJSON_Parse(hello);
    assert(hello_json != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hello_json, "type")), "voice.hello") == 0);
    const cJSON *caps = cJSON_GetObjectItem(hello_json, "capabilities");
    assert(cJSON_GetArraySize(caps) == 8);
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(caps, 4)), "local_wait_cues_v1"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(caps, 5)), "server_wait_cue_v1"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(caps, 6)), "conversations_v1"));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(caps, 7)), "hero_pack_v1"));
    cJSON_Delete(hello_json);
    cJSON_free(hello);
    hello = nearic_voice_wire_encode_hello_ex(NULL, false, NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP, 65);
    assert(hello && strstr(hello, "server_wait_cue_v1") && strstr(hello, "local_wait_cues_v1"));
    assert(!strstr(hello, "wake_word_hotswap_tflite_v1") && strstr(hello, "conversations_v1"));
    assert(strstr(hello, "hero_pack_v1"));
    cJSON_free(hello);

    nearic_hero_active_report_t hello_hero = {
        .hero_id = "explorer",
        .version = "1.0.0",
        .sync_status = NEARIC_HERO_SYNC_SYNCED,
    };
    assert(nearic_hero_decode_sha256_hex(
        "0fbe942fbe5104378ff45eeb1afc0271dd5257d10ca8d4e6314434601da80959", hello_hero.sha256));
    hello = nearic_voice_wire_encode_hello_full(
        &wake, true, false, NULL, NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP, 65);
    assert(hello && !strstr(hello, "hero_pack_v1") && !strstr(hello, "activeHero"));
    cJSON_free(hello);
    hello = nearic_voice_wire_encode_hello_full(
        &wake, true, true, &hello_hero, NEARIC_VOICE_MODE_SPOTTER_FOLLOWUP, 65);
    assert(hello != NULL);
    hello_json = cJSON_Parse(hello);
    assert(hello_json != NULL);
    const cJSON *active_hero = cJSON_GetObjectItemCaseSensitive(hello_json, "activeHero");
    assert(cJSON_IsObject(active_hero));
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_hero, "heroId")), "explorer") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_hero, "version")), "1.0.0") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(active_hero, "status")), "synced") == 0);
    cJSON_Delete(hello_json);
    cJSON_free(hello);

    char *barge = nearic_voice_wire_encode_turn_start(
        "9b1deb4d-3b7d-4bad-9bdd-2b0d7b3dcb6d",
        14,
        NEARIC_VOICE_TRIGGER_BARGE_IN,
        500,
        "tamagent",
        13,
        4180);
    assert(barge != NULL);
    cJSON *barge_json = cJSON_Parse(barge);
    assert(barge_json != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(barge_json, "trigger")), "barge_in") == 0);
    const cJSON *intr = cJSON_GetObjectItemCaseSensitive(barge_json, "interrupted");
    assert(cJSON_IsObject(intr));
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(intr, "playbackStreamId")) == 13);
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(intr, "playedMs")) == 4180);
    cJSON_Delete(barge_json);
    cJSON_free(barge);

    char *prog = nearic_voice_wire_encode_playback_progress(13, 4200, true);
    assert(prog != NULL);
    cJSON *prog_json = cJSON_Parse(prog);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(prog_json, "finished")));
    assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(prog_json, "playedMs")) == 4200);
    cJSON_Delete(prog_json);
    cJSON_free(prog);

    /* 3. Inbound voice.ready (desiredWakeWord, 3s followUpWindowMs, 350ms waitCueDelayMs), voice.playback.duck (280 permille), voice.playback.stop. */
    nearic_voice_server_event_t ev;
    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.ready\",\"codec\":\"pcm_s16le_16k\",\"followUpWindowMs\":3000,"
        "\"waitCueDelayMs\":350,\"activationMode\":\"spotter_followup\","
        "\"desiredWakeWord\":{\"wordId\":\"claw\",\"displayName\":\"Claw\",\"version\":\"1.0.0\","
        "\"sha256\":\"8d0fb56597345b77f8e5597371924eb4bd968be8cd3324320fe132d1decdfb3a\","
        "\"sizeBytes\":61440,\"downloadPath\":\"/device/v1/voice/wake-words/claw/1.0.0.tflite\","
        "\"thresholdScaled\":82},"
        "\"desiredHero\":{\"heroId\":\"sberkot\",\"displayName\":\"Sberkot\",\"version\":\"1.0.0\","
        "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
        "\"sizeBytes\":700000,\"isBuiltinFallback\":false,"
        "\"downloadPath\":\"/device/v1/assets/hero_pack/sberkot/1.0.0.nhp\"}}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_READY);
    assert(ev.has_follow_up_window && ev.follow_up_window_ms == 3000);
    assert(ev.has_wait_cue_delay && ev.wait_cue_delay_ms == 350);
    assert(ev.desired_wake.present);
    assert(strcmp(ev.desired_wake.word_id, "claw") == 0);
    assert(ev.desired_wake.size_bytes == 61440);
    assert(ev.desired_hero.present);
    assert(strcmp(ev.desired_hero.hero_id, "sberkot") == 0);
    assert(ev.desired_hero.size_bytes == 700000U);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.ready\",\"codec\":\"pcm_s16le_16k\",\"followUpWindowMs\":1500,"
        "\"waitCueDelayMs\":100}", &ev));
    assert(!ev.has_follow_up_window);
    assert(!ev.has_wait_cue_delay);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.turn.eou\",\"turnId\":\"current\",\"serverWaitCue\":true}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_TURN_EOU && ev.server_wait_cue);
    assert(nearic_voice_wire_parse_server_event("{\"type\":\"voice.turn.eou\"}", &ev));
    assert(!ev.server_wait_cue);
    assert(nearic_voice_wire_parse_server_event("{\"type\":\"voice.turn.eou\",\"serverWaitCue\":false}", &ev));
    assert(!ev.server_wait_cue);
    assert(nearic_voice_wire_parse_server_event("{\"type\":\"voice.turn.eou\",\"serverWaitCue\":\"true\"}", &ev));
    assert(!ev.server_wait_cue);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.playback.duck\",\"playbackStreamId\":13,\"gainPermille\":280,\"holdMs\":450}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_PLAYBACK_DUCK);
    assert(ev.playback_stream_id == 13 && ev.gain_permille == 280 && ev.hold_ms == 450);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.playback.stop\",\"playbackStreamId\":13,\"reason\":\"barge_in\"}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_PLAYBACK_STOP);
    assert(ev.playback_stream_id == 13 && strcmp(ev.reason, "barge_in") == 0);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.wait.cue\",\"turnId\":\"9b1deb4d-3b7d-4bad-9bdd-2b0d7b3dcb6d\"}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_TURN_WAIT_CUE);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.turn.document_work\",\"turnId\":\"9b1deb4d-3b7d-4bad-9bdd-2b0d7b3dcb6d\"}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_TURN_DOCUMENT_WORK);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.playback.start\",\"playbackStreamId\":70001,\"final\":false}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_PLAYBACK_START);
    assert(ev.playback_stream_id == 70001U);
    assert(ev.has_final_playback && !ev.is_final_playback);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.playback.end\",\"playbackStreamId\":70001,\"audioDurationMs\":920,\"final\":true}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_PLAYBACK_END);
    assert(ev.has_final_playback && ev.is_final_playback);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.spotter.diag\",\"enabled\":true,\"ttlSec\":600}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_SPOTTER_DIAG);
    assert(ev.has_spotter_diag && ev.spotter_diag_enabled && ev.spotter_diag_ttl_sec == 600U);

    nearic_voice_diag_t sdiag = {
        .event = NEARIC_VOICE_DIAG_SPOTTER_ATTEMPT,
        .spotter_hit = false,
        .peak_score = 73,
        .second_score = 68,
        .threshold_scaled = 82,
        .speech_ms = 960,
        .eval_frames = 48,
        .sust_peak_q2 = 92,
        .clean_rms = 412,
        .clean_peak = 6400,
        .speaker_active = false,
    };
    char *sdiag_json = nearic_voice_wire_encode_diag(&sdiag);
    assert(sdiag_json != NULL);
    assert(strstr(sdiag_json, "\"event\":\"spotter_attempt\"") != NULL);
    assert(strstr(sdiag_json, "\"peakScore\":73") != NULL);
    assert(strstr(sdiag_json, "\"triggered\":false") != NULL);
    free(sdiag_json);

    /* 4. Inbound hero.assign + outbound hero.status round-trip. */
    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"hero.assign\",\"desiredHero\":{\"heroId\":\"gyrobot\",\"displayName\":\"Gyrobot\","
        "\"version\":\"1.0.0\","
        "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
        "\"sizeBytes\":681454,\"isBuiltinFallback\":false,"
        "\"downloadPath\":\"/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp\"}}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_HERO_ASSIGN);
    assert(ev.desired_hero.present);
    assert(strcmp(ev.desired_hero.hero_id, "gyrobot") == 0);
    assert(ev.desired_hero.size_bytes == 681454U);
    assert(!ev.desired_hero.is_builtin_fallback);

    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"hero.assign\",\"desiredHero\":{\"heroId\":\"../bad\",\"version\":\"1.0.0\","
        "\"sha256\":\"d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca\","
        "\"sizeBytes\":681454,\"downloadPath\":\"/device/v1/assets/hero_pack/gyrobot/1.0.0.nhp\"}}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_HERO_ASSIGN && !ev.desired_hero.present);

    nearic_hero_active_report_t hrep = {
        .hero_id = "gyrobot",
        .version = "1.0.0",
        .sync_status = NEARIC_HERO_SYNC_FAILED,
        .error_code = "sha256_mismatch",
    };
    assert(nearic_hero_decode_sha256_hex(
        "d67915c8a5edd836f20dd4d272a6dd1fc0352ce7f7d2681aae280d0712d37bca", hrep.sha256));
    char *hstat = nearic_voice_wire_encode_hero_status(&hrep);
    assert(hstat != NULL);
    cJSON *hstat_json = cJSON_Parse(hstat);
    assert(hstat_json != NULL);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hstat_json, "type")), "hero.status") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hstat_json, "heroId")), "gyrobot") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hstat_json, "status")), "failed") == 0);
    assert(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hstat_json, "errorCode")), "sha256_mismatch") == 0);
    cJSON_Delete(hstat_json);
    cJSON_free(hstat);

    return 0;
}
