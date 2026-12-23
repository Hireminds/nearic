#include "box_ui.h"
#include <stdio.h>
#include <string.h>
#include "box_icons.inc"

static void fill(lv_obj_t *obj, uint32_t color, lv_style_selector_t part)
{
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), part);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, part);
}

static lv_obj_t *container(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_gap(obj, BOX_SPACE_GAP, 0);
    return obj;
}

// Smooth C1 raised-wave in fixed point: input t in [0..1000), returns 0..1000 (0 -> 1000 -> 0).
static int32_t wave01(uint32_t t_permille)
{
    int32_t x = (int32_t)(t_permille % 1000U);
    int32_t tri = x < 500 ? (x * 2) : ((1000 - x) * 2);
    return (int32_t)(((int64_t)tri * tri * (3000 - 2 * tri)) / 1000000);
}

static void start_phase_anim(lv_obj_t *obj, uint32_t period_ms, lv_anim_exec_xcb_t exec_cb)
{
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, obj);
    lv_anim_set_values(&anim, 0, (int32_t)period_ms);
    lv_anim_set_duration(&anim, period_ms);
    lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&anim, exec_cb);
    lv_anim_start(&anim);
}

lv_obj_t *box_row(lv_obj_t *parent)
{
    lv_obj_t *row = container(parent);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return row;
}

lv_obj_t *box_stack(lv_obj_t *parent)
{
    lv_obj_t *stack = container(parent);
    lv_obj_set_flex_flow(stack, LV_FLEX_FLOW_COLUMN);
    return stack;
}

lv_obj_t *box_card(lv_obj_t *parent)
{
    lv_obj_t *card = box_stack(parent);
    lv_obj_set_width(card, lv_pct(100));
    fill(card, BOX_COLORS_SURFACE, 0);
    lv_obj_set_style_radius(card, BOX_RADIUS_PANEL, 0);
    lv_obj_set_style_pad_hor(card, BOX_SPACE_INSET, 0);
    lv_obj_set_style_pad_ver(card, BOX_SPACE_INLINE, 0);
    return card;
}

lv_obj_t *box_text(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    return label;
}

lv_obj_t *box_title(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = box_text(parent, text, font, color);
    lv_obj_set_style_text_letter_space(label, BOX_TITLE_SPACING, 0);
    return label;
}

lv_obj_t *box_icon(lv_obj_t *parent, const char *name, box_icon_size_t size, uint32_t color)
{
    if (!name || (unsigned)size > BOX_LARGE) return NULL;
    for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++) {
        if (strcmp(name, icons[i].name) != 0) continue;
        lv_obj_t *image = lv_image_create(parent);
        lv_image_set_src(image, &icons[i].sizes[size]);
        lv_obj_set_style_image_recolor(image, lv_color_hex(color), 0);
        lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, 0);
        lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
        return image;
    }
    return NULL;
}

