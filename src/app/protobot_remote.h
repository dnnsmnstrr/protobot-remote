#pragma once

#include "lvgl.h"
#include "protobot_ble.h"

#include <cstdint>
#include <string>
#include <vector>

namespace app {

class AssetManager;

class ProtoBotRemote {
public:
    ProtoBotRemote(AssetManager& assets, platform::ble::ProtoBotClient& client);
    ~ProtoBotRemote();

    ProtoBotRemote(const ProtoBotRemote&) = delete;
    ProtoBotRemote& operator=(const ProtoBotRemote&) = delete;

    lv_obj_t* create_screen(bool dark_mode);
    void set_dark_mode(bool dark_mode);

    bool is_driving_view() const { return driving_view_; }
    bool is_shapes_view() const { return driving_view_ && shapes_view_; }

    // Scan screen navigation
    void select_previous();
    void select_next();
    void connect_selected();
    void toggle_scan();
    void toggle_show_all_devices();

    // Drive screen controls
    void toggle_shapes_view();
    void disconnect_and_return();
    void emergency_stop();
    void set_speed_level(int level);
    void adjust_speed_level(int delta);
    void toggle_avoid();
    void toggle_face_north();
    void cycle_led_preset();

    // Shapes screen controls
    void select_prev_shape();
    void select_next_shape();
    void trigger_shape_at(size_t index);
    void toggle_selected_shape();
    void adjust_shape_size(int delta);
    void toggle_shape_loop();
    void stop_shape();

private:
    static void poll_timer_cb(lv_timer_t* timer);
    void on_poll_tick();

    void build_top_bar(lv_obj_t* parent);
    void build_scan_view(lv_obj_t* parent);
    void build_drive_view(lv_obj_t* parent);
    void build_shapes_view(lv_obj_t* parent);
    void build_footer_bar(lv_obj_t* parent);

    void apply_theme();
    void sync_view_mode(const platform::ble::ClientSnapshot& snap);
    void update_connected_subview();
    void refresh_top_bar(const platform::ble::ClientSnapshot& snap);
    void refresh_scan_list(const platform::ble::ClientSnapshot& snap);
    void refresh_drive_hud(const platform::ble::ClientSnapshot& snap);
    void refresh_shapes_view(const platform::ble::ClientSnapshot& snap);
    void push_settings();

    AssetManager& assets_;
    platform::ble::ProtoBotClient& client_;

    bool dark_mode_{true};
    bool driving_view_{false};
    bool shapes_view_{false};
    bool show_all_devices_{false};
    int speed_level_{3}; // 1..5
    double smoothed_x_{100.0};
    double smoothed_y_{100.0};
    size_t led_preset_index_{0};
    platform::ble::ProtoBotSettings settings_{};

    size_t selected_shape_index_{0};
    int shape_size_{60}; // 10..100
    bool shape_loop_{false};
    bool shape_running_{false};
    uint8_t active_shape_num_{0};

    std::vector<platform::ble::ProtoBotDevice> cached_devices_;
    size_t selected_index_{0};
    std::string last_device_list_signature_;

    const lv_font_t* font_title_{nullptr};
    const lv_font_t* font_body_{nullptr};
    const lv_font_t* font_small_{nullptr};
    const lv_font_t* font_tiny_{nullptr};

    lv_timer_t* poll_timer_{nullptr};

    // Root and chrome
    lv_obj_t* screen_{nullptr};
    lv_obj_t* top_bar_{nullptr};
    lv_obj_t* status_dot_{nullptr};
    lv_obj_t* title_label_{nullptr};
    lv_obj_t* battery_label_{nullptr};
    lv_obj_t* mode_badge_{nullptr};
    lv_obj_t* mode_badge_label_{nullptr};
    lv_obj_t* footer_bar_{nullptr};
    lv_obj_t* footer_label_{nullptr};

    // Scan view
    lv_obj_t* scan_panel_{nullptr};
    lv_obj_t* scan_status_label_{nullptr};
    lv_obj_t* scan_filter_label_{nullptr};
    lv_obj_t* device_list_{nullptr};
    std::vector<lv_obj_t*> device_rows_;

    // Drive HUD view
    lv_obj_t* drive_panel_{nullptr};
    lv_obj_t* joy_card_{nullptr};
    lv_obj_t* joy_pad_{nullptr};
    lv_obj_t* joy_hline_{nullptr};
    lv_obj_t* joy_vline_{nullptr};
    lv_obj_t* joy_knob_{nullptr};
    lv_obj_t* dir_up_label_{nullptr};
    lv_obj_t* dir_down_label_{nullptr};
    lv_obj_t* dir_left_label_{nullptr};
    lv_obj_t* dir_right_label_{nullptr};
    lv_obj_t* joy_xy_label_{nullptr};

    lv_obj_t* info_card_{nullptr};
    lv_obj_t* speed_value_label_{nullptr};
    lv_obj_t* speed_bar_{nullptr};
    lv_obj_t* avoid_value_label_{nullptr};
    lv_obj_t* north_value_label_{nullptr};
    lv_obj_t* led_swatch_{nullptr};
    lv_obj_t* led_value_label_{nullptr};
    lv_obj_t* tx_label_{nullptr};

    // Shapes view
    lv_obj_t* shapes_panel_{nullptr};
    lv_obj_t* shapes_list_{nullptr};
    std::vector<lv_obj_t*> shape_rows_;
    std::vector<lv_obj_t*> shape_row_labels_;
    std::vector<lv_obj_t*> shape_row_badges_;
    lv_obj_t* shape_info_card_{nullptr};
    lv_obj_t* shape_size_label_{nullptr};
    lv_obj_t* shape_size_bar_{nullptr};
    lv_obj_t* shape_loop_label_{nullptr};
    lv_obj_t* shape_state_label_{nullptr};
    lv_obj_t* shape_hint_label_{nullptr};
};

} // namespace app
