#pragma once

typedef void *esp_codec_dev_handle_t;
#define ESP_CODEC_DEV_OK 0

int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t speaker, int volume);
int esp_codec_dev_write(esp_codec_dev_handle_t speaker, void *data, int bytes);
int esp_codec_dev_read(esp_codec_dev_handle_t microphone, void *data, int bytes);
