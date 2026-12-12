#include "volume.h"
#include "box_tokens.h"

static lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_label_set_text(obj, text);
    return obj;
}

static void clicked(lv_event_t *event)
{
    box_volume_t *view = lv_event_get_user_data(event);
    lv_obj_t *button = lv_event_get_current_target(event);
    if (!lv_obj_has_state(button, LV_STATE_DISABLED)) {
        view->adjust(button == view->up ? view->step : -view->step, view->user);
    }
}

static lv_obj_t *button(box_volume_t *view, const char *symbol)
{
    lv_obj_t *obj = lv_button_create(view->card);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, BOX_SIZE_TOUCH, BOX_SIZE_TOUCH);
    lv_obj_set_style_opa(obj, BOX_OPACITY_DISABLED, LV_STATE_DISABLED);
    lv_obj_add_event_cb(obj, clicked, LV_EVENT_CLICKED, view);
    lv_obj_t *face = lv_obj_create(obj);
    lv_obj_remove_style_all(face);
    lv_obj_remove_flag(face, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(face, BOX_SIZE_CONTROL, BOX_SIZE_CONTROL);
    lv_obj_set_style_radius(face, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(face, lv_color_hex(BOX_COLORS_CONTROL), 0);
    lv_obj_set_style_bg_opa(face, LV_OPA_COVER, 0);
    lv_obj_center(face);
    lv_obj_center(label(face, symbol, &lv_font_montserrat_28, BOX_COLORS_ON_ACTION));
    return obj;
}

void box_volume_set(box_volume_t *view, int level, int step, bool disabled)
{
    level = LV_CLAMP(0, level, 100);
    view->step = step;
    lv_label_set_text_fmt(view->value, "%d%%", level);
    lv_bar_set_value(view->bar, level, LV_ANIM_OFF);
    lv_obj_set_state(view->down, LV_STATE_DISABLED, disabled || step <= 0 || level == 0);
    lv_obj_set_state(view->up, LV_STATE_DISABLED, disabled || step <= 0 || level == 100);
}

void box_volume_create(box_volume_t *view, lv_obj_t *parent, const lv_font_t *font,
                       void (*adjust)(int, void *), void *user)
{
    view->adjust = adjust;
    view->user = user;
    lv_obj_t *card = view->card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(card, 296, 94);
    lv_obj_set_style_radius(card, BOX_RADIUS_PANEL, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(BOX_COLORS_SURFACE), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(card, BOX_SPACE_INSET, 0);
    lv_obj_set_style_pad_ver(card, BOX_SPACE_INLINE, 0);
    lv_obj_set_style_pad_column(card, BOX_SPACE_GAP, 0);
    lv_obj_set_layout(card, LV_LAYOUT_GRID);
    static const int32_t columns[] = {BOX_SIZE_TOUCH, LV_GRID_FR(1), BOX_SIZE_TOUCH, LV_GRID_TEMPLATE_LAST};
    static const int32_t rows[] = {LV_GRID_FR(1), BOX_SIZE_TOUCH, LV_GRID_TEMPLATE_LAST};
    lv_obj_set_grid_dsc_array(card, columns, rows);
    lv_obj_t *title = lv_obj_create(card);
    lv_obj_remove_style_all(title);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_grid_cell(title, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_START, 0, 1);
    lv_obj_set_height(title, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(title, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(title, BOX_SPACE_GAP, 0);
    label(title, LV_SYMBOL_VOLUME_MAX, LV_FONT_DEFAULT, BOX_COLORS_SOUND);
    view->caption = label(title, "Громкость", font, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(view->caption, 1);
    lv_label_set_long_mode(view->caption, LV_LABEL_LONG_MODE_DOTS);
    view->value = label(card, "", font, BOX_COLORS_ACCENT);
    lv_obj_set_grid_cell(view->value, LV_GRID_ALIGN_END, 2, 1, LV_GRID_ALIGN_START, 0, 1);
    view->down = button(view, "-");
    view->up = button(view, "+");
    lv_obj_set_grid_cell(view->down, LV_GRID_ALIGN_START, 0, 1, LV_GRID_ALIGN_END, 1, 1);
    lv_obj_set_grid_cell(view->up, LV_GRID_ALIGN_END, 2, 1, LV_GRID_ALIGN_END, 1, 1);
    view->bar = lv_bar_create(card);
    lv_obj_remove_style_all(view->bar);
    lv_obj_set_height(view->bar, BOX_SIZE_TRACK);
    lv_obj_set_grid_cell(view->bar, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_CENTER, 1, 1);
    lv_obj_set_style_bg_color(view->bar, lv_color_hex(BOX_COLORS_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(view->bar, lv_color_hex(BOX_COLORS_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(view->bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(view->bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(view->bar, BOX_RADIUS_TRACK, LV_PART_MAIN);
    lv_obj_set_style_radius(view->bar, BOX_RADIUS_TRACK, LV_PART_INDICATOR);
    lv_bar_set_range(view->bar, 0, 100);
    box_volume_set(view, 0, 10, false);
}
