#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cstddef>
#include <cstdint>

#include "ag32_link.hpp"
#include "ag32_programmer.hpp"
#include "config_store.hpp"
#include "control_backend.hpp"
#include "probe_monitor.hpp"

namespace c5 {
class ControlServer;
}

namespace app {

// MCU CaptureState values, shared by the UART and the PC protocol.
constexpr std::uint8_t CAPTURE_STOPPED = 0U;
constexpr std::uint8_t CAPTURE_STARTING = 1U;
constexpr std::uint8_t CAPTURE_RUNNING = 2U;
constexpr std::uint8_t CAPTURE_STOPPING = 3U;
constexpr std::uint8_t CAPTURE_FAULT = 4U;

// The UART STATUS result after the request type (hdl repo
// protocol/uart/CONTROL_UART.md).
constexpr std::size_t AG32_STATUS_BYTES = 46U;

// What the last successful HELLO reported.
struct HelloInfo {
    bool          valid = false;
    std::uint8_t  uart_version = 0U;
    std::uint32_t boot_id = 0U;
    std::uint8_t  reset_cause = 255U;
    std::uint8_t  capture_state = CAPTURE_STOPPED;
    std::uint16_t capture_epoch = 0U;
    std::uint32_t xclk_hz = 0U;
    std::uint8_t  camera_status[3] = {};
    std::uint8_t  camera_chip_id[3] = {};
    std::uint8_t  bitstream[8] = {};
    char          version[33] = {};
};

// Counts the records of the self-test capture (docs/FIRMWARE_UPDATE.md in
// the hdl repo, "Self-test"). The record path implements it; the manager
// brackets the capture with begin() and end().
class RecordProbe {
public:
    virtual void begin() = 0;
    // Valid records per stream since begin().
    virtual void end(std::uint32_t (&valid)[3]) = 0;

protected:
    ~RecordProbe() = default;
};

// The AG32 part of a self-test.
struct Ag32SelfTest {
    bool          answered = false; // false: the request timed out
    bool          images_intact = false;
    bool          paired = false;             // HELLO reports the embedded images
    bool          programming_failed = false; // SWD programming failed this boot
    bool          camera_ok[3] = {};
    bool          capture_ran = false; // false: capture was busy or the AG32 not ready
    std::uint32_t valid_records[3] = {};
};

struct Ag32ManagerCounters {
    std::uint32_t bring_ups = 0U;        // completed, successful or not
    std::uint32_t failed_bring_ups = 0U; // no HELLO after three attempts
    std::uint32_t capture_faults = 0U;
    std::uint32_t capture_restarts = 0U; // RESTART_CAPTURE sent by the C5 itself
    std::uint32_t dropped_events = 0U;   // unsolicited EVENTs lost to a full queue
    std::uint32_t programs = 0U;         // SWD programming runs this boot
    std::uint32_t failed_programs = 0U;
};

// Owns the AG32 control link and the AG32 lifecycle in a worker task of its
// own ("ag32"): reset and bring-up (HELLO, SET_LOG_LEVEL, the saved capture
// profile), the periodic STATUS poll, the capture commands from the PC, and
// the reaction to AG32 events (reboot, capture fault). Every UART request is
// made from the worker, so the link is never shared.
//
// The public functions post to the worker or read state under a spinlock and
// are safe from any task.
class Ag32Manager {
public:
    // Records a supervisor fault code (docs/SUPERVISOR.md). Called from the
    // worker task.
    using FaultRecorder = void (*)(std::uint8_t code);

    // Starts the link and the worker, which begins with a bring-up. server is
    // nullptr when networking does not run (no Wi-Fi credentials); events then
    // go nowhere.
    void start(c5::ConfigStore& store, c5::ControlServer* server, std::uint8_t log_level, FaultRecorder record_fault);

    // A capture request from the PC (see ControlBackend::submit). Returns false
    // when the command queue is full, which the server answers with BUSY.
    bool submit(std::uint32_t token, std::uint8_t request_type, const std::uint8_t* body, std::size_t body_bytes);

    // Answers the request with NACK reason (no detail), in order with the other
    // commands, so the result never re-enters the server from its own submit()
    // call.
    bool deny(std::uint32_t token, std::uint8_t reason);

    // LOG_LEVEL_AG32 changed: sent at once if the AG32 is up, and after every
    // bring-up.
    void set_log_level(std::uint8_t level);

    void connection_started(bool encrypted);
    void connection_ended();

    // True between a successful bring-up and the next one.
    bool ready() const;

    // True once the first bring-up has finished, successful or not.
    bool first_bring_up_done() const;

    // True while the AG32 is being programmed over SWD.
    bool programming() const;

    // True once the AG32 was programmed successfully during this boot.
    bool programmed_this_boot() const;

    // True while an external debug probe is active on the SWD port; the AG32
    // is then left alone (docs/SUPERVISOR.md).
    bool debugger_active() const {
        return this->probe_monitor.active();
    }

    // Runs the AG32 part of a self-test in the worker, between bring-ups: the
    // pairing, the cameras and, with a probe and capture stopped, a capture of
    // capture_ms whose records the probe counts. Blocks the caller up to
    // timeout_ms; one caller at a time.
    Ag32SelfTest self_test(RecordProbe* probe, std::uint32_t capture_ms, std::uint32_t timeout_ms);

    void capture_state(std::uint8_t& state, std::uint16_t& epoch) const;

    HelloInfo hello() const;

