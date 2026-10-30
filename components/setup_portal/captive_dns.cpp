#include "captive_dns.hpp"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace c5 {

namespace {

constexpr char TAG[] = "setup";

constexpr std::uint16_t DNS_PORT = 53U;
constexpr std::size_t   MAX_PACKET_BYTES = 512U;
constexpr std::size_t   HEADER_BYTES = 12U;
constexpr std::size_t   ANSWER_BYTES = 16U;
constexpr std::uint32_t TTL_S = 60U;

constexpr std::uint16_t TYPE_A = 1U;
constexpr std::uint16_t CLASS_IN = 1U;

constexpr std::uint16_t FLAG_RESPONSE = 0x8000U;
constexpr std::uint16_t FLAG_OPCODE = 0x7800U;
constexpr std::uint16_t FLAG_RD = 0x0100U;
constexpr std::uint16_t FLAG_RA = 0x0080U;

constexpr std::uint8_t PORTAL_ADDRESS[4] = { 192U, 168U, 4U, 1U };

// The first queries of a boot are logged at debug level, to see whether a
// phone's connectivity probe asks this server at all (a phone with private
// DNS does not); after that the log would only repeat itself.
constexpr unsigned LOGGED_QUERIES = 48U;

unsigned logged_queries = 0U;

// Static: the task stack is only 3 KB and there is one task.
std::uint8_t request[MAX_PACKET_BYTES];
std::uint8_t reply[MAX_PACKET_BYTES + ANSWER_BYTES];

std::uint16_t get16(const std::uint8_t* bytes) {
    return (std::uint16_t) (((unsigned) bytes[0] << 8) | bytes[1]);
}

void put16(std::uint8_t* bytes, std::uint16_t value) {
    bytes[0] = (std::uint8_t) (value >> 8);
    bytes[1] = (std::uint8_t) value;
}

void log_query(std::size_t name_end, std::uint16_t type) {
    if (logged_queries >= LOGGED_QUERIES) return;

    logged_queries++;

    char        name[128];
    std::size_t length = 0U;

    for (std::size_t position = HEADER_BYTES; position < name_end && request[position] != 0U;) {
        const std::uint8_t label = request[position++];

        for (std::uint8_t i = 0U; i < label && length + 2U < sizeof name; i++) {
            const char c = (char) request[position + i];

            name[length++] = (c > ' ' && c < 0x7F) ? c : '?';
        }

        position += label;

        if (length + 1U < sizeof name) name[length++] = '.';
    }

    name[length] = '\0';
    ESP_LOGD(TAG, "DNS query %s type %u", name, (unsigned) type);
}

// Builds the reply to the first question of a standard query. Returns its
// length, or 0 for anything that is not such a query. Compression pointers do
// not occur in a question's name, so one is treated as malformed.
std::size_t build_reply(std::size_t length) {
    if (length < HEADER_BYTES) return 0U;

    const std::uint16_t flags = get16(request + 2);

    if ((flags & FLAG_RESPONSE) != 0U || (flags & FLAG_OPCODE) != 0U) return 0U;
    if (get16(request + 4) < 1U) return 0U;

    std::size_t position = HEADER_BYTES;

    for (;;) {
        if (position >= length) return 0U;

        const std::uint8_t label = request[position];

        if (label == 0U) {
            position++;
            break;
        }

        if ((label & 0xC0U) != 0U) return 0U;

        position += 1U + label;
    }

    if (position + 4U > length) return 0U;

    const std::uint16_t type = get16(request + position);
    const std::uint16_t klass = get16(request + position + 2);

    log_query(position, type);
    position += 4U;

    // Only the first question is answered and echoed.
    std::memcpy(reply, request, position);
    put16(reply + 2, (std::uint16_t) (FLAG_RESPONSE | (flags & FLAG_RD) | FLAG_RA));
    put16(reply + 4, 1U);
    put16(reply + 6, 0U);
    put16(reply + 8, 0U);
    put16(reply + 10, 0U);

    if (type == TYPE_A && klass == CLASS_IN) {
        std::uint8_t* answer = reply + position;

        put16(answer, 0xC00CU);
        put16(answer + 2, TYPE_A);
        put16(answer + 4, CLASS_IN);
        put16(answer + 6, (std::uint16_t) (TTL_S >> 16));
        put16(answer + 8, (std::uint16_t) TTL_S);
        put16(answer + 10, 4U);
        std::memcpy(answer + 12, PORTAL_ADDRESS, sizeof PORTAL_ADDRESS);

        put16(reply + 6, 1U);
        position += ANSWER_BYTES;
    }

    return position;
}

void dns_task(void* argument) {
    const int fd = (int) (std::intptr_t) argument;

    for (;;) {
        sockaddr_in from = {};
        socklen_t   from_length = sizeof from;

        const int received = recvfrom(fd, request, sizeof request, 0, (sockaddr*) &from, &from_length);

        if (received < 0) {
            // A transient error must not spin the task.
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        const std::size_t reply_length = build_reply((std::size_t) received);

        if (reply_length == 0U) continue;

        sendto(fd, reply, reply_length, 0, (const sockaddr*) &from, from_length);
    }
}

} // namespace

bool captive_dns_start() {
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);

    if (fd < 0) {
        ESP_LOGE(TAG, "DNS socket failed: errno %d", errno);
        return false;
    }

    sockaddr_in address = {};

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(DNS_PORT);

    if (bind(fd, (const sockaddr*) &address, sizeof address) != 0) {
        ESP_LOGE(TAG, "DNS bind failed: errno %d", errno);
        close(fd);
        return false;
    }

    if (xTaskCreate(dns_task, "setup_dns", 3072, (void*) (std::intptr_t) fd, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "DNS task failed");
        close(fd);
        return false;
    }

    return true;
}

} // namespace c5
