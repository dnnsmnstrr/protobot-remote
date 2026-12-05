#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace platform::ble {

// ProtoBot / MicroLink BLE GATT UUIDs (from microbotsio/ProtoBot joystick.ino)
inline constexpr const char* kServiceUuid        = "12345678-1234-1234-1234-123456789012";
inline constexpr const char* kGeneralServiceUuid = "12345678-1234-1234-1234-123456789015";
inline constexpr const char* kJoystickUuid       = "abcd1234-abcd-1234-abcd-123456789012";
inline constexpr const char* kSettingsUuid       = "dcba4330-dcba-4321-dcba-432123456789";
inline constexpr const char* kShapeUuid          = "dcba4327-dcba-4321-dcba-432123456789";
inline constexpr const char* kBatteryUuid        = "56781234-5678-5678-5678-567812345671";
inline constexpr const char* kMetricsUuid        = "dcba4322-dcba-4321-dcba-432123456789";

inline constexpr uint8_t kAxisMin     = 0;
inline constexpr uint8_t kAxisNeutral = 100;
inline constexpr uint8_t kAxisMax     = 200;

struct ProtoBotDevice {
    std::string id;
    std::string name;
    std::string address;
    int16_t rssi{-127};
    bool has_protobot_service{false};
    bool is_likely_protobot{false};
};

struct ProtoBotSettings {
    bool avoid_on{false};
    bool front_avoid_on{false};
    bool face_north_on{false};
    bool display_on{true};
    uint8_t red{0xFF};
    uint8_t green{0xFF};
    uint8_t blue{0xFF};
    uint8_t speed_reduction{3};
    uint8_t touch_gesture{0};

    std::array<uint8_t, 10> to_packet() const {
        return {
            1,
            static_cast<uint8_t>(avoid_on ? 1 : 0),
            static_cast<uint8_t>(front_avoid_on ? 1 : 0),
            static_cast<uint8_t>(face_north_on ? 1 : 0),
            static_cast<uint8_t>(display_on ? 0xFF : 0x00),
            red,
            green,
            blue,
            speed_reduction,
            touch_gesture,
        };
    }
};

struct ProtoBotShapeCommand {
    bool enabled{false};
    uint8_t shape_num{1}; // 1=Circle, 2=Triangle, 3=Square, 4=Infinity, 5=Spin
    uint8_t size_thr{60}; // 0..100
    bool loop{false};

    std::array<uint8_t, 4> to_packet() const {
        return {
            static_cast<uint8_t>(enabled ? 1 : 0),
            shape_num,
            size_thr,
            static_cast<uint8_t>(loop ? 1 : 0),
        };
    }
};

enum class ConnectionState : uint8_t {
    Idle = 0,
    Scanning,
    Connecting,
    Connected,
    Reconnecting,
    Disconnecting,
    Error,
};

struct ClientSnapshot {
    ConnectionState state{ConnectionState::Idle};
    bool simulated{false};
    bool show_all_devices{false};
    std::string status_text;
    std::string error_text;
    std::string connected_name;
    std::string connected_address;
    std::vector<ProtoBotDevice> devices;
    uint8_t last_x{kAxisNeutral};
    uint8_t last_y{kAxisNeutral};
    int16_t battery_percent{-1}; // -1 = unknown, 0..100 = %, >100 = charging/USB
    int16_t heading_deg{-1};     // -1 = unknown, 0..359 deg
    uint64_t packets_sent{0};
    uint64_t write_errors{0};
};

class ProtoBotClient {
public:
    ProtoBotClient();
    ~ProtoBotClient();

    ProtoBotClient(const ProtoBotClient&) = delete;
    ProtoBotClient& operator=(const ProtoBotClient&) = delete;

    void start_scan();
    void stop_scan();
    void set_show_all_devices(bool show_all);
    void connect(const std::string& device_id);
    void disconnect();

    void set_joystick(uint8_t x, uint8_t y);
    void set_settings(const ProtoBotSettings& settings);
    void send_shape(const ProtoBotShapeCommand& shape);
    void emergency_stop();

    ClientSnapshot snapshot() const;

private:
    enum class PendingAction : uint8_t {
        None = 0,
        StartScan,
        StopScan,
        Connect,
        Disconnect,
    };

    void worker_loop();

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_requested_{false};

    PendingAction pending_action_{PendingAction::None};
    std::string pending_device_id_;

    bool auto_reconnect_{false};
    std::string last_device_id_;
    std::string last_device_name_;
    std::string last_device_address_;

    uint8_t target_x_{kAxisNeutral};
    uint8_t target_y_{kAxisNeutral};
    bool joystick_dirty_{false};

    ProtoBotSettings settings_{};
    bool settings_dirty_{false};

    ProtoBotShapeCommand shape_{};
    bool shape_dirty_{false};

    ClientSnapshot state_{};
};

} // namespace platform::ble
