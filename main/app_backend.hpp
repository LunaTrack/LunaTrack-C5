#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "config_store.hpp"
#include "control_backend.hpp"
#include "ota_update.hpp"

namespace c5 {
class ControlServer;
class SpiReceiver;
class StatusLed;
class UdpForwarder;
class WifiLink;
} // namespace c5

namespace app {

class Ag32Manager;
class RecordProbe;

// The UPDATE_STATUS result: the 10 bytes of c5::UpdateStatus, then the
// camera or stream of a regression (0xFF for none) and the C5 identity of the
// update (1+L).
constexpr std::size_t UPDATE_STATUS_RESULT_MAX_BYTES = c5::UPDATE_STATUS_BYTES + 1U + 1U + 32U;

constexpr std::size_t DEVICE_NAME_MAX_BYTES = 32U;

// Applies LOG_LEVEL_C5 (0 error, 1 warning, 2 info, 3 debug) to every esp_log
// tag; the log ring sees only what passes, so LOG forwarding follows.
void apply_c5_log_level(std::uint8_t level);

// The default DEVICE_NAME, LunaTrack-XXXX. CONFIG_PARAMS.md names the last two
// device_id bytes, but device_id is the base MAC followed by two zero bytes
// (components/udp_forwarder/discovery.cpp), so XXXX is taken from MAC bytes 4
// and 5, the last two bytes that differ between boards.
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

    // True from UPDATE_BEGIN until the restart into the verified image: while
    // the C5 waits for, receives or verifies it, and while it waits for REBOOT.
    bool updating() const;

    // Where the self-test capture of a baseline counts its records.
    void set_record_probe(RecordProbe* probe);

    // The update record as the supervisor keeps it, and whether this boot's
    // self-test still runs; UPDATE_STATUS reports from it, and a change is
    // sent as EVENT UPDATE_PROGRESS. Any task.
    void set_update_state(const c5::UpdateRecord& record, bool self_testing);

    // True while the self-test runs: capture, configuration and REBOOT_AG32
    // are refused with UPDATE_ACTIVE.
    bool self_testing() const {
        return this->self_test_now.load();
    }

    // ControlBackend.
    bool        submit(std::uint32_t token, std::uint8_t request_type, const std::uint8_t* body, std::size_t body_bytes) override;
    void        configure_device(const std::uint8_t* body, std::size_t body_bytes, c5::CommandResult& result) override;
    std::size_t status(std::uint8_t data_flags, std::uint8_t* out, std::size_t capacity) override;
    std::size_t device_info(std::uint8_t* out, std::size_t capacity) override;
    void        update_begin(const std::uint8_t* body, std::size_t body_bytes, c5::CommandResult& result) override;
    std::size_t update_status(std::uint8_t* out, std::size_t capacity) override;
    void        diag_action(const std::uint8_t* args, std::size_t args_bytes, c5::CommandResult& result) override;
    std::uint32_t congestion_events() override;
    void          capture_state(std::uint8_t& state, std::uint16_t& epoch) override;
    std::uint8_t  data_encryption() override;
    bool          discovery_enabled() override;
    std::uint8_t  log_forward() override;
    const char*   device_name() override;
    void          connection_started(bool encrypted) override;
    void          connection_ended() override;
    bool          supports_setup() override;
    void          enter_setup() override;
    void          factory_reset() override;
    void          reboot() override;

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

    static void on_update_progress(const c5::UpdateStatus& status, void* self);
    std::size_t encode_update_status(std::uint8_t* out);
    static bool next_entry(const std::uint8_t*& cursor, const std::uint8_t* end, Entry& entry);

    // Settings lock held.
    void configure_get(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void configure_set(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void configure_save(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void configure_reset(const std::uint8_t* entries, const std::uint8_t* end, std::uint8_t count, c5::CommandResult& result);
    void apply(const c5::DeviceSettings& previous, c5::DeviceSettings& next);
    bool append_numeric(c5::CommandResult& result, std::uint8_t param);
    bool append_name(c5::CommandResult& result);
    // Sets the power again once the radio has moved to another band, lowered to
    // that band's limit.
    void restore_tx_power();

    void publish();

    c5::ConfigStore*   store = nullptr;
    Ag32Manager*       manager = nullptr;
    c5::WifiLink*      wifi = nullptr;
    c5::StatusLed*     led = nullptr;
    c5::UdpForwarder*  forwarder = nullptr;
    c5::SpiReceiver*   receiver = nullptr;
    c5::ControlServer* server = nullptr;
    c5::OtaReceiver    ota;
    RecordProbe*       probe = nullptr;
    std::atomic<bool>  self_test_now { false };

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
    bool             policy_pending = false;
    std::uint8_t     policy_previous = 0U;
    std::uint8_t     policy_next = 0U;
    bool             band_pending = false;
    std::uint8_t     band_next = 0U;
    std::int64_t     band_at_us = 0;

    // A band change on trial. The network may not exist on the new band, and
    // only the first connection after boot has a deadline, so the station would
    // retry forever. Touched by poll() only, except band_previous.
    std::uint8_t band_previous = 0U;
    bool         band_pending_had_previous = false;
    bool         band_trial = false;
    std::int64_t band_trial_until_us = 0;
    bool             restart_pending = false;
    std::int64_t     restart_at_us = 0;
    bool             reboot_pending = false;
    std::int64_t     reboot_at_us = 0;
    c5::UpdateRecord update_record {};
    bool             setup_pending = false;
    std::int64_t     setup_at_us = 0;
};

} // namespace app
