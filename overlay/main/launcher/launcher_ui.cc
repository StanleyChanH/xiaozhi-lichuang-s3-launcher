#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

#include <esp_lvgl_port.h>

#include "launcher.h"

namespace launcher_ui {

namespace {

void ApplyBoxStyle(lv_obj_t* obj, uint32_t color, int radius) {
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
}

void ButtonEventHandler(lv_event_t* event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    const auto id =
        static_cast<intptr_t>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    LauncherPostEvent(LauncherEventType::TouchButton, static_cast<int>(id));
}

}  // namespace

lv_obj_t* CreateLabel(lv_obj_t* parent, const char* text, const lv_font_t* font, uint32_t color) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    return label;
}

lv_obj_t* CreatePanel(lv_obj_t* parent, int x, int y, int width, int height, uint32_t color,
                      int radius) {
    lv_obj_t* panel = lv_obj_create(parent);
    ApplyBoxStyle(panel, color, radius);
    lv_obj_set_pos(panel, x, y);
    lv_obj_set_size(panel, width, height);
    return panel;
}

lv_obj_t* CreateButton(lv_obj_t* parent, const char* text, int id, int x, int y, int width,
                       int height, uint32_t color) {
    lv_obj_t* button = lv_button_create(parent);
    ApplyBoxStyle(button, color, 8);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, width, height);

    lv_obj_t* label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &launcher_font_14, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(kColorText), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);

    lv_obj_add_event_cb(button, ButtonEventHandler, LV_EVENT_CLICKED,
                        reinterpret_cast<void*>(static_cast<intptr_t>(id)));
    return button;
}

void SetButtonColor(lv_obj_t* button, uint32_t color) {
    lv_obj_set_style_bg_color(button, lv_color_hex(color), 0);
}

void SetButtonText(lv_obj_t* button, const char* text) {
    // The label is the only child created by CreateButton().
    if (lv_obj_get_child_count(button) > 0) {
        lv_label_set_text(lv_obj_get_child(button, 0), text);
    }
}

}  // namespace launcher_ui

#endif  // CONFIG_LAUNCHER_ENABLE
