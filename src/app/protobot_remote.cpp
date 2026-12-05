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

// Speed levels 1..5 map to joystick deflection amplitude (0..100 around neutral 100)
// and ProtoBot settings speed_reduction byte (1..5).
constexpr std::array<int, 5> kSpeedAmplitudes = {35, 55, 75, 90, 100};

constexpr int kTopBarHeight = 24;
constexpr int kFooterHeight = 20;
constexpr int kBodyTop = kTopBarHeight;
constexpr int kBodyHeight = view::kScreenHeight - kTopBarHeight - kFooterHeight; // 126px
constexpr int kJoyPadSize = 90;
constexpr int kJoyKnobSize = 14;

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
    build_footer_bar(screen_);

    lv_obj_add_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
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
    lv_obj_set_width(title_label_, 210);
    lv_obj_align(title_label_, LV_ALIGN_LEFT_MID, 15, 0);
    lv_label_set_text(title_label_, "ProtoBot Remote");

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
    lv_label_set_text(dir_up_label_, "W");
    lv_obj_align(dir_up_label_, LV_ALIGN_TOP_MID, 0, 1);

    dir_down_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_down_label_, font_tiny_, 0);
    lv_label_set_text(dir_down_label_, "S");
    lv_obj_align(dir_down_label_, LV_ALIGN_BOTTOM_MID, 0, -1);

    dir_left_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_left_label_, font_tiny_, 0);
    lv_label_set_text(dir_left_label_, "A");
    lv_obj_align(dir_left_label_, LV_ALIGN_LEFT_MID, 3, 0);

    dir_right_label_ = lv_label_create(joy_pad_);
    lv_obj_set_style_text_font(dir_right_label_, font_tiny_, 0);
    lv_label_set_text(dir_right_label_, "D");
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
        const auto keys = platform::current_drive_keys();
        int dx = (keys.right ? 1 : 0) - (keys.left ? 1 : 0);
        int dy = (keys.forward ? 1 : 0) - (keys.backward ? 1 : 0);

        const int amp = kSpeedAmplitudes[static_cast<size_t>(std::clamp(speed_level_, 1, 5) - 1)];
        // Normalize diagonals slightly so cornering stays smooth and controllable.
        double fx = static_cast<double>(dx);
        double fy = static_cast<double>(dy);
        if (dx != 0 && dy != 0) {
            constexpr double kInvSqrt2 = 0.70710678;
            fx *= kInvSqrt2;
            fy *= kInvSqrt2;
        }

        const int x = 100 + static_cast<int>(std::lround(fx * amp));
        const int y = 100 + static_cast<int>(std::lround(fy * amp));
        client_.set_joystick(static_cast<uint8_t>(std::clamp(x, 0, 200)),
                             static_cast<uint8_t>(std::clamp(y, 0, 200)));

        refresh_drive_hud(snap);
    } else {
        refresh_scan_list(snap);
    }
}

void ProtoBotRemote::sync_view_mode(const platform::ble::ClientSnapshot& snap) {
    const bool should_drive = (snap.state == platform::ble::ConnectionState::Connected);
    if (should_drive == driving_view_) {
        return;
    }

    driving_view_ = should_drive;
    if (driving_view_) {
        platform::clear_drive_keys();
        lv_obj_add_flag(scan_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(footer_label_, "WASD:Drive  1-5:Spd  Spc:Stop  Esc:Disc");
    } else {
        platform::clear_drive_keys();
        lv_obj_add_flag(drive_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(scan_panel_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(footer_label_, "R:Scan  Tab:All  Ent:Conn  HoldEsc:Quit");
        last_device_list_signature_.clear();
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

    if (snap.state == platform::ble::ConnectionState::Connected && !snap.connected_name.empty()) {
        lv_label_set_text(title_label_, snap.connected_name.c_str());
    } else {
        lv_label_set_text(title_label_, "ProtoBot Remote");
    }

    if (snap.simulated) {
        lv_label_set_text(mode_badge_label_, "SIM BLE");
    } else if (snap.state == platform::ble::ConnectionState::Connected) {
        lv_label_set_text(mode_badge_label_, "LINKED");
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

    // Move knob relative to center of joy_pad_
    const int max_offset = (kJoyPadSize - kJoyKnobSize) / 2 - 4;
    const int x_val = static_cast<int>(snap.last_x);
    const int y_val = static_cast<int>(snap.last_y);
    const int offset_x = ((x_val - 100) * max_offset) / 100;
    const int offset_y = -(((y_val - 100) * max_offset) / 100);
    lv_obj_align(joy_knob_, LV_ALIGN_CENTER, offset_x, offset_y);
    lv_obj_set_style_bg_color(joy_knob_,
                              (x_val != 100 || y_val != 100) ? p.success : p.primary,
                              0);

    char xy_buf[32];
    std::snprintf(xy_buf, sizeof(xy_buf), "X:%3d  Y:%3d", x_val, y_val);
    lv_label_set_text(joy_xy_label_, xy_buf);

    const int amp = kSpeedAmplitudes[static_cast<size_t>(std::clamp(speed_level_, 1, 5) - 1)];
    char spd_buf[32];
    std::snprintf(spd_buf, sizeof(spd_buf), "Speed: %d/5 (%d%%)", speed_level_, amp);
    lv_label_set_text(speed_value_label_, spd_buf);
    lv_bar_set_value(speed_bar_, speed_level_, LV_ANIM_OFF);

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

    char tx_buf[40];
    std::snprintf(tx_buf,
                  sizeof(tx_buf),
                  "TX:%llu  ERR:%llu",
                  static_cast<unsigned long long>(snap.packets_sent),
                  static_cast<unsigned long long>(snap.write_errors));
    lv_label_set_text(tx_label_, tx_buf);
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

void ProtoBotRemote::disconnect_and_return() {
    platform::clear_drive_keys();
    client_.emergency_stop();
    client_.disconnect();
}

void ProtoBotRemote::emergency_stop() {
    platform::clear_drive_keys();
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
