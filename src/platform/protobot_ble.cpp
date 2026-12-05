#include "protobot_ble.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>

#if !USE_DESKTOP && defined(APP_HAS_BLUEZ_GIO) && APP_HAS_BLUEZ_GIO
#include <gio/gio.h>
#include <fstream>
#endif

namespace platform::ble {
namespace {

std::string to_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool name_matches_protobot(const std::string& name) {
    const auto lower = to_lower(name);
    return lower.find("protobot") != std::string::npos ||
           lower.find("bot") != std::string::npos ||
           lower.find("robot") != std::string::npos;
}

bool uuid_matches(const std::string& a, const char* b) {
    return to_lower(a) == to_lower(b);
}

void sort_devices(std::vector<ProtoBotDevice>& devices) {
    std::sort(devices.begin(), devices.end(), [](const ProtoBotDevice& a, const ProtoBotDevice& b) {
        if (a.has_protobot_service != b.has_protobot_service) {
            return a.has_protobot_service > b.has_protobot_service;
        }
        if (a.is_likely_protobot != b.is_likely_protobot) {
            return a.is_likely_protobot > b.is_likely_protobot;
        }
        if (a.rssi != b.rssi) {
            return a.rssi > b.rssi;
        }
        return a.name < b.name;
    });
}

#if !USE_DESKTOP && defined(APP_HAS_BLUEZ_GIO) && APP_HAS_BLUEZ_GIO

constexpr const char* kBluezService           = "org.bluez";
constexpr const char* kObjectManagerInterface = "org.freedesktop.DBus.ObjectManager";
constexpr const char* kPropertiesInterface    = "org.freedesktop.DBus.Properties";
constexpr const char* kAdapterInterface       = "org.bluez.Adapter1";
constexpr const char* kDeviceInterface        = "org.bluez.Device1";
constexpr const char* kGattCharInterface      = "org.bluez.GattCharacteristic1";

struct BluezSession {
    GDBusConnection* bus{nullptr};
    std::string adapter_path;
    bool discovering{false};

    std::string device_path;
    std::string joystick_char_path;
    std::string settings_char_path;
    bool joystick_without_response{false};
    bool settings_without_response{false};

    ~BluezSession() {
        if (bus) {
            g_object_unref(bus);
            bus = nullptr;
        }
    }
};

std::string take_gerror(GError*& error) {
    if (!error) {
        return {};
    }
    std::string message = error->message ? error->message : "unknown D-Bus error";
    g_error_free(error);
    error = nullptr;
    return message;
}

void ble_log(const std::string& msg) {
    std::ofstream out("/tmp/protobot-remote.log", std::ios::app);
    if (out) {
        out << msg << "\n";
    }
}

std::string short_dbus_error(const std::string& raw) {
    const std::string prefix = "GDBus.Error:";
    if (raw.rfind(prefix, 0) == 0) {
        return raw.substr(prefix.size());
    }
    return raw;
}

GVariant* get_managed_objects(GDBusConnection* bus, std::string& error_out) {
    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(bus,
                                                  kBluezService,
                                                  "/",
                                                  kObjectManagerInterface,
                                                  "GetManagedObjects",
                                                  nullptr,
                                                  G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
                                                  G_DBUS_CALL_FLAGS_NONE,
                                                  4000,
                                                  nullptr,
                                                  &error);
    if (!reply) {
        error_out = take_gerror(error);
        return nullptr;
    }
    return reply;
}

bool ensure_bus_and_adapter(BluezSession& session, std::string& error_out) {
    if (!session.bus) {
        GError* error = nullptr;
        session.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
        if (!session.bus) {
            error_out = "D-Bus connect failed: " + take_gerror(error);
            return false;
        }
    }

    if (!session.adapter_path.empty()) {
        return true;
    }

    GVariant* reply = get_managed_objects(session.bus, error_out);
    if (!reply) {
        error_out = "BlueZ query failed: " + error_out;
        return false;
    }

    GVariantIter* objects_iter = nullptr;
    g_variant_get(reply, "(a{oa{sa{sv}}})", &objects_iter);
    const gchar* object_path = nullptr;
    GVariant* ifaces = nullptr;
    while (g_variant_iter_next(objects_iter, "{&o@a{sa{sv}}}", &object_path, &ifaces)) {
        GVariant* adapter_props = g_variant_lookup_value(ifaces, kAdapterInterface, G_VARIANT_TYPE_VARDICT);
        if (adapter_props) {
            session.adapter_path = object_path;
            g_variant_unref(adapter_props);
            g_variant_unref(ifaces);
            break;
        }
        g_variant_unref(ifaces);
    }
    g_variant_iter_free(objects_iter);
    g_variant_unref(reply);

    if (session.adapter_path.empty()) {
        error_out = "No Bluetooth adapter found (is bluetoothd running?)";
        return false;
    }

    // Check current Powered state first so we only call Properties.Set when needed.
    bool is_powered = false;
    {
        GError* get_err = nullptr;
        GVariant* get_reply = g_dbus_connection_call_sync(
            session.bus,
            kBluezService,
            session.adapter_path.c_str(),
            kPropertiesInterface,
            "Get",
            g_variant_new("(ss)", kAdapterInterface, "Powered"),
            G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            nullptr,
            &get_err);
        if (get_reply) {
            GVariant* inner = nullptr;
            g_variant_get(get_reply, "(v)", &inner);
            if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_BOOLEAN)) {
                is_powered = (g_variant_get_boolean(inner) == TRUE);
            }
            if (inner) g_variant_unref(inner);
            g_variant_unref(get_reply);
        } else if (get_err) {
            g_error_free(get_err);
        }
    }

