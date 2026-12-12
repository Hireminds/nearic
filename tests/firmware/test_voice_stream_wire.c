#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "voice_stream_wire.h"

int main(void)
{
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
    assert(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(hello_json, "capabilities")) == 5);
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

    /* 3. Inbound voice.ready (desiredWakeWord), voice.playback.duck (280 permille), voice.playback.stop. */
    nearic_voice_server_event_t ev;
    assert(nearic_voice_wire_parse_server_event(
        "{\"type\":\"voice.ready\",\"codec\":\"pcm_s16le_16k\",\"followUpWindowMs\":8000,"
        "\"waitCueDelayMs\":700,\"activationMode\":\"spotter_followup\","
        "\"desiredWakeWord\":{\"wordId\":\"claw\",\"displayName\":\"Claw\",\"version\":\"1.0.0\","
        "\"sha256\":\"8d0fb56597345b77f8e5597371924eb4bd968be8cd3324320fe132d1decdfb3a\","
        "\"sizeBytes\":61440,\"downloadPath\":\"/device/v1/voice/wake-words/claw/1.0.0.tflite\","
        "\"thresholdScaled\":82}}", &ev));
    assert(ev.kind == NEARIC_VOICE_SERVER_READY);
    assert(ev.has_follow_up_window && ev.follow_up_window_ms == 8000);
    assert(ev.has_wait_cue_delay && ev.wait_cue_delay_ms == 700);
    assert(ev.desired_wake.present);
    assert(strcmp(ev.desired_wake.word_id, "claw") == 0);
    assert(ev.desired_wake.size_bytes == 61440);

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

    return 0;
}
