#include "display.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_volume.h"
#include "bsp/esp-bsp.h"
#include "demo_ui.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"

LV_FONT_DECLARE(nearic_wifi_action)
LV_FONT_DECLARE(nearic_setup_caption)
LV_FONT_DECLARE(nearic_setup_regular)
LV_FONT_DECLARE(nearic_setup_bold)
#ifdef NEARIC_HAS_HOME_CHARACTER
LV_IMAGE_DECLARE(nearic_home_character);
#endif

// Pulse color roles from @nearic/tokens 0.1.0-preview.3.
#define COLOR_CANVAS 0x070809
#define COLOR_TEXT 0xf3f6f5
#define COLOR_MUTED 0xadb7b5
#define COLOR_NETWORK 0x77c6ff
#define COLOR_WARNING 0xffd276
#define COLOR_ACCENT 0x73eed0
#define COLOR_ON_ACCENT 0x05291f
#define COLOR_ACTION 0x303634
#define COLOR_SURFACE 0x202324
#define COLOR_TRACK 0x48514c
#define COLOR_SOUND 0xffad72
#define COLOR_ACCENT_SURFACE 0x203d36
#define COLOR_SUCCESS 0x8ae0a8

static lv_obj_t *icon;
static lv_obj_t *heading;
static lv_obj_t *status_label;
static lv_obj_t *setup_button;
static lv_obj_t *setup_button_text;
static lv_obj_t *firmware_label;
static lv_obj_t *qr_frame;
static lv_obj_t *registration_qr;
static lv_obj_t *registration_code;
static lv_obj_t *registration_countdown;
static lv_obj_t *registration_hint;
static lv_obj_t *registration_address;
static lv_obj_t *renew_button;
static lv_obj_t *settings_button;
static lv_obj_t *settings_panel;
static lv_obj_t *home_panel;
static lv_obj_t *binding_label;
static lv_obj_t *volume_card;
static lv_obj_t *volume_value;
static lv_obj_t *volume_bar;
static lv_obj_t *volume_up;
static nearic_wifi_setup_action_t request_action;
static void (*request_renewal)(void);
static bool cancels_setup;
typedef enum { WIFI_JOIN_QR, WIFI_WAIT, WIFI_PORTAL_QR, WIFI_MANUAL } wifi_page_t;

static struct {
    lv_obj_t *panel;
    lv_obj_t *content;
    lv_obj_t *button;
    lv_obj_t *cancel;
    lv_obj_t *qr;
    nearic_setup_ap_t ap;
    wifi_page_t page;
    int64_t joined_at;
    bool change_network;
} wifi_view;
static char rendered_code[sizeof(((nearic_registration_t *)0)->code)];
static const char *qr_url;

static void wifi_button_clicked(lv_event_t *event)
{
    (void)event;
    request_action(cancels_setup);
}

static void renew_button_clicked(lv_event_t *event)
{
    (void)event;
    request_renewal();
}

static lv_obj_t *create_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void indicate(lv_obj_t *object, bool visible)
{
    if (visible) {
        lv_obj_remove_flag(object, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
    }
}

static lv_obj_t *settings_action(lv_obj_t *parent, const char *text, const lv_font_t *font,
                                 int width, int height, lv_event_cb_t on_press)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, width, height);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(COLOR_ACTION), 0);
    lv_obj_t *label = create_label(button, font, COLOR_TEXT);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, on_press, LV_EVENT_CLICKED, NULL);
    return button;
}

static lv_obj_t *wifi_container(lv_obj_t *parent, int width, int height)
{
    lv_obj_t *container = lv_obj_create(parent);
    lv_obj_remove_style_all(container);
    lv_obj_set_size(container, width, height);
    lv_obj_remove_flag(container, LV_OBJ_FLAG_SCROLLABLE);
    return container;
}

static lv_obj_t *wifi_text(lv_obj_t *parent, const char *text, const lv_font_t *font,
                           uint32_t color)
{
    lv_obj_t *label = create_label(parent, font, color);
    lv_label_set_text_static(label, text);
    return label;
}

static void clear_wifi_qr(void)
{
    if (wifi_view.qr != NULL) {
        lv_draw_buf_t *buffer = lv_canvas_get_draw_buf(wifi_view.qr);
        if (buffer != NULL) {
            lv_draw_buf_clear(buffer, NULL);
        }
        wifi_view.qr = NULL;
    }
}

static void close_wifi_view(void)
{
    if (wifi_view.panel != NULL) {
        clear_wifi_qr();
        lv_obj_delete(wifi_view.panel);
        explicit_bzero(&wifi_view, sizeof(wifi_view));
    }
}