    if (!is_powered) {
        GError* set_err = nullptr;
        GVariant* set_reply = g_dbus_connection_call_sync(
            session.bus,
            kBluezService,
            session.adapter_path.c_str(),
            kPropertiesInterface,
            "Set",
            g_variant_new("(ssv)", kAdapterInterface, "Powered", g_variant_new_boolean(TRUE)),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            3000,
            nullptr,
            &set_err);
        if (set_reply) {
            g_variant_unref(set_reply);
            // Give the BCM43430/BlueZ adapter a moment to finish powering up.
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        } else if (set_err) {
            const std::string msg = take_gerror(set_err);
            if (msg.find("Busy") != std::string::npos) {
                // Adapter is already transitioning to powered-on; wait briefly and continue.
                std::this_thread::sleep_for(std::chrono::milliseconds(800));
            } else {
                error_out = "Adapter power-on failed: " + msg;
                return false;
            }
        }
    }

    return true;
}

bool call_start_discovery(BluezSession& session, std::string& error_out) {
    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(session.bus,
                                                  kBluezService,
                                                  session.adapter_path.c_str(),
                                                  kAdapterInterface,
                                                  "StartDiscovery",
                                                  nullptr,
                                                  nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE,
                                                  4000,
                                                  nullptr,
                                                  &error);
    if (!reply) {
        error_out = take_gerror(error);
        if (error_out.find("InProgress") != std::string::npos) {
            error_out.clear();
            return true;
        }
        return false;
    }
    g_variant_unref(reply);
    return true;
}

bool start_discovery(BluezSession& session, std::string& error_out) {
    if (!ensure_bus_and_adapter(session, error_out)) {
        return false;
    }

    // Prefer LE transport so scanning finds ProtoBot quickly.
    GVariantBuilder filter_builder;
    g_variant_builder_init(&filter_builder, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&filter_builder, "{sv}", "Transport", g_variant_new_string("le"));
    GError* filter_error = nullptr;
    GVariant* filter_reply = g_dbus_connection_call_sync(
        session.bus,
        kBluezService,
        session.adapter_path.c_str(),
        kAdapterInterface,
        "SetDiscoveryFilter",
        g_variant_new("(a{sv})", &filter_builder),
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        nullptr,
        &filter_error);
    if (filter_reply) {
        g_variant_unref(filter_reply);
    } else if (filter_error) {
        g_error_free(filter_error);
    }

    std::string first_err;
    if (!call_start_discovery(session, first_err)) {
        // Retry once without transport filter (some Pi/BlueZ stacks reject LE-only filter
        // or need a short delay after powering on).
        GVariantBuilder empty_filter;
        g_variant_builder_init(&empty_filter, G_VARIANT_TYPE_VARDICT);
        GError* clear_err = nullptr;
        GVariant* clear_reply = g_dbus_connection_call_sync(
            session.bus,
            kBluezService,
            session.adapter_path.c_str(),
            kAdapterInterface,
            "SetDiscoveryFilter",
            g_variant_new("(a{sv})", &empty_filter),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            nullptr,
            &clear_err);
        if (clear_reply) g_variant_unref(clear_reply);
        if (clear_err) g_error_free(clear_err);

        std::this_thread::sleep_for(std::chrono::milliseconds(300));

        std::string second_err;
        if (!call_start_discovery(session, second_err)) {
            error_out = "BLE scan failed: " + second_err;
            return false;
        }
    }

    session.discovering = true;
    return true;
}

