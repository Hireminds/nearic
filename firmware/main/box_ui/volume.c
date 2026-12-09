#include "volume.h"
#include "box_ui.h"

static void clicked(lv_event_t *event)
{
    box_volume_t *view = lv_event_get_user_data(event);
    lv_obj_t *button = lv_event_get_current_target(event);
    if (!lv_obj_has_state(button, LV_STATE_DISABLED)) {
        view->adjust(button == view->up ? view->step : -view->step, view->user);
    }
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
    lv_obj_t *card = view->card = box_card(parent);
    lv_obj_set_size(card, 296, 94);
    lv_obj_set_style_pad_row(card, 0, 0);
    lv_obj_set_layout(card, LV_LAYOUT_GRID);
    static const int32_t columns[] = {BOX_SIZE_TOUCH, LV_GRID_FR(1), BOX_SIZE_TOUCH, LV_GRID_TEMPLATE_LAST};
    static const int32_t rows[] = {LV_GRID_FR(1), BOX_SIZE_TOUCH, LV_GRID_TEMPLATE_LAST};
    lv_obj_set_grid_dsc_array(card, columns, rows);
    lv_obj_t *title = box_row(card);
    lv_obj_set_flex_flow(title, LV_FLEX_FLOW_ROW);
    lv_obj_set_grid_cell(title, LV_GRID_ALIGN_STRETCH, 0, 2, LV_GRID_ALIGN_START, 0, 1);
    box_icon(title, "volume", BOX_REGULAR, BOX_COLORS_SOUND);
    view->caption = box_text(title, "Громкость", font, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(view->caption, 1);
    lv_label_set_long_mode(view->caption, LV_LABEL_LONG_MODE_DOTS);
    view->value = box_text(card, "", font, BOX_COLORS_ACCENT);
    lv_obj_set_grid_cell(view->value, LV_GRID_ALIGN_END, 2, 1, LV_GRID_ALIGN_START, 0, 1);
    view->down = box_icon_button(card, "minus", BOX_SECONDARY);
    view->up = box_icon_button(card, "plus", BOX_SECONDARY);
    lv_obj_add_event_cb(view->down, clicked, LV_EVENT_CLICKED, view);
    lv_obj_add_event_cb(view->up, clicked, LV_EVENT_CLICKED, view);
    lv_obj_set_grid_cell(view->down, LV_GRID_ALIGN_START, 0, 1, LV_GRID_ALIGN_END, 1, 1);
    lv_obj_set_grid_cell(view->up, LV_GRID_ALIGN_END, 2, 1, LV_GRID_ALIGN_END, 1, 1);
    view->bar = box_progress(card, 100, 0);
    lv_obj_set_grid_cell(view->bar, LV_GRID_ALIGN_STRETCH, 1, 1, LV_GRID_ALIGN_CENTER, 1, 1);
    box_volume_set(view, 0, 10, false);
}
