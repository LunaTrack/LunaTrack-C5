#include "control_server.hpp"

#include <esp_err.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <lwip/api.h>
#include <lwip/ip_addr.h>
#include <lwip/netbuf.h>
#include <psa/crypto.h>

#include <atomic>
#include <cinttypes>
#include <cstring>

#include "config_store.hpp"
#include "diag_log.hpp"
#include "discovery.hpp"
#include "fv2_crypto.hpp"
#include "log_ring.hpp"
#include "udp_forwarder.hpp"

namespace c5 {

namespace {

constexpr char TAG[] = "control";

// Datagram layout (CONTROL_UDP.md "Datagram layout").
constexpr std::uint16_t MAGIC = 0xC543U;
constexpr std::uint8_t  VERSION = 2U;
constexpr std::size_t   HEADER_BYTES = 12U;
constexpr std::size_t   TRAILER_BYTES = fv2_crypto::TRAILER_BYTES;
constexpr std::size_t   MAX_BODY_BYTES = 256U;
constexpr std::size_t   MAX_DATAGRAM_BYTES = HEADER_BYTES + MAX_BODY_BYTES + TRAILER_BYTES;

constexpr std::uint8_t TYPE_HANDSHAKE = 0x21U;
constexpr std::uint8_t TYPE_PING = 0x22U;
constexpr std::uint8_t TYPE_PROBE = 0x23U;
constexpr std::uint8_t TYPE_ACK = 0x80U;
constexpr std::uint8_t TYPE_NACK = 0x81U;
constexpr std::uint8_t TYPE_EPOCH_STARTED = 0x82U;
constexpr std::uint8_t TYPE_LOG = 0x83U;
constexpr std::uint8_t TYPE_EVENT = 0x84U;
constexpr std::uint8_t TYPE_LOG_DATA = 0x85U;

// Request types below this value that the server does not know still carry a
// conn_id and a trailer, so a newer PC learns UNSUPPORTED instead of timing out.
constexpr std::uint8_t FIRST_RESERVED_TYPE = 0x20U;

constexpr std::uint8_t FLAG_RESPONSE = 0x01U;
constexpr std::uint8_t FLAG_NACK = 0x02U;
constexpr std::uint8_t FLAG_MODE = 0x04U;
constexpr std::uint8_t FLAG_ENCRYPT_DATA = 0x08U;
constexpr std::uint8_t FLAG_TAKEOVER = 0x10U;

constexpr std::uint8_t DATA_FLAG_ENCRYPTED = 0x01U;

constexpr std::uint8_t REASON_BAD_PROOF = 1U;
constexpr std::uint8_t REASON_UNKNOWN_SESSION = 2U;
constexpr std::uint8_t REASON_STALE_NONCE = 3U;
constexpr std::uint8_t REASON_WRONG_DEVICE = 4U;

constexpr std::uint8_t NO_DETAIL = 0xFFU;
constexpr std::size_t  MAX_REASON_TEXT_BYTES = 48U;
constexpr std::size_t  MAX_NAME_BYTES = 32U;
static_assert(MAX_NAME_BYTES == PC_NAME_BYTES);

// LIST_SESSIONS result: total and count, then entries of session_id, idle_s,
// current and the length of pc_name, each followed by the name.
constexpr std::size_t  SESSION_PAGE_HEADER_BYTES = 2U;
constexpr std::size_t  SESSION_ENTRY_FIXED_BYTES = 14U;

// HANDSHAKE request body: device_id, c5_nonce, pc_nonce, session_id, data_port, pc_name.
constexpr std::size_t HANDSHAKE_FIXED_BYTES = 8U + 16U + 16U + 8U + 2U + 1U;
constexpr std::size_t HANDSHAKE_RESPONSE_FIXED_BYTES = 1U + 1U + 8U + 4U + 1U + 1U;
constexpr std::size_t MAX_HANDSHAKE_REPLY_BYTES
    = HEADER_BYTES + HANDSHAKE_RESPONSE_FIXED_BYTES + MAX_REASON_TEXT_BYTES + TRAILER_BYTES;

constexpr std::size_t CONN_ID_BYTES = 4U;

// Configure bodies (CONFIG_PARAMS.md): op, count, entries.
constexpr std::uint8_t OP_RESET = 3U;
constexpr std::uint8_t TARGET_STRING = 0xFEU;
constexpr std::size_t  NUMERIC_ENTRY_BYTES = 6U;

// A CONFIGURE_CAPTURE travels on to the AG32 in one UART frame, which holds at
// most 39 entries and 240 configure bytes.
constexpr std::size_t MAX_CAPTURE_ENTRIES_PER_REQUEST = 39U;
constexpr std::size_t MAX_CAPTURE_BODY_BYTES = 240U;

// UPDATE_BEGIN: image_bytes, SHA-256, version.
constexpr std::size_t UPDATE_BEGIN_FIXED_BYTES = 4U + 32U + 1U;

constexpr std::uint32_t DISCOVERY_PERIOD_MS = 1000U;
constexpr std::uint32_t NONCE_LIFETIME_MS = 10000U;
constexpr std::uint32_t PROBE_INTERVAL_MS = 100U;
constexpr std::uint32_t CACHE_LIFETIME_MS = 10000U;
constexpr std::uint32_t LIVENESS_MS = 5000U;
constexpr int           RECEIVE_TIMEOUT_MS = 20;

// The backend promises one complete() per submit(). This is the safety net if
// that promise breaks, so a lost result cannot leave the connection BUSY for
// good; REBOOT_AG32 (reset, HELLO, up to three attempts, profile) is the slowest
// legitimate request and takes about 16 s with the profile pushes.
constexpr std::uint32_t PENDING_LIMIT_MS = 30000U;

// After the ACK of a restarting action the connection is held and handshakes
// are dropped until the C5 restarts: 200 ms, or a few seconds for the baseline
// of a waiting update. Should the restart never come (a TEST_FAULT whose task
// could not start), the hold ends after this long.
constexpr std::uint32_t RESTART_HOLD_LIMIT_MS = 30000U;

// UPDATE_STATUS states during which no other PC may take over: waiting for
// TCP, receiving, verifying.
constexpr std::uint8_t UPDATE_FIRST_ACTIVE_STATE = 1U;
constexpr std::uint8_t UPDATE_LAST_ACTIVE_STATE = 3U;

constexpr std::size_t  ISSUED_NONCES = 3U;
constexpr std::size_t  PROBE_SOURCES = 4U;
constexpr std::size_t  HANDSHAKE_REPLIES = 4U;
constexpr std::size_t  CACHED_RESPONSES = 16U;
constexpr std::size_t  LOG_LINES_PER_PASS = 16U;
constexpr std::size_t  LOG_PART_BYTES = 242U; // text of one LOG, so its body is 256 bytes
constexpr std::uint8_t LOG_PART_MORE = 0x80U;

// LOG_READ: area u8, generation u32, offset u32; the reply is a log chunk of a
// 14-byte header and up to 237 record stream bytes, a full ACK result.
constexpr std::size_t  LOG_READ_BYTES = 9U;
constexpr std::size_t  LOG_CHUNK_HEADER_BYTES = 14U;
constexpr std::size_t  LOG_CHUNK_DATA_BYTES = MAX_RESULT_BYTES - LOG_CHUNK_HEADER_BYTES;
constexpr std::uint8_t LOG_CHUNK_END = 0x01U;

// The stored-log push on connection (docs/DIAGNOSTIC_LOGS.md in the hdl repo):
// the areas in push order, and the pacing that keeps it out of the camera
// stream's way. One LOG_DATA of 237 data bytes every 20 ms is about 12 KB/s.
constexpr std::uint8_t  PUSH_ORDER[] = { diag_log::AREA_FAULTS, diag_log::AREA_PREVIOUS_BOOT, diag_log::AREA_RECORDING };
constexpr std::size_t   PUSH_AREAS = sizeof(PUSH_ORDER);
constexpr std::uint32_t PUSH_START_MS = 2000U;
constexpr std::uint32_t PUSH_PERIOD_MS = 20U;
constexpr std::uint32_t PUSH_BACKOFF_MS = 200U;
constexpr std::size_t   POST_QUEUE_LENGTH = 8U;

constexpr std::uint32_t IDLE_UNKNOWN = 0xFFFFFFFFU;

struct IssuedNonce {
    std::uint8_t  value[fv2_crypto::NONCE_BYTES] = {};
    std::uint32_t issued_ms = 0U;
    bool          valid = false;
    bool          consumed = false;
};

struct ProbeSource {
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
    std::uint32_t last_ms = 0U;
    bool          valid = false;
};

// A sent HANDSHAKE response, replayed to a retransmission with the same
// pc_nonce. conn_id is zero for a rejection.
struct HandshakeReply {
    std::uint8_t  pc_nonce[fv2_crypto::NONCE_BYTES] = {};
    std::uint8_t  c5_nonce[fv2_crypto::NONCE_BYTES] = {};
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
    std::uint32_t conn_id = 0U;
    std::uint32_t sent_ms = 0U;
    std::size_t   length = 0U;
    std::uint8_t  bytes[MAX_HANDSHAKE_REPLY_BYTES] = {};
    bool          valid = false;
};

struct CachedResponse {
    std::uint32_t txid = 0U;
    std::uint32_t sent_ms = 0U;
    std::size_t   length = 0U;
    std::uint8_t  bytes[MAX_DATAGRAM_BYTES] = {};
    bool          valid = false;
};

// The state-changing request the backend is working on.
struct Pending {
    bool          active = false;
    std::uint32_t token = 0U;
    std::uint32_t txid = 0U;
    std::uint8_t  type = 0U;
    std::uint32_t since_ms = 0U;
};

struct Connection {
    bool          active = false;
    std::uint32_t conn_id = 0U;
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
    std::uint16_t data_port = 0U;
    std::uint8_t  data_flags = 0U;
    std::uint8_t  session_id[fv2_crypto::ID_BYTES] = {};
    std::uint8_t  conn_key[fv2_crypto::KEY_BYTES] = {};
    char          pc_name[MAX_NAME_BYTES + 1U] = {}; // the holder's name, which IN_USE and the logs show