void stop_discovery(BluezSession& session) {
    if (!session.bus || session.adapter_path.empty() || !session.discovering) {
        return;
    }
    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(session.bus,
                                                  kBluezService,
                                                  session.adapter_path.c_str(),
                                                  kAdapterInterface,
                                                  "StopDiscovery",
                                                  nullptr,
                                                  nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE,
                                                  2000,
                                                  nullptr,
                                                  &error);
    if (reply) {
        g_variant_unref(reply);
    }
    if (error) {
        g_error_free(error);
    }
    session.discovering = false;
}

std::vector<ProtoBotDevice> collect_devices(BluezSession& session,
                                            bool include_all,
                                            std::string& error_out) {
    std::vector<ProtoBotDevice> result;
    if (!session.bus) {
        return result;
    }

    GVariant* reply = get_managed_objects(session.bus, error_out);
    if (!reply) {
        return result;
    }

    GVariantIter* objects_iter = nullptr;
    g_variant_get(reply, "(a{oa{sa{sv}}})", &objects_iter);
    const gchar* object_path = nullptr;
    GVariant* ifaces = nullptr;

    while (g_variant_iter_next(objects_iter, "{&o@a{sa{sv}}}", &object_path, &ifaces)) {
        GVariant* dev_props = g_variant_lookup_value(ifaces, kDeviceInterface, G_VARIANT_TYPE_VARDICT);
        if (dev_props) {
            ProtoBotDevice item;
            item.id = object_path;

            const gchar* address = nullptr;
            if (g_variant_lookup(dev_props, "Address", "&s", &address) && address) {
                item.address = address;
            }

            const gchar* name = nullptr;
            if (g_variant_lookup(dev_props, "Name", "&s", &name) && name && name[0] != '\0') {
                item.name = name;
            } else if (g_variant_lookup(dev_props, "Alias", "&s", &name) && name && name[0] != '\0') {
                item.name = name;
            } else {
                item.name = item.address.empty() ? "Unknown BLE" : item.address;
            }

            gint16 rssi = -127;
            if (g_variant_lookup(dev_props, "RSSI", "n", &rssi)) {
                item.rssi = rssi;
            }

            GVariant* uuids = g_variant_lookup_value(dev_props, "UUIDs", G_VARIANT_TYPE_STRING_ARRAY);
            if (uuids) {
                GVariantIter uuid_iter;
                g_variant_iter_init(&uuid_iter, uuids);
                const gchar* uuid = nullptr;
                while (g_variant_iter_next(&uuid_iter, "&s", &uuid)) {
                    if (uuid && (uuid_matches(uuid, kServiceUuid) || uuid_matches(uuid, kGeneralServiceUuid))) {
                        item.has_protobot_service = true;
                        break;
                    }
                }
                g_variant_unref(uuids);
            }

            item.is_likely_protobot = item.has_protobot_service || name_matches_protobot(item.name);

            if (include_all || item.is_likely_protobot) {
                result.push_back(std::move(item));
            }
            g_variant_unref(dev_props);
        }
        g_variant_unref(ifaces);
    }

    g_variant_iter_free(objects_iter);
    g_variant_unref(reply);

    sort_devices(result);
    return result;
}

