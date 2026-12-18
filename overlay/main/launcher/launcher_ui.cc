#include "launcher_ui.h"

#if CONFIG_LAUNCHER_ENABLE

#include <esp_lvgl_port.h>

#include <initializer_list>

#include "launcher.h"

namespace launcher_ui {

namespace {

// Clears what the default theme put on a box, so that nothing but the colour and the
// radius remain.
void ApplyBoxStyle(lv_obj_t* obj, uint32_t color, int radius) {
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
}

bool SameGradient(const Gradient& a, const Gradient& b) {
    return a.vertical == b.vertical && a.from == b.from && a.to == b.to &&
           a.from_opacity == b.from_opacity && a.to_opacity == b.to_opacity;
}

// A style only points to its gradient, so every gradient lives here for good.
const lv_grad_dsc_t* FindGradient(const Gradient& spec) {
    struct Entry {
        Gradient spec;
        lv_grad_dsc_t descriptor;
    };
    static Entry cache[12];
    static int count = 0;  // reached under the LVGL mutex, as everything drawn is
    for (int i = 0; i < count; i++) {
        if (SameGradient(cache[i].spec, spec)) {
            return &cache[i].descriptor;
        }
    }
    Entry& entry = cache[count < 12 ? count++ : 0];
    const lv_color_t colors[2] = {lv_color_hex(spec.from), lv_color_hex(spec.to)};
    const lv_opa_t opacities[2] = {spec.from_opacity, spec.to_opacity};
    const uint8_t fractions[2] = {0, 255};
    entry.descriptor = {};
    lv_grad_init_stops(&entry.descriptor, colors, opacities, fractions, 2);
    entry.descriptor.extend = LV_GRAD_EXTEND_PAD;
    if (spec.vertical) {
        lv_grad_vertical_init(&entry.descriptor);
    } else {
        lv_grad_horizontal_init(&entry.descriptor);
    }
    entry.spec = spec;
    return &entry.descriptor;
}

// Bright fills need dark text; the threshold is where both stay readable.
bool IsBright(uint32_t color) {
    return ((color >> 16 & 0xFF) * 299 + (color >> 8 & 0xFF) * 587 + (color & 0xFF) * 114) / 1000 >
           140;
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

lv_obj_t* CreateCard(lv_obj_t* parent, int x, int y, int width, int height, int radius) {
    lv_obj_t* card = CreatePanel(parent, x, y, width, height, kColorSurface, radius);
    lv_obj_set_style_bg_opa(card, kCardOpacity, 0);
    SetOutline(card, kColorAccent, kOutlineOpacity, 1);
    return card;
}

lv_obj_t* CreateGradientLine(lv_obj_t* parent, int x, int y, int width, int height,
                             const Gradient& gradient) {
    lv_obj_t* line = CreatePanel(parent, x, y, width, height, 0x000000, 0);
    lv_obj_set_style_bg_grad(line, GetGradient(gradient), 0);
    return line;
}

const lv_grad_dsc_t* GetGradient(const Gradient& gradient) {
    return FindGradient(gradient);
}

void CreateBackground(lv_obj_t* parent) {
    lv_obj_t* image = lv_image_create(parent);
    lv_image_set_src(image, &launcher_background);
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
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);
    SetButtonColor(button, color);

    lv_obj_add_event_cb(button, ButtonEventHandler, LV_EVENT_CLICKED,
                        reinterpret_cast<void*>(static_cast<intptr_t>(id)));
    return button;
}

void SetButtonColor(lv_obj_t* button, uint32_t color) {
    const bool filled = IsBright(color);
    lv_obj_set_style_bg_color(button, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(button, filled ? LV_OPA_COVER : kCardOpacity, 0);
    SetOutline(button, filled ? 0xFFFFFF : kColorAccent, filled ? uint8_t(0x4D) : kOutlineOpacity, 1);
    // The label is the first child created by CreateButton().
    if (lv_obj_get_child_count(button) > 0) {
        lv_obj_set_style_text_color(lv_obj_get_child(button, 0),
                                    lv_color_hex(filled ? kColorTextDark : kColorText), 0);
    }
}

void SetButtonText(lv_obj_t* button, const char* text) {
    if (lv_obj_get_child_count(button) > 0) {
        lv_label_set_text(lv_obj_get_child(button, 0), text);
    }
}

void SetOutline(lv_obj_t* obj, uint32_t color, lv_opa_t opacity, int width) {
    lv_obj_set_style_outline_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_outline_opa(obj, opacity, 0);
    lv_obj_set_style_outline_width(obj, width, 0);
    lv_obj_set_style_outline_pad(obj, 0, 0);
}

void StyleSlider(lv_obj_t* slider, uint32_t color) {
    lv_obj_set_style_bg_color(slider, lv_color_hex(kColorSurfaceActive), LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_hex(kColorText), LV_PART_KNOB);
    // Flat parts: the theme draws borders and shadows around them.
    for (lv_part_t part : {LV_PART_MAIN, LV_PART_INDICATOR, LV_PART_KNOB}) {
        lv_obj_set_style_border_width(slider, 0, part);
        lv_obj_set_style_shadow_width(slider, 0, part);
        lv_obj_set_style_outline_width(slider, 0, part);
    }
    lv_obj_set_style_pad_all(slider, 3, LV_PART_KNOB);  // the knob is the track plus this
}

}  // namespace launcher_ui

#endif  // CONFIG_LAUNCHER_ENABLE
