#pragma once

#include <cstddef>
#include <cstdint>

namespace c5 {

// PC control v2 request types and reason codes (hdl repo
// protocol/v2/CONTROL_UDP.md) that the server and its backend share.
constexpr std::uint8_t PC_STATUS = 0x02U;
constexpr std::uint8_t PC_CONFIGURE_CAPTURE = 0x03U;
constexpr std::uint8_t PC_START_CAPTURE = 0x04U;
constexpr std::uint8_t PC_STOP_CAPTURE = 0x05U;
constexpr std::uint8_t PC_RESTART_CAPTURE = 0x06U;
constexpr std::uint8_t PC_CONFIGURE_DEVICE = 0x07U;
constexpr std::uint8_t PC_DEVICE_INFO = 0x08U;
constexpr std::uint8_t PC_DEVICE_ACTION = 0x09U;
constexpr std::uint8_t PC_UPDATE_BEGIN = 0x0AU;
constexpr std::uint8_t PC_UPDATE_STATUS = 0x0BU;
constexpr std::uint8_t PC_LOG_READ = 0x0CU;
constexpr std::uint8_t PC_DISCONNECT = 0x0DU;

constexpr std::uint8_t REASON_OK = 0U;
constexpr std::uint8_t REASON_UNSUPPORTED = 5U;
constexpr std::uint8_t REASON_BUSY = 6U;
constexpr std::uint8_t REASON_FAILED = 7U;
constexpr std::uint8_t REASON_TIMEOUT = 8U;
constexpr std::uint8_t REASON_INVALID_STATE = 9U;
constexpr std::uint8_t REASON_INVALID_PARAM = 10U;
constexpr std::uint8_t REASON_DENIED = 11U;
constexpr std::uint8_t REASON_UPDATE_ACTIVE = 12U;
constexpr std::uint8_t REASON_IN_USE = 13U;

constexpr std::uint8_t ACTION_REBOOT = 1U;
constexpr std::uint8_t ACTION_REBOOT_AG32 = 2U;
constexpr std::uint8_t ACTION_ENTER_SETUP = 3U;
constexpr std::uint8_t ACTION_FACTORY_RESET = 4U;
constexpr std::uint8_t ACTION_LIST_SESSIONS = 5U;
constexpr std::uint8_t ACTION_REVOKE_SESSION = 6U;
constexpr std::uint8_t ACTION_LOG_DELIVERED = 7U;
constexpr std::uint8_t ACTION_RECORD_NEXT_BOOT = 8U;
constexpr std::uint8_t ACTION_CLEAR_LOGS = 9U;
constexpr std::uint8_t ACTION_TEST_FAULT = 10U;

constexpr std::uint8_t EVENT_AG32_REBOOTED = 1U;
constexpr std::uint8_t EVENT_CAPTURE_STATE = 2U;
constexpr std::uint8_t EVENT_CAPTURE_FAULT = 3U;
constexpr std::uint8_t EVENT_CAMERA_FAULT = 4U;
constexpr std::uint8_t EVENT_CONFIG_CHANGED = 5U;
constexpr std::uint8_t EVENT_UPDATE_PROGRESS = 6U;
constexpr std::uint8_t EVENT_ENCRYPTION_POLICY = 7U;
constexpr std::uint8_t EVENT_CONNECTION_ENDING = 8U;
constexpr std::uint8_t EVENT_CAMERA_TIMING_MARGIN = 9U;
constexpr std::uint8_t EVENT_CAMERA_RECONNECT = 10U;

// CONNECTION_ENDING reasons. ENDING_NONE is no reason on the wire: the end
// goes unannounced (after DISCONNECT, or a reclaim from the same endpoint).
constexpr std::uint8_t ENDING_NONE = 0U;
constexpr std::uint8_t ENDING_TAKEN_OVER = 1U;
constexpr std::uint8_t ENDING_RESTART = 2U;
constexpr std::uint8_t ENDING_REKEY = 3U;
constexpr std::uint8_t ENDING_IDLE = 4U;
constexpr std::uint8_t ENDING_REPLACED = 5U;

constexpr std::uint32_t CONFIRM_VALUE = 0x4D524643U; // "CFRM"

// Largest ACK result: a body of 256 bytes minus conn_id and request_type.
constexpr std::size_t MAX_RESULT_BYTES = 251U;

// What the PC gets for a request the backend handled.
struct CommandResult {
    enum Kind : std::uint8_t {
        ACK,
        EPOCH_STARTED,
        NACK,
    };