bool resolve_gatt_characteristics(BluezSession& session, std::string& error_out) {
    session.joystick_char_path.clear();
    session.settings_char_path.clear();
    session.joystick_without_response = false;
    session.settings_without_response = false;

    const std::string prefix = session.device_path + "/";
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(8);

    while (std::chrono::steady_clock::now() < deadline) {
        GVariant* reply = get_managed_objects(session.bus, error_out);
        if (!reply) {
            return false;
        }

        bool services_resolved = false;
        bool is_connected = true;
        GVariantIter* objects_iter = nullptr;
        g_variant_get(reply, "(a{oa{sa{sv}}})", &objects_iter);
        const gchar* object_path = nullptr;
        GVariant* ifaces = nullptr;

        while (g_variant_iter_next(objects_iter, "{&o@a{sa{sv}}}", &object_path, &ifaces)) {
            if (session.device_path == object_path) {
                GVariant* dev_props = g_variant_lookup_value(ifaces, kDeviceInterface, G_VARIANT_TYPE_VARDICT);
                if (dev_props) {
                    gboolean resolved = FALSE;
                    if (g_variant_lookup(dev_props, "ServicesResolved", "b", &resolved)) {
                        services_resolved = (resolved == TRUE);
                    }
                    gboolean conn = FALSE;
                    if (g_variant_lookup(dev_props, "Connected", "b", &conn)) {
                        is_connected = (conn == TRUE);
                    }
                    g_variant_unref(dev_props);
                }
            } else if (std::strncmp(object_path, prefix.c_str(), prefix.size()) == 0) {
                GVariant* char_props = g_variant_lookup_value(ifaces, kGattCharInterface, G_VARIANT_TYPE_VARDICT);
                if (char_props) {
                    const gchar* uuid = nullptr;
                    if (g_variant_lookup(char_props, "UUID", "&s", &uuid) && uuid) {
                        bool has_wwr = false;
                        GVariant* flags = g_variant_lookup_value(char_props, "Flags", G_VARIANT_TYPE_STRING_ARRAY);
                        if (flags) {
                            GVariantIter f_iter;
                            g_variant_iter_init(&f_iter, flags);
                            const gchar* flag = nullptr;
                            while (g_variant_iter_next(&f_iter, "&s", &flag)) {
                                if (flag && std::strcmp(flag, "write-without-response") == 0) {
                                    has_wwr = true;
                                }
                            }
                            g_variant_unref(flags);
                        }

                        if (uuid_matches(uuid, kJoystickUuid)) {
                            session.joystick_char_path = object_path;
                            session.joystick_without_response = has_wwr;
                            ble_log(std::string("Found JOYSTICK char: ") + object_path +
                                    (has_wwr ? " (write-without-response)" : " (write-request)"));
                        } else if (uuid_matches(uuid, kSettingsUuid)) {
                            session.settings_char_path = object_path;
                            session.settings_without_response = has_wwr;
                            ble_log(std::string("Found SETTINGS char: ") + object_path +
                                    (has_wwr ? " (write-without-response)" : " (write-request)"));
                        }
                    }
                    g_variant_unref(char_props);
                }
            }
            g_variant_unref(ifaces);
        }

        g_variant_iter_free(objects_iter);
        g_variant_unref(reply);

        if (!session.joystick_char_path.empty()) {
            return true;
        }
        if (services_resolved) {
            error_out = "Connected, but ProtoBot joystick characteristic not found";
            return false;
        }
        if (!is_connected &&
            (std::chrono::steady_clock::now() - started) > std::chrono::milliseconds(500)) {
            ble_log("Device disconnected during GATT service resolution");
            error_out = "Disconnected during GATT discovery";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    error_out = "Timed out waiting for ProtoBot GATT services";
    return false;
}

bool write_characteristic(GDBusConnection* bus,
                          const std::string& char_path,
                          const uint8_t* data,
                          size_t length,
                          bool without_response,
                          std::string& error_out) {
    if (!bus || char_path.empty()) {
        error_out = "Characteristic unavailable";
        return false;
    }

    GVariantBuilder bytes_builder;
    g_variant_builder_init(&bytes_builder, G_VARIANT_TYPE("ay"));
    for (size_t i = 0; i < length; ++i) {
        g_variant_builder_add(&bytes_builder, "y", static_cast<guchar>(data[i]));
    }

    GVariantBuilder opts_builder;
    g_variant_builder_init(&opts_builder, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts_builder,
                          "{sv}",
                          "type",
                          g_variant_new_string(without_response ? "command" : "request"));

    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus,
        kBluezService,
        char_path.c_str(),
        kGattCharInterface,
        "WriteValue",
        g_variant_new("(aya{sv})", &bytes_builder, &opts_builder),
        nullptr,
        G_DBUS_CALL_FLAGS_NONE,
        2500,
        nullptr,
        &error);
    if (!reply) {
        error_out = take_gerror(error);
        return false;
    }
    g_variant_unref(reply);
    return true;
}

void disconnect_device(BluezSession& session) {
    if (!session.bus || session.device_path.empty()) {
        return;
    }
    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(session.bus,
                                                  kBluezService,
                                                  session.device_path.c_str(),
                                                  kDeviceInterface,
                                                  "Disconnect",
                                                  nullptr,
                                                  nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE,
                                                  3000,
                                                  nullptr,
                                                  &error);
    if (reply) {
        g_variant_unref(reply);
    }
    if (error) {
        g_error_free(error);
    }
    session.device_path.clear();
    session.joystick_char_path.clear();
    session.settings_char_path.clear();
}

#endif

} // namespace

ProtoBotClient::ProtoBotClient() {
#if USE_DESKTOP
    state_.simulated = true;
    state_.status_text = "Simulator ready (mock BLE)";
#elif defined(APP_HAS_BLUEZ_GIO) && APP_HAS_BLUEZ_GIO
    state_.simulated = false;
    state_.status_text = "Ready to scan for ProtoBot";
#else
    state_.simulated = false;
    state_.status_text = "BLE backend unavailable";
#endif
    worker_ = std::thread(&ProtoBotClient::worker_loop, this);
}