    // Replay window: the highest accepted txid and a bitmap of txids
    // highest - 63 .. highest, bit 0 for highest itself.
    std::uint32_t highest_txid = 0U;
    std::uint64_t seen = 0U;

    std::uint32_t    last_verified_ms = 0U;
    std::uint32_t    notify_txid = 1U; // next LOG / EVENT txid
    log_ring::Cursor log_cursor {};
    std::uint32_t    log_skipped = 0U; // overwritten records not yet reported
    Pending          pending {};

    // The stored-log push: the step in PUSH_ORDER, the area generation and
    // offset being sent (generation 0: the step has not started), when the
    // next LOG_DATA may go, and the backend's congestion count last seen.
    std::uint32_t started_ms = 0U;
    std::size_t   push_step = 0U;
    std::uint32_t push_generation = 0U;
    std::uint32_t push_offset = 0U;
    std::uint32_t push_next_ms = 0U;
    std::uint32_t congestion = 0U;
};

// What the other tasks hand to the server task.
struct Post {
    enum Kind : std::uint8_t {
        COMPLETE,
        EVENT,
        END,
    };

    Kind          kind = COMPLETE;
    std::uint32_t token = 0U; // COMPLETE: submit token; EVENT and END: connection generation
    const char*   why = "";   // END
    CommandResult result {};  // COMPLETE; EVENT: reason = event, result bytes = data
};

// A received datagram, parsed by validate().
struct Datagram {
    std::uint8_t  bytes[MAX_DATAGRAM_BYTES] = {};
    std::size_t   length = 0U;
    std::uint8_t  type = 0U;
    std::uint8_t  flags = 0U;
    std::uint32_t txid = 0U;
    std::size_t   body_bytes = 0U;
    ip_addr_t     from = {};
    std::uint16_t from_port = 0U;

    const std::uint8_t* body() const {
        return this->bytes + HEADER_BYTES;
    }

    const std::uint8_t* trailer() const {
        return this->bytes + HEADER_BYTES + this->body_bytes;
    }
};

struct Server {
    ConfigStore*           store = nullptr;
    ControlBackend*        backend = nullptr;
    UdpForwarder*          forwarder = nullptr;
    ControlServerCounters* totals = nullptr;
    netconn*               control = nullptr;
    QueueHandle_t          posts = nullptr;

    std::uint8_t key[DEVICE_KEY_MAX_BYTES] = {};
    std::size_t  key_bytes = 0U;
    std::uint8_t device_id[fv2_crypto::DEVICE_ID_BYTES] = {};

    // The stored sessions, and per session (same index) when its last handshake
    // of this boot was; idle_s of LIST_SESSIONS.
    StoredSession sessions[MAX_SESSIONS] {};
    std::size_t   session_count = 0U;
    std::uint32_t session_used_ms[MAX_SESSIONS] = {};
    bool          session_used[MAX_SESSIONS] = {};

    IssuedNonce    nonces[ISSUED_NONCES] {};
    std::size_t    next_nonce = 0U;
    ProbeSource    probes[PROBE_SOURCES] {};
    HandshakeReply handshake_replies[HANDSHAKE_REPLIES] {};
    CachedResponse responses[CACHED_RESPONSES] {};

