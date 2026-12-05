#include "protobot_ble.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
    std::string shape_char_path;
    std::string battery_char_path;
    std::string metrics_char_path;
    bool joystick_without_response{false};
    bool settings_without_response{false};
    bool shape_without_response{false};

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
    static const bool enabled = []() {
        const char* env = std::getenv("PROTOBOT_BLE_DEBUG");
        return env && env[0] != '\0' && std::strcmp(env, "0") != 0;
    }();
    if (!enabled) {
        return;
    }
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
    session.shape_char_path.clear();
    session.battery_char_path.clear();
    session.metrics_char_path.clear();
    session.joystick_without_response = false;
    session.settings_without_response = false;
    session.shape_without_response = false;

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
                        } else if (uuid_matches(uuid, kShapeUuid)) {
                            session.shape_char_path = object_path;
                            session.shape_without_response = has_wwr;
                            ble_log(std::string("Found SHAPE char: ") + object_path);
                        } else if (uuid_matches(uuid, kBatteryUuid)) {
                            session.battery_char_path = object_path;
                            ble_log(std::string("Found BATTERY char: ") + object_path);
                        } else if (uuid_matches(uuid, kMetricsUuid)) {
                            session.metrics_char_path = object_path;
                            ble_log(std::string("Found METRICS char: ") + object_path);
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

bool read_characteristic(GDBusConnection* bus,
                         const std::string& char_path,
                         std::vector<uint8_t>& out,
                         std::string& error_out) {
    out.clear();
    if (!bus || char_path.empty()) {
        error_out = "Characteristic unavailable";
        return false;
    }

    GVariantBuilder opts_builder;
    g_variant_builder_init(&opts_builder, G_VARIANT_TYPE_VARDICT);

    GError* error = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus,
        kBluezService,
        char_path.c_str(),
        kGattCharInterface,
        "ReadValue",
        g_variant_new("(a{sv})", &opts_builder),
        G_VARIANT_TYPE("(ay)"),
        G_DBUS_CALL_FLAGS_NONE,
        1500,
        nullptr,
        &error);
    if (!reply) {
        error_out = take_gerror(error);
        return false;
    }

    GVariant* bytes = g_variant_get_child_value(reply, 0);
    if (bytes) {
        gsize n = 0;
        const auto* data = static_cast<const uint8_t*>(
            g_variant_get_fixed_array(bytes, &n, sizeof(uint8_t)));
        if (data && n > 0) {
            out.assign(data, data + n);
        }
        g_variant_unref(bytes);
    }
    g_variant_unref(reply);
    return !out.empty();
}

bool send_initial_handshake(BluezSession& session,
                            const ProtoBotSettings& settings,
                            std::string& error_out) {
    // Let BlueZ finish internal GATT setup before the first ATT Write Request.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    if (!session.settings_char_path.empty()) {
        const auto pkt = settings.to_packet();
        bool settings_ok = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::string werr;
            if (write_characteristic(session.bus,
                                     session.settings_char_path,
                                     pkt.data(),
                                     pkt.size(),
                                     session.settings_without_response,
                                     werr)) {
                settings_ok = true;
                break;
            }
            ble_log("Initial SETTINGS write attempt " + std::to_string(attempt + 1) +
                    " failed: " + werr);
            error_out = werr;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (!settings_ok) {
            return false;
        }
        // Give ProtoBot's ESP32-C6 time to process isAppConnectionReady & EEPROM save.
        std::this_thread::sleep_for(std::chrono::milliseconds(180));
    }

    const uint8_t neutral[2] = {kAxisNeutral, kAxisNeutral};
    std::string jerr;
    if (!write_characteristic(session.bus,
                              session.joystick_char_path,
                              neutral,
                              sizeof(neutral),
                              session.joystick_without_response,
                              jerr)) {
        ble_log("Initial neutral JOYSTICK write failed: " + jerr);
        error_out = jerr;
        return false;
    }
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
    session.shape_char_path.clear();
    session.battery_char_path.clear();
    session.metrics_char_path.clear();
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
        auto_reconnect_ = false;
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
        auto_reconnect_ = false;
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

