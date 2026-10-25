#include "log_ring.hpp"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace c5::log_ring {

namespace {

// 48 lines of up to 200 bytes, about 10 KB: a few seconds of a busy log.
constexpr std::size_t LINE_COUNT = 48U;

portMUX_TYPE   lock = portMUX_INITIALIZER_UNLOCKED;
Line           lines[LINE_COUNT];
std::uint32_t  next_sequence = 0U;
vprintf_like_t console = nullptr;

std::uint8_t level_of(char letter) {
    switch (letter) {
    case 'E':
        return 0U;
    case 'W':
        return 1U;
    case 'I':
        return 2U;
    default:
        return 3U;
    }
}

// Copies one esp_log line into the ring. Log V1 formats a line as
// "L (uptime) tag: message\n" in one call; the level letter and the text after
// the uptime are kept, the uptime is replaced by the ring's own millisecond
// clock. Anything else is kept whole as an info line.
void capture(const char* formatted, std::size_t length) {
    while (length > 0U && (formatted[length - 1U] == '\n' || formatted[length - 1U] == '\r')) length--;
    if (length == 0U) return;

    std::uint8_t level = 2U;
    const char*  text = formatted;

    if (length > 4U && formatted[1] == ' ' && formatted[2] == '(') {
        const char* const close = static_cast<const char*>(std::memchr(formatted, ')', length));

        if (close != nullptr && (std::size_t) (close - formatted) + 2U <= length) {
            level = level_of(formatted[0]);
            text = close + 2;
        }
    }

    push(SOURCE_C5, level, 0U, (std::uint32_t) (esp_timer_get_time() / 1000), text, length - (std::size_t) (text - formatted));
}

int ring_vprintf(const char* format, va_list arguments) {
    char    formatted[TEXT_MAX_BYTES + 48U];
    va_list copy;

    va_copy(copy, arguments);
    const int length = std::vsnprintf(formatted, sizeof(formatted), format, copy);
    va_end(copy);

    const int written = console(format, arguments);

    if (length > 0) capture(formatted, (std::size_t) length < sizeof(formatted) ? (std::size_t) length : sizeof(formatted) - 1U);
    return written;
}

} // namespace

void install() {
    if (console != nullptr) return;
    console = esp_log_set_vprintf(ring_vprintf);
}

void push(Source source, std::uint8_t level, std::uint16_t dropped, std::uint32_t uptime_ms, const char* text, std::size_t length) {
    if (length > TEXT_MAX_BYTES) length = TEXT_MAX_BYTES;

    portENTER_CRITICAL(&lock);
    Line& line = lines[next_sequence % LINE_COUNT];

    line.sequence = next_sequence++;
    line.uptime_ms = uptime_ms;
    line.dropped = dropped;
    line.source = source;
    line.level = level > 3U ? 3U : level;
    line.length = (std::uint8_t) length;
    std::memcpy(line.text, text, length);
    portEXIT_CRITICAL(&lock);
}

std::uint32_t head() {
    portENTER_CRITICAL(&lock);
    const std::uint32_t sequence = next_sequence;
    portEXIT_CRITICAL(&lock);

    return sequence;
}

bool read(std::uint32_t& cursor, Line& line, std::uint32_t& skipped) {
    portENTER_CRITICAL(&lock);
    if (cursor == next_sequence) {
        portEXIT_CRITICAL(&lock);
        return false;
    }

    // Lines older than the ring holds are gone.
    const std::uint32_t oldest = next_sequence > LINE_COUNT ? next_sequence - LINE_COUNT : 0U;

    skipped = cursor < oldest ? oldest - cursor : 0U;
    if (cursor < oldest) cursor = oldest;
    line = lines[cursor % LINE_COUNT];
    cursor++;
    portEXIT_CRITICAL(&lock);

    return true;
}

} // namespace c5::log_ring
