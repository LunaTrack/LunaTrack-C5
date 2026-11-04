#include "device_key.hpp"

#include <esp_random.h>

#include <cstdint>
#include <cstring>

// The EFF large wordlist, one lowercase word per line
// (https://www.eff.org/dice, CC BY 3.0 US). A Windows checkout may give it CR LF
// line ends, and it is embedded as it is on disk.
extern const char wordlist_start[] asm("_binary_eff_large_wordlist_txt_start");
extern const char wordlist_end[] asm("_binary_eff_large_wordlist_txt_end");

namespace c5::device_key {

namespace {

// Uniform in [0, bound): values from the top partial range are rejected, so
// no word is likelier than another.
std::uint32_t uniform(std::uint32_t bound) {
    const std::uint32_t limit = UINT32_MAX - UINT32_MAX % bound;
    std::uint32_t       value = 0U;

    do {
        value = esp_random();
    } while (value >= limit);
    return value % bound;
}

// The index-th word and its length. A linear scan of 62 KB, eight times per
// key, is cheaper than an index in RAM for something that runs once.
const char* word_at(std::size_t index, std::size_t& length) {
    const char* cursor = wordlist_start;

    for (std::size_t line = 0U; line < index && cursor < wordlist_end; line++) {
        const void* newline = std::memchr(cursor, '\n', (std::size_t) (wordlist_end - cursor));

        cursor = newline != nullptr ? static_cast<const char*>(newline) + 1 : wordlist_end;
    }

    const void* newline = std::memchr(cursor, '\n', (std::size_t) (wordlist_end - cursor));

    length = (std::size_t) ((newline != nullptr ? static_cast<const char*>(newline) : wordlist_end) - cursor);
    if (length > 0U && cursor[length - 1U] == '\r') length--;
    return cursor;
}

} // namespace

void generate(char (&key)[MAX_BYTES + 1U]) {
    while (true) {
        std::size_t used = 0U;
        bool        fits = true;

        for (std::size_t word = 0U; word < WORDS && fits; word++) {
            std::size_t       length = 0U;
            const char* const text = word_at(uniform(WORDLIST_SIZE), length);

            if (used + length > MAX_BYTES) {
                fits = false;
                break;
            }

            std::memcpy(key + used, text, length);
            if (length > 0U && key[used] >= 'a' && key[used] <= 'z') key[used] = (char) (key[used] - 'a' + 'A');
            used += length;
        }

        key[fits ? used : 0U] = '\0';
        if (fits && used >= MIN_BYTES) return;
    }
}

bool valid(const char* key) {
    if (key == nullptr) return false;

    const std::size_t length = strnlen(key, MAX_BYTES + 1U);

    if (length < MIN_BYTES || length > MAX_BYTES) return false;
    for (std::size_t index = 0U; index < length; index++) {
        if (key[index] < 0x20 || key[index] > 0x7E) return false;
    }
    return true;
}

} // namespace c5::device_key
