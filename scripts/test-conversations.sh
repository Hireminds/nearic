#!/usr/bin/env bash
# Host C tests, including the device WSS worker with the same ESP stubs as firmware CI.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${IDF_PATH:?Activate ESP-IDF 5.5.6 first}"
build="$(mktemp -d)"
trap 'rm -rf "$build"' EXIT
cjson="$IDF_PATH/components/json/cJSON"
crypto="$IDF_PATH/components/mbedtls/mbedtls"
if [[ ! -f "$crypto/library/libmbedcrypto.a" ]]; then
    cp -R "$crypto" "$build/mbedtls"
    crypto="$build/mbedtls"
    make -C "$crypto" -j2 lib
fi
flags=(-std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I "$cjson" -I firmware/main -I tests/firmware/stubs -I "$crypto/include")
wire=(firmware/main/voice_stream_wire.c firmware/main/wake_word_store.c firmware/main/hero_pack.c
      firmware/main/conversations.c firmware/main/json_object.c "$cjson/cJSON.c" "$crypto/library/libmbedcrypto.a")
for test in conversations voice_stream_wire; do
    cc "${flags[@]}" "tests/firmware/test_$test.c" "${wire[@]}" -lm -o "$build/$test"
    "$build/$test"
    echo "$test passed"
done

test_voice_stream_client() {
    cc "${flags[@]}" "$@" tests/firmware/test_voice_stream_client.c \
        firmware/main/{voice_stream_client,voice_presence,voice_preroll,voice_waiting_clips,audio_player,voice_earcon}.c \
        "${wire[@]}" -lm -o "$build/voice_stream_client"
    "$build/voice_stream_client"
    "$build/voice_stream_client" --fail-psram
    echo "voice_stream_client (${1:-default}) passed with and without simulated PSRAM task failure"
}
test_voice_stream_client
test_voice_stream_client -DCONFIG_NEARIC_VOICE_SOFT_BARGE=1

# The pinned LVGL dependency is available after the first idf.py build.
if [[ "${1:-}" == --with-lvgl ]]; then
    lv=firmware/managed_components/lvgl__lvgl
    printf '#ifndef LV_CONF_H\n#define LV_CONF_H\n#define LV_USE_STDLIB_MALLOC LV_STDLIB_CLIB\n#endif\n' > "$build/lv_conf.h"
    cmake -S "$lv" -G Ninja -B "$build/lvgl" -DLV_BUILD_CONF_PATH="$build/lv_conf.h" \
        -DCONFIG_LV_BUILD_EXAMPLES=OFF -DCONFIG_LV_BUILD_DEMOS=OFF -DCONFIG_LV_USE_THORVG_INTERNAL=OFF
    cmake --build "$build/lvgl" -j3 --target lvgl
    cc "${flags[@]}" -I "$lv" -DLV_CONF_PATH="\"$build/lv_conf.h\"" -DLV_KCONFIG_IGNORE -DLV_LVGL_H_INCLUDE_SIMPLE \
        tests/firmware/test_conversation_ui.c firmware/main/{conversation_ui,session_ui,request_ui,conversations,json_object}.c \
        firmware/main/box_ui/{box_ui,box_font_body,box_font_heading,box_font_title,box_font_label,box_font_control,box_font_badge}.c \
        "$cjson/cJSON.c" "$build/lvgl/lib/liblvgl.a" -lm -o "$build/ui"
    timeout 20 "$build/ui"
    echo "conversation_ui passed"
fi
