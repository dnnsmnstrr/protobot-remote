/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "app.h"

#include "application_config.h"
#include "asset_manager.h"
#include "base_viewmodel.h"
#include "linux_input.h"
#include "logger.h"
#include "protobot_ble.h"
#include "protobot_remote.h"
#include "screenshot_service.h"
#include "theme.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#if USE_DESKTOP
#include "desktop_simulator_frame.h"
#endif

#if !USE_DESKTOP
#if APP_USE_DRM
#include "src/drivers/display/drm/lv_linux_drm.h"
#else
#include "src/drivers/display/fb/lv_linux_fbdev.h"
#endif
#endif

#ifndef APP_FRAMEBUFFER_DEVICE
#define APP_FRAMEBUFFER_DEVICE ""
#endif

#ifndef APP_DRM_DEVICE
#define APP_DRM_DEVICE "/dev/dri/card0"
#endif

#ifndef APP_DRM_CONNECTOR_ID
#define APP_DRM_CONNECTOR_ID -1
#endif

#ifndef APP_CONFIG_FILE
#define APP_CONFIG_FILE "protobot-remote.conf"
#endif

namespace app {
namespace {

void quit_requested_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* running = static_cast<bool*>(lv_observer_get_user_data(observer));
    if (running && lv_subject_get_int(subject)) {
        *running = false;
    }
}

struct DarkModePersistence {
    std::string config_path;
    bool last_dark_mode;
    lv_display_t* display;
    const lv_font_t* font;
    ProtoBotRemote* remote;
};

std::string writable_config_path() {
#if USE_DESKTOP
    return APP_CONFIG_FILE;
#else
    if (const char* xdg_config_home = std::getenv("XDG_CONFIG_HOME")) {
        const std::filesystem::path root(xdg_config_home);
        if (!root.empty() && root.is_absolute()) {
            return (root / "protobot-remote" / "protobot-remote.conf").string();
        }
    }
    if (const char* home = std::getenv("HOME")) {
        const std::filesystem::path root(home);
        if (!root.empty() && root.is_absolute()) {
            return (root / ".config" / "protobot-remote" / "protobot-remote.conf").string();
        }
    }
    return APP_CONFIG_FILE;
#endif
}

void persist_dark_mode_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* persistence = static_cast<DarkModePersistence*>(lv_observer_get_user_data(observer));
    if (!persistence) {
        return;
    }
    const bool dark_mode = lv_subject_get_int(subject) != 0;
    if (dark_mode == persistence->last_dark_mode) {
        return;
    }
    persistence->last_dark_mode = dark_mode;

    if (persistence->display) {
        view::apply_lvgl_theme(persistence->display, dark_mode, persistence->font);
    }
    if (persistence->remote) {
        persistence->remote->set_dark_mode(dark_mode);
    }

    ApplicationConfig config;
    config.dark_mode = dark_mode;
    std::string error;
    if (save_application_config(persistence->config_path, config, error)) {
        LOG_INFO("saved config: {} (dark_mode={})",
                 persistence->config_path,
                 config.dark_mode ? "yes" : "no");
    } else {
        LOG_WARN("failed to save config {}: {}", persistence->config_path, error);
    }
}

class RemoteKeyRouter {
public:
    RemoteKeyRouter(ProtoBotRemote& remote, viewmodel::BaseViewModel& view_model)
        : remote_(remote), view_model_(view_model) {
        platform::set_global_key_listener(global_key_listener, this);
        platform::set_key_release_listener(key_release_listener, this);
    }