ProtoBotClient::~ProtoBotClient() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_x_ = kAxisNeutral;
        target_y_ = kAxisNeutral;
        joystick_dirty_ = true;
        stop_requested_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void ProtoBotClient::start_scan() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_action_ = PendingAction::StartScan;
    }
    cv_.notify_all();
}

void ProtoBotClient::stop_scan() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_action_ = PendingAction::StopScan;
    }
    cv_.notify_all();
}

void ProtoBotClient::set_show_all_devices(bool show_all) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_.show_all_devices = show_all;
    }
    cv_.notify_all();
}

void ProtoBotClient::connect(const std::string& device_id) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_device_id_ = device_id;
        pending_action_ = PendingAction::Connect;
    }
    cv_.notify_all();
}

void ProtoBotClient::disconnect() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_x_ = kAxisNeutral;
        target_y_ = kAxisNeutral;
        joystick_dirty_ = true;
        pending_action_ = PendingAction::Disconnect;
    }
    cv_.notify_all();
}

void ProtoBotClient::set_joystick(uint8_t x, uint8_t y) {
    x = std::clamp(x, kAxisMin, kAxisMax);
    y = std::clamp(y, kAxisMin, kAxisMax);
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_x_ != x || target_y_ != y) {
        target_x_ = x;
        target_y_ = y;
        joystick_dirty_ = true;
        cv_.notify_all();
    }
}

void ProtoBotClient::set_settings(const ProtoBotSettings& settings) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        settings_ = settings;
        settings_dirty_ = true;
    }
    cv_.notify_all();
}

void ProtoBotClient::emergency_stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_x_ = kAxisNeutral;
        target_y_ = kAxisNeutral;
        joystick_dirty_ = true;
    }
    cv_.notify_all();
}

ClientSnapshot ProtoBotClient::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

void ProtoBotClient::worker_loop() {
    using clock = std::chrono::steady_clock;

#if USE_DESKTOP
    auto scan_started = clock::now();
    auto last_tx = clock::now();

    while (true) {
        PendingAction action = PendingAction::None;
        std::string device_id;
        bool stop = false;
        ConnectionState cur_state = ConnectionState::Idle;
        uint8_t tx_x = kAxisNeutral;
        uint8_t tx_y = kAxisNeutral;
        bool joy_dirty = false;
        bool set_dirty = false;
        bool show_all = false;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wait_ms = (state_.state == ConnectionState::Connected) ? 40 : 120;
            cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
                return stop_requested_ ||
                       pending_action_ != PendingAction::None ||
                       joystick_dirty_ ||
                       settings_dirty_;
            });

            stop = stop_requested_;
            action = pending_action_;
            pending_action_ = PendingAction::None;
            device_id = pending_device_id_;
            cur_state = state_.state;
            tx_x = target_x_;
            tx_y = target_y_;
            joy_dirty = joystick_dirty_;
            set_dirty = settings_dirty_;
            show_all = state_.show_all_devices;
        }

        if (stop) {
            break;
        }

        if (action == PendingAction::StartScan) {
            scan_started = clock::now();
            std::lock_guard<std::mutex> lock(mutex_);
            state_.state = ConnectionState::Scanning;
            state_.error_text.clear();
            state_.status_text = "Scanning (simulated BLE)...";
            state_.devices.clear();
        } else if (action == PendingAction::StopScan) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_.state == ConnectionState::Scanning) {
                state_.state = ConnectionState::Idle;
                state_.status_text = state_.devices.empty()
                    ? "No ProtoBot found"
                    : "Select a ProtoBot to connect";
            }
        } else if (action == PendingAction::Connect) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Connecting;
                state_.error_text.clear();
                state_.status_text = "Connecting (simulated)...";
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            std::lock_guard<std::mutex> lock(mutex_);
            std::string found_name = "ProtoBot-Sim";
            std::string found_addr = "AA:BB:CC:DD:EE:01";
            for (const auto& d : state_.devices) {
                if (d.id == device_id) {
                    found_name = d.name;
                    found_addr = d.address;
                    break;
                }
            }
            state_.state = ConnectionState::Connected;
            state_.connected_name = found_name;
            state_.connected_address = found_addr;
            state_.status_text = "Connected (simulated)";
            state_.last_x = kAxisNeutral;
            state_.last_y = kAxisNeutral;
            state_.packets_sent = 1; // initial settings packet
            settings_dirty_ = false;
            joystick_dirty_ = false;
            last_tx = clock::now();
        } else if (action == PendingAction::Disconnect) {
            std::lock_guard<std::mutex> lock(mutex_);
            state_.state = ConnectionState::Idle;
            state_.connected_name.clear();
            state_.connected_address.clear();
            state_.last_x = kAxisNeutral;
            state_.last_y = kAxisNeutral;
            state_.status_text = "Disconnected";
        } else if (cur_state == ConnectionState::Scanning) {
            if (clock::now() - scan_started > std::chrono::milliseconds(350)) {
                std::lock_guard<std::mutex> lock(mutex_);
                std::vector<ProtoBotDevice> mock = {
                    {"mock://protobot-1", "ProtoBot-Demo", "C6:42:10:00:01:A1", -48, true, true},
                    {"mock://protobot-2", "ProtoBot-Lab", "C6:42:10:00:02:B4", -63, true, true},
                };
                if (show_all) {
                    mock.push_back({"mock://other-1", "Desk-Speaker", "11:22:33:44:55:66", -79, false, false});
                }
                state_.devices = std::move(mock);
                state_.status_text = "Simulated scan active";
            }
        } else if (cur_state == ConnectionState::Connected) {
            const auto now = clock::now();
            const bool driving = (tx_x != kAxisNeutral || tx_y != kAxisNeutral);
            const bool due = (now - last_tx) >= std::chrono::milliseconds(driving ? 40 : 250);
            if (joy_dirty || set_dirty || due) {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.last_x = tx_x;
                state_.last_y = tx_y;
                state_.packets_sent += (set_dirty ? 1 : 0) + ((joy_dirty || due) ? 1 : 0);
                joystick_dirty_ = false;
                settings_dirty_ = false;
                last_tx = now;
            }
        }
    }
