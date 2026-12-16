#include "request_ui.h"

#include <string.h>
#include "ui_layout.h"

LV_FONT_DECLARE(box_font_body)
LV_FONT_DECLARE(box_font_control)
LV_FONT_DECLARE(box_font_heading)
LV_FONT_DECLARE(box_font_label)
LV_FONT_DECLARE(box_font_title)

enum { SCREEN_W = 320, SCREEN_H = 240, INNER = SCREEN_W - 24, PROMPT_H = 134 };

static void on_scroll(lv_event_t *event)
{
    nearic_request_ui_t *ui = lv_event_get_user_data(event);
    set_visible(ui->fade, lv_obj_get_scroll_bottom(ui->scroll) > 1);
}

void nearic_request_ui_create(nearic_request_ui_t *ui, lv_obj_t *parent,
                              lv_event_cb_t on_close_overlay, lv_event_cb_t on_go_home)
{
    ui->overlay = plain_box(parent, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(ui->overlay, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui->overlay, LV_OPA_COVER, 0);

    lv_obj_t *req_bar = plain_box(ui->overlay, SCREEN_W, BOX_SIZE_TOUCH);
    lv_obj_set_pos(req_bar, 0, 0);
    lv_obj_set_style_pad_left(req_bar, 3, 0);
    lv_obj_set_style_pad_right(req_bar, 12, 0);
    lv_obj_set_flex_flow(req_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(req_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(req_bar, 5, 0);
    make_icon_hit(req_bar, "back", BOX_LARGE, BOX_COLORS_TEXT, on_close_overlay);
    ui->header = box_text(req_bar, "", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_flex_grow(ui->header, 1);
    lv_obj_set_height(ui->header, lv_font_get_line_height(&box_font_heading));
    lv_label_set_long_mode(ui->header, LV_LABEL_LONG_MODE_DOTS);

    ui->later = lv_button_create(req_bar);
    lv_obj_remove_style_all(ui->later);
    lv_obj_set_size(ui->later, 62, BOX_SIZE_TOUCH);
    lv_obj_set_style_opa(ui->later, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_remove_flag(ui->later, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(ui->later, on_close_overlay, LV_EVENT_CLICKED, NULL);
    lv_obj_t *later_lbl = box_text(ui->later, "Позже", &box_font_label, BOX_COLORS_ACCENT);
    lv_obj_center(later_lbl);

    // The prompt scrolls between the stationary header and actions.
    ui->body = plain_box(ui->overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui->body, 0, BOX_SIZE_TOUCH);

    lv_obj_t *prompt_scroll = plain_box(ui->body, INNER, PROMPT_H);
    lv_obj_set_pos(prompt_scroll, 12, 2);
    lv_obj_add_flag(prompt_scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(prompt_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(prompt_scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_pad_top(prompt_scroll, 2, 0);
    lv_obj_set_style_pad_bottom(prompt_scroll, 8, 0);
    lv_obj_set_flex_flow(prompt_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(prompt_scroll, 9, 0);

    ui->scroll = prompt_scroll;
    ui->fade = plain_box(ui->body, INNER, 14);
    lv_obj_set_pos(ui->fade, 12, 2 + PROMPT_H - 14);
    lv_obj_remove_flag(ui->fade, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(ui->fade, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_grad_color(ui->fade, lv_color_hex(BOX_COLORS_CANVAS), 0);
    lv_obj_set_style_bg_opa(ui->fade, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_dir(ui->fade, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(ui->fade, LV_OPA_TRANSP, 0);
    lv_obj_add_event_cb(prompt_scroll, on_scroll, LV_EVENT_SCROLL, ui);
    lv_obj_add_event_cb(prompt_scroll, on_scroll, LV_EVENT_LAYOUT_CHANGED, ui);

    ui->actions = plain_box(ui->body, INNER, BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui->actions, 12, SCREEN_H - BOX_SIZE_TOUCH - 8 - BOX_SIZE_TOUCH);

    // Receipt view: centered check + heading + muted caption + bottom full-width primary button
    ui->receipt = plain_box(ui->overlay, SCREEN_W, SCREEN_H - BOX_SIZE_TOUCH);
    lv_obj_set_pos(ui->receipt, 0, BOX_SIZE_TOUCH);

    lv_obj_t *rc_stack = plain_box(ui->receipt, INNER, 136);
    lv_obj_set_pos(rc_stack, 12, 0);
    lv_obj_set_flex_flow(rc_stack, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(rc_stack, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(rc_stack, 6, 0);
    box_icon(rc_stack, "check", BOX_REGULAR, BOX_COLORS_ACCENT);
    ui->receipt_heading = box_text(rc_stack, "Готово", &box_font_heading, BOX_COLORS_TEXT);
    lv_obj_set_width(ui->receipt_heading, INNER);
    lv_obj_set_style_text_align(ui->receipt_heading, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(ui->receipt_heading, LV_LABEL_LONG_MODE_WRAP);
    ui->caption = box_text(rc_stack, "Ответ отправлен", &box_font_body, BOX_COLORS_MUTED);

    lv_obj_t *home_btn = box_button(ui->receipt, "На главный экран", &box_font_control, BOX_PRIMARY);
    lv_obj_set_size(home_btn, INNER, BOX_SIZE_TOUCH);
    lv_obj_set_pos(home_btn, 12, SCREEN_H - BOX_SIZE_TOUCH - 8 - BOX_SIZE_TOUCH);
    lv_obj_add_event_cb(home_btn, on_go_home, LV_EVENT_CLICKED, NULL);
    set_visible(ui->receipt, false);
    set_visible(ui->overlay, false);
}

void nearic_request_ui_prompt(nearic_request_ui_t *ui, const char *source,
                              const char *title, const char *detail)
{
    set_visible(ui->body, true);
    set_visible(ui->receipt, false);
    set_visible(ui->later, true);
    lv_label_set_text(ui->header, source);
    lv_obj_t *prompt_scroll = ui->scroll;
    lv_obj_clean(prompt_scroll);
    lv_obj_clean(ui->actions);
    ui->title = box_title(prompt_scroll, title, &box_font_title, BOX_COLORS_TEXT);
    lv_obj_set_width(ui->title, INNER);
    lv_obj_set_style_text_line_space(ui->title, -2, 0);
    lv_label_set_long_mode(ui->title, LV_LABEL_LONG_MODE_WRAP);

    ui->detail = box_text(prompt_scroll, detail, &box_font_body, BOX_COLORS_MUTED);
    lv_obj_set_width(ui->detail, INNER);
    lv_label_set_long_mode(ui->detail, LV_LABEL_LONG_MODE_WRAP);

    set_visible(ui->detail, *detail != 0);
    // Measure the actual BOX font. Keep short prompts large and paragraphs readable.
    lv_point_t size;
    lv_text_get_size(&size, title, &box_font_title, BOX_TITLE_SPACING, -2, INNER, LV_TEXT_FLAG_NONE);
    if (size.y > 2 * lv_font_get_line_height(&box_font_title)) {
        lv_text_get_size(&size, title, &box_font_heading, 0, 0, INNER, LV_TEXT_FLAG_NONE);
        const lv_font_t *font = size.y > PROMPT_H - 10 ? &box_font_body : &box_font_heading;
        lv_obj_set_style_text_font(ui->title, font, 0);
        lv_obj_set_style_text_line_space(ui->title, 0, 0);
        lv_obj_set_style_text_letter_space(ui->title, 0, 0);
    }
}

void nearic_request_ui_scroll(nearic_request_ui_t *ui, int32_t y)
{
    lv_obj_update_layout(ui->scroll);
    lv_obj_scroll_to_y(ui->scroll, y, LV_ANIM_OFF);
    set_visible(ui->fade, lv_obj_get_scroll_bottom(ui->scroll) > 1);
}

static bool fits(const char *label, int width)
{
    if (!*label || strpbrk(label, "\r\n")) return false;
    lv_point_t size;
    lv_text_get_size(&size, label, &box_font_control, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x <= width - 2 * BOX_SPACE_COMPACT;
}

bool nearic_request_ui_fits(const char *left, const char *right)
{
    // box_decisions gives secondary and primary actions 5:7 of the available width.
    const int available = INNER - BOX_SPACE_GAP;
    return fits(left, available * 5 / 12) && fits(right, available * 7 / 12);
}

box_decisions_t nearic_request_ui_pair(nearic_request_ui_t *ui, const char *left, const char *right)
{
    box_decisions_t pair = box_decisions(ui->actions, &box_font_control, left, right,
                                         BOX_SECONDARY, BOX_PRIMARY);
    lv_obj_set_width(pair.row, INNER);
    lv_obj_center(pair.row);
    return pair;
}

void nearic_request_ui_receipt(nearic_request_ui_t *ui, const char *source,
                               const char *heading, const char *caption)
{
    set_visible(ui->body, false);
    set_visible(ui->receipt, true);
    set_visible(ui->later, false);
    lv_label_set_text(ui->header, source);
    lv_label_set_text(ui->receipt_heading, heading);
    lv_label_set_text(ui->caption, caption);
}