    // Copies the last STATUS result; false while none was received since the
    // last bring-up.
    bool status(std::uint8_t (&result)[AG32_STATUS_BYTES]) const;

    // Written by the link and the worker; a torn read only skews one report line.
    const c5::Ag32LinkCounters& link_counters() const {
        return this->link.counters();
    }

    const Ag32ManagerCounters& counters() const {
        return this->totals;
    }

private:
    // Small messages from other tasks: AG32 events from the link reader task
    // and connection or log level changes from the server task.
    struct Notice {
        enum Kind : std::uint8_t {
            EVENT,
            LOG_LEVEL,
            CONNECTION_STARTED,
            CONNECTION_ENDED,
        };

        Kind         kind = EVENT;
        std::uint8_t length = 0U;
        std::uint8_t data[8] = {};
    };

    // A PC request waiting for the worker. generation is the connection's, from
    // the token: a command of an ended connection must not run under a new one.
    struct Command {
        std::uint32_t token = 0U;
        std::uint16_t generation = 0U;
        std::uint8_t  request_type = 0U; // 0: answer NACK reason/detail at once
        std::uint8_t  reason = 0U;
        std::uint8_t  detail = 0xFFU;
        std::uint16_t body_bytes = 0U;
        std::uint8_t  body[c5::CONTROL_MAX_PAYLOAD_BYTES] = {};
    };

    static void on_unsolicited(const c5::ControlFrame& frame, void* self);
    static void worker_task(void* self);

    [[noreturn]] void run();
    void              post_notice(const Notice& notice);

    // Worker only.
    void drain_notices();
    void handle_notice(const Notice& notice);
    void handle_event(const std::uint8_t* data, std::size_t bytes);
    void drain_commands(bool answer_not_ready);
    bool stale(const Command& command) const;
    void discard_stale_commands();
    void stop_unwanted_capture();
    void execute(const Command& command);
    bool bring_up(bool reset);
    bool contact(bool reset, HelloInfo& hello, std::size_t& healthy_cameras);
    bool paired(const HelloInfo& hello) const;
    bool program_ag32();
    bool wait_booted(std::uint32_t timeout_ms);
    bool hello_request(HelloInfo& info);
    bool send_log_level();
    bool push_profile();
    void announce_reboot();
    void serve_self_test();
    void poll_status();
    void capture_fault_seen(std::uint16_t epoch);
    void count_capture_fault(std::uint32_t now_s);
    void restart_capture();
    bool capture_command(std::uint8_t type, std::uint16_t& epoch, std::uint8_t& reason, std::uint8_t& detail);
    void configure(const Command& command, c5::CommandResult& result);
    void save_profile(const std::uint8_t* entries, std::size_t entries_bytes, std::size_t count, c5::CommandResult& result);
    void epoch_started(std::uint16_t epoch);
    void set_capture(std::uint8_t state, std::uint16_t epoch);
    void send_event(std::uint8_t event, const std::uint8_t* data, std::size_t bytes);
    bool request(std::uint8_t type, const std::uint8_t* payload, std::size_t bytes, std::uint32_t timeout_ms);

    c5::Ag32Link        link;
    c5::ConfigStore*    store = nullptr;
    c5::ControlServer*  server = nullptr;
    FaultRecorder       record_fault = nullptr;
    TaskHandle_t        worker = nullptr;
    QueueHandle_t       notices = nullptr;
    QueueHandle_t       commands = nullptr;
    Ag32ManagerCounters totals {};

    // Shared with the getters, under lock.
    mutable portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    bool                 is_ready = false;
    bool                 first_done = false;
    std::uint8_t         state = CAPTURE_STOPPED;
    std::uint16_t        epoch = 0U;
    HelloInfo            info {};
    bool                 status_valid = false;
    std::uint8_t         status_result[AG32_STATUS_BYTES] = {};
    bool                 is_programming = false;
    bool                 programmed = false;

    // A self-test request and its result, under lock; done is given when served.
    SemaphoreHandle_t self_test_done = nullptr;
    bool              self_test_pending = false;
    RecordProbe*      self_test_probe = nullptr;
    std::uint32_t     self_test_capture_ms = 0U;
    Ag32SelfTest      self_test_result {};

    // Worker only.
    c5::Ag32Programmer programmer;
    c5::ProbeMonitor   probe_monitor;
    bool               images_intact = false;
    std::uint8_t       log_level = 2U;
    bool               booted_seen = false;
    std::uint32_t      booted_id = 0U;
    bool               capture_wanted = false;
    bool               unwanted_logged = false;
    bool               connection_encrypted = false;
    std::uint32_t      connection_epochs = 0U;
    std::uint32_t      missed_polls = 0U;
    std::int64_t       retry_at_us = 0;
    std::int64_t       last_restart_us = 0;
    std::uint8_t       fault_cause = 0U;
    std::uint16_t      fault_cause_epoch = 0U;
    std::uint32_t      fault_times_s[5] = {};
    std::size_t        fault_index = 0U;
    std::uint32_t      start_timeouts = 0U;
    c5::ControlFrame   reply {};
    std::uint8_t       payload[c5::CONTROL_MAX_PAYLOAD_BYTES] = {};
    Command            command {};

    // The saved capture profile, or the profile being saved; 1 KB, kept off the
    // worker stack.
    c5::CaptureEntry profile[c5::MAX_CAPTURE_ENTRIES] = {};

    // The values in effect while a SAVE merges them into the profile.
    c5::CaptureEntry in_effect[c5::MAX_CAPTURE_ENTRIES] = {};
};

} // namespace app