void ProtoBotClient::send_shape(const ProtoBotShapeCommand& shape) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shape_ = shape;
        shape_dirty_ = true;
    }
    cv_.notify_all();
}

void ProtoBotClient::emergency_stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target_x_ = kAxisNeutral;
        target_y_ = kAxisNeutral;
        joystick_dirty_ = true;
        if (shape_.enabled) {
            shape_.enabled = false;
            shape_dirty_ = true;
        }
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
        bool shp_dirty = false;
        bool show_all = false;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wait_ms = (state_.state == ConnectionState::Connected) ? 40 : 120;
            cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
                return stop_requested_ ||
                       pending_action_ != PendingAction::None ||
                       joystick_dirty_ ||
                       settings_dirty_ ||
                       shape_dirty_;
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
            shp_dirty = shape_dirty_;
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
            state_.battery_percent = 87;
            state_.heading_deg = 135;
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
            if (joy_dirty || set_dirty || shp_dirty || due) {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.last_x = tx_x;
                state_.last_y = tx_y;
                state_.packets_sent += (set_dirty ? 1 : 0) + (shp_dirty ? 1 : 0) + ((joy_dirty || due) ? 1 : 0);
                joystick_dirty_ = false;
                settings_dirty_ = false;
                shape_dirty_ = false;
                last_tx = now;
            }
        }
    }