    ~RemoteKeyRouter() {
        platform::clear_key_release_listener(key_release_listener, this);
        platform::clear_global_key_listener(global_key_listener, this);
    }

private:
    bool handle_key(uint32_t key, bool long_pressed) {
        if (key == LV_KEY_ESC) {
            if (long_pressed) {
                remote_.emergency_stop();
                view_model_.request_quit();
                pending_esc_ = false;
            } else {
                pending_esc_ = true;
            }
            return true;
        }

        if (long_pressed) {
            return true;
        }

        if (key == 't' || key == 'T') {
            view_model_.set_dark_mode(!view_model_.is_dark_mode());
            return true;
        }

        if (remote_.is_driving_view()) {
            if (key == '\t') {
                remote_.toggle_shapes_view();
                return true;
            }
            if (key == ' ') {
                remote_.emergency_stop();
                return true;
            }
            if (key == LV_KEY_BACKSPACE) {
                remote_.disconnect_and_return();
                return true;
            }

            if (remote_.is_shapes_view()) {
                switch (key) {
                    case LV_KEY_UP:
                    case 'w':
                    case 'W':
                    case 'f':
                    case 'F':
                        remote_.select_prev_shape();
                        return true;
                    case LV_KEY_DOWN:
                    case 's':
                    case 'S':
                    case 'x':
                    case 'X':
                        remote_.select_next_shape();
                        return true;
                    case LV_KEY_ENTER:
                        remote_.toggle_selected_shape();
                        return true;
                    case '1': remote_.trigger_shape_at(0); return true;
                    case '2': remote_.trigger_shape_at(1); return true;
                    case '3': remote_.trigger_shape_at(2); return true;
                    case '4': remote_.trigger_shape_at(3); return true;
                    case '5': remote_.trigger_shape_at(4); return true;
                    case LV_KEY_LEFT:
                    case 'a':
                    case 'A':
                    case 'z':
                    case 'Z':
                    case 'q':
                    case 'Q':
                    case '-':
                        remote_.adjust_shape_size(-10);
                        return true;
                    case LV_KEY_RIGHT:
                    case 'd':
                    case 'D':
                    case 'c':
                    case 'C':
                    case 'e':
                    case 'E':
                    case '+':
                    case '=':
                        remote_.adjust_shape_size(10);
                        return true;
                    case 'l':
                    case 'L':
                        remote_.toggle_shape_loop();
                        return true;
                    default:
                        return true;
                }
            }

            switch (key) {
                case '1': remote_.set_speed_level(1); return true;
                case '2': remote_.set_speed_level(2); return true;
                case '3': remote_.set_speed_level(3); return true;
                case '4': remote_.set_speed_level(4); return true;
                case '5': remote_.set_speed_level(5); return true;
                case 'q':
                case 'Q':
                case '-':
                    remote_.adjust_speed_level(-1);
                    return true;
                case 'e':
                case 'E':
                case '+':
                case '=':
                    remote_.adjust_speed_level(1);
                    return true;
                case 'o':
                case 'O':
                    remote_.toggle_avoid();
                    return true;
                case 'n':
                case 'N':
                    remote_.toggle_face_north();
                    return true;
                case 'l':
                case 'L':
                    remote_.cycle_led_preset();
                    return true;
                default:
                    // Driving keys (WASD / Arrows / FZXC) are tracked directly via
                    // platform::current_drive_keys() for simultaneous multi-key support.
                    return true;
            }
        }

        // Scan / Connect view
        switch (key) {
            case LV_KEY_UP:
            case 'w':
            case 'W':
            case 'f':
            case 'F':
            case '5':
                remote_.select_previous();
                return true;
            case LV_KEY_DOWN:
            case 's':
            case 'S':
            case 'x':
            case 'X':
            case '6':
                remote_.select_next();
                return true;
            case LV_KEY_ENTER:
            case '7':
                remote_.connect_selected();
                return true;
            case 'r':
            case 'R':
            case ' ':
                remote_.toggle_scan();
                return true;
            case '\t':
                remote_.toggle_show_all_devices();
                return true;
            default:
                return false;
        }
    }

    void handle_release(uint32_t key) {
        if (key == LV_KEY_ESC && pending_esc_) {
            pending_esc_ = false;
            if (remote_.is_driving_view()) {
                remote_.disconnect_and_return();
            }
        }
    }

    static bool global_key_listener(uint32_t key,
                                    const char*,
                                    bool long_pressed,
                                    void* user_data) {
        auto* self = static_cast<RemoteKeyRouter*>(user_data);
        return self && self->handle_key(key, long_pressed);
    }

    static void key_release_listener(uint32_t key, const char*, void* user_data) {
        auto* self = static_cast<RemoteKeyRouter*>(user_data);
        if (self) {
            self->handle_release(key);
        }
    }

    ProtoBotRemote& remote_;
    viewmodel::BaseViewModel& view_model_;
    bool pending_esc_{false};
};

