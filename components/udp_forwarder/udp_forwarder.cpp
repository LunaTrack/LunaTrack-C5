#include "udp_forwarder.hpp"

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/api.h>
#include <lwip/netbuf.h>
#include <lwip/pbuf.h>

#include <atomic>
#include <cstddef>
#include <cstring>

namespace c5 {

// The PC endpoint, written by the session's task and read by the receiver task
// for every record.
struct ForwardDestination {
    bool          active = false;
    bool          encrypted = false;
    std::uint32_t generation = 0U; // changes with every set_destination()
    std::uint32_t owner = 0U;      // the caller's connection generation, for clear_destination_if()
    ip_addr_t     address = {};
    std::uint16_t port = 0U;
    std::uint8_t  key[16] = {};
};

namespace {

// While the Wi-Fi driver has no free TX buffer, retry every tick (1 ms) for up
// to 100 ms. The receiver task waits meanwhile, its buffers run out and READY
// drops, so the AG32 holds the next records instead of losing them.
constexpr std::uint32_t MAX_SEND_RETRIES = 100U;

// DATA_RECORD.md: bytes 14 to the end (CRC and payload) are encrypted; flag bit
// 0 at byte 6 marks it; stream at 3, epoch at 4, sequence at 8.
constexpr std::size_t   ENCRYPTED_OFFSET = 14U;
constexpr std::uint8_t  FLAG_ENCRYPTED = 0x01U;
constexpr std::uint32_t LAST_SEQUENCE = 0xFFFFFFFFU;

std::atomic<bool> exhausted { false };

portMUX_TYPE       destination_lock = portMUX_INITIALIZER_UNLOCKED;
ForwardDestination destination;

ForwardDestination read_destination() {
    portENTER_CRITICAL(&destination_lock);
    const ForwardDestination copy = destination;
    portEXIT_CRITICAL(&destination_lock);

    return copy;
}

// Counter block: stream, epoch LE, sequence LE, five zero bytes, block index BE
// from 0. Sets the encrypted flag and encrypts bytes 14 to the end in place.
bool encrypt_record(esp_aes_context& cipher, std::uint8_t* record, std::size_t length) {
    unsigned char counter[16] = {};
    unsigned char keystream[16] = {};
    std::size_t   offset = 0U;

    counter[0] = record[3];
    std::memcpy(counter + 1, record + 4, 2U);
    std::memcpy(counter + 3, record + 8, 4U);
    record[6] |= FLAG_ENCRYPTED;

    return esp_aes_crypt_ctr(&cipher,
                             length - ENCRYPTED_OFFSET,
                             &offset,
                             counter,
                             keystream,
                             record + ENCRYPTED_OFFSET,
                             record + ENCRYPTED_OFFSET)
           == 0;
}

} // namespace

void UdpForwarder::start() {
    this->data = netconn_new(NETCONN_UDP);
    ESP_ERROR_CHECK(this->data != nullptr ? ESP_OK : ESP_ERR_NO_MEM);
}

void UdpForwarder::set_destination(const ip_addr_t& address, std::uint16_t port, const std::uint8_t* data_key, std::uint32_t owner) {
    portENTER_CRITICAL(&destination_lock);
    destination.active = true;
    destination.owner = owner;
    destination.encrypted = data_key != nullptr;
    destination.generation++;
    destination.address = address;
    destination.port = port;
    if (data_key != nullptr) std::memcpy(destination.key, data_key, sizeof(destination.key));
    else std::memset(destination.key, 0, sizeof(destination.key));
    exhausted.store(false);
    portEXIT_CRITICAL(&destination_lock);
}

void UdpForwarder::clear_destination() {
    portENTER_CRITICAL(&destination_lock);
    destination.active = false;
    std::memset(destination.key, 0, sizeof(destination.key));
    portEXIT_CRITICAL(&destination_lock);
}

bool UdpForwarder::clear_destination_if(std::uint32_t owner) {
    // The compare and the clear share one critical section, so a destination
    // that a newer handshake set in between is never cleared.
    portENTER_CRITICAL(&destination_lock);
    const bool matches = destination.active && destination.owner == owner;

    if (matches) {
        destination.active = false;
        std::memset(destination.key, 0, sizeof(destination.key));
    }
    portEXIT_CRITICAL(&destination_lock);

    return matches;
}

bool UdpForwarder::active() const {
    return read_destination().active;
}

bool UdpForwarder::key_exhausted() const {
    return exhausted.load();
}

bool UdpForwarder::encrypt(std::uint8_t* record, std::size_t length, const ForwardDestination& target) {
    if (length <= ENCRYPTED_OFFSET) return false;

    const std::uint32_t sequence = (std::uint32_t) record[8] | ((std::uint32_t) record[9] << 8U)
                                   | ((std::uint32_t) record[10] << 16U) | ((std::uint32_t) record[11] << 24U);

    if (exhausted.load()) return false;
    if (sequence == LAST_SEQUENCE) exhausted.store(true);

    // The key schedule is redone only when the connection changed.
    if (!this->cipher_ready || this->cipher_generation != target.generation) {
        if (!this->cipher_ready) esp_aes_init(&this->cipher);
        esp_aes_setkey(&this->cipher, target.key, 128U);
        this->cipher_ready = true;
        this->cipher_generation = target.generation;
    }

    return encrypt_record(this->cipher, record, length);
}

bool UdpForwarder::self_test() {
    // The record of protocol/v2/golden_vectors.json (header, then bytes counting
    // from 0) encrypted for the connection of control_golden_vectors.json whose
    // data key is data_key_2. A local context keeps the live cipher state alone.
    static constexpr std::uint8_t DATA_KEY_2[16] = { 0x0F, 0xD6, 0xB8, 0xCE, 0x99, 0xE9, 0xCC, 0x7A,
                                                     0xA6, 0x09, 0x4C, 0xFD, 0x6E, 0x90, 0x8D, 0xA8 };
    static constexpr std::uint8_t PLAIN_HEADER[ENCRYPTED_OFFSET + 4U]
        = { 0x32, 0xC5, 0x02, 0x02, 0x34, 0x12, 0x00, 0x00, 0xEF, 0xCD, 0xAB, 0x89, 0x78, 0x05, 0x47, 0xE9, 0xC2, 0x06 };
    static constexpr std::uint8_t EXPECTED_HEADER[sizeof(PLAIN_HEADER)]
        = { 0x32, 0xC5, 0x02, 0x02, 0x34, 0x12, 0x01, 0x00, 0xEF, 0xCD, 0xAB, 0x89, 0x78, 0x05, 0x18, 0x07, 0x23, 0x8D };
    static constexpr std::uint8_t EXPECTED_PAYLOAD[32]
        = { 0xE6, 0x9D, 0x3D, 0x0E, 0xBC, 0xC9, 0x6A, 0xE0, 0x2E, 0xA1, 0x1C, 0x78, 0xE3, 0xD9, 0x03, 0x62,
            0x5A, 0xD1, 0xEC, 0x0B, 0x64, 0x41, 0xDE, 0x0B, 0x52, 0x74, 0x7F, 0xD3, 0x82, 0x36, 0xD5, 0xE6 };
    constexpr std::size_t RECORD_BYTES = sizeof(PLAIN_HEADER) + 1400U;

    std::uint8_t record[RECORD_BYTES];

    std::memcpy(record, PLAIN_HEADER, sizeof(PLAIN_HEADER));
    for (std::size_t index = 0U; index < RECORD_BYTES - sizeof(PLAIN_HEADER); index++)
        record[sizeof(PLAIN_HEADER) + index] = (std::uint8_t) index;

    esp_aes_context context;

    esp_aes_init(&context);
    esp_aes_setkey(&context, DATA_KEY_2, 128U);

    const bool encrypted = encrypt_record(context, record, RECORD_BYTES);

    esp_aes_free(&context);

    return encrypted && std::memcmp(record, EXPECTED_HEADER, sizeof(EXPECTED_HEADER)) == 0
           && std::memcmp(record + sizeof(EXPECTED_HEADER), EXPECTED_PAYLOAD, sizeof(EXPECTED_PAYLOAD)) == 0;
}

bool UdpForwarder::forward(netbuf* record) {
    pbuf* const         packet = record->p;
    std::uint8_t* const payload = static_cast<std::uint8_t*>(packet->payload);
    std::uint32_t       encrypted_for = 0U;
    bool                encrypted = false;

    for (std::uint32_t attempt = 0U;; attempt++) {
        const ForwardDestination target = read_destination();

        if (!target.active) {
            this->totals.dropped++;
            return false;
        }

        // Encrypt once, before the first attempt. A record encrypted for one
        // connection never goes to another: a new destination in between drops it.
        if (target.encrypted && !encrypted) {
            if (!this->encrypt(payload, packet->tot_len, target)) {
                this->totals.dropped++;
                return false;
            }
            encrypted = true;
            encrypted_for = target.generation;
            this->totals.encrypted++;
        } else if (encrypted && encrypted_for != target.generation) {
            this->totals.dropped++;
            return false;
        } else if (!target.encrypted && encrypted) {
            this->totals.dropped++;
            return false;
        }

        const err_t result = netconn_sendto(this->data, record, &target.address, target.port);

        if (result == ERR_OK) {
            this->totals.forwarded++;
            this->totals.forwarded_bytes += packet->tot_len;
            return true;
        }

        // lwIP leaves the headers it wrote in front of the record: remove them
        // so a retry starts from the record again.
        pbuf_remove_header(packet, (std::size_t) (payload - static_cast<std::uint8_t*>(packet->payload)));

        if (result != ERR_MEM || attempt >= MAX_SEND_RETRIES) {
            this->totals.dropped++;
            return false;
        }

        this->totals.retries++;
        vTaskDelay(1);
    }
}

} // namespace c5