static void interactive(lv_obj_t *obj)
{
    lv_obj_set_style_opa(obj, BOX_OPACITY_DISABLED, LV_STATE_DISABLED);
    lv_obj_set_style_outline_color(obj, lv_color_hex(BOX_COLORS_FOCUS), LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_width(obj, BOX_SIZE_FOCUS, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_opa(obj, LV_OPA_80, LV_STATE_PRESSED);
}

void box_pressed_fill(lv_obj_t *obj, uint32_t color)
{
    lv_obj_set_style_opa(obj, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_STATE_PRESSED);
}

static uint32_t foreground(box_variant_t variant)
{
    switch (variant) {
        case BOX_PRIMARY: return BOX_COLORS_ON_ACCENT;
        case BOX_TINTED: return BOX_COLORS_ACCENT;
        case BOX_DESTRUCTIVE: return BOX_COLORS_ON_DESTRUCTIVE;
        case BOX_SECONDARY: return BOX_COLORS_ON_ACTION;
        default: return BOX_COLORS_MUTED;
    }
}

static void surface(lv_obj_t *obj, box_variant_t variant, uint32_t secondary)
{
    switch (variant) {
        case BOX_PRIMARY: fill(obj, BOX_COLORS_ACCENT, 0); break;
        case BOX_SECONDARY: fill(obj, secondary, 0); break;
        case BOX_TINTED:
            fill(obj, BOX_COLORS_ACCENT_SURFACE, 0);
            lv_obj_set_style_border_width(obj, 1, 0);
            lv_obj_set_style_border_color(obj, lv_color_hex(BOX_COLORS_ACCENT), 0);
            lv_obj_set_style_border_opa(obj, LV_OPA_30, 0);
            break;
        case BOX_DESTRUCTIVE: fill(obj, BOX_COLORS_DESTRUCTIVE, 0); break;
        case BOX_QUIET: break;
    }
}

static lv_obj_t *control(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_button_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, LV_SIZE_CONTENT, BOX_SIZE_TOUCH);
    lv_obj_set_style_min_width(obj, BOX_SIZE_TOUCH, 0);
    lv_obj_set_style_radius(obj, BOX_RADIUS_CONTROL, 0);
    interactive(obj);
    return obj;
}

lv_obj_t *box_button(lv_obj_t *parent, const char *text, const lv_font_t *font, box_variant_t variant)
{
    lv_obj_t *button = control(parent);
    surface(button, variant, BOX_COLORS_ACTION);
    lv_obj_set_style_pad_hor(button, BOX_SPACE_INSET, 0);
    lv_obj_center(box_text(button, text, font, foreground(variant)));
    return button;
}

bool box_action_icon(lv_obj_t *action, const char *name, bool leading, uint32_t color)
{
    lv_obj_t *label = lv_obj_get_child(action, 0);
    lv_obj_t *icon = box_icon(action, name, BOX_SMALL, color);
    if (!icon) return false;
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_decor(label, LV_TEXT_DECOR_NONE, 0);
    if (leading) lv_obj_move_to_index(icon, 0);
    lv_obj_set_flex_flow(action, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_gap(action, BOX_SPACE_GAP, 0);
    lv_obj_set_flex_align(action, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return true;
}

lv_obj_t *box_icon_button_sized(lv_obj_t *parent, const char *name, box_icon_size_t size, box_variant_t variant)
{
    lv_obj_t *button = control(parent);
    lv_obj_set_size(button, BOX_SIZE_TOUCH, BOX_SIZE_TOUCH);
    lv_obj_t *face = container(button);
    lv_obj_set_size(face, BOX_SIZE_CONTROL, BOX_SIZE_CONTROL);
    lv_obj_set_style_radius(face, LV_RADIUS_CIRCLE, 0);
    surface(face, variant, BOX_COLORS_CONTROL);
    lv_obj_center(face);
    lv_obj_t *icon = box_icon(face, name, size, foreground(variant));
    if (!icon) {
        lv_obj_delete(button);
        return NULL;
    }
    lv_obj_center(icon);
    return button;
}

lv_obj_t *box_icon_button(lv_obj_t *parent, const char *name, box_variant_t variant)
{
    return box_icon_button_sized(parent, name, BOX_LARGE, variant);
}

lv_obj_t *box_link(lv_obj_t *parent, const char *text, const lv_font_t *font)
{
    lv_obj_t *button = control(parent);
    lv_obj_t *label = box_text(button, text, font, BOX_COLORS_INFO);
    lv_obj_set_style_text_decor(label, LV_TEXT_DECOR_UNDERLINE, 0);
    lv_obj_center(label);
    return button;
}

lv_obj_t *box_status(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *row = box_row(parent);
    lv_obj_t *dot = container(row);
    lv_obj_set_size(dot, BOX_SIZE_INDICATOR, BOX_SIZE_INDICATOR);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    if (color == BOX_COLORS_MUTED) {
        lv_obj_set_style_border_width(dot, 1, 0);
        lv_obj_set_style_border_color(dot, lv_color_hex(color), 0);
    } else {
        fill(dot, color, 0);
    }
    box_text(row, text, font, color);
    return row;
}

lv_obj_t *box_badge(lv_obj_t *parent, int32_t count, int32_t max_count,
                    box_badge_tone_t tone, bool outlined, bool show_zero,
                    const lv_font_t *font)
{
    if (!font) return NULL;
    if (count <= 0 && !show_zero) return NULL;
    int32_t limit = max_count > 0 ? max_count : 99;
    int32_t clamped = count < 0 ? 0 : count;
    char buf[16];
    if (clamped > limit) snprintf(buf, sizeof buf, "%d+", (int)limit);
    else snprintf(buf, sizeof buf, "%d", (int)clamped);

    uint32_t bg = BOX_COLORS_ACCENT;
    uint32_t fg = BOX_COLORS_ON_ACCENT;
    if (tone == BOX_BADGE_NEUTRAL) {
        bg = BOX_COLORS_ACTION;
        fg = BOX_COLORS_ON_ACTION;
    } else if (tone == BOX_BADGE_ERROR) {
        bg = BOX_COLORS_DESTRUCTIVE;
        fg = BOX_COLORS_ON_DESTRUCTIVE;
    }

    // Use a solid canvas backing pill when outlined so the inner badge blends
    // directly over opaque pixels with no semi-transparent outline seam.
    lv_obj_t *host = parent;
    lv_obj_t *outer = NULL;
    if (outlined) {
        outer = container(parent);
        lv_obj_set_size(outer, LV_SIZE_CONTENT, 22);
        lv_obj_set_style_min_width(outer, 22, 0);
        lv_obj_set_style_pad_all(outer, 2, 0);
        lv_obj_set_style_radius(outer, LV_RADIUS_CIRCLE, 0);
        fill(outer, BOX_COLORS_CANVAS, 0);
        host = outer;
    }

    lv_obj_t *pill = container(host);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, 18);
    lv_obj_set_style_min_width(pill, 18, 0);
    lv_obj_set_style_pad_hor(pill, strlen(buf) > 1 ? 5 : 0, 0);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    fill(pill, bg, 0);

    lv_obj_t *num = box_text(pill, buf, font, fg);
    lv_obj_center(num);

    return outer ? outer : pill;
}

void box_activity_dots_set_phase(lv_obj_t *dots, uint32_t phase_ms)
{
    if (!dots) return;
    uint32_t count = lv_obj_get_child_count(dots);
    for (uint32_t i = 0; i < count && i < 3; ++i) {
        lv_obj_t *dot = lv_obj_get_child(dots, (int32_t)i);
        uint32_t shifted = (phase_ms + (2U - i) * 220U) % 1400U;
        int32_t level = shifted < 900U ? wave01((shifted * 1000U) / 900U) : 0;
        lv_opa_t opa = (lv_opa_t)(76 + (level * (255 - 76)) / 1000);
        lv_obj_set_style_bg_opa(dot, opa, 0);
    }
}

static void activity_dots_anim_cb(void *var, int32_t value)
{
    box_activity_dots_set_phase((lv_obj_t *)var, (uint32_t)value);
}

lv_obj_t *box_activity_dots(lv_obj_t *parent, bool active, uint32_t color)
{
    lv_obj_t *dots = container(parent);
    lv_obj_set_size(dots, 20, 12);
    lv_obj_set_flex_flow(dots, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dots, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(dots, 4, 0);
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *dot = container(dots);
        lv_obj_set_size(dot, 4, 4);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        fill(dot, color, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_90, 0);
    }
    if (active) {
        box_activity_dots_set_phase(dots, 0);
        start_phase_anim(dots, 1400, activity_dots_anim_cb);
    }
    return dots;
}

lv_obj_t *box_switch(lv_obj_t *parent, bool checked)
{
    lv_obj_t *toggle = lv_switch_create(parent);
    lv_obj_remove_style_all(toggle);
    lv_obj_set_size(toggle, BOX_SIZE_SWITCH_TRACK_WIDTH, BOX_SIZE_THUMB + 2 * BOX_SIZE_SWITCH_PAD);
    lv_obj_set_ext_click_area(toggle, BOX_SIZE_TOUCH / 2 - BOX_SIZE_THUMB / 2 - BOX_SIZE_SWITCH_PAD);
    fill(toggle, BOX_COLORS_TRACK, 0);
    fill(toggle, BOX_COLORS_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    fill(toggle, BOX_COLORS_TEXT, LV_PART_KNOB);
    fill(toggle, BOX_COLORS_ON_ACCENT, LV_PART_KNOB | LV_STATE_CHECKED);
    lv_obj_set_style_radius(toggle, BOX_RADIUS_SWITCH_TRACK, 0);
    lv_obj_set_style_radius(toggle, BOX_RADIUS_SWITCH_TRACK, LV_PART_INDICATOR);
    lv_obj_set_style_radius(toggle, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(toggle, -BOX_SIZE_SWITCH_PAD, LV_PART_KNOB);
    lv_obj_set_state(toggle, LV_STATE_CHECKED, checked);
    interactive(toggle);
    return toggle;
}

static void track(lv_obj_t *bar)
{
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, lv_pct(100), BOX_SIZE_TRACK);
    fill(bar, BOX_COLORS_TRACK, LV_PART_MAIN);
    fill(bar, BOX_COLORS_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, BOX_RADIUS_TRACK, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, BOX_RADIUS_TRACK, LV_PART_INDICATOR);
}

lv_obj_t *box_slider(lv_obj_t *parent, int32_t steps, int32_t index)
{
    if (steps < 1) return NULL;
    lv_obj_t *slider = lv_slider_create(parent);
    track(slider);
    fill(slider, BOX_COLORS_TEXT, LV_PART_KNOB);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, (BOX_SIZE_THUMB - BOX_SIZE_TRACK) / 2, LV_PART_KNOB);
    lv_obj_set_ext_click_area(slider, (BOX_SIZE_TOUCH - BOX_SIZE_TRACK) / 2);
    lv_slider_set_range(slider, 0, steps);
    lv_slider_set_value(slider, index, LV_ANIM_OFF);
    interactive(slider);
    return slider;
}

lv_obj_t *box_progress(lv_obj_t *parent, int32_t maximum, int32_t value)
{
    lv_obj_t *bar = lv_bar_create(parent);
    track(bar);
    if (maximum > 0) {
        lv_bar_set_range(bar, 0, maximum);
        lv_bar_set_value(bar, value, LV_ANIM_OFF);
    } else {
        // A centred segment distinguishes unknown duration from zero.
        lv_bar_set_mode(bar, LV_BAR_MODE_RANGE);
        lv_bar_set_range(bar, 0, 3);
        lv_bar_set_value(bar, 2, LV_ANIM_OFF);
        lv_bar_set_start_value(bar, 1, LV_ANIM_OFF);
    }
    return bar;
}

lv_obj_t *box_network(lv_obj_t *parent, const char *ssid, bool online,
                      const lv_font_t *body, const lv_font_t *caption)
{
    lv_obj_t *card = box_card(parent);
    lv_obj_set_style_min_height(card, BOX_SIZE_TOUCH, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    box_icon(card, "wifi", BOX_REGULAR, online ? BOX_COLORS_NETWORK : BOX_COLORS_MUTED);
    box_text(card, "Wi-Fi", body, BOX_COLORS_TEXT);
    lv_obj_t *value = box_text(card, online ? ssid : "Вне сети", caption, BOX_COLORS_MUTED);
    lv_obj_set_flex_grow(value, 1);
    lv_obj_set_height(value, lv_font_get_line_height(caption));
    lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(value, LV_LABEL_LONG_MODE_DOTS);
    return card;
}

box_decisions_t box_decisions(lv_obj_t *parent, const lv_font_t *font,
                              const char *secondary, const char *primary,
                              box_variant_t secondary_variant, box_variant_t primary_variant)
{
    box_decisions_t result = {.row = box_row(parent)};
    lv_obj_set_width(result.row, lv_pct(100));
    lv_obj_set_flex_flow(result.row, LV_FLEX_FLOW_ROW);
    result.secondary = box_button(result.row, secondary, font, secondary_variant);
    result.primary = box_button(result.row, primary, font, primary_variant);
    lv_obj_set_flex_grow(result.secondary, secondary_variant == BOX_PRIMARY ? 7 : 5);
    lv_obj_set_flex_grow(result.primary, primary_variant == BOX_PRIMARY ? 7 : 5);
    for (int i = 0; i < 2; ++i) {
        lv_obj_t *button = i ? result.primary : result.secondary;
        lv_obj_set_style_pad_hor(button, BOX_SPACE_COMPACT, 0);
        lv_obj_t *label = lv_obj_get_child(button, 0);
        lv_obj_set_width(label, lv_pct(100));
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    }
    return result;
}

static void orb_ext_draw_cb(lv_event_t *e)
{
    lv_event_set_ext_draw_size(e, 12);
}

void box_orb_set_phase(lv_obj_t *orb, uint32_t phase_ms)
{
    if (!orb || lv_obj_get_child_count(orb) < 2) return;
    lv_obj_t *ring = lv_obj_get_child(orb, 0);
    lv_obj_t *face = lv_obj_get_child(orb, 1);
    uint32_t t = phase_ms % 2600U;
    if (t < 1500U) {
        int32_t p = (int32_t)((t * 1000U) / 1500U);
        int32_t inv = 1000 - p;
        int32_t ease = 1000 - (inv * inv) / 1000;
        int32_t dia = (BOX_SIZE_CONTROL + (14 * ease) / 1000) & ~1;
        lv_opa_t ring_opa = 0;
        if (t < 240U) {
            ring_opa = (lv_opa_t)((t * 170U) / 240U);
        } else {
            ring_opa = (lv_opa_t)(((1500U - t) * 170U) / (1500U - 240U));
        }
        int32_t rim_boost = wave01((t * 1000U) / 1500U);
        lv_opa_t face_border = (lv_opa_t)(LV_OPA_30 + (rim_boost * 96) / 1000);
        lv_obj_set_size(ring, dia, dia);
        lv_obj_center(ring);
        lv_obj_set_style_border_opa(ring, ring_opa, 0);
        lv_obj_set_style_border_opa(face, face_border, 0);
    } else {
        lv_obj_set_size(ring, BOX_SIZE_CONTROL, BOX_SIZE_CONTROL);
        lv_obj_center(ring);
        lv_obj_set_style_border_opa(ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_opa(face, LV_OPA_30, 0);
    }
}

static void orb_anim_cb(void *var, int32_t value)
{
    box_orb_set_phase((lv_obj_t *)var, (uint32_t)value);
}

lv_obj_t *box_orb_ex(lv_obj_t *parent, const char *icon_name, box_icon_size_t icon_size,
                     int32_t count, bool pulse, const lv_font_t *badge_font)
{
    lv_obj_t *button = box_icon_button_sized(parent, icon_name, icon_size, BOX_TINTED);
    if (!button) return NULL;
    lv_obj_set_style_radius(button, 0, 0);
    lv_obj_add_flag(button, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_add_event_cb(button, orb_ext_draw_cb, LV_EVENT_REFR_EXT_DRAW_SIZE, NULL);
    lv_obj_refresh_ext_draw_size(button);

    // Expanding pulse ring lives behind face (child index 0).
    lv_obj_t *ring = container(button);
    lv_obj_set_size(ring, BOX_SIZE_CONTROL, BOX_SIZE_CONTROL);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ring, 1, 0);
    lv_obj_set_style_border_color(ring, lv_color_hex(BOX_COLORS_ACCENT), 0);
    lv_obj_set_style_border_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_center(ring);
    lv_obj_move_to_index(ring, 0);

    if (count > 0 && badge_font) {
        lv_obj_t *badge = box_badge(button, count, 99, BOX_BADGE_ACCENT, true, false, badge_font);
        if (badge) {
            int32_t dx = count > 99 ? 8 : count > 9 ? 5 : 2;
            lv_obj_align(badge, LV_ALIGN_TOP_RIGHT, dx, -2);
        }
    }
    if (pulse) {
        box_orb_set_phase(button, 240);
        start_phase_anim(button, 2600, orb_anim_cb);
    }
    return button;
}

lv_obj_t *box_orb(lv_obj_t *parent, const char *icon_name, int32_t count, const lv_font_t *badge_font)
{
    box_icon_size_t icon_size = (icon_name && strcmp(icon_name, "message") == 0) ? BOX_REGULAR : BOX_LARGE;
    return box_orb_ex(parent, icon_name, icon_size, count, false, badge_font);
}

static const uint8_t default_voice_heights[BOX_VOICE_BARS] = {6, 12, 18, 22, 15, 24, 17, 11, 6};
static const lv_opa_t default_voice_opa[BOX_VOICE_BARS] = {150, 195, 232, 255, 255, 255, 232, 195, 150};
static const uint16_t voice_periods[BOX_VOICE_BARS] = {860, 720, 820, 660, 940, 740, 880, 700, 920};
static const uint16_t voice_offsets[BOX_VOICE_BARS] = {0, 180, 420, 260, 540, 120, 380, 620, 220};

static void voice_open_apply_phase(lv_obj_t *open, uint32_t phase_ms)
{
    if (!open) return;
    uint32_t count = lv_obj_get_child_count(open);
    for (uint32_t i = 0; i < count && i < BOX_VOICE_BARS; ++i) {
        lv_obj_t *bar = lv_obj_get_child(open, (int32_t)i);
        uint32_t p = voice_periods[i];
        uint32_t t = ((phase_ms + voice_offsets[i]) % p) * 1000U / p;
        int32_t w = wave01(t); // 0..1000
        int32_t scale = 360 + (w * 640) / 1000; // 36%..100%
        int32_t h = (default_voice_heights[i] * scale + 500) / 1000;
        if (h < 4) h = 4;
        if (h > 24) h = 24;
        lv_obj_set_height(bar, h);
    }
}

static void voice_anim_cb(void *var, int32_t value)
{
    voice_open_apply_phase((lv_obj_t *)var, (uint32_t)value);
}

box_voice_bar_t box_voice_bar(lv_obj_t *parent)
{
    box_voice_bar_t result = {0};
    result.row = container(parent);
    lv_obj_set_size(result.row, lv_pct(100), BOX_SIZE_PRIMARY);
    lv_obj_set_flex_flow(result.row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(result.row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(result.row, BOX_SPACE_COMPACT, 0);

    result.open = control(result.row);
    lv_obj_set_flex_grow(result.open, 1);
    lv_obj_set_height(result.open, BOX_SIZE_TOUCH);
    lv_obj_set_style_pad_left(result.open, BOX_SIZE_TOUCH, 0);
    lv_obj_set_flex_flow(result.open, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(result.open, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(result.open, 4, 0);

    for (int i = 0; i < BOX_VOICE_BARS; ++i) {
        lv_obj_t *bar = container(result.open);
        lv_obj_set_size(bar, 3, default_voice_heights[i]);
        lv_obj_set_style_radius(bar, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(bar, lv_color_hex(BOX_COLORS_ACCENT), 0);
        lv_obj_set_style_bg_opa(bar, default_voice_opa[i], 0);
        result.bars[i] = bar;
    }

    result.stop = box_icon_button_sized(result.row, "stop", BOX_SMALL, BOX_SECONDARY);
    return result;
}

void box_voice_bar_set_playing(const box_voice_bar_t *bar, bool playing)
{
    if (!bar || !bar->open) return;
    lv_anim_delete(bar->open, voice_anim_cb);
    if (playing) {
        // Common cycle long enough for smooth continuous animation on hardware.
        start_phase_anim(bar->open, 60000, voice_anim_cb);
    } else {
        for (int i = 0; i < BOX_VOICE_BARS; ++i) {
            if (bar->bars[i]) lv_obj_set_height(bar->bars[i], default_voice_heights[i]);
        }
    }
}

void box_voice_bar_set_levels(const box_voice_bar_t *bar, const uint8_t levels[BOX_VOICE_BARS])
{
    if (!bar || !levels) return;
    if (bar->open) lv_anim_delete(bar->open, voice_anim_cb);
    for (int i = 0; i < BOX_VOICE_BARS; ++i) {
        if (!bar->bars[i]) continue;
        int32_t h = levels[i];
        if (h < 4) h = 4;
        if (h > 24) h = 24;
        lv_obj_set_height(bar->bars[i], h);
    }
}

void box_voice_bar_set_phase(const box_voice_bar_t *bar, uint32_t phase_ms)
{
    if (!bar || !bar->open) return;
    voice_open_apply_phase(bar->open, phase_ms);
}

void box_waiting_pill_set_phase(lv_obj_t *pill_btn, uint32_t phase_ms)
{
    if (!pill_btn || lv_obj_get_child_count(pill_btn) < 1) return;
    lv_obj_t *pill = lv_obj_get_child(pill_btn, 0);
    if (!pill || lv_obj_get_child_count(pill) < 1) return;
    lv_obj_t *lead = lv_obj_get_child(pill, 0);
    if (lv_obj_get_child_count(lead) == 3) {
        box_activity_dots_set_phase(lead, phase_ms);
    } else {
        int32_t w = wave01(((phase_ms % 2400U) * 1000U) / 2400U);
        lv_opa_t opa = (lv_opa_t)(135 + (w * (255 - 135)) / 1000);
        lv_obj_set_style_bg_opa(lead, opa, 0);
    }
}

static void waiting_dot_anim_cb(void *var, int32_t value)
{
    box_waiting_pill_set_phase((lv_obj_t *)var, (uint32_t)value);
}

lv_obj_t *box_waiting_pill(lv_obj_t *parent, const char *label, const char *working_label,
                           const lv_font_t *control_font, const lv_font_t *label_font)
{
    if (!label || !*label || !control_font || !label_font) return NULL;
    lv_obj_t *button = control(parent);
    lv_obj_set_size(button, LV_SIZE_CONTENT, BOX_SIZE_TOUCH);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);

    lv_obj_t *pill = container(button);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, BOX_SIZE_CONTROL);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, lv_color_mix(lv_color_hex(BOX_COLORS_SURFACE), lv_color_hex(BOX_COLORS_CANVAS), LV_OPA_80), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(BOX_COLORS_TEXT), 0);
    lv_obj_set_style_border_opa(pill, 28, 0);
    lv_obj_set_style_pad_left(pill, 13, 0);
    lv_obj_set_style_pad_right(pill, 10, 0);
    lv_obj_set_flex_flow(pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(pill, 6, 0);
    lv_obj_center(pill);

    if (working_label && *working_label) {
        box_activity_dots(pill, true, BOX_COLORS_ACCENT);
        box_text(pill, working_label, label_font, BOX_COLORS_MUTED);
        box_text(pill, "·", label_font, BOX_COLORS_MUTED);
    } else {
        lv_obj_t *dot = container(pill);
        lv_obj_set_size(dot, 6, 6);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        fill(dot, BOX_COLORS_ACCENT, 0);
        start_phase_anim(button, 2400, waiting_dot_anim_cb);
    }

    box_text(pill, label, control_font, BOX_COLORS_TEXT);
    box_icon(pill, "next", BOX_SMALL, BOX_COLORS_MUTED);
    return button;
}

lv_obj_t *box_page_dots(lv_obj_t *parent, int32_t count, int32_t active, int32_t accent_index)
{
    if (count < 1) return NULL;
    lv_obj_t *row = container(parent);
    lv_obj_set_size(row, LV_SIZE_CONTENT, BOX_SIZE_TOUCH);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(row, BOX_SPACE_GAP, 0);

    for (int32_t i = 0; i < count; ++i) {
        lv_obj_t *dot = container(row);
        int32_t dia = (i == active) ? 8 : (i == accent_index) ? 7 : 6;
        lv_obj_set_size(dot, dia, dia);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        uint32_t color = (i == active) ? BOX_COLORS_TEXT
                       : (i == accent_index) ? BOX_COLORS_ACCENT
                       : BOX_COLORS_TRACK;
        fill(dot, color, 0);
    }
    return row;
}

lv_obj_t *box_chat_bubble(lv_obj_t *parent, const char *text, box_bubble_dir_t dir,
                          bool clickable, const char *action_label, const char *action_icon,
                          uint32_t action_color, const lv_font_t *body_font, const lv_font_t *label_font)
{
    if (!text || !body_font) return NULL;
    lv_obj_t *bubble = clickable ? control(parent) : container(parent);
    lv_obj_set_size(bubble, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(bubble, BOX_SIZE_TOUCH, 0);
    lv_obj_set_style_max_width(bubble, 254, 0);
    lv_obj_set_style_radius(bubble, 18, 0);
    lv_obj_set_style_pad_ver(bubble, 9, 0);
    lv_obj_set_style_pad_hor(bubble, 13, 0);
    lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(bubble, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_gap(bubble, 4, 0);
    fill(bubble, dir == BOX_BUBBLE_OUTGOING ? BOX_COLORS_MESSAGE_SENT : BOX_COLORS_SURFACE, 0);
    /* A bubble in a scrolling chat answers a press with an opaque fill, never by blending the whole card. */
    if (clickable) box_pressed_fill(bubble, dir == BOX_BUBBLE_OUTGOING ? BOX_COLORS_MESSAGE_SENT : BOX_COLORS_CONTROL);

    lv_obj_t *msg = box_text(bubble, text, body_font, BOX_COLORS_TEXT);
    lv_obj_set_style_max_width(msg, 228, 0);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_MODE_WRAP);

    if (action_label && *action_label && label_font) {
        lv_obj_t *meta = container(bubble);
        lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_gap(meta, 4, 0);
        bool trailing = action_icon && strcmp(action_icon, "next") == 0;
        if (action_icon && *action_icon && !trailing) {
            box_icon(meta, action_icon, BOX_SMALL, action_color);
        }
        box_text(meta, action_label, label_font, action_color);
        if (action_icon && *action_icon && trailing) {
            box_icon(meta, action_icon, BOX_SMALL, action_color);
        }
    }
    return bubble;
}

lv_obj_t *box_activity(lv_obj_t *parent, const char *text, const lv_font_t *font, bool running)
{
    if (!text || !font) return NULL;
    lv_obj_t *row = container(parent);
    lv_obj_set_size(row, LV_SIZE_CONTENT, BOX_SIZE_TOUCH);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(row, BOX_SPACE_GAP, 0);
    if (running) box_activity_dots(row, true, BOX_COLORS_ACCENT);
    box_text(row, text, font, BOX_COLORS_MUTED);
    return row;
}
