#include "display.h"

#include <stdio.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "lvgl.h"

LV_FONT_DECLARE(nearic_setup_regular)
LV_FONT_DECLARE(nearic_setup_bold)

// Pulse color roles from @nearic/tokens 0.1.0-preview.3.
#define COLOR_CANVAS 0x070809
#define COLOR_TEXT 0xf3f6f5
#define COLOR_MUTED 0xadb7b5
#define COLOR_NETWORK 0x77c6ff
#define COLOR_WARNING 0xffd276
#define COLOR_ACCENT 0x73eed0
#define COLOR_ON_ACCENT 0x05291f
#define COLOR_ACTION 0x303634

static lv_obj_t *icon;
static lv_obj_t *heading;
static lv_obj_t *status_label;
static lv_obj_t *setup_button;
static lv_obj_t *setup_button_text;
static nearic_wifi_setup_action_t request_action;
static bool cancels_setup;
// LVGL refers to this buffer rather than keeping a separate heap copy of the
// credentials. Every screen transition clears it under the display lock.
static char details[128];

static void wifi_button_clicked(lv_event_t *event)
{
    (void)event;
    request_action(cancels_setup);
}

static lv_obj_t *create_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

esp_err_t nearic_display_init(const char *version, nearic_wifi_setup_action_t action)
{
    if (bsp_display_start() == NULL) {
        return ESP_FAIL;
    }
    if (!bsp_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(COLOR_CANVAS), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    request_action = action;

    icon = create_label(screen, LV_FONT_DEFAULT, COLOR_NETWORK);
    lv_label_set_text(icon, LV_SYMBOL_WIFI);
    lv_obj_align(icon, LV_ALIGN_TOP_LEFT, 12, 12);

    heading = create_label(screen, &nearic_setup_bold, COLOR_TEXT);
    lv_label_set_text(heading, "Nearic");
    lv_obj_align(heading, LV_ALIGN_TOP_LEFT, 36, 10);

    status_label = create_label(screen, &nearic_setup_regular, COLOR_MUTED);
    lv_obj_set_width(status_label, lv_pct(92));
    lv_label_set_text(status_label, "Запуск");
    lv_obj_align(status_label, LV_ALIGN_TOP_LEFT, 12, 43);

    setup_button = lv_button_create(screen);
    lv_obj_set_size(setup_button, 296, 44);
    lv_obj_align(setup_button, LV_ALIGN_TOP_LEFT, 12, 164);
    lv_obj_set_style_radius(setup_button, 11, 0);
    lv_obj_set_style_shadow_width(setup_button, 0, 0);
    lv_obj_add_flag(setup_button, LV_OBJ_FLAG_HIDDEN);
    if (action != NULL) {
        lv_obj_add_event_cb(setup_button, wifi_button_clicked, LV_EVENT_CLICKED, NULL);
    }
    setup_button_text = create_label(setup_button, &nearic_setup_bold, COLOR_ON_ACCENT);
    lv_obj_center(setup_button_text);

    lv_obj_t *firmware = create_label(screen, LV_FONT_DEFAULT, COLOR_MUTED);
    lv_label_set_text_fmt(firmware, "Firmware %s", version);
    lv_obj_align(firmware, LV_ALIGN_BOTTOM_LEFT, 12, -8);

    bsp_display_unlock();
    return bsp_display_backlight_on();
}

esp_err_t nearic_display_status(const char *status)
{
    if (status_label == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!bsp_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    explicit_bzero(details, sizeof(details));
    lv_label_set_text(status_label, status);
    lv_obj_add_flag(setup_button, LV_OBJ_FLAG_HIDDEN);
    bsp_display_unlock();
    return ESP_OK;
}

esp_err_t nearic_display_wifi(const nearic_setup_status_t *setup, bool online, bool configured)
{
    if (status_label == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!bsp_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    const char *title = online ? "Wi-Fi подключён" : "Wi-Fi";
    const char *description = online ? "Временная сеть закрыта" : "Подключаемся к сохранённой сети";
    const char *button = configured ? "Сменить сеть Wi-Fi" : "Начать снова";
    bool warning = false;
    bool cancel = false;
    explicit_bzero(details, sizeof(details));
    switch (setup->phase) {
    case NEARIC_SETUP_SCANNING:
    case NEARIC_SETUP_READY:
    case NEARIC_SETUP_RETRY:
        title = "Подключите телефон";
        snprintf(details, sizeof(details), "Сеть  %s\nПароль  %s\nВ браузере  %s",
                 setup->ap.ssid, setup->ap.password, setup->ap.address);
        description = details;
        button = configured ? "Отменить смену сети" : NULL;
        cancel = configured;
        break;
    case NEARIC_SETUP_CONNECTING:
        title = "Подключаемся к Wi-Fi";
        description = "Продолжите в браузере телефона";
        button = configured ? "Отменить смену сети" : NULL;
        cancel = configured;
        break;
    case NEARIC_SETUP_OPENING:
    case NEARIC_SETUP_CLOSING:
        title = "Настройка Wi-Fi";
        description = setup->phase == NEARIC_SETUP_OPENING ? "Открываем временную сеть" : "Закрываем временную сеть";
        button = NULL;
        break;
    case NEARIC_SETUP_EXPIRED:
        title = "Время настройки истекло";
        description = "";
        button = "Начать снова";
        warning = true;
        break;
    case NEARIC_SETUP_ERROR:
        title = "Ошибка настройки Wi-Fi";
        description = "Попробуйте начать настройку снова";
        button = "Начать снова";
        warning = true;
        break;
    case NEARIC_SETUP_CANCELLED:
        title = "Смена сети отменена";
        description = online ? "Прежняя сеть подключена" : "Возвращаемся к прежней сети";
        break;
    case NEARIC_SETUP_CONNECTED:
    case NEARIC_SETUP_IDLE:
        break;
    }

    lv_label_set_text(icon, warning ? LV_SYMBOL_WARNING : LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(icon, lv_color_hex(warning ? COLOR_WARNING : COLOR_NETWORK), 0);
    lv_label_set_text(heading, title);
    if (description == details) {
        lv_label_set_text_static(status_label, details);
    } else {
        lv_label_set_text(status_label, description);
    }
    lv_obj_set_style_text_line_space(status_label, 13, 0);

    cancels_setup = cancel;
    if (button == NULL || request_action == NULL) {
        lv_obj_add_flag(setup_button, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_set_style_bg_color(setup_button, lv_color_hex(cancel ? COLOR_ACTION : COLOR_ACCENT), 0);
        lv_obj_set_style_text_color(setup_button_text, lv_color_hex(cancel ? COLOR_TEXT : COLOR_ON_ACCENT), 0);
        lv_label_set_text(setup_button_text, button);
        lv_obj_remove_flag(setup_button, LV_OBJ_FLAG_HIDDEN);
    }
    bsp_display_unlock();
    return ESP_OK;
}
