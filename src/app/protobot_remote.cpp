#include "protobot_remote.h"

#include "asset_manager.h"
#include "linux_input.h"
#include "logger.h"
#include "theme.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

namespace app {
namespace {

struct LedPreset {
    const char* name;
    bool on;
    uint8_t r;
    uint8_t g;
    uint8_t b;
};

constexpr std::array<LedPreset, 7> kLedPresets = {{
    {"White", true, 0xFF, 0xFF, 0xFF},
    {"Cyan", true, 0x00, 0xE5, 0xFF},
    {"Green", true, 0x22, 0xE5, 0x66},
    {"Amber", true, 0xFF, 0xB0, 0x00},
    {"Red", true, 0xFF, 0x33, 0x33},
    {"Violet", true, 0xB2, 0x66, 0xFF},
    {"Off", false, 0x00, 0x00, 0x00},
}};

struct ShapePreset {
    uint8_t id;
    const char* name;
};

constexpr std::array<ShapePreset, 5> kShapePresets = {{
    {1, "1. Circle"},
    {2, "2. Triangle"},
    {3, "3. Square"},
    {4, "4. Infinity"},
    {5, "5. Spin"},
}};

// Speed levels 1..5 map to forward/reverse joystick amplitude (0..100 around neutral 100)
// and gentler in-place turn amplitude so left/right rotations stay smooth and controllable.
constexpr std::array<int, 5> kSpeedAmplitudes = {35, 52, 68, 84, 100};
constexpr std::array<int, 5> kTurnAmplitudes  = {24, 27, 31, 37, 44};

double ramp_axis(double current, double target, double max_step) {
    // Snap immediately back to neutral (100) on key release for crisp stopping.
    if (std::abs(target - 100.0) < 0.5) {
        return 100.0;
    }
    const double delta = target - current;
    if (std::abs(delta) <= max_step) {
        return target;
    }
    return current + (delta > 0.0 ? max_step : -max_step);
}

constexpr int kTopBarHeight = 24;
constexpr int kFooterHeight = 20;
constexpr int kBodyTop = kTopBarHeight;
constexpr int kBodyHeight = view::kScreenHeight - kTopBarHeight - kFooterHeight; // 126px
constexpr int kJoyPadSize = 90;
constexpr int kJoyKnobSize = 14;

const char* heading_cardinal(int deg) {
    static constexpr const char* kDirs[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    const int idx = ((deg + 22) % 360) / 45;
    return kDirs[idx];
}

std::string build_device_signature(const std::vector<platform::ble::ProtoBotDevice>& devices,
                                   size_t selected) {
    std::string sig = std::to_string(selected) + "|";
    for (const auto& d : devices) {
        sig += d.id;
        sig += ':';
        sig += d.name;
        sig += ':';
        sig += std::to_string(d.rssi);
        sig += ':';
        sig += d.is_likely_protobot ? '1' : '0';
        sig += ';';
    }
    return sig;
}

} // namespace

ProtoBotRemote::ProtoBotRemote(AssetManager& assets, platform::ble::ProtoBotClient& client)
    : assets_(assets), client_(client) {
    font_title_ = assets_.load_standard_font(13, StandardFontWeight::Bold);
    font_body_ = assets_.load_standard_font(12, StandardFontWeight::Regular);
    font_small_ = assets_.load_standard_font(11, StandardFontWeight::Regular);
    font_tiny_ = assets_.load_standard_font(10, StandardFontWeight::Regular);

    if (!font_title_) font_title_ = LV_FONT_DEFAULT;
    if (!font_body_) font_body_ = LV_FONT_DEFAULT;
    if (!font_small_) font_small_ = LV_FONT_DEFAULT;
    if (!font_tiny_) font_tiny_ = LV_FONT_DEFAULT;

    settings_.speed_reduction = static_cast<uint8_t>(speed_level_);
    settings_.display_on = kLedPresets[led_preset_index_].on;
    settings_.red = kLedPresets[led_preset_index_].r;
    settings_.green = kLedPresets[led_preset_index_].g;
    settings_.blue = kLedPresets[led_preset_index_].b;
}

ProtoBotRemote::~ProtoBotRemote() {
    if (poll_timer_) {
        lv_timer_delete(poll_timer_);
        poll_timer_ = nullptr;
    }
}

lv_obj_t* ProtoBotRemote::create_screen(bool dark_mode) {
    dark_mode_ = dark_mode;

    screen_ = lv_obj_create(nullptr);
    lv_obj_set_size(screen_, view::kScreenWidth, view::kScreenHeight);
    lv_obj_set_style_pad_all(screen_, 0, 0);
    lv_obj_set_style_border_width(screen_, 0, 0);
    lv_obj_remove_flag(screen_, LV_OBJ_FLAG_SCROLLABLE);

    build_top_bar(screen_);
    build_scan_view(screen_);
    build_drive_view(screen_);
    build_shapes_view(screen_);
    build_footer_bar(screen_);

    lv_obj_add_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(shapes_panel_, LV_OBJ_FLAG_HIDDEN);
    apply_theme();

    poll_timer_ = lv_timer_create(poll_timer_cb, 33, this);
    client_.start_scan();
    on_poll_tick();
    return screen_;
}

void ProtoBotRemote::set_dark_mode(bool dark_mode) {
    dark_mode_ = dark_mode;
    apply_theme();
    last_device_list_signature_.clear();
    on_poll_tick();
}

void ProtoBotRemote::build_top_bar(lv_obj_t* parent) {
    top_bar_ = lv_obj_create(parent);
    lv_obj_set_pos(top_bar_, 0, 0);
    lv_obj_set_size(top_bar_, view::kScreenWidth, kTopBarHeight);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_hor(top_bar_, 8, 0);
    lv_obj_set_style_pad_ver(top_bar_, 0, 0);
    lv_obj_remove_flag(top_bar_, LV_OBJ_FLAG_SCROLLABLE);

    status_dot_ = lv_obj_create(top_bar_);
    lv_obj_set_size(status_dot_, 9, 9);
    lv_obj_set_style_radius(status_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(status_dot_, 0, 0);
    lv_obj_align(status_dot_, LV_ALIGN_LEFT_MID, 0, 0);

    title_label_ = lv_label_create(top_bar_);
    lv_obj_set_style_text_font(title_label_, font_title_, 0);
    lv_label_set_long_mode(title_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_width(title_label_, 142);
    lv_obj_align(title_label_, LV_ALIGN_LEFT_MID, 15, 0);
    lv_label_set_text(title_label_, "ProtoBot Remote");

    battery_label_ = lv_label_create(top_bar_);
    lv_obj_set_style_text_font(battery_label_, font_small_, 0);
    lv_obj_align(battery_label_, LV_ALIGN_RIGHT_MID, -70, 0);
    lv_label_set_text(battery_label_, "");

    mode_badge_ = lv_obj_create(top_bar_);
    lv_obj_set_size(mode_badge_, 64, 16);
    lv_obj_set_style_radius(mode_badge_, 4, 0);
    lv_obj_set_style_border_width(mode_badge_, 1, 0);
    lv_obj_set_style_pad_all(mode_badge_, 0, 0);
    lv_obj_remove_flag(mode_badge_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(mode_badge_, LV_ALIGN_RIGHT_MID, 0, 0);

    mode_badge_label_ = lv_label_create(mode_badge_);
    lv_obj_set_style_text_font(mode_badge_label_, font_tiny_, 0);
    lv_obj_center(mode_badge_label_);
    lv_label_set_text(mode_badge_label_, "BLE");
}

void ProtoBotRemote::build_scan_view(lv_obj_t* parent) {
    scan_panel_ = lv_obj_create(parent);
    lv_obj_set_pos(scan_panel_, 0, kBodyTop);
    lv_obj_set_size(scan_panel_, view::kScreenWidth, kBodyHeight);
    lv_obj_set_style_radius(scan_panel_, 0, 0);
    lv_obj_set_style_border_width(scan_panel_, 0, 0);
    lv_obj_set_style_pad_all(scan_panel_, 6, 0);
    lv_obj_remove_flag(scan_panel_, LV_OBJ_FLAG_SCROLLABLE);

    scan_status_label_ = lv_label_create(scan_panel_);
    lv_obj_set_style_text_font(scan_status_label_, font_small_, 0);
    lv_label_set_long_mode(scan_status_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_width(scan_status_label_, 188);
    lv_obj_align(scan_status_label_, LV_ALIGN_TOP_LEFT, 2, 0);
    lv_label_set_text(scan_status_label_, "Scanning...");

    scan_filter_label_ = lv_label_create(scan_panel_);
    lv_obj_set_style_text_font(scan_filter_label_, font_tiny_, 0);
    lv_obj_align(scan_filter_label_, LV_ALIGN_TOP_RIGHT, -2, 1);
    lv_label_set_text(scan_filter_label_, "Filter: ProtoBot");

    device_list_ = lv_obj_create(scan_panel_);
    lv_obj_set_pos(device_list_, 0, 18);
    lv_obj_set_size(device_list_, view::kScreenWidth - 12, kBodyHeight - 28);
    lv_obj_set_style_radius(device_list_, 6, 0);
    lv_obj_set_style_border_width(device_list_, 1, 0);
    lv_obj_set_style_pad_all(device_list_, 4, 0);
    lv_obj_set_style_pad_row(device_list_, 3, 0);
    lv_obj_set_flex_flow(device_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(device_list_, LV_SCROLLBAR_MODE_AUTO);
}

void ProtoBotRemote::build_drive_view(lv_obj_t* parent) {
    drive_panel_ = lv_obj_create(parent);
    lv_obj_set_pos(drive_panel_, 0, kBodyTop);
    lv_obj_set_size(drive_panel_, view::kScreenWidth, kBodyHeight);
    lv_obj_set_style_radius(drive_panel_, 0, 0);
    lv_obj_set_style_border_width(drive_panel_, 0, 0);
    lv_obj_set_style_pad_all(drive_panel_, 6, 0);
    lv_obj_remove_flag(drive_panel_, LV_OBJ_FLAG_SCROLLABLE);

    // Left: Virtual joystick card
    joy_card_ = lv_obj_create(drive_panel_);
    lv_obj_set_pos(joy_card_, 0, 0);
    lv_obj_set_size(joy_card_, 146, kBodyHeight - 12);
    lv_obj_set_style_radius(joy_card_, 6, 0);
    lv_obj_set_style_border_width(joy_card_, 1, 0);
    lv_obj_set_style_pad_all(joy_card_, 4, 0);
    lv_obj_remove_flag(joy_card_, LV_OBJ_FLAG_SCROLLABLE);

    joy_pad_ = lv_obj_create(joy_card_);
    lv_obj_set_size(joy_pad_, kJoyPadSize, kJoyPadSize);
    lv_obj_align(joy_pad_, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_set_style_radius(joy_pad_, 8, 0);
    lv_obj_set_style_border_width(joy_pad_, 1, 0);
    lv_obj_set_style_pad_all(joy_pad_, 0, 0);
    lv_obj_remove_flag(joy_pad_, LV_OBJ_FLAG_SCROLLABLE);

    joy_hline_ = lv_obj_create(joy_pad_);
    lv_obj_set_size(joy_hline_, kJoyPadSize - 8, 1);
    lv_obj_set_style_border_width(joy_hline_, 0, 0);
    lv_obj_center(joy_hline_);

    joy_vline_ = lv_obj_create(joy_pad_);
    lv_obj_set_size(joy_vline_, 1, kJoyPadSize - 8);
    lv_obj_set_style_border_width(joy_vline_, 0, 0);
    lv_obj_center(joy_vline_);

    dir_up_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_up_label_, font_tiny_, 0);
    lv_label_set_text(dir_up_label_, "^");
    lv_obj_align(dir_up_label_, LV_ALIGN_TOP_MID, 0, 1);

    dir_down_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_down_label_, font_tiny_, 0);
    lv_label_set_text(dir_down_label_, "v");
    lv_obj_align(dir_down_label_, LV_ALIGN_BOTTOM_MID, 0, -1);

    dir_left_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_left_label_, font_tiny_, 0);
    lv_label_set_text(dir_left_label_, "<");
    lv_obj_align(dir_left_label_, LV_ALIGN_LEFT_MID, 3, 0);

    dir_right_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_right_label_, font_tiny_, 0);
    lv_label_set_text(dir_right_label_, ">");
    lv_obj_align(dir_right_label_, LV_ALIGN_RIGHT_MID, -3, 0);

    joy_knob_ = lv_obj_create(joy_pad_);
    lv_obj_set_size(joy_knob_, kJoyKnobSize, kJoyKnobSize);
    lv_obj_set_style_radius(joy_knob_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(joy_knob_, 2, 0);
    lv_obj_center(joy_knob_);

    joy_xy_label_ = lv_label_create(joy_card_);
    lv_obj_set_style_text_font(joy_xy_label_, font_tiny_, 0);
    lv_obj_align(joy_xy_label_, LV_ALIGN_BOTTOM_MID, 0, 1);
    lv_label_set_text(joy_xy_label_, "X:100  Y:100");

    // Right: Controls & status card
    info_card_ = lv_obj_create(drive_panel_);
    lv_obj_set_pos(info_card_, 152, 0);
    lv_obj_set_size(info_card_, 156, kBodyHeight - 12);
    lv_obj_set_style_radius(info_card_, 6, 0);
    lv_obj_set_style_border_width(info_card_, 1, 0);
    lv_obj_set_style_pad_hor(info_card_, 8, 0);
    lv_obj_set_style_pad_ver(info_card_, 6, 0);
    lv_obj_remove_flag(info_card_, LV_OBJ_FLAG_SCROLLABLE);

    speed_value_label_ = lv_label_create(info_card_);
    lv_obj_set_style_text_font(speed_value_label_, font_small_, 0);
    lv_obj_set_pos(speed_value_label_, 0, 0);
    lv_label_set_text(speed_value_label_, "Speed: 3/5 (75%)");

    speed_bar_ = lv_bar_create(info_card_);
    lv_obj_set_pos(speed_bar_, 0, 17);
    lv_obj_set_size(speed_bar_, 138, 8);
    lv_bar_set_range(speed_bar_, 1, 5);
    lv_bar_set_value(speed_bar_, speed_level_, LV_ANIM_OFF);

    avoid_value_label_ = lv_label_create(info_card_);
    lv_obj_set_style_text_font(avoid_value_label_, font_small_, 0);
    lv_obj_set_pos(avoid_value_label_, 0, 32);
    lv_label_set_text(avoid_value_label_, "[O] Avoid: OFF");

    north_value_label_ = lv_label_create(info_card_);
    lv_obj_set_style_text_font(north_value_label_, font_small_, 0);
    lv_obj_set_pos(north_value_label_, 0, 50);
    lv_label_set_text(north_value_label_, "[N] North: OFF");

    led_swatch_ = lv_obj_create(info_card_);
    lv_obj_set_pos(led_swatch_, 0, 70);
    lv_obj_set_size(led_swatch_, 11, 11);
    lv_obj_set_style_radius(led_swatch_, 3, 0);
    lv_obj_set_style_border_width(led_swatch_, 1, 0);

    led_value_label_ = lv_label_create(info_card_);
    lv_obj_set_style_text_font(led_value_label_, font_small_, 0);
    lv_obj_set_pos(led_value_label_, 16, 68);
    lv_label_set_text(led_value_label_, "[L] LED: White");

    tx_label_ = lv_label_create(info_card_);
    lv_obj_set_style_text_font(tx_label_, font_tiny_, 0);
    lv_obj_align(tx_label_, LV_ALIGN_BOTTOM_LEFT, 0, 1);
    lv_label_set_text(tx_label_, "TX: 0  ERR: 0");
}

void ProtoBotRemote::build_shapes_view(lv_obj_t* parent) {
    shapes_panel_ = lv_obj_create(parent);
    lv_obj_set_pos(shapes_panel_, 0, kBodyTop);
    lv_obj_set_size(shapes_panel_, view::kScreenWidth, kBodyHeight);
    lv_obj_set_style_radius(shapes_panel_, 0, 0);
    lv_obj_set_style_border_width(shapes_panel_, 0, 0);
    lv_obj_set_style_pad_all(shapes_panel_, 6, 0);
    lv_obj_remove_flag(shapes_panel_, LV_OBJ_FLAG_SCROLLABLE);

    shapes_list_ = lv_obj_create(shapes_panel_);
    lv_obj_set_pos(shapes_list_, 0, 0);
    lv_obj_set_size(shapes_list_, 158, kBodyHeight - 12);
    lv_obj_set_style_radius(shapes_list_, 6, 0);
    lv_obj_set_style_border_width(shapes_list_, 1, 0);
    lv_obj_set_style_pad_all(shapes_list_, 4, 0);
    lv_obj_set_style_pad_row(shapes_list_, 2, 0);
    lv_obj_set_flex_flow(shapes_list_, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(shapes_list_, LV_OBJ_FLAG_SCROLLABLE);

    shape_rows_.clear();
    shape_row_labels_.clear();
    shape_row_badges_.clear();
    for (const auto& preset : kShapePresets) {
        auto* row = lv_obj_create(shapes_list_);
        lv_obj_set_size(row, LV_PCT(100), 19);
        lv_obj_set_style_radius(row, 4, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_hor(row, 6, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        auto* name_lbl = lv_label_create(row);
        lv_obj_set_style_text_font(name_lbl, font_small_, 0);
        lv_obj_align(name_lbl, LV_ALIGN_LEFT_MID, 0, 0);
        lv_label_set_text(name_lbl, preset.name);

        auto* badge_lbl = lv_label_create(row);
        lv_obj_set_style_text_font(badge_lbl, font_tiny_, 0);
        lv_obj_align(badge_lbl, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_label_set_text(badge_lbl, "");

        shape_rows_.push_back(row);
        shape_row_labels_.push_back(name_lbl);
        shape_row_badges_.push_back(badge_lbl);
    }

    shape_info_card_ = lv_obj_create(shapes_panel_);
    lv_obj_set_pos(shape_info_card_, 164, 0);
    lv_obj_set_size(shape_info_card_, 144, kBodyHeight - 12);
    lv_obj_set_style_radius(shape_info_card_, 6, 0);
    lv_obj_set_style_border_width(shape_info_card_, 1, 0);
    lv_obj_set_style_pad_hor(shape_info_card_, 8, 0);
    lv_obj_set_style_pad_ver(shape_info_card_, 6, 0);
    lv_obj_remove_flag(shape_info_card_, LV_OBJ_FLAG_SCROLLABLE);

    shape_size_label_ = lv_label_create(shape_info_card_);
    lv_obj_set_style_text_font(shape_size_label_, font_small_, 0);
    lv_obj_set_pos(shape_size_label_, 0, 0);
    lv_label_set_text(shape_size_label_, "Size: 60%");

    shape_size_bar_ = lv_bar_create(shape_info_card_);
    lv_obj_set_pos(shape_size_bar_, 0, 17);
    lv_obj_set_size(shape_size_bar_, 126, 8);
    lv_bar_set_range(shape_size_bar_, 10, 100);
    lv_bar_set_value(shape_size_bar_, shape_size_, LV_ANIM_OFF);

    shape_loop_label_ = lv_label_create(shape_info_card_);
    lv_obj_set_style_text_font(shape_loop_label_, font_small_, 0);
    lv_obj_set_pos(shape_loop_label_, 0, 34);
    lv_label_set_text(shape_loop_label_, "[L] Loop: OFF");

    shape_state_label_ = lv_label_create(shape_info_card_);
    lv_obj_set_style_text_font(shape_state_label_, font_small_, 0);
    lv_obj_set_pos(shape_state_label_, 0, 56);
    lv_label_set_text(shape_state_label_, "State: IDLE");

    shape_hint_label_ = lv_label_create(shape_info_card_);
    lv_obj_set_style_text_font(shape_hint_label_, font_tiny_, 0);
    lv_obj_align(shape_hint_label_, LV_ALIGN_BOTTOM_LEFT, 0, 1);
    lv_label_set_text(shape_hint_label_, "Ent:Go/Stop  Q/E:Size");
}

void ProtoBotRemote::build_footer_bar(lv_obj_t* parent) {
    footer_bar_ = lv_obj_create(parent);
    lv_obj_set_pos(footer_bar_, 0, view::kScreenHeight - kFooterHeight);
    lv_obj_set_size(footer_bar_, view::kScreenWidth, kFooterHeight);
    lv_obj_set_style_radius(footer_bar_, 0, 0);
    lv_obj_set_style_border_width(footer_bar_, 0, 0);
    lv_obj_set_style_pad_hor(footer_bar_, 6, 0);
    lv_obj_set_style_pad_ver(footer_bar_, 0, 0);
    lv_obj_remove_flag(footer_bar_, LV_OBJ_FLAG_SCROLLABLE);

    footer_label_ = lv_label_create(footer_bar_);
    lv_obj_set_style_text_font(footer_label_, font_tiny_, 0);
    lv_obj_align(footer_label_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_label_set_text(footer_label_, "R:Scan  Tab:All  Ent:Conn  HoldEsc:Quit");
}

void ProtoBotRemote::apply_theme() {
    if (!screen_) return;
    const auto p = view::palette(dark_mode_);

    lv_obj_set_style_bg_color(screen_, p.background, 0);
    lv_obj_set_style_bg_opa(screen_, LV_OPA_COVER, 0);

    lv_obj_set_style_bg_color(top_bar_, p.bar, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(title_label_, p.text, 0);
    lv_obj_set_style_bg_color(mode_badge_, p.surface, 0);
    lv_obj_set_style_border_color(mode_badge_, p.border, 0);
    lv_obj_set_style_text_color(mode_badge_label_, p.info, 0);

    lv_obj_set_style_bg_color(scan_panel_, p.background, 0);
    lv_obj_set_style_bg_opa(scan_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(scan_status_label_, p.text, 0);
    lv_obj_set_style_text_color(scan_filter_label_, p.text_disabled, 0);
    lv_obj_set_style_bg_color(device_list_, p.surface, 0);
    lv_obj_set_style_border_color(device_list_, p.border, 0);

    lv_obj_set_style_bg_color(drive_panel_, p.background, 0);
    lv_obj_set_style_bg_opa(drive_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(joy_card_, p.surface, 0);
    lv_obj_set_style_border_color(joy_card_, p.border, 0);
    lv_obj_set_style_bg_color(joy_pad_, p.background, 0);
    lv_obj_set_style_border_color(joy_pad_, p.border, 0);
    lv_obj_set_style_bg_color(joy_hline_, p.border, 0);
    lv_obj_set_style_bg_color(joy_vline_, p.border, 0);
    lv_obj_set_style_bg_color(joy_knob_, p.primary, 0);
    lv_obj_set_style_border_color(joy_knob_, p.text, 0);
    lv_obj_set_style_text_color(joy_xy_label_, p.text, 0);

    lv_obj_set_style_bg_color(info_card_, p.surface, 0);
    lv_obj_set_style_border_color(info_card_, p.border, 0);
    lv_obj_set_style_text_color(speed_value_label_, p.text, 0);
    lv_obj_set_style_bg_color(speed_bar_, p.button, LV_PART_MAIN);
    lv_obj_set_style_bg_color(speed_bar_, p.primary, LV_PART_INDICATOR);
    lv_obj_set_style_text_color(avoid_value_label_, p.text, 0);
    lv_obj_set_style_text_color(north_value_label_, p.text, 0);
    lv_obj_set_style_text_color(led_value_label_, p.text, 0);
    lv_obj_set_style_border_color(led_swatch_, p.border, 0);
    lv_obj_set_style_text_color(tx_label_, p.text_disabled, 0);

    lv_obj_set_style_bg_color(shapes_panel_, p.background, 0);
    lv_obj_set_style_bg_opa(shapes_panel_, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(shapes_list_, p.surface, 0);
    lv_obj_set_style_border_color(shapes_list_, p.border, 0);
    lv_obj_set_style_bg_color(shape_info_card_, p.surface, 0);
    lv_obj_set_style_border_color(shape_info_card_, p.border, 0);
    lv_obj_set_style_text_color(shape_size_label_, p.text, 0);
    lv_obj_set_style_bg_color(shape_size_bar_, p.button, LV_PART_MAIN);
    lv_obj_set_style_bg_color(shape_size_bar_, p.info, LV_PART_INDICATOR);
    lv_obj_set_style_text_color(shape_loop_label_, p.text, 0);
    lv_obj_set_style_text_color(shape_state_label_, p.text, 0);
    lv_obj_set_style_text_color(shape_hint_label_, p.text_disabled, 0);

    lv_obj_set_style_bg_color(footer_bar_, p.bar, 0);
    lv_obj_set_style_bg_opa(footer_bar_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(footer_label_, p.text_disabled, 0);
}

void ProtoBotRemote::poll_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<ProtoBotRemote*>(lv_timer_get_user_data(timer));
    if (self) {
        self->on_poll_tick();
    }
}

void ProtoBotRemote::on_poll_tick() {
    const auto snap = client_.snapshot();

    sync_view_mode(snap);
    refresh_top_bar(snap);

    if (driving_view_) {
        if (shapes_view_) {
            smoothed_x_ = 100.0;
            smoothed_y_ = 100.0;
            refresh_shapes_view(snap);
        } else if (snap.state == platform::ble::ConnectionState::Connected) {
            const auto keys = platform::current_drive_keys();
            const int dx = (keys.right ? 1 : 0) - (keys.left ? 1 : 0);
            const int dy = (keys.forward ? 1 : 0) - (keys.backward ? 1 : 0);

            const auto idx = static_cast<size_t>(std::clamp(speed_level_, 1, 5) - 1);
            const double fwd_amp = keys.boost ? 100.0 : static_cast<double>(kSpeedAmplitudes[idx]);
            const double turn_amp = keys.boost ? static_cast<double>(kTurnAmplitudes[4])
                                               : static_cast<double>(kTurnAmplitudes[idx]);

            double target_x = 100.0;
            double target_y = 100.0;
            if (dx != 0 && dy != 0) {
                // Smooth carving arc when driving + turning simultaneously.
                target_y = 100.0 + static_cast<double>(dy) * (fwd_amp * 0.90);
                target_x = 100.0 + static_cast<double>(dx) * (turn_amp * 0.90);
            } else if (dy != 0) {
                target_y = 100.0 + static_cast<double>(dy) * fwd_amp;
            } else if (dx != 0) {
                // Gentle in-place rotation.
                target_x = 100.0 + static_cast<double>(dx) * turn_amp;
            }

            // Poll timer runs at ~30 Hz (33 ms): ramp smoothly on press (~180 ms),
            // snappier under Shift boost, snap to 100 immediately on release.
            smoothed_x_ = ramp_axis(smoothed_x_, target_x, keys.boost ? 14.0 : 9.0);
            smoothed_y_ = ramp_axis(smoothed_y_, target_y, keys.boost ? 20.0 : 12.0);

            int x = static_cast<int>(std::lround(smoothed_x_));
            const int y = static_cast<int>(std::lround(smoothed_y_));
            // ProtoBot DriveHandler mirrors xy_angle (180 - xy_angle) for non-spin angles,
            // which inverts X relative to pure in-place spin whenever Y != 100.
            if (x != 100 && y != 100) {
                x = 200 - x;
            }
            client_.set_joystick(static_cast<uint8_t>(std::clamp(x, 0, 200)),
                                 static_cast<uint8_t>(std::clamp(y, 0, 200)));
            refresh_drive_hud(snap);
        } else {
            smoothed_x_ = 100.0;
            smoothed_y_ = 100.0;
            refresh_drive_hud(snap);
        }
    } else {
        smoothed_x_ = 100.0;
        smoothed_y_ = 100.0;
        refresh_scan_list(snap);
    }
}

void ProtoBotRemote::sync_view_mode(const platform::ble::ClientSnapshot& snap) {
    const bool should_drive = (snap.state == platform::ble::ConnectionState::Connected ||
                               snap.state == platform::ble::ConnectionState::Reconnecting);
    if (should_drive == driving_view_) {
        return;
    }

    driving_view_ = should_drive;
    if (driving_view_) {
        platform::clear_drive_keys();
        shapes_view_ = false;
        shape_running_ = false;
        active_shape_num_ = 0;
        lv_obj_add_flag(scan_panel_, LV_OBJ_FLAG_HIDDEN);
        update_connected_subview();
    } else {
        platform::clear_drive_keys();
        shapes_view_ = false;
        shape_running_ = false;
        active_shape_num_ = 0;
        lv_obj_add_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(shapes_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(scan_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(footer_label_, "R:Scan  Tab:All  Ent:Conn  HoldEsc:Quit");
        last_device_list_signature_.clear();
    }
}

void ProtoBotRemote::update_connected_subview() {
    if (!driving_view_) return;
    if (shapes_view_) {
        platform::clear_drive_keys();
        client_.set_joystick(platform::ble::kAxisNeutral, platform::ble::kAxisNeutral);
        lv_obj_add_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(shapes_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(footer_label_, "1-5/Ent:Run  L:Loop  Spc:Stop  Tab:Drive");
    } else {
        lv_obj_add_flag(shapes_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(footer_label_, "Drive:WASD/Arr  Tab:Shapes  Spc:Stop");
    }
}

void ProtoBotRemote::refresh_top_bar(const platform::ble::ClientSnapshot& snap) {
    const auto p = view::palette(dark_mode_);
    lv_color_t dot_color = p.text_disabled;
    switch (snap.state) {
        case platform::ble::ConnectionState::Connected:
            dot_color = p.success;
            break;
        case platform::ble::ConnectionState::Scanning:
        case platform::ble::ConnectionState::Connecting:
        case platform::ble::ConnectionState::Reconnecting:
        case platform::ble::ConnectionState::Disconnecting:
            dot_color = p.warning;
            break;
        case platform::ble::ConnectionState::Error:
            dot_color = p.error;
            break;
        case platform::ble::ConnectionState::Idle:
            dot_color = p.text_disabled;
            break;
    }
    lv_obj_set_style_bg_color(status_dot_, dot_color, 0);

    if ((snap.state == platform::ble::ConnectionState::Connected ||
         snap.state == platform::ble::ConnectionState::Reconnecting) &&
        !snap.connected_name.empty()) {
        lv_label_set_text(title_label_, snap.connected_name.c_str());
    } else {
        lv_label_set_text(title_label_, "ProtoBot Remote");
    }

    if (snap.state == platform::ble::ConnectionState::Connected ||
        snap.state == platform::ble::ConnectionState::Reconnecting) {
        if (snap.battery_percent < 0) {
            lv_label_set_text(battery_label_, "BAT --%");
            lv_obj_set_style_text_color(battery_label_, p.text_disabled, 0);
        } else if (snap.battery_percent > 100) {
            lv_label_set_text(battery_label_, "BAT CHG");
            lv_obj_set_style_text_color(battery_label_, p.info, 0);
        } else {
            char bat_buf[16];
            std::snprintf(bat_buf, sizeof(bat_buf), "BAT %d%%", static_cast<int>(snap.battery_percent));
            lv_label_set_text(battery_label_, bat_buf);
            if (snap.battery_percent >= 50) {
                lv_obj_set_style_text_color(battery_label_, p.success, 0);
            } else if (snap.battery_percent >= 20) {
                lv_obj_set_style_text_color(battery_label_, p.warning, 0);
            } else {
                lv_obj_set_style_text_color(battery_label_, p.error, 0);
            }
        }
    } else {
        lv_label_set_text(battery_label_, "");
    }

    if (snap.simulated) {
        lv_label_set_text(mode_badge_label_, "SIM BLE");
    } else if (snap.state == platform::ble::ConnectionState::Connected) {
        lv_label_set_text(mode_badge_label_, "LINKED");
    } else if (snap.state == platform::ble::ConnectionState::Reconnecting) {
        lv_label_set_text(mode_badge_label_, "RECONN");
    } else if (snap.state == platform::ble::ConnectionState::Scanning) {
        lv_label_set_text(mode_badge_label_, "SCAN");
    } else {
        lv_label_set_text(mode_badge_label_, "BLE");
    }
}

void ProtoBotRemote::refresh_scan_list(const platform::ble::ClientSnapshot& snap) {
    const auto p = view::palette(dark_mode_);

    if (!snap.error_text.empty()) {
        lv_label_set_text(scan_status_label_, snap.error_text.c_str());
        lv_obj_set_style_text_color(scan_status_label_, p.error, 0);
    } else {
        lv_label_set_text(scan_status_label_, snap.status_text.c_str());
        lv_obj_set_style_text_color(scan_status_label_, p.text, 0);
    }

    lv_label_set_text(scan_filter_label_,
                      show_all_devices_ ? "Filter: All BLE" : "Filter: ProtoBot");

    cached_devices_ = snap.devices;
    if (cached_devices_.empty()) {
        selected_index_ = 0;
    } else if (selected_index_ >= cached_devices_.size()) {
        selected_index_ = cached_devices_.size() - 1;
    }

    const auto sig = build_device_signature(cached_devices_, selected_index_) + "|" + snap.error_text;
    if (sig == last_device_list_signature_) {
        return;
    }
    last_device_list_signature_ = sig;

    lv_obj_clean(device_list_);
    device_rows_.clear();

    if (cached_devices_.empty()) {
        auto* empty = lv_label_create(device_list_);
        lv_obj_set_style_text_font(empty, font_small_, 0);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(empty, view::kScreenWidth - 26);
        if (!snap.error_text.empty()) {
            lv_obj_set_style_text_color(empty, p.error, 0);
            std::string msg = snap.error_text;
            if (msg.find("AccessDenied") != std::string::npos) {
                msg += "\nHint: add user to 'bluetooth' group or run bluetoothctl.";
            } else if (msg.find("NotReady") != std::string::npos) {
                msg += "\nHint: adapter off or rfkill blocked (bluetoothctl power on).";
            }
            lv_label_set_text(empty, msg.c_str());
        } else {
            lv_obj_set_style_text_color(empty, p.text_disabled, 0);
            lv_label_set_text(empty,
                              snap.state == platform::ble::ConnectionState::Scanning
                                  ? "Listening for ProtoBot advertisements...\nPress Tab to show all BLE devices."
                                  : "No devices found.\nPress R to scan or Tab to show all BLE.");
        }
        return;
    }

    if (!snap.error_text.empty() && !cached_devices_.empty()) {
        auto* err_lbl = lv_label_create(device_list_);
        lv_obj_set_style_text_font(err_lbl, font_tiny_, 0);
        lv_obj_set_style_text_color(err_lbl, p.error, 0);
        lv_label_set_long_mode(err_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(err_lbl, view::kScreenWidth - 26);
        lv_label_set_text(err_lbl, snap.error_text.c_str());
    }

    for (size_t i = 0; i < cached_devices_.size(); ++i) {
        const auto& dev = cached_devices_[i];
        const bool selected = (i == selected_index_);

        auto* row = lv_obj_create(device_list_);
        lv_obj_set_size(row, LV_PCT(100), 26);
        lv_obj_set_style_radius(row, 4, 0);
        lv_obj_set_style_border_width(row, selected ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, p.primary, 0);
        lv_obj_set_style_bg_color(row, selected ? p.primary : p.button, 0);
        lv_obj_set_style_bg_opa(row, selected ? LV_OPA_30 : LV_OPA_60, 0);
        lv_obj_set_style_pad_hor(row, 6, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        auto* name_lbl = lv_label_create(row);
        lv_obj_set_style_text_font(name_lbl, font_body_, 0);
        lv_obj_set_style_text_color(name_lbl, p.text, 0);
        lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(name_lbl, 196);
        lv_obj_align(name_lbl, LV_ALIGN_LEFT_MID, 0, 0);

        std::string title = dev.name;
        if (dev.has_protobot_service) {
            title = "* " + title;
        }
        lv_label_set_text(name_lbl, title.c_str());

        auto* rssi_lbl = lv_label_create(row);
        lv_obj_set_style_text_font(rssi_lbl, font_tiny_, 0);
        lv_obj_set_style_text_color(rssi_lbl, selected ? p.text : p.text_disabled, 0);
        lv_obj_align(rssi_lbl, LV_ALIGN_RIGHT_MID, 0, 0);
        char rssi_buf[24];
        std::snprintf(rssi_buf, sizeof(rssi_buf), "%d dBm", static_cast<int>(dev.rssi));
        lv_label_set_text(rssi_lbl, rssi_buf);

        device_rows_.push_back(row);
    }

    if (selected_index_ < device_rows_.size()) {
        lv_obj_scroll_to_view(device_rows_[selected_index_], LV_ANIM_OFF);
    }
}

void ProtoBotRemote::refresh_drive_hud(const platform::ble::ClientSnapshot& snap) {
    const auto p = view::palette(dark_mode_);
    const auto keys = platform::current_drive_keys();

    // Update direction label highlights
    lv_obj_set_style_text_color(dir_up_label_, keys.forward ? p.primary : p.text_disabled, 0);
    lv_obj_set_style_text_color(dir_down_label_, keys.backward ? p.primary : p.text_disabled, 0);
    lv_obj_set_style_text_color(dir_left_label_, keys.left ? p.primary : p.text_disabled, 0);
    lv_obj_set_style_text_color(dir_right_label_, keys.right ? p.primary : p.text_disabled, 0);

    // Move knob relative to center of joy_pad_ using intuitive user direction
    const int max_offset = (kJoyPadSize - kJoyKnobSize) / 2 - 4;
    const int x_val = static_cast<int>(std::lround(smoothed_x_));
    const int y_val = static_cast<int>(std::lround(smoothed_y_));
    const int offset_x = ((x_val - 100) * max_offset) / 100;
    const int offset_y = -(((y_val - 100) * max_offset) / 100);
    lv_obj_align(joy_knob_, LV_ALIGN_CENTER, offset_x, offset_y);
    lv_obj_set_style_bg_color(joy_knob_,
                              (x_val != 100 || y_val != 100) ? p.success : p.primary,
                              0);

    char xy_buf[32];
    std::snprintf(xy_buf,
                  sizeof(xy_buf),
                  "X:%3d  Y:%3d",
                  static_cast<int>(snap.last_x),
                  static_cast<int>(snap.last_y));
    lv_label_set_text(joy_xy_label_, xy_buf);

    if (keys.boost) {
        lv_label_set_text(speed_value_label_, "BOOST! (100%)");
        lv_obj_set_style_text_color(speed_value_label_, p.warning, 0);
        lv_bar_set_value(speed_bar_, 5, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(speed_bar_, p.warning, LV_PART_INDICATOR);
    } else {
        const int amp = kSpeedAmplitudes[static_cast<size_t>(std::clamp(speed_level_, 1, 5) - 1)];
        char spd_buf[32];
        std::snprintf(spd_buf, sizeof(spd_buf), "Speed: %d/5 (%d%%)", speed_level_, amp);
        lv_label_set_text(speed_value_label_, spd_buf);
        lv_obj_set_style_text_color(speed_value_label_, p.text, 0);
        lv_bar_set_value(speed_bar_, speed_level_, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(speed_bar_, p.primary, LV_PART_INDICATOR);
    }

    lv_label_set_text(avoid_value_label_,
                      settings_.avoid_on ? "[O] Avoid: ON" : "[O] Avoid: OFF");
    lv_obj_set_style_text_color(avoid_value_label_, settings_.avoid_on ? p.success : p.text, 0);

    lv_label_set_text(north_value_label_,
                      settings_.face_north_on ? "[N] North: ON" : "[N] North: OFF");
    lv_obj_set_style_text_color(north_value_label_, settings_.face_north_on ? p.info : p.text, 0);

    const auto& preset = kLedPresets[led_preset_index_];
    char led_buf[32];
    std::snprintf(led_buf, sizeof(led_buf), "[L] LED: %s", preset.name);
    lv_label_set_text(led_value_label_, led_buf);
    lv_obj_set_style_bg_color(led_swatch_,
                              preset.on ? lv_color_make(preset.r, preset.g, preset.b) : p.background,
                              0);

    if (snap.state == platform::ble::ConnectionState::Reconnecting) {
        lv_label_set_text(tx_label_, "Reconnecting...");
        lv_obj_set_style_text_color(tx_label_, p.warning, 0);
    } else {
        char tx_buf[48];
        if (snap.heading_deg >= 0) {
            std::snprintf(tx_buf,
                          sizeof(tx_buf),
                          "HDG:%3d %s  TX:%llu",
                          static_cast<int>(snap.heading_deg),
                          heading_cardinal(snap.heading_deg),
                          static_cast<unsigned long long>(snap.packets_sent));
        } else {
            std::snprintf(tx_buf,
                          sizeof(tx_buf),
                          "TX:%llu  ERR:%llu",
                          static_cast<unsigned long long>(snap.packets_sent),
                          static_cast<unsigned long long>(snap.write_errors));
        }
        lv_label_set_text(tx_label_, tx_buf);
        lv_obj_set_style_text_color(tx_label_, p.text_disabled, 0);
    }
}

void ProtoBotRemote::refresh_shapes_view(const platform::ble::ClientSnapshot& snap) {
    const auto p = view::palette(dark_mode_);

    for (size_t i = 0; i < shape_rows_.size() && i < kShapePresets.size(); ++i) {
        const bool selected = (i == selected_shape_index_);
        const bool active = shape_running_ && (kShapePresets[i].id == active_shape_num_);
        auto* row = shape_rows_[i];
        lv_obj_set_style_border_width(row, selected ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, active ? p.success : p.primary, 0);
        lv_obj_set_style_bg_color(row, selected ? (active ? p.success : p.primary) : p.button, 0);
        lv_obj_set_style_bg_opa(row, selected ? LV_OPA_30 : LV_OPA_50, 0);
        lv_obj_set_style_text_color(shape_row_labels_[i], p.text, 0);
        lv_label_set_text(shape_row_badges_[i], active ? "RUN" : "");
        lv_obj_set_style_text_color(shape_row_badges_[i], p.success, 0);
    }

    char size_buf[24];
    std::snprintf(size_buf, sizeof(size_buf), "Size: %d%%", shape_size_);
    lv_label_set_text(shape_size_label_, size_buf);
    lv_bar_set_value(shape_size_bar_, shape_size_, LV_ANIM_OFF);

    lv_label_set_text(shape_loop_label_, shape_loop_ ? "[L] Loop: ON" : "[L] Loop: OFF");
    lv_obj_set_style_text_color(shape_loop_label_, shape_loop_ ? p.info : p.text, 0);

    if (snap.state == platform::ble::ConnectionState::Reconnecting) {
        lv_label_set_text(shape_state_label_, "Reconnecting...");
        lv_obj_set_style_text_color(shape_state_label_, p.warning, 0);
    } else if (shape_running_) {
        lv_label_set_text(shape_state_label_, "State: RUNNING");
        lv_obj_set_style_text_color(shape_state_label_, p.success, 0);
    } else {
        lv_label_set_text(shape_state_label_, "State: IDLE");
        lv_obj_set_style_text_color(shape_state_label_, p.text_disabled, 0);
    }
}

void ProtoBotRemote::push_settings() {
    // ProtoBot firmware computes `speed_reduction = 4U - value[8]`, so valid values are 1..3
    // (sending 4 causes divide-by-zero on the ESP32-C6!). Keep value[8] = 3 (full speed)
    // and scale joystick [X, Y] amplitude cleanly across our 5 UI speed levels.
    settings_.speed_reduction = 3;
    const auto& preset = kLedPresets[led_preset_index_];
    settings_.display_on = preset.on;
    settings_.red = preset.r;
    settings_.green = preset.g;
    settings_.blue = preset.b;
    client_.set_settings(settings_);
}

void ProtoBotRemote::select_previous() {
    if (cached_devices_.empty()) return;
    if (selected_index_ == 0) {
        selected_index_ = cached_devices_.size() - 1;
    } else {
        selected_index_--;
    }
    on_poll_tick();
}

void ProtoBotRemote::select_next() {
    if (cached_devices_.empty()) return;
    selected_index_ = (selected_index_ + 1) % cached_devices_.size();
    on_poll_tick();
}

void ProtoBotRemote::connect_selected() {
    if (cached_devices_.empty() || selected_index_ >= cached_devices_.size()) {
        return;
    }
    const auto& target = cached_devices_[selected_index_];
    LOG_INFO("connecting to ProtoBot: {} ({})", target.name, target.address);
    client_.connect(target.id);
}

void ProtoBotRemote::toggle_scan() {
    const auto snap = client_.snapshot();
    if (snap.state == platform::ble::ConnectionState::Scanning) {
        client_.stop_scan();
    } else {
        client_.start_scan();
    }
}

void ProtoBotRemote::toggle_show_all_devices() {
    show_all_devices_ = !show_all_devices_;
    client_.set_show_all_devices(show_all_devices_);
    client_.start_scan();
    last_device_list_signature_.clear();
}

void ProtoBotRemote::toggle_shapes_view() {
    if (!driving_view_) return;
    shapes_view_ = !shapes_view_;
    update_connected_subview();
}

void ProtoBotRemote::disconnect_and_return() {
    platform::clear_drive_keys();
    shape_running_ = false;
    active_shape_num_ = 0;
    client_.emergency_stop();
    client_.disconnect();
}

void ProtoBotRemote::emergency_stop() {
    platform::clear_drive_keys();
    smoothed_x_ = 100.0;
    smoothed_y_ = 100.0;
    shape_running_ = false;
    active_shape_num_ = 0;
    client_.emergency_stop();
}

void ProtoBotRemote::select_prev_shape() {
    if (selected_shape_index_ == 0) {
        selected_shape_index_ = kShapePresets.size() - 1;
    } else {
        selected_shape_index_--;
    }
}

void ProtoBotRemote::select_next_shape() {
    selected_shape_index_ = (selected_shape_index_ + 1) % kShapePresets.size();
}

void ProtoBotRemote::trigger_shape_at(size_t index) {
    if (index >= kShapePresets.size()) return;
    selected_shape_index_ = index;
    const uint8_t id = kShapePresets[index].id;
    shape_running_ = true;
    active_shape_num_ = id;
    platform::ble::ProtoBotShapeCommand cmd{};
    cmd.enabled = true;
    cmd.shape_num = id;
    cmd.size_thr = static_cast<uint8_t>(std::clamp(shape_size_, 10, 100));
    cmd.loop = shape_loop_;
    client_.send_shape(cmd);
}

void ProtoBotRemote::toggle_selected_shape() {
    if (selected_shape_index_ >= kShapePresets.size()) return;
    const uint8_t id = kShapePresets[selected_shape_index_].id;
    if (shape_running_ && active_shape_num_ == id) {
        stop_shape();
    } else {
        trigger_shape_at(selected_shape_index_);
    }
}

void ProtoBotRemote::adjust_shape_size(int delta) {
    shape_size_ = std::clamp(shape_size_ + delta, 10, 100);
    if (shape_running_) {
        trigger_shape_at(selected_shape_index_);
    }
}

void ProtoBotRemote::toggle_shape_loop() {
    shape_loop_ = !shape_loop_;
    if (shape_running_) {
        trigger_shape_at(selected_shape_index_);
    }
}

void ProtoBotRemote::stop_shape() {
    const uint8_t id = active_shape_num_ ? active_shape_num_ : kShapePresets[selected_shape_index_].id;
    shape_running_ = false;
    active_shape_num_ = 0;
    platform::ble::ProtoBotShapeCommand cmd{};
    cmd.enabled = false;
    cmd.shape_num = id;
    cmd.size_thr = static_cast<uint8_t>(std::clamp(shape_size_, 10, 100));
    cmd.loop = false;
    client_.send_shape(cmd);
    client_.emergency_stop();
}

void ProtoBotRemote::set_speed_level(int level) {
    speed_level_ = std::clamp(level, 1, 5);
}

void ProtoBotRemote::adjust_speed_level(int delta) {
    set_speed_level(speed_level_ + delta);
}

void ProtoBotRemote::toggle_avoid() {
    settings_.avoid_on = !settings_.avoid_on;
    settings_.front_avoid_on = settings_.avoid_on;
    push_settings();
}

void ProtoBotRemote::toggle_face_north() {
    settings_.face_north_on = !settings_.face_north_on;
    push_settings();
}

void ProtoBotRemote::cycle_led_preset() {
    led_preset_index_ = (led_preset_index_ + 1) % kLedPresets.size();
    push_settings();
}

} // namespace app
