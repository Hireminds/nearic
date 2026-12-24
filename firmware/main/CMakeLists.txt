idf_component_register(
    SRCS "main.c" "display.c" "display_port_box3.c" "touch_filter.c" "network.c" "setup_dns.c" "setup_dns_packet.c" "provisioning.c" "wifi_settings.c" "device_access.c"
         "fonts/nearic_setup_caption.c" "fonts/nearic_wifi_action.c"
         "device_https.c" "device_bootstrap.c" "service_sync.c" "update.c" "update_journal.c" "update_download.c"
         "clock_sync.c" "roughtime_packet.c" "registration.c" "json_object.c" "service_runtime.c" "service_status.c"
         "usb_preparation.c" "station_usb_tx.c" "station_measurement.c" "audio_volume.c" "volume_state.c" "volume_wire.c"
         "audio_player.c" "audio_duplex.c" "voice_preroll.c" "wake_word_store.c" "wake_spotter.c" "wake_spotter_tflm.cc"
         "voice_waiting_clips.c" "voice_earcon.c" "voice_presence.c" "voice_stream_wire.c" "voice_stream_client.c"
         "conversations.c" "conversation_ui.c" "session_ui.c" "request_ui.c" "demo_wire.c" "demo_runtime.c" "demo_ui.c" "hero_pack.c" "hero_store.c" "hero_clips.c" "hero_player.c" "lvgl_mem.c"
         "box_ui/box_ui.c" "box_ui/volume.c"
         "box_ui/box_font_badge.c" "box_ui/box_font_body.c" "box_ui/box_font_control.c"
         "box_ui/box_font_heading.c" "box_ui/box_font_label.c" "box_ui/box_font_title.c"
         "fonts/nearic_setup_regular.c" "fonts/nearic_setup_bold.c"
    INCLUDE_DIRS "." "box_ui"
    PRIV_REQUIRES app_update bootloader_support esp_app_format esp_driver_gpio esp_driver_spi esp_driver_usb_serial_jtag
                  esp_event esp_hw_support
                  esp_http_client esp_http_server esp_lcd esp_netif esp_partition esp_timer esp_wifi esphome__libsodium
                  espressif__esp_lcd_ili9341 espressif__esp_lcd_touch espressif__esp_lcd_touch_tt21100
                  espressif__esp-nn espressif__esp-sr espressif__esp-tflite-micro espressif__esp_websocket_client
                  json lwip mbedtls nvs_flash spi_flash
    EMBED_FILES "setup/index.html" "setup/setup.css" "setup/setup.js" "models/wake_nearic_default.tflite"
    LDFRAGMENTS "linker.lf"
)

if(CONFIG_IDF_TARGET_ESP32S3)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_nn_conv_s8_esp32s3")
endif()

if(CONFIG_LV_USE_CUSTOM_MALLOC)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--undefined=lv_mem_init")
endif()

if(NEARIC_PILOT_PROFILE)
    configure_file("${NEARIC_PILOT_PROFILE}" "${CMAKE_CURRENT_BINARY_DIR}/nearic_pilot_profile.h" COPYONLY)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NEARIC_HAS_PILOT_PROFILE=1)
endif()

if(NEARIC_HOME_CHARACTER_SOURCE)
    set(nearic_home_character "${CMAKE_CURRENT_BINARY_DIR}/nearic_home_character.c")
    configure_file("${NEARIC_HOME_CHARACTER_SOURCE}" "${nearic_home_character}" COPYONLY)
    target_sources(${COMPONENT_LIB} PRIVATE "${nearic_home_character}")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NEARIC_HAS_HOME_CHARACTER=1)
endif()

if(CONFIG_NEARIC_DNS_OBSERVATION)
    target_sources(${COMPONENT_LIB} PRIVATE "dns_observation.c")
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=udp_sendto" "-Wl,--wrap=udp_input")
endif()