#elif defined(APP_HAS_BLUEZ_GIO) && APP_HAS_BLUEZ_GIO
    BluezSession session;
    auto scan_started = clock::now();
    auto last_scan_poll = clock::now() - std::chrono::seconds(1);
    auto last_tx = clock::now();
    auto last_battery_poll = clock::now() - std::chrono::seconds(10);
    auto last_metrics_poll = clock::now() - std::chrono::seconds(10);
    int consecutive_write_errors = 0;
    int consecutive_in_progress = 0;

    while (true) {
        PendingAction action = PendingAction::None;
        std::string device_id;
        bool stop = false;
        ConnectionState cur_state = ConnectionState::Idle;
        uint8_t tx_x = kAxisNeutral;
        uint8_t tx_y = kAxisNeutral;
        bool joy_dirty = false;
        bool set_dirty = false;
        bool shp_dirty = false;
        ProtoBotSettings cur_settings{};
        ProtoBotShapeCommand cur_shape{};
        bool show_all = false;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wait_ms = (state_.state == ConnectionState::Connected) ? 35 : 150;
            cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
                return stop_requested_ ||
                       pending_action_ != PendingAction::None ||
                       joystick_dirty_ ||
                       settings_dirty_ ||
                       shape_dirty_;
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
            shp_dirty = shape_dirty_;
            cur_settings = settings_;
            cur_shape = shape_;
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
                if (dev_addr.empty() && device_id == last_device_id_) {
                    dev_name = last_device_name_;
                    dev_addr = last_device_address_;
                }
                last_device_id_ = device_id;
                last_device_name_ = dev_name;
                last_device_address_ = dev_addr;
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

            std::string handshake_err;
            if (!send_initial_handshake(session, cur_settings, handshake_err)) {
                disconnect_device(session);
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Error;
                state_.error_text = "Handshake: " + short_dbus_error(handshake_err);
                state_.status_text = "Init write failed";
                continue;
            }

            consecutive_write_errors = 0;
            consecutive_in_progress = 0;
            last_tx = clock::now();
            last_battery_poll = clock::now() - std::chrono::seconds(10);
            last_metrics_poll = clock::now() - std::chrono::seconds(10);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto_reconnect_ = true;
                state_.state = ConnectionState::Connected;
                state_.connected_name = dev_name;
                state_.connected_address = dev_addr;
                state_.status_text = "Connected";
                state_.error_text.clear();
                state_.last_x = kAxisNeutral;
                state_.last_y = kAxisNeutral;
                state_.battery_percent = -1;
                state_.heading_deg = -1;
                state_.packets_sent = 1;
                state_.write_errors = 0;
                joystick_dirty_ = false;
                settings_dirty_ = false;
            }
            continue;
        }

        if (cur_state == ConnectionState::Reconnecting) {
            bool keep_reconnecting = false;
            std::string target_id;
            std::string target_addr;
            std::string target_name;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                keep_reconnecting = auto_reconnect_;
                target_id = last_device_id_;
                target_addr = last_device_address_;
                target_name = last_device_name_;
            }
            if (!keep_reconnecting || target_id.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Idle;
                state_.status_text = "Disconnected";
                continue;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(700));
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!auto_reconnect_ || stop_requested_ || pending_action_ != PendingAction::None) {
                    continue;
                }
                state_.status_text = "Reconnecting...";
            }

            std::string err;
            if (!ensure_bus_and_adapter(session, err)) {
                continue;
            }

            // Try direct Connect first; if BlueZ pruned the object, run a short scan to find it again.
            GError* gerr = nullptr;
            GVariant* reply = g_dbus_connection_call_sync(session.bus,
                                                          kBluezService,
                                                          target_id.c_str(),
                                                          kDeviceInterface,
                                                          "Connect",
                                                          nullptr,
                                                          nullptr,
                                                          G_DBUS_CALL_FLAGS_NONE,
                                                          8000,
                                                          nullptr,
                                                          &gerr);
            if (!reply) {
                const std::string cerr = take_gerror(gerr);
                ble_log("Auto-reconnect Connect failed: " + cerr);
                if (cerr.find("UnknownObject") != std::string::npos) {
                    std::string scan_err;
                    if (start_discovery(session, scan_err)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2200));
                        std::string poll_err;
                        auto found = collect_devices(session, true, poll_err);
                        stop_discovery(session);
                        std::this_thread::sleep_for(std::chrono::milliseconds(250));
                        for (const auto& d : found) {
                            if ((!target_addr.empty() && d.address == target_addr) ||
                                (!target_name.empty() && d.name == target_name)) {
                                std::lock_guard<std::mutex> lock(mutex_);
                                last_device_id_ = d.id;
                                break;
                            }
                        }
                    }
                }
                continue;
            }
            g_variant_unref(reply);
            session.device_path = target_id;

            std::string gatt_err;
            if (!resolve_gatt_characteristics(session, gatt_err)) {
                ble_log("Auto-reconnect GATT resolve failed: " + gatt_err);
                disconnect_device(session);
                continue;
            }

            std::string handshake_err;
            if (!send_initial_handshake(session, cur_settings, handshake_err)) {
                ble_log("Auto-reconnect handshake failed: " + handshake_err);
                disconnect_device(session);
                continue;
            }

            consecutive_write_errors = 0;
            consecutive_in_progress = 0;
            last_tx = clock::now();
            last_battery_poll = clock::now() - std::chrono::seconds(10);
            last_metrics_poll = clock::now() - std::chrono::seconds(10);
            ble_log("Auto-reconnected to " + target_id);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                state_.state = ConnectionState::Connected;
                state_.connected_name = target_name.empty() ? "ProtoBot" : target_name;
                state_.connected_address = target_addr;
                state_.status_text = "Connected";
                state_.error_text.clear();
                state_.last_x = kAxisNeutral;
                state_.last_y = kAxisNeutral;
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
            // - 120ms keepalive while actively driving
            // - 1500ms heartbeat while idle at [100, 100]
            const bool change_due = joy_dirty && elapsed_ms >= 50;
            const bool periodic_due = elapsed_ms >= (driving ? 120 : 1500);

            bool immediate_link_loss = false;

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
                    consecutive_in_progress = 0;
                } else {
                    ble_log("Settings write error: " + write_err);
                    if (write_err.find("Not connected") != std::string::npos) {
                        immediate_link_loss = true;
                    } else if (write_err.find("In Progress") != std::string::npos) {
                        consecutive_in_progress++;
                    } else {
                        state_.write_errors++;
                        consecutive_write_errors++;
                        state_.error_text = "Settings: " + short_dbus_error(write_err);
                    }
                }
            }

            if (!immediate_link_loss && shp_dirty && !session.shape_char_path.empty()) {
                const auto pkt = cur_shape.to_packet();
                std::string write_err;
                const bool ok = write_characteristic(session.bus,
                                                     session.shape_char_path,
                                                     pkt.data(),
                                                     pkt.size(),
                                                     session.shape_without_response,
                                                     write_err);
                std::lock_guard<std::mutex> lock(mutex_);
                shape_dirty_ = false;
                if (ok) {
                    state_.packets_sent++;
                    consecutive_write_errors = 0;
                    consecutive_in_progress = 0;
                } else {
                    ble_log("Shape write error: " + write_err);
                    if (write_err.find("Not connected") != std::string::npos) {
                        immediate_link_loss = true;
                    } else if (write_err.find("In Progress") != std::string::npos) {
                        consecutive_in_progress++;
                    } else {
                        state_.write_errors++;
                        consecutive_write_errors++;
                        state_.error_text = "Shape: " + short_dbus_error(write_err);
                    }
                }
            }

            if (!immediate_link_loss && (change_due || periodic_due)) {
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
                    consecutive_in_progress = 0;
                } else {
                    ble_log("Joystick write error: " + write_err);
                    if (write_err.find("Not connected") != std::string::npos) {
                        immediate_link_loss = true;
                    } else if (write_err.find("In Progress") != std::string::npos) {
                        consecutive_in_progress++;
                    } else {
                        state_.write_errors++;
                        consecutive_write_errors++;
                        state_.error_text = "Drive: " + short_dbus_error(write_err);
                    }
                }
            }

            // Poll battery & heading gently when not actively sending a joystick write
            if (!immediate_link_loss && !driving && consecutive_write_errors == 0 &&
                consecutive_in_progress == 0) {
                if (!session.battery_char_path.empty() &&
                    (now - last_battery_poll) >= std::chrono::milliseconds(3000)) {
                    last_battery_poll = now;
                    std::vector<uint8_t> raw;
                    std::string rerr;
                    if (read_characteristic(session.bus, session.battery_char_path, raw, rerr) &&
                        !raw.empty()) {
                        std::lock_guard<std::mutex> lock(mutex_);
                        state_.battery_percent = static_cast<int16_t>(raw[0]);
                    }
                } else if (!session.metrics_char_path.empty() &&
                           (now - last_metrics_poll) >= std::chrono::milliseconds(1000)) {
                    last_metrics_poll = now;
                    std::vector<uint8_t> raw;
                    std::string rerr;
                    if (read_characteristic(session.bus, session.metrics_char_path, raw, rerr) &&
                        raw.size() >= 2) {
                        const uint16_t heading =
                            static_cast<uint16_t>(raw[0]) |
                            (static_cast<uint16_t>(raw[1]) << 8);
                        std::lock_guard<std::mutex> lock(mutex_);
                        state_.heading_deg = static_cast<int16_t>(heading % 360U);
                    }
                }
            }

            if (immediate_link_loss || consecutive_write_errors >= 3 || consecutive_in_progress >= 4) {
                ble_log("Link lost -> entering auto-reconnect");
                disconnect_device(session);
                std::lock_guard<std::mutex> lock(mutex_);
                target_x_ = kAxisNeutral;
                target_y_ = kAxisNeutral;
                joystick_dirty_ = false;
                state_.last_x = kAxisNeutral;
                state_.last_y = kAxisNeutral;
                if (auto_reconnect_) {
                    state_.state = ConnectionState::Reconnecting;
                    state_.status_text = "Reconnecting...";
                } else {
                    state_.state = ConnectionState::Error;
                    state_.connected_name.clear();
                    state_.connected_address.clear();
                    state_.status_text = "Connection lost";
                }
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