#if !USE_DESKTOP
lv_display_t* init_device_display() {
#if APP_USE_DRM
    auto* display = lv_linux_drm_create();
    if (!display) {
        return nullptr;
    }

    if (lv_linux_drm_set_file(display, APP_DRM_DEVICE, APP_DRM_CONNECTOR_ID) != LV_RESULT_OK) {
        lv_display_delete(display);
        return nullptr;
    }

    platform::init_key_input(display);
    return display;
#else
    auto* display = lv_linux_fbdev_create();
    if (!display) {
        return nullptr;
    }

    std::string framebuffer;
    if (const char* override_path = std::getenv("LV_LINUX_FBDEV_DEVICE"); override_path && *override_path) {
        framebuffer = override_path;
    } else {
        std::ifstream fb_map("/proc/fb");
        std::string line;
        while (std::getline(fb_map, line)) {
            if (line.find("fb_st7789v") == std::string::npos) continue;
            const auto space = line.find(' ');
            if (space != std::string::npos) framebuffer = "/dev/" + line.substr(0, space);
            break;
        }
    }
    if (framebuffer.empty() && APP_FRAMEBUFFER_DEVICE[0] != '\0') framebuffer = APP_FRAMEBUFFER_DEVICE;
    if (framebuffer.empty()) {
        LOG_ERROR("no fb_st7789v framebuffer found; set LV_LINUX_FBDEV_DEVICE to override");
        lv_display_delete(display);
        return nullptr;
    }
    if (lv_linux_fbdev_set_file(display, framebuffer.c_str()) != LV_RESULT_OK) {
        LOG_ERROR("failed to open framebuffer {}", framebuffer);
        lv_display_delete(display);
        return nullptr;
    }

    platform::init_key_input(display);
    return display;
#endif
}
#endif

} // namespace

int Application::run() {
    logger::Logger::init();
    logger::Logger::set_tag("protobot");

    lv_init();

    AssetManager assets;
    for (const auto& root : assets.roots()) {
        LOG_INFO("asset root: {}", root.string());
    }

    viewmodel::BaseViewModel view_model;
    view_model.set_dark_mode(true);

    const std::string user_config_path = writable_config_path();
    std::string loaded_config_path = APP_CONFIG_FILE;
    if (user_config_path != APP_CONFIG_FILE) {
        std::error_code filesystem_error;
        if (std::filesystem::is_regular_file(user_config_path, filesystem_error)) {
            loaded_config_path = user_config_path;
        }
    }

    ApplicationConfig config;
    std::string config_error;
    if (load_application_config(loaded_config_path, config, config_error)) {
        view_model.set_dark_mode(config.dark_mode);
        LOG_INFO("loaded config: {} (dark_mode={})",
                 loaded_config_path,
                 config.dark_mode ? "yes" : "no");
    } else {
        LOG_WARN("failed to load config {}: {}; using defaults", loaded_config_path, config_error);
    }

#if USE_DESKTOP
    DesktopSimulatorFrame simulator_frame(assets);
    auto* display = simulator_frame.display();
#else
    auto* display = init_device_display();
#endif
    if (!display) {
        LOG_ERROR("failed to initialize display");
        return 1;
    }

    auto* standard_font = assets.load_standard_font(13);
    const auto* active_font = standard_font ? standard_font : LV_FONT_DEFAULT;
    view::apply_lvgl_theme(display, view_model.is_dark_mode(), active_font);

#if USE_DESKTOP
    simulator_frame.bind_dark_mode(view_model.dark_mode_subject());
#endif

    platform::ble::ProtoBotClient ble_client;
    ProtoBotRemote remote(assets, ble_client);
    lv_screen_load(remote.create_screen(view_model.is_dark_mode()));
    RemoteKeyRouter key_router(remote, view_model);

    DarkModePersistence dark_mode_persistence{
        user_config_path,
        view_model.is_dark_mode(),
        display,
        active_font,
        &remote,
    };
    auto* dark_mode_observer = lv_subject_add_observer(view_model.dark_mode_subject(),
                                                       persist_dark_mode_observer,
                                                       &dark_mode_persistence);

    bool running = true;
    auto* quit_observer = lv_subject_add_observer(view_model.quit_requested_subject(),
                                                  quit_requested_observer,
                                                  &running);

    LOG_INFO("ProtoBot Remote started at {}x{}",
             lv_display_get_horizontal_resolution(display),
             lv_display_get_vertical_resolution(display));

    bool initial_capture_done = false;
    while (running
#if USE_DESKTOP
           && simulator_frame.process_events()
#endif
    ) {
        lv_timer_handler();
        if (!initial_capture_done && std::getenv("PROTOBOT_SIMULATOR_CAPTURE")) {
            const auto capture = platform::screenshot::capture_active_screen();
            if (capture.success) {
                LOG_INFO("initial simulator screen captured: {}", capture.path);
            } else {
                LOG_WARN("initial simulator capture failed: {}", capture.error);
            }
            initial_capture_done = true;
        }
        lv_delay_ms(5);
    }

    ble_client.emergency_stop();

    if (quit_observer) {
        lv_observer_remove(quit_observer);
    }
    if (dark_mode_observer) {
        lv_observer_remove(dark_mode_observer);
    }

    return 0;
}

} // namespace app