#elif defined(APP_HAS_BLUEZ_GIO) && APP_HAS_BLUEZ_GIO
    BluezSession session;
    auto scan_started = clock::now();
    auto last_scan_poll = clock::now() - std::chrono::seconds(1);
    auto last_tx = clock::now();
    int consecutive_write_errors = 0;

    while (true) {
        PendingAction action = PendingAction::None;
        std::string device_id;
        bool stop = false;
        ConnectionState cur_state = ConnectionState::Idle;
        uint8_t tx_x = kAxisNeutral;
        uint8_t tx_y = kAxisNeutral;
        bool joy_dirty = false;
        bool set_dirty = false;
        ProtoBotSettings cur_settings{};
        bool show_all = false;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wait_ms = (state_.state == ConnectionState::Connected) ? 35 : 150;
            cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
                return stop_requested_ ||
                       pending_action_ != PendingAction::None ||
                       joystick_dirty_ ||
                       settings_dirty_;
            });

            stop = stop_requested_;
            action = pending_action_;
            pending_action_ = PendingAction::None;
            device_id = pending_device_id_;
            cur_state = state_.state;
            tx_x = target_x_;
            tx_y = target_y_;
            joy_dirty = joystick_dirty_;
            set_dirty = settings_dirty_;
            cur_settings = settings_;
            show_all = state_.show_all_devices;
        }

        if (stop) {
            if (!session.joystick_char_path.empty()) {
                const uint8_t stop_pkt[2] = {kAxisNeutral, kAxisNeutral};
                std::string ignored;
                write_characteristic(session.bus,
                                     session.joystick_char_path,
                                     stop_pkt,
                                     sizeof(stop_pkt),
                                     session.joystick_without_response,
                                     ignored);
            }
            stop_discovery(session);
            disconnect_device(session);
            break;
        }

        if (action == PendingAction::StartScan) {
            if (!session.device_path.empty()) {
                const uint8_t stop_pkt[2] = {kAxisNeutral, kAxisNeutral};
                std::string ignored;
                write_characteristic(session.bus,
                                     session.joystick_char_path,
                                     stop_pkt,
                                     sizeof(stop_pkt),
                                     session.joystick_without_response,
                                     ignored);
                disconnect_device(session);
            }

            std::string error;
            if (!start_discovery(session, error)) {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Error;
                state_.error_text = error;
                state_.status_text = "BLE scan error";
            } else {
                scan_started = clock::now();
                last_scan_poll = clock::now() - std::chrono::seconds(1);
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Scanning;
                state_.error_text.clear();
                state_.status_text = "Scanning BLE...";
            }
            continue;
        }

        if (action == PendingAction::StopScan) {
            stop_discovery(session);
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_.state == ConnectionState::Scanning) {
                state_.state = ConnectionState::Idle;
                state_.status_text = state_.devices.empty()
                    ? "Scan stopped (none found)"
                    : "Select a ProtoBot";
            }
            continue;
        }

        if (action == PendingAction::Disconnect) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Disconnecting;
                state_.status_text = "Stopping & disconnecting...";
            }
            if (!session.joystick_char_path.empty()) {
                const uint8_t stop_pkt[2] = {kAxisNeutral, kAxisNeutral};
                std::string ignored;
                write_characteristic(session.bus,
                                     session.joystick_char_path,
                                     stop_pkt,
                                     sizeof(stop_pkt),
                                     session.joystick_without_response,
                                     ignored);
            }
            disconnect_device(session);
            std::lock_guard<std::mutex> lock(mutex_);
            state_.state = ConnectionState::Idle;
            state_.connected_name.clear();
            state_.connected_address.clear();
            state_.last_x = kAxisNeutral;
            state_.last_y = kAxisNeutral;
            state_.status_text = "Disconnected";
            continue;
        }

        if (action == PendingAction::Connect) {
            const bool was_discovering = session.discovering;
            stop_discovery(session);
            disconnect_device(session);
            if (was_discovering) {
                // Let the BCM43430 radio finish exiting LE scan mode before Connect().
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }

            std::string dev_name = "ProtoBot";
            std::string dev_addr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Connecting;
                state_.error_text.clear();
                state_.status_text = "Connecting...";
                for (const auto& d : state_.devices) {
                    if (d.id == device_id) {
                        dev_name = d.name;
                        dev_addr = d.address;
                        break;
                    }
                }
            }

            std::string error;
            if (!ensure_bus_and_adapter(session, error)) {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Error;
                state_.error_text = error;
                state_.status_text = "Adapter error";
                continue;
            }

            bool connected_and_resolved = false;
            std::string last_err;
            bool need_rescan = false;

            for (int attempt = 0; attempt < 3; ++attempt) {
                if (attempt > 0) {
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        state_.status_text = "Retrying connect (" + std::to_string(attempt + 1) + "/3)...";
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(450));
                }

                GError* gerr = nullptr;
                GVariant* reply = g_dbus_connection_call_sync(session.bus,
                                                              kBluezService,
                                                              device_id.c_str(),
                                                              kDeviceInterface,
                                                              "Connect",
                                                              nullptr,
                                                              nullptr,
                                                              G_DBUS_CALL_FLAGS_NONE,
                                                              10000,
                                                              nullptr,
                                                              &gerr);
                if (!reply) {
                    last_err = take_gerror(gerr);
                    ble_log("Connect attempt " + std::to_string(attempt + 1) + " failed: " + last_err);
                    if (last_err.find("UnknownObject") != std::string::npos) {
                        need_rescan = true;
                        break;
                    }
                    continue;
                }
                g_variant_unref(reply);
                ble_log("Connected to " + device_id + " (attempt " + std::to_string(attempt + 1) + ")");

                session.device_path = device_id;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    state_.status_text = "Resolving GATT...";
                }

                if (resolve_gatt_characteristics(session, last_err)) {
                    connected_and_resolved = true;
                    break;
                }

                ble_log("GATT resolve attempt " + std::to_string(attempt + 1) + " failed: " + last_err);
                disconnect_device(session);
            }

            if (need_rescan) {
                std::string scan_err;
                if (start_discovery(session, scan_err)) {
                    scan_started = clock::now();
                    last_scan_poll = clock::now() - std::chrono::seconds(1);
                    std::lock_guard<std::mutex> lock(mutex_);
                    state_.state = ConnectionState::Scanning;
                    state_.error_text.clear();
                    state_.status_text = "Rescanning for ProtoBot...";
                    continue;
                }
            }

            if (!connected_and_resolved) {
                disconnect_device(session);
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Error;
                state_.error_text = "Connect: " + short_dbus_error(last_err);
                state_.status_text = "Connect failed";
                continue;
            }

            // Send initial 10-byte settings packet (matching ProtoBot joystick.ino)
            if (!session.settings_char_path.empty()) {
                const auto pkt = cur_settings.to_packet();
                std::string write_err;
                write_characteristic(session.bus,
                                     session.settings_char_path,
                                     pkt.data(),
                                     pkt.size(),
                                     session.settings_without_response,
                                     write_err);
                // Give ProtoBot's ESP32-C6 time to complete its EEPROM save on first connect.
                std::this_thread::sleep_for(std::chrono::milliseconds(180));
            }

            // Send initial neutral joystick packet [100, 100]
            const uint8_t neutral[2] = {kAxisNeutral, kAxisNeutral};
            std::string joy_err;
            write_characteristic(session.bus,
                                 session.joystick_char_path,
                                 neutral,
                                 sizeof(neutral),
                                 session.joystick_without_response,
                                 joy_err);

            consecutive_write_errors = 0;
            last_tx = clock::now();

            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Connected;
                state_.connected_name = dev_name;
                state_.connected_address = dev_addr;
                state_.status_text = "Connected";
                state_.error_text.clear();
                state_.last_x = kAxisNeutral;
                state_.last_y = kAxisNeutral;
                state_.packets_sent = 1;
                state_.write_errors = 0;
                joystick_dirty_ = false;
                settings_dirty_ = false;
            }
            continue;
        }

        if (cur_state == ConnectionState::Scanning) {
            const auto now = clock::now();
            if (now - last_scan_poll >= std::chrono::milliseconds(400)) {
                last_scan_poll = now;
                std::string poll_err;
                auto found = collect_devices(session, show_all, poll_err);
                std::lock_guard<std::mutex> lock(mutex_);
                if (poll_err.empty()) {
                    state_.devices = std::move(found);
                }
            }
            if (now - scan_started >= std::chrono::seconds(12)) {
                stop_discovery(session);
                std::lock_guard<std::mutex> lock(mutex_);
                if (state_.state == ConnectionState::Scanning) {
                    state_.state = ConnectionState::Idle;
                    state_.status_text = state_.devices.empty()
                        ? "No ProtoBot found (R to rescan)"
                        : "Select a ProtoBot";
                }
            }
        } else if (cur_state == ConnectionState::Connected) {
            const auto now = clock::now();
            const bool driving = (tx_x != kAxisNeutral || tx_y != kAxisNeutral);
            const auto elapsed_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tx).count();
            // Rate-limit joystick writes so we never flood BlueZ/ESP32-C6 ATT queues:
            // - Immediate on change (min 50ms spacing)
            // - 100ms keepalive while actively driving
            // - 1000ms heartbeat while idle at [100, 100]
            const bool change_due = joy_dirty && elapsed_ms >= 50;
            const bool periodic_due = elapsed_ms >= (driving ? 100 : 1000);

            if (set_dirty && !session.settings_char_path.empty()) {
                const auto pkt = cur_settings.to_packet();
                std::string write_err;
                const bool ok = write_characteristic(session.bus,
                                                     session.settings_char_path,
                                                     pkt.data(),
                                                     pkt.size(),
                                                     session.settings_without_response,
                                                     write_err);
                std::lock_guard<std::mutex> lock(mutex_);
                settings_dirty_ = false;
                if (ok) {
                    state_.packets_sent++;
                    consecutive_write_errors = 0;
                } else {
                    ble_log("Settings write error: " + write_err);
                    if (write_err.find("In Progress") == std::string::npos) {
                        state_.write_errors++;
                        consecutive_write_errors++;
                        state_.error_text = "Settings: " + short_dbus_error(write_err);
                    }
                }
            }

            if (change_due || periodic_due) {
                const uint8_t pkt[2] = {tx_x, tx_y};
                std::string write_err;
                const bool ok = write_characteristic(session.bus,
                                                     session.joystick_char_path,
                                                     pkt,
                                                     sizeof(pkt),
                                                     session.joystick_without_response,
                                                     write_err);
                last_tx = now;
                std::lock_guard<std::mutex> lock(mutex_);
                joystick_dirty_ = false;
                if (ok) {
                    state_.last_x = tx_x;
                    state_.last_y = tx_y;
                    state_.packets_sent++;
                    consecutive_write_errors = 0;
                } else {
                    ble_log("Joystick write error: " + write_err);
                    if (write_err.find("In Progress") == std::string::npos) {
                        state_.write_errors++;
                        consecutive_write_errors++;
                        state_.error_text = "Drive: " + short_dbus_error(write_err);
                    }
                }
            }

            if (consecutive_write_errors >= 5) {
                ble_log("Disconnecting after 5 consecutive write errors");
                disconnect_device(session);
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Error;
                state_.connected_name.clear();
                state_.connected_address.clear();
                state_.last_x = kAxisNeutral;
                state_.last_y = kAxisNeutral;
                state_.status_text = "Connection lost (Enter to reconnect)";
            }
        }
    }
#else
    while (true) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] { return stop_requested_; });
        break;
    }
#endif
}

} // namespace platform::ble