    Connection    connection {};
    bool          restarting = false; // a restarting action was acknowledged
    std::uint32_t restarting_since_ms = 0U;
    std::uint32_t discovery_txid = 0U;
    std::uint32_t last_discovery_ms = 0U;
    bool          discovery_due = true;
};

Server   server;
Datagram received;

// Read by other tasks: connected(), encrypted() and the generation that
// end_connection() tags its request with.
std::atomic<bool>          is_connected { false };
std::atomic<bool>          is_encrypted { false };
std::atomic<std::uint32_t> connection_generation { 0U };

std::uint32_t now_ms() {
    return (std::uint32_t) (esp_timer_get_time() / 1000);
}

std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

std::uint32_t read_le32(const std::uint8_t* source) {
    return (std::uint32_t) read_le16(source) | ((std::uint32_t) read_le16(source + 2) << 16U);
}

void write_le16(std::uint8_t* target, std::uint16_t value) {
    target[0] = (std::uint8_t) value;
    target[1] = (std::uint8_t) (value >> 8U);
}

void write_le32(std::uint8_t* target, std::uint32_t value) {
    write_le16(target, (std::uint16_t) value);
    write_le16(target + 2, (std::uint16_t) (value >> 16U));
}

bool all_zero(const std::uint8_t* bytes, std::size_t length) {
    std::uint8_t any = 0U;

    for (std::size_t index = 0U; index < length; index++) any |= bytes[index];
    return any == 0U;
}

bool same_endpoint(const ip_addr_t& a, std::uint16_t a_port, const ip_addr_t& b, std::uint16_t b_port) {
    return a_port == b_port && ip_addr_eq(&a, &b);
}

const char* address_text(const ip_addr_t& address, char (&text)[48]) {
    if (ipaddr_ntoa_r(&address, text, (int) sizeof(text)) == nullptr) text[0] = '\0';
    return text;
}

// --- Sending -----------------------------------------------------------------

void send_bytes(const ip_addr_t& address, std::uint16_t port, const std::uint8_t* bytes, std::size_t length) {
    netbuf* const datagram = netbuf_new();

    if (datagram == nullptr) return;

    void* const payload = netbuf_alloc(datagram, (u16_t) length);

    // Failures are not logged: LOG forwarding sends from here too, and a log
    // line per failed send would feed itself.
    if (payload != nullptr) {
        std::memcpy(payload, bytes, length);
        netconn_sendto(server.control, datagram, &address, port);
    }
    netbuf_delete(datagram);
}

enum class Trailer : std::uint8_t {
    ZERO,
    MESSAGE,
};

// Builds a datagram into out and returns its length, 0 when the body is too
// long or the trailer could not be computed. Responses always carry attempt 1.
std::size_t build(std::uint8_t        type,
                  std::uint8_t        flags,
                  std::uint32_t       txid,
                  const std::uint8_t* body,
                  std::size_t         body_bytes,
                  Trailer             trailer,
                  std::uint8_t (&out)[MAX_DATAGRAM_BYTES]) {
    if (body_bytes > MAX_BODY_BYTES) return 0U;

    write_le16(out, MAGIC);
    out[2] = VERSION;
    out[3] = type;
    out[4] = flags;
    out[5] = 1U;
    write_le32(out + 6, txid);
    write_le16(out + 10, (std::uint16_t) body_bytes);
    if (body_bytes != 0U) std::memcpy(out + HEADER_BYTES, body, body_bytes);

    std::uint8_t* const tail = out + HEADER_BYTES + body_bytes;

    if (trailer == Trailer::ZERO) {
        std::memset(tail, 0, TRAILER_BYTES);
    } else {
        std::uint8_t mac[TRAILER_BYTES];

        if (!fv2_crypto::message_trailer(server.connection.conn_key, out, HEADER_BYTES + body_bytes, mac)) return 0U;
        std::memcpy(tail, mac, TRAILER_BYTES);
    }
    return HEADER_BYTES + body_bytes + TRAILER_BYTES;
}

void cache_response(std::uint32_t txid, const std::uint8_t* bytes, std::size_t length) {
    const std::uint32_t now = now_ms();
    CachedResponse*     slot = &server.responses[0];

    // A free or expired slot, else the oldest.
    for (CachedResponse& entry : server.responses) {
        if (!entry.valid || now - entry.sent_ms >= CACHE_LIFETIME_MS) {
            slot = &entry;
            break;
        }
        if (now - entry.sent_ms > now - slot->sent_ms) slot = &entry;
    }

    slot->valid = true;
    slot->txid = txid;
    slot->sent_ms = now;
    slot->length = length;
    std::memcpy(slot->bytes, bytes, length);
}

const CachedResponse* find_response(std::uint32_t txid) {
    const std::uint32_t now = now_ms();

    for (CachedResponse& entry : server.responses) {
        if (entry.valid && entry.txid == txid) {
            if (now - entry.sent_ms < CACHE_LIFETIME_MS) return &entry;
            entry.valid = false;
        }
    }
    return nullptr;
}

// Sends a response to the connected PC and caches it for duplicates. PONG is
// not cached: PING is never retransmitted, and a PONG per second would push the
// responses that matter out of the 16 entries.
void respond(std::uint8_t type, std::uint8_t flags, std::uint32_t txid, const std::uint8_t* body, std::size_t body_bytes) {
    std::uint8_t      datagram[MAX_DATAGRAM_BYTES];
    const std::size_t length = build(type, flags, txid, body, body_bytes, Trailer::MESSAGE, datagram);
    Connection&       connection = server.connection;

    if (length == 0U) return;
    send_bytes(connection.address, connection.port, datagram, length);
    if (type != TYPE_PING) cache_response(txid, datagram, length);
}

void respond_ack(std::uint32_t txid, std::uint8_t request_type, const std::uint8_t* result, std::size_t result_bytes) {
    std::uint8_t body[MAX_BODY_BYTES];

    if (result_bytes > MAX_RESULT_BYTES) result_bytes = MAX_RESULT_BYTES;
    write_le32(body, server.connection.conn_id);
    body[4] = request_type;
    if (result_bytes != 0U) std::memcpy(body + 5, result, result_bytes);
    respond(TYPE_ACK, FLAG_RESPONSE, txid, body, 5U + result_bytes);
}

void respond_nack(std::uint32_t txid, std::uint8_t request_type, std::uint8_t reason, std::uint8_t detail, const char* text) {
    std::uint8_t      body[CONN_ID_BYTES + 4U + MAX_REASON_TEXT_BYTES];
    const std::size_t text_bytes = text != nullptr ? strnlen(text, MAX_REASON_TEXT_BYTES) : 0U;

    write_le32(body, server.connection.conn_id);
    body[4] = request_type;
    body[5] = reason;
    body[6] = detail;
    body[7] = (std::uint8_t) text_bytes;
    if (text_bytes != 0U) std::memcpy(body + 8, text, text_bytes);
    respond(TYPE_NACK, FLAG_RESPONSE | FLAG_NACK, txid, body, 8U + text_bytes);
}

void respond_result(std::uint32_t txid, std::uint8_t request_type, const CommandResult& result) {
    switch (result.kind) {
    case CommandResult::ACK:
        respond_ack(txid, request_type, result.result, result.result_bytes);
        break;

    case CommandResult::EPOCH_STARTED: {
        std::uint8_t body[CONN_ID_BYTES + 3U];

        write_le32(body, server.connection.conn_id);
        body[4] = request_type;
        write_le16(body + 5, result.epoch);
        respond(TYPE_EPOCH_STARTED, FLAG_RESPONSE, txid, body, sizeof(body));
        break;
    }

    case CommandResult::NACK:
    default:
        respond_nack(txid, request_type, result.reason, result.detail, result.text);
        break;
    }
}

// LOG and EVENT: flags 0, attempt 1, the connection's own txid counter.
bool notify(std::uint8_t type, const std::uint8_t* body, std::size_t body_bytes) {
    std::uint8_t datagram[MAX_DATAGRAM_BYTES];
    Connection&  connection = server.connection;

    const std::size_t length = build(type, 0U, connection.notify_txid, body, body_bytes, Trailer::MESSAGE, datagram);

    if (length == 0U) return false;
    connection.notify_txid++;
    send_bytes(connection.address, connection.port, datagram, length);
    return true;
}

// --- Discovery -----------------------------------------------------------------

using Nonce = std::uint8_t[fv2_crypto::NONCE_BYTES];

// Draws a fresh c5_nonce and remembers it for the handshake check, replacing
// the oldest of the last three.
const Nonce& issue_nonce() {
    IssuedNonce& slot = server.nonces[server.next_nonce];

    server.next_nonce = (server.next_nonce + 1U) % ISSUED_NONCES;
    esp_fill_random(slot.value, sizeof(slot.value));
    slot.issued_ms = now_ms();
    slot.valid = true;
    slot.consumed = false;
    return slot.value;
}

void broadcast_discovery() {
    send_discovery(server.control,
                   IP_ADDR_BROADCAST,
                   DISCOVERY_PORT,
                   server.discovery_txid++,
                   issue_nonce(),
                   false,
                   server.backend->device_name());
}

void handle_probe(const Datagram& probe) {
    if (!all_zero(probe.body(), fv2_crypto::DEVICE_ID_BYTES)
        && std::memcmp(probe.body(), server.device_id, fv2_crypto::DEVICE_ID_BYTES) != 0) {
        return;
    }

    // One answer per 100 ms per source. An unknown source takes a free slot or
    // the one that answered longest ago.
    const std::uint32_t now = now_ms();
    ProbeSource*        slot = &server.probes[0];

    for (ProbeSource& source : server.probes) {
        if (source.valid && same_endpoint(source.address, source.port, probe.from, probe.from_port)) {
            slot = &source;
            break;
        }
        if (!source.valid) slot = &source;
        else if (slot->valid && now - source.last_ms > now - slot->last_ms) slot = &source;
    }

    if (slot->valid && same_endpoint(slot->address, slot->port, probe.from, probe.from_port)
        && now - slot->last_ms < PROBE_INTERVAL_MS) {
        return;
    }

    slot->valid = true;
    slot->address = probe.from;
    slot->port = probe.from_port;
    slot->last_ms = now;
    send_discovery(server.control,
                   &probe.from,
                   probe.from_port,
                   server.discovery_txid++,
                   issue_nonce(),
                   server.connection.active,
                   server.backend->device_name());
}

// --- Sessions --------------------------------------------------------------------

int find_session(const std::uint8_t* id) {
    for (std::size_t index = 0U; index < server.session_count; index++) {
        if (std::memcmp(server.sessions[index].id, id, SESSION_ID_BYTES) == 0) return (int) index;
    }
    return -1;
}

std::uint32_t next_use() {
    std::uint32_t highest = 0U;

    for (std::size_t index = 0U; index < server.session_count; index++) {
        if (server.sessions[index].use > highest) highest = server.sessions[index].use;
    }
    return highest + 1U;
}

void mark_used(std::size_t index) {
    server.sessions[index].use = next_use();
    server.session_used[index] = true;
    server.session_used_ms[index] = now_ms();
}

void remove_session(std::size_t index) {
    for (std::size_t next = index + 1U; next < server.session_count; next++) {
        server.sessions[next - 1U] = server.sessions[next];
        server.session_used[next - 1U] = server.session_used[next];
        server.session_used_ms[next - 1U] = server.session_used_ms[next];
    }
    server.session_count--;
}

void persist_sessions() {
    server.store->save_sessions(server.sessions, server.session_count);
}

// Issues a new random session id, evicting the least recently used session
// when all 8 are taken. Returns its index.
std::size_t issue_session() {
    if (server.session_count == MAX_SESSIONS) {
        std::size_t oldest = 0U;

        for (std::size_t index = 1U; index < server.session_count; index++) {
            if (server.sessions[index].use < server.sessions[oldest].use) oldest = index;
        }
        ESP_LOGI(TAG, "session store full, evicting the least recently used session");
        remove_session(oldest);
    }

    StoredSession session;

    do {
        esp_fill_random(session.id, sizeof(session.id));
    } while (all_zero(session.id, sizeof(session.id)) || find_session(session.id) >= 0);

    const std::size_t index = server.session_count++;

    server.sessions[index] = session;
    mark_used(index);
    return index;
}

// --- Connection ------------------------------------------------------------------

void clear_responses() {
    for (CachedResponse& entry : server.responses) {
        entry.valid = false;
        fv2_crypto::wipe(entry.bytes, sizeof(entry.bytes));
    }
}

// EVENT CONNECTION_ENDING: reason, and the new PC's name for TAKEN_OVER.
void send_connection_ending(std::uint8_t reason, const char* by) {
    std::uint8_t      body[CONN_ID_BYTES + 3U + MAX_NAME_BYTES];
    const std::size_t name_bytes = reason == ENDING_TAKEN_OVER ? strnlen(by, MAX_NAME_BYTES) : 0U;

    write_le32(body, server.connection.conn_id);
    body[4] = EVENT_CONNECTION_ENDING;
    body[5] = reason;
    body[6] = (std::uint8_t) name_bytes;
    std::memcpy(body + 7, by, name_bytes);
    if (notify(TYPE_EVENT, body, 7U + name_bytes)) server.totals->events_sent++;
}

// Ends the active connection. Unless ending is ENDING_NONE, the PC first gets
// CONNECTION_ENDING with that reason, signed with the connection's own key;
// by names the new PC for ENDING_TAKEN_OVER.
void end_connection_now(const char* why, std::uint8_t ending, const char* by = "") {
    Connection& connection = server.connection;

    if (!connection.active) return;

    const std::uint32_t conn_id = connection.conn_id;

    if (ending != ENDING_NONE) send_connection_ending(ending, by);

    // Data stops first, then the backend stops capture.
    server.forwarder->clear_destination();
    is_connected.store(false);
    is_encrypted.store(false);
    connection_generation.fetch_add(1U);
    server.backend->connection_ended();

    fv2_crypto::wipe(connection.conn_key, sizeof(connection.conn_key));
    connection = Connection {};
    clear_responses();
    server.discovery_due = true;
    server.totals->connections_ended++;
    ESP_LOGI(TAG, "connection %08" PRIx32 " ended: %s", conn_id, why);
}

// After the ACK of an action that restarts the C5: the PC learns it now, and
// the connection with its response cache stays until the restart, so a
// retransmission still gets its ACK and no other PC connects in between.
void hold_for_restart() {
    if (server.restarting) return; // a second restarting action; the PC was told already

    send_connection_ending(ENDING_RESTART, "");
    server.restarting = true;
    server.restarting_since_ms = now_ms();
}

void cache_handshake_reply(const Datagram& request, std::uint32_t conn_id, const std::uint8_t* bytes, std::size_t length) {
    const std::uint32_t now = now_ms();
    HandshakeReply*     slot = &server.handshake_replies[0];

    for (HandshakeReply& entry : server.handshake_replies) {
        if (!entry.valid || now - entry.sent_ms >= CACHE_LIFETIME_MS) {
            slot = &entry;
            break;
        }
        if (now - entry.sent_ms > now - slot->sent_ms) slot = &entry;
    }

    slot->valid = true;
    std::memcpy(slot->c5_nonce, request.body() + 8, fv2_crypto::NONCE_BYTES);
    std::memcpy(slot->pc_nonce, request.body() + 24, fv2_crypto::NONCE_BYTES);
    slot->address = request.from;
    slot->port = request.from_port;
    slot->conn_id = conn_id;
    slot->sent_ms = now;
    slot->length = length;
    std::memcpy(slot->bytes, bytes, length);
}

// A retransmitted HANDSHAKE (same nonces, same source) gets the response the
// first copy got. Returns false when there is none to replay.
bool replay_handshake(const Datagram& request) {
    const std::uint32_t now = now_ms();

    for (HandshakeReply& entry : server.handshake_replies) {
        if (!entry.valid) continue;
        if (now - entry.sent_ms >= CACHE_LIFETIME_MS) {
            entry.valid = false;
            continue;
        }
        if (std::memcmp(entry.pc_nonce, request.body() + 24, fv2_crypto::NONCE_BYTES) != 0
            || std::memcmp(entry.c5_nonce, request.body() + 8, fv2_crypto::NONCE_BYTES) != 0
            || !same_endpoint(entry.address, entry.port, request.from, request.from_port)) {
            continue;
        }

        // An acceptance is only worth repeating while its connection lives;
        // its conn_key is gone otherwise. The PC times out and starts over.
        if (entry.conn_id != 0U && !(server.connection.active && server.connection.conn_id == entry.conn_id)) return true;

        send_bytes(request.from, request.from_port, entry.bytes, entry.length);
        server.totals->replayed++;
        return true;
    }
    return false;
}

void reject_handshake(const Datagram& request, std::uint8_t reason, const char* text) {
    std::uint8_t      body[HANDSHAKE_RESPONSE_FIXED_BYTES + MAX_REASON_TEXT_BYTES] = {};
    const std::size_t text_bytes = strnlen(text, MAX_REASON_TEXT_BYTES);
    std::uint8_t      datagram[MAX_DATAGRAM_BYTES];
    char              from[48];

    // accepted 0, reason, session_id 0, conn_id 0, data_flags 0, reason_text.
    body[1] = reason;
    body[15] = (std::uint8_t) text_bytes;
    std::memcpy(body + 16, text, text_bytes);

    const std::size_t length = build(TYPE_HANDSHAKE,
                                     FLAG_RESPONSE | FLAG_NACK,
                                     request.txid,
                                     body,
                                     HANDSHAKE_RESPONSE_FIXED_BYTES + text_bytes,
                                     Trailer::ZERO,
                                     datagram);

    send_bytes(request.from, request.from_port, datagram, length);
    cache_handshake_reply(request, 0U, datagram, length);
    server.totals->rejected++;
    ESP_LOGI(TAG, "handshake from %s:%u rejected: %s", address_text(request.from, from), (unsigned) request.from_port, text);
}

// ending is how the previous connection, if any, learns of its end
// (In-use and takeover in CONTROL_UDP.md).
void accept_handshake(const Datagram& request,
                      IssuedNonce&    nonce,
                      int             session_index,
                      std::uint8_t (&session_key)[32],
                      std::uint8_t ending) {
    const std::uint8_t* const body = request.body();
    const bool                key_mode = (request.flags & FLAG_MODE) == 0U;
    std::uint8_t              c5_nonce[fv2_crypto::NONCE_BYTES];
    std::uint8_t              pc_nonce[fv2_crypto::NONCE_BYTES];
    char                      pc_name[MAX_NAME_BYTES + 1U] = {};

    std::memcpy(c5_nonce, body + 8, sizeof(c5_nonce));
    std::memcpy(pc_nonce, body + 24, sizeof(pc_nonce));
    std::memcpy(pc_name, body + HANDSHAKE_FIXED_BYTES, body[HANDSHAKE_FIXED_BYTES - 1U]);
    nonce.consumed = true;
    end_connection_now(ending == ENDING_TAKEN_OVER ? "taken over by another PC" : "replaced by a new handshake",
                       ending,
                       pc_name);

    // Key mode issues a session; session mode makes its session the most
    // recently used. Either way the store is written, so LRU survives a reboot.
    if (key_mode) {
        session_index = (int) issue_session();
        if (!fv2_crypto::session_key(server.key,
                                     server.key_bytes,
                                     server.device_id,
                                     server.sessions[session_index].id,
                                     session_key)) {
            ESP_LOGE(TAG, "session key derivation failed");
        }
    } else {
        mark_used((std::size_t) session_index);
    }

    // The list shows the name of the last handshake, so one without a name
    // clears the name before it.
    std::memcpy(server.sessions[session_index].pc_name, pc_name, sizeof(pc_name));
    persist_sessions();

    Connection& connection = server.connection;
    const bool  ask_encrypt = (request.flags & FLAG_ENCRYPT_DATA) != 0U;
    const auto  policy = server.backend->data_encryption();
    const bool  encrypt = policy >= 2U || (policy == 1U && ask_encrypt);

    connection = Connection {};
    do {
        connection.conn_id = esp_random();
    } while (connection.conn_id == 0U);
    std::memcpy(connection.session_id, server.sessions[session_index].id, SESSION_ID_BYTES);
    if (!fv2_crypto::conn_key(session_key, c5_nonce, pc_nonce, connection.conn_key))
        ESP_LOGE(TAG, "connection key derivation failed");
    fv2_crypto::wipe(session_key, sizeof(session_key));

    std::memcpy(connection.pc_name, pc_name, sizeof(pc_name));
    connection.address = request.from;
    connection.port = request.from_port;
    connection.data_port = read_le16(body + 48);
    connection.data_flags = encrypt ? DATA_FLAG_ENCRYPTED : 0U;

    // The handshake used txid 1, so the first session request is 2.
    connection.highest_txid = 1U;
    connection.seen = 1U;
    connection.last_verified_ms = now_ms();
    connection.notify_txid = 1U;
    connection.log_cursor = log_ring::head();
    connection.started_ms = connection.last_verified_ms;
    connection.congestion = server.backend->congestion_events();
    connection.active = true;
    clear_responses();

    // The destination carries the generation that is published below, so
    // end_connection() from another task can tell this connection from an older
    // one without waiting for this task.
    const std::uint32_t next_generation = connection_generation.load() + 1U;

    if (encrypt) {
        std::uint8_t data_key[fv2_crypto::DATA_KEY_BYTES];

        if (!fv2_crypto::data_key(connection.conn_key, data_key)) ESP_LOGE(TAG, "data key derivation failed");
        server.forwarder->set_destination(request.from, connection.data_port, data_key, next_generation);
        fv2_crypto::wipe(data_key, sizeof(data_key));
    } else {
        server.forwarder->set_destination(request.from, connection.data_port, nullptr, next_generation);
    }

    connection_generation.store(next_generation);
    is_encrypted.store(encrypt);
    is_connected.store(true);
    server.backend->connection_started(encrypt);

    // accepted 1, reason OK, session_id, conn_id, data_flags, empty reason_text.
    std::uint8_t response[HANDSHAKE_RESPONSE_FIXED_BYTES] = {};
    std::uint8_t datagram[MAX_DATAGRAM_BYTES];

    response[0] = 1U;
    std::memcpy(response + 2, connection.session_id, SESSION_ID_BYTES);
    write_le32(response + 10, connection.conn_id);
    response[14] = connection.data_flags;

    const std::size_t length
        = build(TYPE_HANDSHAKE, FLAG_RESPONSE, request.txid, response, sizeof(response), Trailer::MESSAGE, datagram);

    if (length != 0U) {
        send_bytes(request.from, request.from_port, datagram, length);
        cache_handshake_reply(request, connection.conn_id, datagram, length);
    }
    server.totals->handshakes++;

    char from[48];

    ESP_LOGI(TAG,
             "connection %08" PRIx32 " from %s (%s:%u), %s mode, data to port %u %s",
             connection.conn_id,
             connection.pc_name,
             address_text(request.from, from),
             (unsigned) request.from_port,
             key_mode ? "key" : "session",
             (unsigned) connection.data_port,
             encrypt ? "encrypted" : "plaintext");
}

bool update_in_progress() {
    std::uint8_t status[MAX_RESULT_BYTES];

    return server.backend->update_status(status, sizeof(status)) > 0U && status[0] >= UPDATE_FIRST_ACTIVE_STATE
           && status[0] <= UPDATE_LAST_ACTIVE_STATE;
}

// A verified handshake while a connection is active, decided as CONTROL_UDP.md
// "In-use and takeover" says. Returns false after rejecting it; otherwise sets
// ending to how the active connection learns of its end.
bool allow_while_active(const Datagram& request, IssuedNonce& nonce, int session_index, std::uint8_t& ending) {
    const Connection& connection = server.connection;
    const bool        key_mode = (request.flags & FLAG_MODE) == 0U;

    // The same session reclaims its connection; announced only when it comes
    // from elsewhere, so two holders of one session do not take turns.
    if (!key_mode && std::memcmp(server.sessions[session_index].id, connection.session_id, SESSION_ID_BYTES) == 0) {
        ending = same_endpoint(connection.address, connection.port, request.from, request.from_port) ? ENDING_NONE
                                                                                                     : ENDING_REPLACED;
        return true;
    }

    // The request was verified, so a reject spends its nonce as an acceptance
    // would: a captured copy cannot win the connection once the holder leaves.
    if (update_in_progress()) {
        nonce.consumed = true;
        reject_handshake(request, REASON_UPDATE_ACTIVE, "update in progress");
        return false;
    }
    if ((request.flags & FLAG_TAKEOVER) == 0U) {
        nonce.consumed = true;
        reject_handshake(request, REASON_IN_USE, connection.pc_name);
        return false;
    }

    ending = ENDING_TAKEN_OVER;
    return true;
}

void handle_handshake(const Datagram& request) {
    // Nobody connects between a restarting action's ACK and the restart.
    if (server.restarting) {
        server.totals->dropped++;
        return;
    }
    if (replay_handshake(request)) return;

    const std::uint8_t* const body = request.body();
    const bool                key_mode = (request.flags & FLAG_MODE) == 0U;
    const std::uint32_t       now = now_ms();

    // The checks of CONTROL_UDP.md "Handshake flow", step 3, in order.
    if (std::memcmp(body, server.device_id, fv2_crypto::DEVICE_ID_BYTES) != 0) {
        reject_handshake(request, REASON_WRONG_DEVICE, "wrong device");
        return;
    }

    IssuedNonce* nonce = nullptr;

    for (IssuedNonce& issued : server.nonces) {
        if (issued.valid && !issued.consumed && now - issued.issued_ms < NONCE_LIFETIME_MS
            && std::memcmp(issued.value, body + 8, fv2_crypto::NONCE_BYTES) == 0) {
            nonce = &issued;
        }
    }
    if (nonce == nullptr) {
        reject_handshake(request, REASON_STALE_NONCE, "stale nonce");
        return;
    }

    const int session_index = key_mode ? -1 : find_session(body + 40);

    if (!key_mode && session_index < 0) {
        reject_handshake(request, REASON_UNKNOWN_SESSION, "unknown session");
        return;
    }
    if (server.key_bytes == 0U) {
        reject_handshake(request, REASON_BAD_PROOF, "no device key");
        return;
    }

    // Key mode signs with the key itself, session mode with the session key.
    std::uint8_t session_key[fv2_crypto::KEY_BYTES] = {};
    std::uint8_t expected[TRAILER_BYTES];
    bool         ok = true;

    if (key_mode) {
        ok = fv2_crypto::handshake_trailer(server.key,
                                           server.key_bytes,
                                           request.bytes,
                                           HEADER_BYTES + request.body_bytes,
                                           expected);
    } else {
        ok = fv2_crypto::session_key(server.key,
                                     server.key_bytes,
                                     server.device_id,
                                     server.sessions[session_index].id,
                                     session_key)
             && fv2_crypto::handshake_trailer(session_key,
                                              sizeof(session_key),
                                              request.bytes,
                                              HEADER_BYTES + request.body_bytes,
                                              expected);
    }

    if (!ok || !fv2_crypto::equal(expected, request.trailer(), TRAILER_BYTES)) {
        fv2_crypto::wipe(session_key, sizeof(session_key));
        reject_handshake(request, REASON_BAD_PROOF, "bad proof");
        return;
    }

    std::uint8_t ending = ENDING_NONE;

    if (server.connection.active && !allow_while_active(request, *nonce, session_index, ending)) {
        fv2_crypto::wipe(session_key, sizeof(session_key));
        return;
    }

    accept_handshake(request, *nonce, session_index, session_key, ending);
}

// --- Session requests ------------------------------------------------------------

enum class Replay : std::uint8_t {
    NEW,
    DUPLICATE,
    DROP,
};

// CONTROL_UDP.md "Transaction ids and replay protection". Only called for a
// packet whose trailer verified; a NEW txid is marked as seen.
Replay check_replay(std::uint32_t txid) {
    Connection& connection = server.connection;

    if (txid == 0U) return Replay::DROP;
    if (txid > connection.highest_txid) {
        const std::uint32_t shift = txid - connection.highest_txid;

        connection.seen = shift >= 64U ? 0U : connection.seen << shift;
        connection.seen |= 1U;
        connection.highest_txid = txid;
        return Replay::NEW;
    }

    const std::uint32_t age = connection.highest_txid - txid;

    if (age >= 64U) return Replay::DROP;

    const std::uint64_t bit = (std::uint64_t) 1U << age;

    if ((connection.seen & bit) != 0U) return Replay::DUPLICATE;
    connection.seen |= bit;
    return Replay::NEW;
}

// Checks the entry list of a configure body (op, count, entries). Returns
// true when it is well formed; otherwise detail is the NACK detail: the index
// of a string entry where strings are not allowed, else 0xFF.
bool configure_framing_valid(const std::uint8_t* body, std::size_t body_bytes, bool allow_strings, std::uint8_t& detail) {
    detail = NO_DETAIL;
    if (body_bytes < 2U || body[0] > OP_RESET) return false;

    const std::size_t count = body[1];
    std::size_t       offset = 2U;

    for (std::size_t index = 0U; index < count; index++) {
        if (offset + 2U > body_bytes) return false;

        if (body[offset + 1U] == TARGET_STRING) {
            if (!allow_strings) {
                detail = (std::uint8_t) index;
                return false;
            }
            if (offset + 3U > body_bytes) return false;
            offset += 3U + body[offset + 2U];
        } else {
            offset += NUMERIC_ENTRY_BYTES;
        }
        if (offset > body_bytes) return false;
    }
    return offset == body_bytes;
}

std::uint32_t make_token(std::uint32_t txid) {
    return (connection_generation.load() << 16U) | (txid & 0xFFFFU);
}

bool refuse_if_busy(std::uint32_t txid, std::uint8_t type) {
    if (!server.connection.pending.active) return false;
    respond_nack(txid, type, REASON_BUSY, NO_DETAIL, "another request is pending");
    return true;
}

// Hands a state-changing request to the backend; the response follows from
// complete(). Duplicates meanwhile find no cached response and are dropped.
void submit(std::uint32_t txid, std::uint8_t type, const std::uint8_t* body, std::size_t body_bytes) {
    if (refuse_if_busy(txid, type)) return;

    Pending& pending = server.connection.pending;

    // Pending is set before submit(), which may call complete() at once.
    pending.active = true;
    pending.token = make_token(txid);
    pending.txid = txid;
    pending.type = type;
    pending.since_ms = now_ms();
    if (!server.backend->submit(pending.token, type, body, body_bytes)) {
        pending.active = false;
        respond_nack(txid, type, REASON_BUSY, NO_DETAIL, "device busy");
    }
}

// One page of the stored sessions: as many whole entries from first as fit a
// result. The PC asks again from first + count until it has them all.
void list_sessions(std::uint32_t txid, std::size_t first) {
    std::uint8_t        result[MAX_RESULT_BYTES];
    std::size_t         length = SESSION_PAGE_HEADER_BYTES;
    std::size_t         count = 0U;
    const std::uint32_t now = now_ms();

    for (std::size_t index = first; index < server.session_count; index++) {
        const StoredSession& session = server.sessions[index];
        const std::size_t    name_bytes = strnlen(session.pc_name, MAX_NAME_BYTES);

        if (length + SESSION_ENTRY_FIXED_BYTES + name_bytes > MAX_RESULT_BYTES) break;

        const std::uint32_t idle_s = server.session_used[index] ? (now - server.session_used_ms[index]) / 1000U : IDLE_UNKNOWN;

        std::memcpy(result + length, session.id, SESSION_ID_BYTES);
        write_le32(result + length + 8U, idle_s);
        result[length + 12U] = std::memcmp(session.id, server.connection.session_id, SESSION_ID_BYTES) == 0 ? 1U : 0U;
        result[length + 13U] = (std::uint8_t) name_bytes;
        std::memcpy(result + length + SESSION_ENTRY_FIXED_BYTES, session.pc_name, name_bytes);
        length += SESSION_ENTRY_FIXED_BYTES + name_bytes;
        count++;
    }
    result[0] = (std::uint8_t) server.session_count;
    result[1] = (std::uint8_t) count;
    respond_ack(txid, PC_DEVICE_ACTION, result, length);
}

void revoke_session(std::uint32_t txid, const std::uint8_t* id) {
    const int current = find_session(server.connection.session_id);

    if (all_zero(id, SESSION_ID_BYTES)) {
        // Every session but the current one.
        for (std::size_t index = server.session_count; index-- > 0U;) {
            if ((int) index != current) remove_session(index);
        }
        persist_sessions();
        respond_ack(txid, PC_DEVICE_ACTION, nullptr, 0U);
        ESP_LOGI(TAG, "revoked every session but the current one");
        return;
    }

    const int index = find_session(id);

    if (index < 0) {
        respond_nack(txid, PC_DEVICE_ACTION, REASON_INVALID_PARAM, NO_DETAIL, "unknown session");
        return;
    }
    if (index == current) {
        respond_nack(txid, PC_DEVICE_ACTION, REASON_INVALID_PARAM, NO_DETAIL, "current session");
        return;
    }

    remove_session((std::size_t) index);
    persist_sessions();
    respond_ack(txid, PC_DEVICE_ACTION, nullptr, 0U);
    ESP_LOGI(TAG, "revoked a session, %u left", (unsigned) server.session_count);
}

void handle_device_action(std::uint32_t txid, const std::uint8_t* args, std::size_t args_bytes) {
    if (refuse_if_busy(txid, PC_DEVICE_ACTION)) return;

    switch (args[0]) {
    case ACTION_REBOOT:
        respond_ack(txid, PC_DEVICE_ACTION, nullptr, 0U);
        ESP_LOGI(TAG, "restarting on request");
        hold_for_restart();
        server.backend->reboot();
        break;

    case ACTION_REBOOT_AG32:
        submit(txid, PC_DEVICE_ACTION, nullptr, 0U);
        break;

    case ACTION_ENTER_SETUP:
        if (!server.backend->supports_setup()) {
            respond_nack(txid, PC_DEVICE_ACTION, REASON_UNSUPPORTED, NO_DETAIL, "no setup mode");
            break;
        }
        respond_ack(txid, PC_DEVICE_ACTION, nullptr, 0U);
        hold_for_restart();
        server.backend->enter_setup();
        break;

    case ACTION_FACTORY_RESET:
        if (args_bytes != 5U || read_le32(args + 1) != CONFIRM_VALUE) {
            respond_nack(txid, PC_DEVICE_ACTION, REASON_DENIED, NO_DETAIL, "confirmation required");
            break;
        }
        respond_ack(txid, PC_DEVICE_ACTION, nullptr, 0U);
        ESP_LOGW(TAG, "factory reset on request");
        hold_for_restart();
        server.backend->factory_reset();
        break;

    case ACTION_LIST_SESSIONS:
        list_sessions(txid, args[1]);
        break;

    case ACTION_REVOKE_SESSION:
        revoke_session(txid, args + 1);
        break;

    case ACTION_LOG_DELIVERED:
    case ACTION_RECORD_NEXT_BOOT:
    case ACTION_CLEAR_LOGS:
    case ACTION_TEST_FAULT: {
        CommandResult outcome;

        server.backend->diag_action(args, args_bytes, outcome);
        respond_result(txid, PC_DEVICE_ACTION, outcome);
        if (args[0] == ACTION_TEST_FAULT && outcome.kind == CommandResult::ACK) hold_for_restart();
        break;
    }

    default:
        respond_nack(txid, PC_DEVICE_ACTION, REASON_UNSUPPORTED, NO_DETAIL, "unknown action");
        break;
    }
}

// Fills a log chunk (protocol/v2/CONTROL_UDP.md) of area from offset into out,
// which holds MAX_RESULT_BYTES. Returns its length, or 0 for an unknown area or
// a nonzero generation the area does not hold.
std::size_t log_chunk(std::uint8_t area, std::uint32_t generation, std::uint32_t offset, std::uint8_t* out) {
    diag_log::Chunk chunk;

    if (!diag_log::read_area(area, generation, offset, out + LOG_CHUNK_HEADER_BYTES, LOG_CHUNK_DATA_BYTES, chunk)) return 0U;

    // area, flags, generation, offset, total, data.
    out[0] = area;
    out[1] = chunk.offset + chunk.bytes >= chunk.total ? LOG_CHUNK_END : 0U;
    write_le32(out + 2, chunk.generation);
    write_le32(out + 6, chunk.offset);
    write_le32(out + 10, chunk.total);
    return LOG_CHUNK_HEADER_BYTES + chunk.bytes;
}

void dispatch(std::uint8_t type, std::uint32_t txid, const std::uint8_t* args, std::size_t args_bytes) {
    std::uint8_t result[MAX_RESULT_BYTES];
    std::uint8_t detail = NO_DETAIL;

    switch (type) {
    case TYPE_PING: {
        std::uint8_t  body[CONN_ID_BYTES + 3U];
        std::uint8_t  state = 0U;
        std::uint16_t epoch = 0U;

        server.backend->capture_state(state, epoch);
        write_le32(body, server.connection.conn_id);
        body[4] = state;
        write_le16(body + 5, epoch);
        respond(TYPE_PING, FLAG_RESPONSE, txid, body, sizeof(body));
        break;
    }

    case PC_STATUS:
        respond_ack(txid, type, result, server.backend->status(server.connection.data_flags, result, sizeof(result)));
        break;

    case PC_DEVICE_INFO:
        respond_ack(txid, type, result, server.backend->device_info(result, sizeof(result)));
        break;

    case PC_UPDATE_STATUS:
        respond_ack(txid, type, result, server.backend->update_status(result, sizeof(result)));
        break;

    case PC_LOG_READ: {
        const std::size_t length = log_chunk(args[0], read_le32(args + 1), read_le32(args + 5), result);

        if (length == 0U) respond_nack(txid, type, REASON_INVALID_PARAM, NO_DETAIL, "no such log area or generation");
        else respond_ack(txid, type, result, length);
        break;
    }

    case PC_UPDATE_BEGIN: {
        if (refuse_if_busy(txid, type)) break;

        CommandResult outcome;

        server.backend->update_begin(args, args_bytes, outcome);
        respond_result(txid, type, outcome);
        break;
    }

    case PC_CONFIGURE_DEVICE: {
        if (!configure_framing_valid(args, args_bytes, true, detail)) {
            respond_nack(txid, type, REASON_INVALID_PARAM, detail, "malformed entry list");
            break;
        }
        if (refuse_if_busy(txid, type)) break;

        CommandResult outcome;

        server.backend->configure_device(args, args_bytes, outcome);
        respond_result(txid, type, outcome);
        break;
    }

    case PC_CONFIGURE_CAPTURE:
        if (args_bytes > MAX_CAPTURE_BODY_BYTES || args[1] > MAX_CAPTURE_ENTRIES_PER_REQUEST) {
            respond_nack(txid, type, REASON_INVALID_PARAM, NO_DETAIL, "too many entries");
            break;
        }
        if (!configure_framing_valid(args, args_bytes, false, detail)) {
            respond_nack(txid, type, REASON_INVALID_PARAM, detail, detail == NO_DETAIL ? "malformed entry list" : "string entry");
            break;
        }
        submit(txid, type, args, args_bytes);
        break;

    case PC_START_CAPTURE:
    case PC_STOP_CAPTURE:
    case PC_RESTART_CAPTURE:
        submit(txid, type, nullptr, 0U);
        break;

    case PC_DEVICE_ACTION:
        handle_device_action(txid, args, args_bytes);
        break;

    // Answered even while a state change is pending, whose result then has no
    // connection to go to. A retransmission finds the connection gone and is
    // dropped; the PC stops waiting after about 300 ms.
    case PC_DISCONNECT:
        respond_ack(txid, type, nullptr, 0U);
        end_connection_now("the PC disconnected", ENDING_NONE);
        break;

    default:
        respond_nack(txid, type, REASON_UNSUPPORTED, NO_DETAIL, "unknown request");
        break;
    }
}

void handle_session_request(const Datagram& request) {
    Connection& connection = server.connection;

    // Validation step 5: endpoint, conn_id, trailer.
    if (!connection.active || !same_endpoint(connection.address, connection.port, request.from, request.from_port)
        || read_le32(request.body()) != connection.conn_id) {
        server.totals->dropped++;
        return;
    }

    std::uint8_t expected[TRAILER_BYTES];

    if (!fv2_crypto::message_trailer(connection.conn_key, request.bytes, HEADER_BYTES + request.body_bytes, expected)
        || !fv2_crypto::equal(expected, request.trailer(), TRAILER_BYTES)) {
        server.totals->dropped++;
        return;
    }

    // Step 6: the replay window. A duplicate is answered from the cache, or
    // dropped while its response does not exist yet (or has expired).
    switch (check_replay(request.txid)) {
    case Replay::NEW:
        break;

    case Replay::DUPLICATE: {
        const CachedResponse* const cached = find_response(request.txid);

        if (cached != nullptr) {
            send_bytes(connection.address, connection.port, cached->bytes, cached->length);
            server.totals->replayed++;
        }
        return;
    }

    case Replay::DROP:
    default:
        server.totals->dropped++;
        return;
    }

    // Only new requests keep the connection alive, so a recorded packet
    // replayed by someone else cannot hold it open.
    connection.last_verified_ms = now_ms();
    dispatch(request.type, request.txid, request.body() + CONN_ID_BYTES, request.body_bytes - CONN_ID_BYTES);
}

// --- Validation ------------------------------------------------------------------

enum class Kind : std::uint8_t {
    INVALID,
    PROBE,
    HANDSHAKE,
    SESSION,
};

bool is_session_type(std::uint8_t type) {
    return type == TYPE_PING || (type != 0U && type < FIRST_RESERVED_TYPE);
}

// Validation step 4: the exact body layout of each type.
bool session_layout_valid(std::uint8_t type, const std::uint8_t* body, std::size_t body_bytes) {
    if (body_bytes < CONN_ID_BYTES) return false;

    const std::uint8_t* const args = body + CONN_ID_BYTES;
    const std::size_t         args_bytes = body_bytes - CONN_ID_BYTES;

    switch (type) {
    case TYPE_PING:
    case PC_STATUS:
    case PC_START_CAPTURE:
    case PC_STOP_CAPTURE:
    case PC_RESTART_CAPTURE:
    case PC_DEVICE_INFO:
    case PC_UPDATE_STATUS:
    case PC_DISCONNECT:
        return args_bytes == 0U;

    // The entry list is checked after the trailer and answered with
    // INVALID_PARAM, so the PC learns why.
    case PC_CONFIGURE_CAPTURE:
    case PC_CONFIGURE_DEVICE:
        return args_bytes >= 2U;

    case PC_DEVICE_ACTION:
        if (args_bytes < 1U) return false;
        switch (args[0]) {
        case ACTION_REBOOT:
        case ACTION_REBOOT_AG32:
        case ACTION_ENTER_SETUP:
            return args_bytes == 1U;
        case ACTION_LIST_SESSIONS:
            return args_bytes == 1U + 1U;
        case ACTION_FACTORY_RESET:
            return args_bytes == 1U + 4U;
        case ACTION_REVOKE_SESSION:
            return args_bytes == 1U + SESSION_ID_BYTES;
        case ACTION_LOG_DELIVERED:
            return args_bytes == 1U + 1U + 4U;
        case ACTION_RECORD_NEXT_BOOT:
            return args_bytes == 1U + 1U;
        case ACTION_CLEAR_LOGS:
            return args_bytes == 1U + 4U;
        case ACTION_TEST_FAULT:
            return args_bytes == 1U + 1U;
        default:
            return true; // answered UNSUPPORTED
        }
        return false;

    case PC_LOG_READ:
        return args_bytes == LOG_READ_BYTES;

    case PC_UPDATE_BEGIN:
        return args_bytes >= UPDATE_BEGIN_FIXED_BYTES && args[UPDATE_BEGIN_FIXED_BYTES - 1U] <= MAX_NAME_BYTES
               && args_bytes == UPDATE_BEGIN_FIXED_BYTES + args[UPDATE_BEGIN_FIXED_BYTES - 1U];

    default:
        return true; // unknown request type, answered UNSUPPORTED
    }
}

bool handshake_layout_valid(std::uint8_t flags, const std::uint8_t* body, std::size_t body_bytes) {
    if (body_bytes < HANDSHAKE_FIXED_BYTES) return false;

    const std::size_t name_bytes = body[HANDSHAKE_FIXED_BYTES - 1U];

    if (name_bytes > MAX_NAME_BYTES || body_bytes != HANDSHAKE_FIXED_BYTES + name_bytes) return false;
    if (read_le16(body + 48) == 0U) return false;

    // session_id is zero in key mode.
    return (flags & FLAG_MODE) != 0U || all_zero(body + 40, SESSION_ID_BYTES);
}

// Validation steps 1 to 4. Fills the parsed header fields of datagram.
Kind validate(Datagram& datagram) {
    const std::uint8_t* const bytes = datagram.bytes;

    if (datagram.length < HEADER_BYTES || read_le16(bytes) != MAGIC || bytes[2] != VERSION) return Kind::INVALID;

    datagram.type = bytes[3];
    datagram.flags = bytes[4];
    datagram.txid = read_le32(bytes + 6);
    datagram.body_bytes = read_le16(bytes + 10);

    // Step 2: type, flags and direction; attempt nonzero.
    Kind kind = Kind::INVALID;

    if (bytes[5] == 0U) return Kind::INVALID;
    if (datagram.type == TYPE_PROBE && datagram.flags == 0U) kind = Kind::PROBE;
    else if (datagram.type == TYPE_HANDSHAKE && (datagram.flags & ~(FLAG_MODE | FLAG_ENCRYPT_DATA | FLAG_TAKEOVER)) == 0U)
        kind = Kind::HANDSHAKE;
    else if (is_session_type(datagram.type) && datagram.flags == 0U) kind = Kind::SESSION;
    if (kind == Kind::INVALID) return Kind::INVALID;

    // Step 3: the length matches the body length exactly.
    const std::size_t trailer = kind == Kind::PROBE ? 0U : TRAILER_BYTES;

    if (datagram.body_bytes > MAX_BODY_BYTES || datagram.length != HEADER_BYTES + datagram.body_bytes + trailer)
        return Kind::INVALID;

    // Step 4: the body layout.
    switch (kind) {
    case Kind::PROBE:
        return datagram.body_bytes == fv2_crypto::DEVICE_ID_BYTES ? kind : Kind::INVALID;
    case Kind::HANDSHAKE:
        return handshake_layout_valid(datagram.flags, datagram.body(), datagram.body_bytes) ? kind : Kind::INVALID;
    case Kind::SESSION:
        return session_layout_valid(datagram.type, datagram.body(), datagram.body_bytes) ? kind : Kind::INVALID;
    default:
        return Kind::INVALID;
    }
}

void handle_datagram(netbuf* input) {
    Datagram&         datagram = received;
    const std::size_t length = netbuf_len(input);

    server.totals->datagrams++;
    if (length > sizeof(datagram.bytes) || netbuf_copy(input, datagram.bytes, (u16_t) length) != length) {
        server.totals->dropped++;
        return;
    }
    datagram.length = length;
    datagram.from = *netbuf_fromaddr(input);
    datagram.from_port = netbuf_fromport(input);

    switch (validate(datagram)) {
    case Kind::PROBE:
        handle_probe(datagram);
        break;
    case Kind::HANDSHAKE:
        handle_handshake(datagram);
        break;
    case Kind::SESSION:
        handle_session_request(datagram);
        break;
    case Kind::INVALID:
    default:
        server.totals->dropped++;
        break;
    }
}

// --- Server loop -----------------------------------------------------------------

void handle_post(const Post& post) {
    Connection& connection = server.connection;

    switch (post.kind) {
    case Post::COMPLETE:
        // A result for an ended connection, or for a request that already timed
        // out, has nobody to go to.
        if (!connection.active || !connection.pending.active || connection.pending.token != post.token) break;
        connection.pending.active = false;
        respond_result(connection.pending.txid, connection.pending.type, post.result);
        break;

    case Post::EVENT: {
        // Stamped when posted: an event of a connection that has ended since must
        // not reach the next one.
        if (!connection.active || post.token != connection_generation.load()) break;

        std::uint8_t      body[MAX_BODY_BYTES];
        const std::size_t data_bytes = post.result.result_bytes;

        write_le32(body, connection.conn_id);
        body[4] = post.result.reason;
        std::memcpy(body + 5, post.result.result, data_bytes);
        if (notify(TYPE_EVENT, body, 5U + data_bytes)) server.totals->events_sent++;
        break;
    }

    case Post::END:
        // Only the connection the caller saw; a newer one stays.
        // During a restart hold the PC already knows, and REKEY would only make
        // it reconnect into handshakes that are dropped.
        if (connection.active && post.token == connection_generation.load())
            end_connection_now(post.why, server.restarting ? ENDING_NONE : ENDING_REKEY);
        break;
    }
}

void drain_posts() {
    Post post;

    while (xQueueReceive(server.posts, &post, 0) == pdTRUE) handle_post(post);
}

void forward_logs() {
    Connection&        connection = server.connection;
    const std::uint8_t sources = server.backend->log_forward() & 0x03U;

    // Nothing selected: skip what accumulated, so enabling it later starts now.
    if (sources == 0U) {
        connection.log_cursor = log_ring::head();
        connection.log_skipped = 0U;
        return;
    }

    for (std::size_t pass = 0U; pass < LOG_LINES_PER_PASS; pass++) {
        log_ring::Line line;
        std::uint32_t  skipped = 0U;

        if (!log_ring::read(connection.log_cursor, line, skipped)) break;

        // Overwritten lines count against the next line sent, whatever their
        // source was; the ring does not know it any more.
        connection.log_skipped
            = connection.log_skipped + skipped < connection.log_skipped ? 0xFFFFFFFFU : connection.log_skipped + skipped;
        if ((sources & (1U << line.source)) == 0U) continue;

        const std::uint32_t sum = (std::uint32_t) line.dropped + connection.log_skipped;
        const std::uint16_t dropped = sum > 0xFFFFU || sum < connection.log_skipped ? 0xFFFFU : (std::uint16_t) sum;
        const std::size_t   parts = line.length == 0U ? 1U : (line.length + LOG_PART_BYTES - 1U) / LOG_PART_BYTES;
        bool                sent = true;

        connection.log_skipped = 0U;

        // A line longer than one body goes out as consecutive parts that repeat
        // the line fields; the PC joins them. Never log from here: the line
        // would come back as a LOG.
        for (std::size_t part = 0U; part < parts; part++) {
            const std::size_t first = part * LOG_PART_BYTES;
            const std::size_t rest = line.length - first;
            const std::size_t text_bytes = rest < LOG_PART_BYTES ? rest : LOG_PART_BYTES;
            std::uint8_t      body[14U + LOG_PART_BYTES];

            // conn_id, source, level, dropped (saturating), uptime, part, text.
            write_le32(body, connection.conn_id);
            body[4] = line.source;
            body[5] = line.level;
            write_le16(body + 6, dropped);
            write_le32(body + 8, line.uptime_ms);
            body[12] = (std::uint8_t) (part | (part + 1U < parts ? LOG_PART_MORE : 0U));
            body[13] = (std::uint8_t) text_bytes;
            std::memcpy(body + 14, line.text + first, text_bytes);
            sent = notify(TYPE_LOG, body, 14U + text_bytes) && sent;
        }
        if (sent) server.totals->logs_sent++;
    }
}

// Sends the next LOG_DATA chunk of the stored logs this PC has not confirmed,
// at most one per PUSH_PERIOD_MS, and none for PUSH_BACKOFF_MS after any sign
// of back-pressure on the camera stream. Lost chunks the PC fills in with
// LOG_READ, which is not paced.
void push_logs(std::uint32_t now) {
    Connection& connection = server.connection;

    if (connection.push_step >= PUSH_AREAS || now - connection.started_ms < PUSH_START_MS) return;

    const std::uint32_t congestion = server.backend->congestion_events();

    if (congestion != connection.congestion) {
        connection.congestion = congestion;
        connection.push_next_ms = now + PUSH_BACKOFF_MS;
        return;
    }
    if ((std::int32_t) (now - connection.push_next_ms) < 0) return;

    const std::uint8_t area = PUSH_ORDER[connection.push_step];

    if (connection.push_generation == 0U) {
        connection.push_generation = diag_log::push_generation(area);
        connection.push_offset = 0U;
        if (connection.push_generation == 0U) {
            connection.push_step++;
            return;
        }
    }

    // conn_id, then the log chunk.
    std::uint8_t      body[CONN_ID_BYTES + MAX_RESULT_BYTES];
    const std::size_t length = log_chunk(area, connection.push_generation, connection.push_offset, body + CONN_ID_BYTES);

    // The area changed under the push (a new fault, CLEAR_LOGS): move on;
    // the next connection pushes the new generation.
    if (length == 0U) {
        connection.push_generation = 0U;
        connection.push_step++;
        return;
    }

    const std::uint8_t* const chunk = body + CONN_ID_BYTES;
    const std::uint32_t       offset = read_le32(chunk + 6);
    const std::uint32_t       total = read_le32(chunk + 10);
    const std::size_t         data_bytes = length - LOG_CHUNK_HEADER_BYTES;

    write_le32(body, connection.conn_id);
    notify(TYPE_LOG_DATA, body, CONN_ID_BYTES + length);
    connection.push_offset = offset + (std::uint32_t) data_bytes;
    connection.push_next_ms = now + PUSH_PERIOD_MS;

    // An empty chunk before the end is a recording cut by a bad chunk.
    if (connection.push_offset >= total || data_bytes == 0U) {
        connection.push_generation = 0U;
        connection.push_step++;
    }
}

void service(std::uint32_t now) {
    Connection& connection = server.connection;

    drain_posts();

    if (server.restarting && now - server.restarting_since_ms > RESTART_HOLD_LIMIT_MS) {
        server.restarting = false;
        ESP_LOGE(TAG, "the announced restart did not come; accepting handshakes again");
    }

    if (connection.active && server.forwarder->key_exhausted())
        end_connection_now("data key exhausted", server.restarting ? ENDING_NONE : ENDING_REKEY);

    // A connection held for a restart stays even when the PC, told of the
    // restart, has stopped pinging.
    if (connection.active && !server.restarting && now - connection.last_verified_ms > LIVENESS_MS)
        end_connection_now("no verified packet for 5 s", ENDING_IDLE);

    if (connection.active && connection.pending.active && now - connection.pending.since_ms > PENDING_LIMIT_MS) {
        connection.pending.active = false;
        respond_nack(connection.pending.txid, connection.pending.type, REASON_TIMEOUT, NO_DETAIL, "no result");
        ESP_LOGW(TAG, "request type 0x%02x got no result in time", (unsigned) connection.pending.type);
    }

    if (connection.active) forward_logs();
    if (connection.active) push_logs(now);

    if (!connection.active && !server.restarting && server.backend->discovery_enabled()
        && (server.discovery_due || now - server.last_discovery_ms >= DISCOVERY_PERIOD_MS)) {
        server.discovery_due = false;
        server.last_discovery_ms = now;
        broadcast_discovery();
    }
}

bool post(const Post& item, TickType_t wait) {
    if (server.posts == nullptr) return false;
    return xQueueSend(server.posts, &item, wait) == pdTRUE;
}

} // namespace

void ControlServer::start(ConfigStore& store, ControlBackend& backend, UdpForwarder& forwarder, const char* key) {
    server.store = &store;
    server.backend = &backend;
    server.forwarder = &forwarder;
    server.totals = &this->totals;

    // mbedtls 4 runs its hashes through PSA, which must be initialised first.
    const psa_status_t crypto = psa_crypto_init();

    if (crypto != PSA_SUCCESS) ESP_LOGE(TAG, "psa_crypto_init failed: %d", (int) crypto);
    if (fv2_crypto::self_test()) ESP_LOGI(TAG, "HMAC self-test PASS");
    else ESP_LOGE(TAG, "HMAC self-test FAIL: handshakes will not verify");

    server.key_bytes = key != nullptr ? strnlen(key, DEVICE_KEY_MAX_BYTES) : 0U;
    if (server.key_bytes != 0U) std::memcpy(server.key, key, server.key_bytes);
    if (server.key_bytes == 0U) ESP_LOGW(TAG, "no device key: every handshake is refused with BAD_PROOF");

    // device_id is the factory base MAC followed by two zero bytes, as in DISCOVERY.
    esp_efuse_mac_get_default(server.device_id);
    server.session_count = store.load_sessions(server.sessions);
    if (server.session_count > MAX_SESSIONS) server.session_count = MAX_SESSIONS;

    server.posts = xQueueCreate(POST_QUEUE_LENGTH, sizeof(Post));
    ESP_ERROR_CHECK(server.posts != nullptr ? ESP_OK : ESP_ERR_NO_MEM);

    server.control = netconn_new(NETCONN_UDP);
    ESP_ERROR_CHECK(server.control != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(netconn_bind(server.control, IP4_ADDR_ANY, CONTROL_PORT) == ERR_OK ? ESP_OK : ESP_FAIL);

    // Short receive timeout: the loop also sends LOG lines, results and
    // DISCOVERY between requests.
    netconn_set_recvtimeout(server.control, RECEIVE_TIMEOUT_MS);
    ESP_LOGI(TAG, "control v2 on UDP port %u, %u stored sessions", (unsigned) CONTROL_PORT, (unsigned) server.session_count);
}

void ControlServer::run() {
    while (true) {
        netbuf* input = nullptr;

        if (netconn_recv(server.control, &input) == ERR_OK) {
            handle_datagram(input);
            netbuf_delete(input);
        }
        service(now_ms());
    }
}

void ControlServer::complete(std::uint32_t token, const CommandResult& result) {
    Post item;

    item.kind = Post::COMPLETE;
    item.token = token;
    item.result = result;

    // The server task may be the caller (a backend that completes inside
    // submit()), so it must not wait forever on its own queue.
    if (!post(item, pdMS_TO_TICKS(100))) ESP_LOGE(TAG, "result of request %08" PRIx32 " lost: queue full", token);
}

void ControlServer::send_event(std::uint8_t event, const std::uint8_t* data, std::size_t data_bytes) {
    if (!is_connected.load()) return;

    Post item;

    item.kind = Post::EVENT;
    item.token = connection_generation.load();
    item.result.reason = event;
    item.result.result_bytes = data_bytes <= MAX_RESULT_BYTES ? data_bytes : MAX_RESULT_BYTES;
    if (item.result.result_bytes != 0U) std::memcpy(item.result.result, data, item.result.result_bytes);
    post(item, 0);
}

std::uint32_t ControlServer::generation() const {
    // Tokens are (generation << 16) | txid.
    return connection_generation.load() & 0xFFFFU;
}

void ControlServer::end_connection(const char* why) {
    // The generation first: a connection that started after this read has a
    // newer one, which neither the clear below nor the END will touch.
    const std::uint32_t stamped = connection_generation.load();

    if (!is_connected.load()) return;

    // Data stops now. The server task ends the connection only when it gets to
    // the post, and a record must not go out under the old key meanwhile.
    server.forwarder->clear_destination_if(stamped);

    Post item;

    item.kind = Post::END;
    item.token = stamped;
    item.why = why != nullptr ? why : "";
    post(item, pdMS_TO_TICKS(100));
}

bool ControlServer::connected() const {
    return is_connected.load();
}

bool ControlServer::encrypted() const {
    return is_encrypted.load();
}

} // namespace c5