    Kind          kind = ACK;
    std::uint8_t  reason = REASON_OK; // NACK
    std::uint8_t  detail = 0xFFU;     // NACK
    std::uint16_t epoch = 0U;         // EPOCH_STARTED
    const char*   text = "";          // NACK reason_text, a static string, cut to 48 bytes
    std::size_t   result_bytes = 0U;  // ACK result bytes after request_type
    std::uint8_t  result[MAX_RESULT_BYTES] = {};

    static CommandResult nack(std::uint8_t reason, std::uint8_t detail, const char* text) {
        CommandResult result;

        result.kind = NACK;
        result.reason = reason;
        result.detail = detail;
        result.text = text;
        return result;
    }
};

// The application behind the control server: the AG32, the device settings
// and the board state. The server owns the protocol (validation, sessions,
// trailers, replay window, response cache) and calls the backend from its own
// task unless noted.
class ControlBackend {
public:
    // A state-changing request that needs the AG32: CONFIGURE_CAPTURE (body is
    // the configure body after conn_id), START_CAPTURE, STOP_CAPTURE,
    // RESTART_CAPTURE (empty body) and DEVICE_ACTION REBOOT_AG32 (empty body).
    // The backend runs it asynchronously and reports through
    // ControlServer::complete(token, result), from any task, exactly once.
    // Returns false when it cannot take it now; the server answers BUSY.
    virtual bool submit(std::uint32_t token, std::uint8_t request_type, const std::uint8_t* body, std::size_t body_bytes) = 0;

    // CONFIGURE_DEVICE, handled at once (body after conn_id, framing already
    // checked by the server). Side effects that must follow the reply, such as
    // a Wi-Fi reconnect for WIFI_BAND, are deferred by the backend.
    virtual void configure_device(const std::uint8_t* body, std::size_t body_bytes, CommandResult& result) = 0;

    // STATUS result bytes (62) for a connection with data_flags.
    virtual std::size_t status(std::uint8_t data_flags, std::uint8_t* out, std::size_t capacity) = 0;

    // DEVICE_INFO result bytes.
    virtual std::size_t device_info(std::uint8_t* out, std::size_t capacity) = 0;

    // UPDATE_BEGIN (body after conn_id, length already checked: image_bytes,
    // SHA-256, version), handled at once: the ACK result is the TCP port and
    // the token, or a NACK.
    virtual void update_begin(const std::uint8_t* body, std::size_t body_bytes, CommandResult& result) = 0;

    // UPDATE_STATUS result bytes (10).
    virtual std::size_t update_status(std::uint8_t* out, std::size_t capacity) = 0;

    // For PONG.
    virtual void capture_state(std::uint8_t& state, std::uint16_t& epoch) = 0;

    // Device settings the server needs: DATA_ENCRYPTION (0 off, 1 allowed,
    // 2 required), DISCOVERY_ENABLE, LOG_FORWARD and the name for DISCOVERY.
    virtual std::uint8_t data_encryption() = 0;
    virtual bool         discovery_enabled() = 0;
    virtual std::uint8_t log_forward() = 0;
    virtual const char*  device_name() = 0;

    // A connection was accepted (the forwarder already has its destination) or
    // ended (the forwarder already dropped it). On an end the backend stops
    // capture if it is not stopped.
    virtual void connection_started(bool encrypted) = 0;
    virtual void connection_ended() = 0;

    // Called after the ACK went out. FACTORY_RESET erases the settings and
    // restarts; ENTER_SETUP restarts into setup mode. The server asks
    // supports_setup() before the ACK and answers UNSUPPORTED when it is false,
    // for a backend without a setup mode.
    virtual bool supports_setup() = 0;
    virtual void enter_setup() = 0;
    virtual void factory_reset() = 0;

    // The diagnostic DEVICE_ACTIONs LOG_DELIVERED, RECORD_NEXT_BOOT, CLEAR_LOGS
    // and TEST_FAULT (args from the action byte on, length already checked),
    // handled at once. A TEST_FAULT crash comes after the ACK went out.
    virtual void diag_action(const std::uint8_t* args, std::size_t args_bytes, CommandResult& result) = 0;

    // A count that grows with every sign of back-pressure on the camera
    // stream (send retries, dropped records, READY-low events). The
    // stored-log push pauses whenever it changes.
    virtual std::uint32_t congestion_events() = 0;

    // DEVICE_ACTION REBOOT, called after the ACK went out. The backend restarts
    // shortly after, once it has recorded what a waiting update needs.
    virtual void reboot() = 0;

protected:
    ~ControlBackend() = default;
};

} // namespace c5
