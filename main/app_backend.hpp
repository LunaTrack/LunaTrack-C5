#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "config_store.hpp"
#include "control_backend.hpp"

namespace c5 {
class ControlServer;
class SpiReceiver;
class StatusLed;
class UdpForwarder;
class WifiLink;
} // namespace c5

namespace app {

class Ag32Manager;

constexpr std::size_t DEVICE_NAME_MAX_BYTES = 32U;

// Applies LOG_LEVEL_C5 (0 error, 1 warning, 2 info, 3 debug) to every esp_log
// tag; the log ring sees only what passes, so LOG forwarding follows.
void apply_c5_log_level(std::uint8_t level);

// The default DEVICE_NAME, facial-v2-XXXX. CONFIG_PARAMS.md names the last two
// device_id bytes, but device_id is the base MAC followed by two zero bytes
// (components/udp_forwarder/discovery.cpp), so XXXX is taken from MAC bytes 4
// and 5, the last two bytes that differ between boards. The setup access
// point SSID uses the same rule.
void default_device_name(char (&name)[DEVICE_NAME_MAX_BYTES + 1U]);

// The application behind the control server: the device settings of
// CONFIGURE_DEVICE, the STATUS and DEVICE_INFO results, and the capture
// commands, which go to the AG32 manager. Called from the server task, except
// poll() (supervisor task) and set_fault_record() (any task).
class AppBackend final : public c5::ControlBackend {
public:
    void start(c5::ConfigStore&          store,
               const c5::DeviceSettings& settings,
               Ag32Manager&              manager,
               c5::WifiLink&             wifi,
               c5::StatusLed&            led,
               c5::UdpForwarder&         forwarder,
               c5::SpiReceiver&          receiver,
               c5::ControlServer&        server);

    // Runs the actions that must follow a reply: the ENCRYPTION_POLICY event,
    // the WIFI_BAND reconnect and the restarts after FACTORY_RESET and
    // ENTER_SETUP. Called by the supervisor every 100 ms. Every such action is
    // queued by the server task before it sends the reply, and send_event()
    // only posts to the server queue, so the event always leaves after the ACK.
    void poll();

    // The fault record for DEVICE_INFO, kept current by the supervisor.
    void set_fault_record(const c5::FaultRecord& record);

    // A copy of the settings in effect.
    c5::DeviceSettings settings();

    // ControlBackend.
    bool        submit(std::uint32_t token, std::uint8_t request_type, const std::uint8_t* body, std::size_t body_bytes) override;
    void        configure_device(const std::uint8_t* body, std::size_t body_bytes, c5::CommandResult& result) override;
    std::size_t status(std::uint8_t data_flags, std::uint8_t* out, std::size_t capacity) override;
    std::size_t device_info(std::uint8_t* out, std::size_t capacity) override;
    void        capture_state(std::uint8_t& state, std::uint16_t& epoch) override;
    std::uint8_t data_encryption() override;
    bool         discovery_enabled() override;
    std::uint8_t log_forward() override;
    const char*  device_name() override;
    void         connection_started(bool encrypted) override;
    void         connection_ended() override;
    bool         supports_setup() override;
    void         enter_setup() override;
    void         factory_reset() override;

private:
    // One configure entry as parsed from the body.
    struct Entry {
        std::uint8_t        param = 0U;
        std::uint8_t        target = 0U;
        bool                is_string = false;
        std::int32_t        value = 0;
        std::uint8_t        length = 0U;
        const std::uint8_t* text = nullptr;
    };

    static bool next_entry(const std::uint8_t*& cursor, const std::uint8_t* end, Entry& entry);

    // Settings lock held.
    void configure_get(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void configure_set(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void configure_reset(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void apply(const c5::DeviceSettings& previous, c5::DeviceSettings& next);
    bool append_numeric(c5::CommandResult& result, std::uint8_t param);
    bool append_name(c5::CommandResult& result);
    void publish();

    c5::ConfigStore*   store = nullptr;
    Ag32Manager*       manager = nullptr;
    c5::WifiLink*      wifi = nullptr;
    c5::StatusLed*     led = nullptr;
    c5::UdpForwarder*  forwarder = nullptr;
    c5::SpiReceiver*   receiver = nullptr;
    c5::ControlServer* server = nullptr;

    // Under mutex.
    SemaphoreHandle_t  mutex = nullptr;
    c5::DeviceSettings current {};
    c5::FaultRecord    fault {};

    // Copies of the settings the server reads on every loop pass (about every
    // 20 ms), so those getters never wait for the mutex. Written by publish().
    std::atomic<std::uint8_t> encryption_now { 1U };
    std::atomic<std::uint8_t> discovery_now { 1U };
    std::atomic<std::uint8_t> log_forward_now { 0U };
    std::atomic<std::uint8_t> debug_now { 0U };

    // The name in effect: the setting, or the default. Read by the server task
    // without the lock for DISCOVERY; it changes only on a SET of DEVICE_NAME,
    // and a torn read only garbles one DISCOVERY.
    char name[DEVICE_NAME_MAX_BYTES + 1U] = {};

    // Deferred actions, under mutex.
    bool         policy_pending = false;
    std::uint8_t policy_previous = 0U;
    std::uint8_t policy_next = 0U;
    bool         band_pending = false;
    std::uint8_t band_next = 0U;
    std::int64_t band_at_us = 0;
    bool         restart_pending = false;
    std::int64_t restart_at_us = 0;
    bool         setup_pending = false;
    std::int64_t setup_at_us = 0;
};

} // namespace app