static void wifi_manual_row(const char *caption, const char *value, int y)
{
    lv_obj_t *name = wifi_text(wifi_view.content, caption, &nearic_setup_caption, COLOR_MUTED);
    lv_obj_set_pos(name, 13, y + 3);
    lv_point_t size;
    lv_text_get_size(&size, value, &nearic_setup_bold, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int x = 101;
    const lv_font_t *font = &nearic_setup_bold;
    if (size.x > 307 - x) {
        font = &nearic_setup_caption;
        lv_text_get_size(&size, value, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (size.x > 307 - x) {
            x = 307 - size.x;
        }
    }
    lv_obj_t *field = wifi_text(wifi_view.content, value, font, COLOR_TEXT);
    lv_obj_set_pos(field, x, y);
}

static bool show_wifi_qr(bool portal)
{
    const int side = portal ? 165 : 164;
    lv_obj_t *frame = wifi_container(wifi_view.content, side, side);
    lv_obj_set_pos(frame, 13, 9);
    lv_obj_set_style_bg_color(frame, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(frame, LV_OPA_COVER, 0);
    wifi_view.qr = lv_qrcode_create(frame);
    // Leave at least four white modules on every edge at integer module scale.
    lv_qrcode_set_size(wifi_view.qr, portal ? 125 : 132);
    lv_qrcode_set_quiet_zone(wifi_view.qr, false);
    lv_qrcode_set_light_color(wifi_view.qr, lv_color_white());
    lv_qrcode_set_dark_color(wifi_view.qr, lv_color_black());
    lv_obj_center(wifi_view.qr);
    char payload[80];
    // The AP generator uses only QR-safe alphanumeric credentials and a hyphen.
    int length = portal ? snprintf(payload, sizeof(payload), "http://%s/", wifi_view.ap.address) :
                          snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;",
                                   wifi_view.ap.ssid, wifi_view.ap.password);
    bool ok = length > 0 && (size_t)length < sizeof(payload) &&
              lv_qrcode_update(wifi_view.qr, payload, (uint32_t)length) == LV_RESULT_OK;
    explicit_bzero(payload, sizeof(payload));
    if (!ok) {
        clear_wifi_qr();
        lv_obj_delete(frame);
        return false;
    }
    lv_obj_t *help = wifi_container(wifi_view.content, 120, side);
    lv_obj_set_pos(help, 187, 9);
    lv_obj_set_flex_flow(help, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(help, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(help, 8, 0);
    lv_obj_set_style_text_line_space(help, 2, 0);
    lv_obj_set_width(wifi_text(help, portal ? "Телефон подключён" : "Подключите телефон",
                               &nearic_setup_bold, COLOR_TEXT), 120);
    lv_obj_set_width(wifi_text(help, portal ? "Нет окна настроек? Сканируйте код." :
                               "Наведите камеру на код и подтвердите вход в сеть.",
                               &nearic_setup_caption, COLOR_MUTED), 120);
    if (portal) {
        wifi_text(help, wifi_view.ap.address, &nearic_setup_regular, COLOR_TEXT);
    }
    return true;
}

static lv_obj_t *signal_shape(lv_obj_t *parent, int x, int y, int w, int h,
                              int radius, uint32_t color)
{
    lv_obj_t *shape = wifi_container(parent, w, h);
    lv_obj_set_pos(shape, x, y);
    lv_obj_set_style_radius(shape, radius, 0);
    lv_obj_set_style_bg_color(shape, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(shape, LV_OPA_COVER, 0);
    return shape;
}

// A soft crest travels from BOX to phone, then leaves a short quiet interval.
static void animate_signal(void *target, int32_t phase)
{
    lv_obj_t *wave = target;
    for (int i = 0; i < 9; ++i) {
        int distance = abs(phase - 18 - i * 7);
        int strength = 0;
        if (distance < 21) {
            int remaining = 21 - distance;
            strength = 255 * remaining * remaining / (21 * 21);
        }
        int height = 4 + 28 * strength / 255;
        lv_obj_t *bar = lv_obj_get_child(wave, i);
        lv_obj_set_height(bar, height);
        lv_obj_set_y(bar, (36 - height) / 2);
        lv_obj_set_style_bg_color(bar, lv_color_mix(lv_color_hex(COLOR_ACCENT),
                                  lv_color_hex(COLOR_TRACK), strength), 0);
    }
    // The phone lights up as the crest reaches it.
    lv_obj_t *list = lv_obj_get_user_data(wave);
    for (int i = 0; i < 3; ++i) {
        int distance = abs(phase - 80 - i * 4);
        int strength = distance < 16 ? 255 * (16 - distance) / 16 : 0;
        lv_obj_set_style_bg_color(lv_obj_get_child(list, i),
                                  lv_color_mix(lv_color_hex(COLOR_NETWORK),
                                               lv_color_hex(COLOR_TRACK), strength), 0);
    }
}

static void show_wifi_wait(void)
{
    lv_obj_t *parent = wifi_view.content;
    lv_obj_t *box = signal_shape(parent, 60, 33, 50, 40, 10, COLOR_ACCENT);
    signal_shape(box, 3, 3, 44, 29, 7, COLOR_CANVAS);
    signal_shape(box, 16, 13, 4, 8, 2, COLOR_ACCENT);
    signal_shape(box, 30, 13, 4, 8, 2, COLOR_ACCENT);
    lv_obj_t *phone = signal_shape(parent, 222, 24, 34, 58, 8, COLOR_NETWORK);
    signal_shape(phone, 3, 3, 28, 52, 5, COLOR_CANVAS);
    signal_shape(phone, 12, 5, 10, 2, 1, COLOR_NETWORK);
    signal_shape(phone, 11, 49, 12, 2, 1, COLOR_NETWORK);

    lv_obj_t *list = wifi_container(phone, 18, 23);
    lv_obj_set_pos(list, 8, 18);
    for (int i = 0; i < 3; ++i) {
        signal_shape(list, 0, i * 9, 18, 3, 2, COLOR_TRACK);
    }
    lv_obj_t *wave = wifi_container(parent, 84, 36);
    lv_obj_set_user_data(wave, list);
    lv_obj_set_pos(wave, 124, 35);
    for (int i = 0; i < 9; ++i) {
        signal_shape(wave, i * 10, 16, 4, 4, 2, COLOR_TRACK);
    }
    // LVGL removes animations bound to the wave when the page is deleted.
    lv_anim_t pulse;
    lv_anim_init(&pulse);
    lv_anim_set_var(&pulse, wave);
    lv_anim_set_exec_cb(&pulse, animate_signal);
    lv_anim_set_values(&pulse, 0, 108);
    lv_anim_set_duration(&pulse, 2100);
    lv_anim_set_repeat_count(&pulse, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&pulse);

    lv_obj_align(wifi_text(parent, "Телефон подключён", &nearic_setup_bold, COLOR_TEXT),
                 LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_t *hint = wifi_text(parent, "Ждём окно настройки Wi-Fi.\nЭто может занять полминуты.",
                               &nearic_setup_regular, COLOR_MUTED);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 130);
}

static void render_wifi_page(void)
{
    clear_wifi_qr();
    lv_obj_clean(wifi_view.content);
    if ((wifi_view.page == WIFI_JOIN_QR || wifi_view.page == WIFI_PORTAL_QR) &&
        !show_wifi_qr(wifi_view.page == WIFI_PORTAL_QR)) {
        wifi_view.page = WIFI_MANUAL;
    }
    const char *action = "Ввести вручную";
    if (wifi_view.page == WIFI_MANUAL) {
        lv_obj_set_pos(wifi_text(wifi_view.content, LV_SYMBOL_WIFI, LV_FONT_DEFAULT, COLOR_NETWORK), 13, 11);
        lv_obj_set_pos(wifi_text(wifi_view.content, "Подключите телефон", &nearic_setup_bold, COLOR_TEXT), 39, 9);
        wifi_manual_row("Сеть", wifi_view.ap.ssid, 45);
        wifi_manual_row("Пароль", wifi_view.ap.password, 77);
        wifi_manual_row("В браузере", wifi_view.ap.address, 111);
        action = "Показать QR";
    } else if (wifi_view.page == WIFI_WAIT) {
        show_wifi_wait();
        action = "Открыть вручную";
    } else if (wifi_view.page == WIFI_PORTAL_QR) {
        action = "Назад к Wi-Fi";
    }
    lv_obj_t *label = lv_obj_get_child(wifi_view.button, 0);
    lv_obj_set_style_text_font(label, wifi_view.page == WIFI_WAIT ? &nearic_setup_bold : &nearic_wifi_action, 0);
    lv_label_set_text_static(label, action);
}

static void wifi_page_clicked(lv_event_t *event)
{
    (void)event;
    switch (wifi_view.page) {
    case WIFI_WAIT:
        wifi_view.page = WIFI_PORTAL_QR;
        break;
    case WIFI_JOIN_QR:
        wifi_view.page = WIFI_MANUAL;
        break;
    case WIFI_PORTAL_QR:
    case WIFI_MANUAL:
        wifi_view.page = WIFI_JOIN_QR;
        break;
    }
    render_wifi_page();
}

static void cancel_wifi_change(lv_event_t *event)
{
    (void)event;
    if (request_action != NULL) {
        request_action(true);
    }
}

static void show_wifi_page(const nearic_setup_status_t *setup, bool change_network)
{
    if (wifi_view.panel != NULL && wifi_view.joined_at == setup->phone_joined_at &&
        wifi_view.change_network == change_network &&
        memcmp(&wifi_view.ap, &setup->ap, sizeof(wifi_view.ap)) == 0) {
        if (wifi_view.page == WIFI_WAIT && setup->phone == PHONE_SHOW_ADDRESS) {
            wifi_view.page = WIFI_PORTAL_QR;
            render_wifi_page();
        }
        return;
    }

    if (wifi_view.panel == NULL) {
        wifi_view.panel = wifi_container(lv_screen_active(), 320, 240);
        lv_obj_set_style_bg_color(wifi_view.panel, lv_color_hex(COLOR_CANVAS), 0);
        lv_obj_set_style_bg_opa(wifi_view.panel, LV_OPA_COVER, 0);
        wifi_view.content = wifi_container(wifi_view.panel, 320, 180);
        wifi_view.button = settings_action(wifi_view.panel, "", &nearic_wifi_action, 294, 44, wifi_page_clicked);
        lv_obj_set_pos(wifi_view.button, 13, 187);
        wifi_view.cancel = settings_action(wifi_view.panel, "Отмена", &nearic_wifi_action, 88, 44, cancel_wifi_change);
        lv_obj_set_pos(wifi_view.cancel, 219, 187);
        lv_obj_set_style_bg_opa(wifi_view.cancel, LV_OPA_TRANSP, 0);
    }
    wifi_view.ap = setup->ap;
    wifi_view.joined_at = setup->phone_joined_at;
    wifi_view.change_network = change_network;
    wifi_view.page = WIFI_JOIN_QR;
    if (setup->phone_joined_at) {
        wifi_view.page = setup->phone == PHONE_SHOW_ADDRESS ? WIFI_PORTAL_QR : WIFI_WAIT;
    }
    lv_obj_set_width(wifi_view.button, change_network ? 198 : 294);
    indicate(wifi_view.cancel, change_network && request_action != NULL);
    render_wifi_page();
}

static void show_volume(uint8_t value)
{
    lv_label_set_text_fmt(volume_value, "%u%%", (unsigned)value);
    lv_bar_set_value(volume_bar, value, LV_ANIM_OFF);
}

static void refresh_volume(lv_timer_t *timer)
{
    (void)timer;
    if (!lv_obj_has_flag(settings_panel, LV_OBJ_FLAG_HIDDEN) &&
        !lv_obj_has_flag(volume_card, LV_OBJ_FLAG_HIDDEN)) {
        uint8_t volume = nearic_audio_volume_level();
        if (lv_bar_get_value(volume_bar) != volume) {
            show_volume(volume);
        }
    }
}

static void open_settings(lv_event_t *event)
{
    (void)event;
    const bool volume_available = nearic_audio_volume_available();
    indicate(volume_card, volume_available);
    if (volume_available) {
        show_volume(nearic_audio_volume_level());
    }
    indicate(settings_panel, true);
}

static void close_settings(lv_event_t *event)
{
    (void)event;
    indicate(settings_panel, false);
}

static void settings_wifi(lv_event_t *event)
{
    close_settings(event);
    request_action(false);
}

static void change_volume(lv_event_t *event)
{
    const int step = lv_event_get_target(event) == volume_up ? 5 : -5;
    show_volume(nearic_audio_volume_adjust(step));
}

static void create_settings(lv_obj_t *screen)
{
    settings_button = settings_action(screen, LV_SYMBOL_SETTINGS, LV_FONT_DEFAULT, 44, 44, open_settings);
    lv_obj_align(settings_button, LV_ALIGN_TOP_RIGHT, -12, 4);
    indicate(settings_button, false);

    settings_panel = lv_obj_create(screen);
    lv_obj_remove_style_all(settings_panel);
    lv_obj_set_size(settings_panel, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(settings_panel, lv_color_hex(COLOR_CANVAS), 0);
    lv_obj_set_style_bg_opa(settings_panel, LV_OPA_COVER, 0);
    lv_obj_remove_flag(settings_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *back = settings_action(settings_panel, LV_SYMBOL_LEFT, LV_FONT_DEFAULT, 44, 44, close_settings);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 12, 6);
    lv_obj_t *title = create_label(settings_panel, &nearic_setup_bold, COLOR_TEXT);
    lv_label_set_text(title, "Настройки");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 68, 18);

    lv_obj_t *card = lv_obj_create(settings_panel);
    volume_card = card;
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, 296, 94);
    lv_obj_set_style_bg_color(card, lv_color_hex(COLOR_SURFACE), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(card, LV_ALIGN_TOP_LEFT, 12, 64);
    lv_obj_t *sound = create_label(card, LV_FONT_DEFAULT, COLOR_SOUND);
    lv_label_set_text(sound, LV_SYMBOL_VOLUME_MAX);
    lv_obj_align(sound, LV_ALIGN_TOP_LEFT, 15, 11);
    lv_obj_t *caption = create_label(card, &nearic_setup_bold, COLOR_TEXT);
    lv_label_set_text(caption, "Громкость");
    lv_obj_align(caption, LV_ALIGN_TOP_LEFT, 39, 9);
    volume_value = create_label(card, &nearic_setup_bold, COLOR_ACCENT);
    lv_obj_align(volume_value, LV_ALIGN_TOP_RIGHT, -15, 9);

    lv_obj_t *volume_down = settings_action(card, "-", &lv_font_montserrat_28, 44, 44, change_volume);
    lv_obj_align(volume_down, LV_ALIGN_BOTTOM_LEFT, 12, -9);
    volume_up = settings_action(card, "+", &lv_font_montserrat_28, 44, 44, change_volume);
    lv_obj_align(volume_up, LV_ALIGN_BOTTOM_RIGHT, -12, -9);
    volume_bar = lv_bar_create(card);
    lv_obj_set_size(volume_bar, 160, 8);
    lv_obj_set_style_bg_color(volume_bar, lv_color_hex(COLOR_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(volume_bar, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_radius(volume_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_radius(volume_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_bar_set_range(volume_bar, 0, NEARIC_VOLUME_MAX);
    lv_obj_align(volume_bar, LV_ALIGN_BOTTOM_MID, 0, -27);
    if (request_action != NULL) {
        lv_obj_t *wifi = settings_action(settings_panel, "Сменить сеть Wi-Fi", &nearic_setup_bold,
                                         296, 44, settings_wifi);
        lv_obj_align(wifi, LV_ALIGN_TOP_LEFT, 12, 170);
    }
    binding_label = create_label(settings_panel, &nearic_setup_regular, COLOR_MUTED);
    lv_obj_align(binding_label, LV_ALIGN_BOTTOM_MID, 0, -2);
    indicate(binding_label, false);
    indicate(settings_panel, false);
    lv_timer_create(refresh_volume, 200, NULL);
}

static void demo_wifi_action(void)
{
    if (request_action != NULL) {
        request_action(false);
    }
}

static void create_home(lv_obj_t *screen, const char *version)
{
    home_panel = lv_obj_create(screen);
    lv_obj_remove_style_all(home_panel);
    lv_obj_set_size(home_panel, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(home_panel, lv_color_hex(COLOR_CANVAS), 0);
    lv_obj_set_style_bg_opa(home_panel, LV_OPA_COVER, 0);
    lv_obj_remove_flag(home_panel, LV_OBJ_FLAG_SCROLLABLE);

    nearic_demo_ui_create(home_panel, version, request_action != NULL ? demo_wifi_action : NULL);
    indicate(home_panel, false);
}

static void render_home(nearic_registration_phase_t phase, bool service_reachable)
{
    nearic_demo_ui_set_connection(phase, service_reachable);
    lv_label_set_text(binding_label, phase == NEARIC_REGISTRATION_BOUND ? "Привязан к разговору" : "Готов к привязке");
    indicate(binding_label, service_reachable);
    indicate(home_panel, true);
}

static void use_setup_button(const char *title, bool secondary, bool cancel, bool compact)
{
    cancels_setup = cancel;
    indicate(setup_button, title != NULL && request_action != NULL);
    if (title == NULL) {
        return;
    }
    lv_obj_set_size(setup_button, compact ? 142 : 296, 44);
    lv_obj_align(setup_button, LV_ALIGN_TOP_LEFT, compact ? 166 : 12, compact ? 151 : 164);
    lv_obj_set_style_bg_color(setup_button, lv_color_hex(secondary ? COLOR_ACTION : COLOR_ACCENT), 0);
    lv_obj_set_style_text_color(setup_button_text, lv_color_hex(secondary ? COLOR_TEXT : COLOR_ON_ACCENT), 0);
    lv_label_set_text(setup_button_text, title);
}

static void hide_registration(void)
{
    explicit_bzero(rendered_code, sizeof(rendered_code));
    indicate(qr_frame, false);
    indicate(registration_code, false);
    indicate(registration_countdown, false);
    indicate(registration_hint, false);
    indicate(registration_address, false);
    indicate(renew_button, false);
    indicate(firmware_label, true);
    lv_obj_set_width(status_label, lv_pct(92));
    lv_obj_align(status_label, LV_ALIGN_TOP_LEFT, 12, 43);
}

static SemaphoreHandle_t s_flush_wait_sem;
static atomic_bool s_disp_flushing;

extern void __real_lv_display_flush_ready(lv_display_t *disp);

void IRAM_ATTR __wrap_lv_display_flush_ready(lv_display_t *disp)
{
    __real_lv_display_flush_ready(disp);
    atomic_store(&s_disp_flushing, false);
    SemaphoreHandle_t sem = s_flush_wait_sem;
    if (sem != NULL) {
        if (xPortInIsrContext()) {
            BaseType_t hpw = pdFALSE;
            xSemaphoreGiveFromISR(sem, &hpw);
            if (hpw == pdTRUE) {
                portYIELD_FROM_ISR();
            }
        } else {
            xSemaphoreGive(sem);
        }
    }
}

static void on_display_flush_start(lv_event_t *e)
{
    (void)e;
    atomic_store(&s_disp_flushing, true);
    if (s_flush_wait_sem != NULL) {
        (void)xSemaphoreTake(s_flush_wait_sem, 0);
    }
}

static void display_flush_wait_cb(lv_display_t *disp)
{
    (void)disp;
    if (s_flush_wait_sem == NULL) {
        return;
    }
    while (atomic_load(&s_disp_flushing)) {
        (void)xSemaphoreTake(s_flush_wait_sem, pdMS_TO_TICKS(5));
    }
}

/* ~60 FPS frame budget for display refresh, animations and touch polling (CONFIG_LV_DEF_REFR_PERIOD). */
#define NEARIC_LVGL_FRAME_MS 16U
/* A touch poll this soon after the previous controller read returns nothing new. */
#define NEARIC_TOUCH_COALESCE_US 12000

/* esp_lvgl_port advances LVGL time in timer_period_ms steps from an esp_timer callback. A tick
 * callback reads the same monotonic clock with 1 ms resolution, and LVGL then ignores the port's
 * lv_tick_inc() increments, so the two sources never fight. */
static uint32_t lvgl_tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static lv_indev_read_cb_t s_touch_read;
static int64_t s_touch_read_us;

static void coalesced_touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    s_touch_read(indev, data);
    s_touch_read_us = esp_timer_get_time();
}

/* The GT911 interrupt wakes the port task for every report, including the release, and those reads
 * always reach the controller. While a finger is down LVGL additionally polls on the indev timer;
 * skip a poll that would repeat an I2C read made less than 12 ms ago on the shared bus. */
static void touch_poll_timer_cb(lv_timer_t *timer)
{
    if (esp_timer_get_time() - s_touch_read_us < NEARIC_TOUCH_COALESCE_US) {
        return;
    }
    lv_indev_read((lv_indev_t *)lv_timer_get_user_data(timer));
}

static void tune_lvgl_timing(lv_display_t *disp)
{
    lv_tick_set_cb(lvgl_tick_ms);
    lv_timer_set_period(lv_display_get_refr_timer(disp), NEARIC_LVGL_FRAME_MS);
    lv_timer_set_period(lv_anim_get_timer(), NEARIC_LVGL_FRAME_MS);

    lv_indev_t *touch = bsp_display_get_input_dev();
    if (touch == NULL || s_touch_read != NULL) {
        return;
    }
    lv_timer_t *poll = lv_indev_get_read_timer(touch);
    lv_indev_read_cb_t read = lv_indev_get_read_cb(touch);
    if (poll == NULL || read == NULL || lv_indev_get_mode(touch) != LV_INDEV_MODE_EVENT) {
        return;
    }
    s_touch_read = read;
    lv_indev_set_read_cb(touch, coalesced_touch_read);
    lv_timer_set_period(poll, NEARIC_LVGL_FRAME_MS);
    lv_timer_set_cb(poll, touch_poll_timer_cb);
}

esp_err_t nearic_display_init(const char *version, nearic_wifi_setup_action_t action,
                              void (*renew_code)(void))
{
    if (s_flush_wait_sem == NULL) {
        s_flush_wait_sem = xSemaphoreCreateBinary();
        if (s_flush_wait_sem == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    bsp_display_cfg_t display_cfg = {
        .lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
        .buffer_size = BSP_LCD_H_RES * 30,
        .double_buffer = 1,
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
        },
    };
    display_cfg.lvgl_port_cfg.task_stack = 10240;
    display_cfg.lvgl_port_cfg.task_affinity = 0;
    lv_display_t *disp = bsp_display_start_with_config(&display_cfg);
    if (disp == NULL) {
        return ESP_FAIL;
    }
    if (!bsp_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    atomic_store(&s_disp_flushing, false);
    lv_display_add_event_cb(disp, on_display_flush_start, LV_EVENT_FLUSH_START, NULL);
    lv_display_set_flush_wait_cb(disp, display_flush_wait_cb);
    tune_lvgl_timing(disp);

    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(COLOR_CANVAS), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    request_action = action;
    request_renewal = renew_code;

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

    firmware_label = create_label(screen, LV_FONT_DEFAULT, COLOR_MUTED);
    lv_label_set_text_fmt(firmware_label, "Firmware %s", version);
    lv_obj_align(firmware_label, LV_ALIGN_BOTTOM_LEFT, 12, -8);

    qr_frame = lv_obj_create(screen);
    lv_obj_remove_style_all(qr_frame);
    lv_obj_set_size(qr_frame, 142, 142);
    lv_obj_align(qr_frame, LV_ALIGN_TOP_LEFT, 12, 40);
    lv_obj_set_style_bg_color(qr_frame, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(qr_frame, LV_OPA_COVER, 0);
    lv_obj_remove_flag(qr_frame, LV_OBJ_FLAG_SCROLLABLE);
    registration_qr = lv_qrcode_create(qr_frame);
    lv_qrcode_set_size(registration_qr, 110);
    lv_qrcode_set_dark_color(registration_qr, lv_color_black());
    lv_qrcode_set_light_color(registration_qr, lv_color_white());
    lv_obj_center(registration_qr);

    registration_code = create_label(screen, &lv_font_montserrat_28, COLOR_TEXT);
    lv_obj_set_width(registration_code, 142);
    lv_obj_align(registration_code, LV_ALIGN_TOP_LEFT, 166, 83);
    registration_countdown = create_label(screen, &nearic_setup_regular, COLOR_MUTED);
    lv_obj_align(registration_countdown, LV_ALIGN_TOP_LEFT, 166, 124);
    registration_hint = create_label(screen, &nearic_setup_regular, COLOR_MUTED);
    lv_label_set_text(registration_hint, "Верните телефон в интернет.");
    lv_obj_align(registration_hint, LV_ALIGN_TOP_LEFT, 12, 196);
    registration_address = create_label(screen, &nearic_setup_regular, COLOR_TEXT);
    lv_obj_set_width(registration_address, 296);
    lv_label_set_long_mode(registration_address, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_align(registration_address, LV_ALIGN_TOP_LEFT, 12, 217);

    renew_button = lv_button_create(screen);
    lv_obj_set_size(renew_button, 142, 44);
    lv_obj_align(renew_button, LV_ALIGN_TOP_LEFT, 166, 96);
    lv_obj_set_style_radius(renew_button, 11, 0);
    lv_obj_set_style_shadow_width(renew_button, 0, 0);
    lv_obj_set_style_bg_color(renew_button, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_t *renew = create_label(renew_button, &nearic_setup_bold, COLOR_ON_ACCENT);
    lv_label_set_text(renew, "Новый код");
    lv_obj_center(renew);
    if (renew_code != NULL) {
        lv_obj_add_event_cb(renew_button, renew_button_clicked, LV_EVENT_CLICKED, NULL);
    }
    hide_registration();
    create_home(screen, version);
    create_settings(screen);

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

    close_wifi_view();
    hide_registration();
    lv_label_set_text(status_label, status);
    nearic_demo_ui_hide_overlays();
    indicate(home_panel, false);
    indicate(binding_label, false);
    lv_obj_add_flag(setup_button, LV_OBJ_FLAG_HIDDEN);
    indicate(settings_button, false);
    indicate(settings_panel, false);
    bsp_display_unlock();
    return ESP_OK;
}

esp_err_t nearic_display_wifi(const nearic_setup_status_t *setup, bool online, bool configured, bool awaiting_ip)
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
    hide_registration();
    nearic_demo_ui_hide_overlays();
    indicate(home_panel, false);
    indicate(binding_label, false);
    const bool accepts_phone = setup->phase == NEARIC_SETUP_READY || setup->phase == NEARIC_SETUP_SCANNING ||
                               setup->phase == NEARIC_SETUP_RETRY;
    if (accepts_phone && setup->phone != PHONE_PAGE_ACTIVE && setup->ap.ssid[0] &&
        setup->ap.password[0] && setup->ap.address[0]) {
        indicate(settings_panel, false);
        show_wifi_page(setup, configured);
        bsp_display_unlock();
        return ESP_OK;
    }
    close_wifi_view();
    switch (setup->phase) {
    case NEARIC_SETUP_SCANNING:
    case NEARIC_SETUP_READY:
    case NEARIC_SETUP_RETRY:
        title = "Настройка Wi-Fi";
        description = setup->phone == PHONE_PAGE_ACTIVE ? "Продолжите на телефоне" :
                                                        "Открываем временную сеть";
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
        if (awaiting_ip) {
            description = "Ждём IP-адрес от роутера";
        }
        break;
    }

    lv_label_set_text(icon, warning ? LV_SYMBOL_WARNING : LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(icon, lv_color_hex(warning ? COLOR_WARNING : COLOR_NETWORK), 0);
    lv_label_set_text(heading, title);
    lv_label_set_text(status_label, description);
    lv_obj_set_style_text_line_space(status_label, 13, 0);
    lv_obj_set_style_text_color(status_label, lv_color_hex(COLOR_MUTED), 0);

    use_setup_button(button, cancel, cancel, false);
    const bool setting_up = setup->phase >= NEARIC_SETUP_OPENING && setup->phase <= NEARIC_SETUP_CLOSING;
    indicate(settings_button, !setting_up && nearic_audio_volume_available());
    if (setting_up) {
        indicate(settings_panel, false);
    }
    bsp_display_unlock();
    return ESP_OK;
}

static const char *join_description(nearic_join_status_t join)
{
    switch (join.step) {
    case NEARIC_JOIN_WORKER: return "Служба подключения не запущена";
    case NEARIC_JOIN_CLOCK_INIT: return join.failed ? "Не удалось запустить проверку времени" : "Готовим проверку времени";
    case NEARIC_JOIN_CLOCK_DNS: return join.failed ? "Не найден адрес службы времени" : "Ищем службу времени";
    case NEARIC_JOIN_CLOCK_SOCKET: return join.failed ? "Не удалось открыть соединение UDP" : "Подключаемся к службе времени";
    case NEARIC_JOIN_CLOCK_SEND: return join.failed ? "Не удалось отправить запрос времени" : "Отправляем запрос времени";
    case NEARIC_JOIN_CLOCK_REPLY: return join.failed ? "Нет ответа от службы времени" : "Ждём ответ службы времени";
    case NEARIC_JOIN_CLOCK_LATE: return "Ответ службы времени пришёл поздно";
    case NEARIC_JOIN_CLOCK_VERIFY: return join.failed ? "Ответ службы времени не прошёл проверку" : "Проверяем ответ службы времени";
    case NEARIC_JOIN_CLOCK_ACCURACY: return join.failed ? "Время вне допустимых границ" : "Проверяем точность времени";
    case NEARIC_JOIN_CLOCK_INSTALL: return join.failed ? "Не удалось установить время" : "Устанавливаем время";
    case NEARIC_JOIN_IDENTITY: return join.failed ? "Не удалось прочитать ключ колонки" : "Проверяем ключ колонки";
    case NEARIC_JOIN_CHALLENGE: return join.failed ? "Не получен запрос проверки ключа" : "Запрашиваем проверку ключа";
    case NEARIC_JOIN_PROOF: return join.failed ? "Не удалось подписать запрос Nearic" : "Подписываем запрос Nearic";
    case NEARIC_JOIN_ACCESS: return join.failed ? "Не удалось получить доступ колонки" : "Получаем доступ колонки";
    case NEARIC_JOIN_CODE: return join.failed ? "Не удалось связаться с Nearic" : "Подключаемся к Nearic";
    case NEARIC_JOIN_UPDATE: return "Обновляем прошивку";
    case NEARIC_JOIN_PENDING: return "Nearic пока не выдал код";
    case NEARIC_JOIN_DENIED: return "Доступ колонки отозван";
    default: return "Подключаемся к Nearic";
    }
}

esp_err_t nearic_display_registration(const nearic_registration_t *registration, const char *url,
                                      bool service_reachable, nearic_join_status_t join)
{
    if (status_label == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!bsp_display_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    close_wifi_view();
    hide_registration();
    if (registration->phase >= NEARIC_REGISTRATION_REGISTERED) {
        indicate(settings_button, false);
        use_setup_button(NULL, false, false, false);
        render_home(registration->phase, service_reachable);
        bsp_display_unlock();
        return ESP_OK;
    }
    if (!lv_obj_has_flag(home_panel, LV_OBJ_FLAG_HIDDEN)) {
        nearic_demo_ui_hide_overlays();
        indicate(settings_panel, false);
    }
    indicate(home_panel, false);
    indicate(binding_label, false);
    const bool ready = registration->phase == NEARIC_REGISTRATION_CODE_READY;
    const bool expired = registration->phase == NEARIC_REGISTRATION_CODE_EXPIRED;
    indicate(settings_button, !ready && !expired && nearic_audio_volume_available());
    lv_label_set_text(icon, expired ? LV_SYMBOL_WARNING : LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(icon, lv_color_hex(expired ? COLOR_WARNING : COLOR_NETWORK), 0);
    lv_obj_set_style_text_color(status_label, lv_color_hex(expired ? COLOR_WARNING : COLOR_MUTED), 0);
    lv_obj_set_style_text_line_space(status_label, 0, 0);

    if ((ready || expired) && url != NULL) {
        lv_label_set_text(heading, "Добавьте Nearic");
        if (qr_url != url && lv_qrcode_update(registration_qr, url, strlen(url)) == LV_RESULT_OK) {
            qr_url = url;
        }
        indicate(qr_frame, qr_url == url);
        indicate(firmware_label, false);
        indicate(registration_hint, true);
        lv_label_set_text_static(registration_address, url + sizeof("https://") - 1);
        indicate(registration_address, true);
        lv_obj_set_width(status_label, 142);
        lv_obj_align(status_label, LV_ALIGN_TOP_LEFT, 166, ready ? 45 : 64);
        lv_label_set_text(status_label, ready ? "Код подтверждения" : "Код истёк");
        if (ready) {
            bool compact_code = strlen(registration->code) == 6 &&
                                strspn(registration->code, "0123456789") == 6;
            if (compact_code) {
                snprintf(rendered_code, sizeof(rendered_code), "%.3s %s",
                         registration->code, registration->code + 3);
            } else {
                memcpy(rendered_code, registration->code, sizeof(rendered_code));
            }
            lv_obj_set_style_text_font(registration_code,
                                       compact_code ? &lv_font_montserrat_28 : &nearic_setup_bold, 0);
            lv_label_set_text_static(registration_code, rendered_code);
            lv_label_set_text_fmt(registration_countdown, "Ещё %" PRIu32 ":%02" PRIu32,
                                  registration->remaining_seconds / 60, registration->remaining_seconds % 60);
            indicate(registration_code, true);
            indicate(registration_countdown, true);
        } else {
            indicate(renew_button, request_renewal != NULL);
        }
        use_setup_button("Сменить сеть", true, false, true);
    } else {
        lv_label_set_text(heading, "Wi-Fi подключён");
        lv_label_set_text(status_label, join_description(join));
        lv_obj_set_style_text_color(status_label, lv_color_hex(join.failed ? COLOR_WARNING : COLOR_MUTED), 0);
        use_setup_button("Сменить сеть Wi-Fi", false, false, false);
    }
    bsp_display_unlock();
    return ESP_OK;
}
