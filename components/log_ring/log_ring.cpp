#include "log_ring.hpp"

#include <esp_attr.h>
#include <esp_cache.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace c5::log_ring {

namespace {

constexpr char          TAG[] = "log_ring";
constexpr std::uint32_t MAGIC = 0x474C3543U; // "C5LG"
constexpr std::uint16_t VERSION = 3U;
constexpr std::uint16_t STATE_CURRENT = 1U;
constexpr std::uint16_t STATE_PREVIOUS = 2U;

// 64 KB hold a boot up to RUN with room to spare; 1 MB is minutes of a busy
// debug log. Two slots of both take about 2.2 MB of the 8 MB PSRAM.
constexpr std::size_t PINNED_BYTES = 64U * 1024U;
constexpr std::size_t RING_BYTES = 1024U * 1024U;

constexpr char        CUT_MARK[] = "...";
constexpr std::size_t CUT_MARK_BYTES = sizeof(CUT_MARK) - 1U;

// Room for the "L (uptime) tag: " prefix of log V1 before the text.
constexpr std::size_t FORMAT_BYTES = TEXT_MAX_BYTES + 64U;

// How long a logging task waits for the format buffer before its line counts
// as dropped.
constexpr TickType_t FORMAT_WAIT = pdMS_TO_TICKS(50);

// Stream offsets below pinned_end are in the pinned area; from pinned_end on
// they are in the ring at (offset - pinned_end) mod RING_BYTES. While the
// pinned area is open, pinned_end and ring_oldest follow end.
struct Header {
    std::uint32_t magic;
    std::uint16_t version;
    std::uint16_t state;
    std::uint32_t serial;
    std::uint32_t pinned_open;
    std::uint32_t pinned_end;
    std::uint32_t pinned_count; // records in the pinned area
    std::uint32_t ring_oldest;
    std::uint32_t ring_oldest_index;
    std::uint32_t end;
    std::uint32_t end_index;
    std::uint32_t boot_number; // from the diag partition, 0 until it is known
};

struct SlotMemory {
    Header       header;
    std::uint8_t pinned[PINNED_BYTES];
    std::uint8_t ring[RING_BYTES];
};

// Neither cleared at start-up nor touched by the PSRAM memory test. The PSRAM
// driver does write a test word at PSRAM address 0 at every start-up, and the
// noinit section starts there, so the slots begin one cache line later.
struct NoinitArea {
    std::uint8_t driver_test_word[64];
    SlotMemory   slots[2];
};

EXT_RAM_NOINIT_ATTR NoinitArea noinit;
SlotMemory (&slots)[2] = noinit.slots;

portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
SlotMemory*  current = nullptr;
SlotMemory*  previous = nullptr;

SemaphoreHandle_t          format_lock = nullptr;
char                       formatted[FORMAT_BYTES];
std::size_t                pending_bytes = 0U; // start of a line still waiting for its end
TaskHandle_t               pending_task = nullptr;
std::atomic<std::uint32_t> hook_drops { 0U };
vprintf_like_t             console = nullptr;

std::uint16_t read_le16(const std::uint8_t* bytes) {
    return (std::uint16_t) (bytes[0] | (bytes[1] << 8));
}

std::uint32_t read_le32(const std::uint8_t* bytes) {
    return (std::uint32_t) bytes[0] | ((std::uint32_t) bytes[1] << 8) | ((std::uint32_t) bytes[2] << 16)
           | ((std::uint32_t) bytes[3] << 24);
}

void write_le16(std::uint8_t* bytes, std::uint16_t value) {
    bytes[0] = (std::uint8_t) value;
    bytes[1] = (std::uint8_t) (value >> 8);
}

void write_le32(std::uint8_t* bytes, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; index++) bytes[index] = (std::uint8_t) (value >> (8U * index));
}

// Whether a slot found in PSRAM at boot is one this firmware wrote. After a
// power cycle PSRAM holds noise, which fails here.
// Returns why not, or nullptr for a slot that passes.
const char* rejection(const Header& header) {
    if (header.magic != MAGIC) return "no magic";
    if (header.version != VERSION) return "other version";
    if (header.state != STATE_CURRENT && header.state != STATE_PREVIOUS) return "bad state";
    if (header.pinned_end > PINNED_BYTES || header.pinned_count > header.end_index) return "bad pinned area";
    if (header.ring_oldest < header.pinned_end || header.ring_oldest > header.end) return "bad ring start";
    if (header.end - header.ring_oldest > RING_BYTES) return "ring overfull";
    if (header.ring_oldest_index < header.pinned_count || header.ring_oldest_index > header.end_index) return "bad record index";
    if (header.pinned_open != 0U && header.end != header.pinned_end) return "open pinned area overrun";
    return nullptr;
}

// A record never crosses from the pinned area into the ring, so a copy stays
// in one of them; in the ring it may wrap.
void copy_out(const SlotMemory& slot, std::uint32_t offset, std::uint8_t* out, std::size_t bytes) {
    const Header& header = slot.header;

    if (offset < header.pinned_end) {
        std::memcpy(out, slot.pinned + offset, bytes);
        return;
    }

    const std::size_t position = (offset - header.pinned_end) % RING_BYTES;
    const std::size_t first = bytes < RING_BYTES - position ? bytes : RING_BYTES - position;

    std::memcpy(out, slot.ring + position, first);
    std::memcpy(out + first, slot.ring, bytes - first);
}

void copy_in(SlotMemory& slot, std::uint32_t offset, const void* data, std::size_t bytes) {
    const Header& header = slot.header;

    if (header.pinned_open != 0U) {
        std::memcpy(slot.pinned + offset, data, bytes);
        return;
    }

    const std::size_t position = (offset - header.pinned_end) % RING_BYTES;
    const std::size_t first = bytes < RING_BYTES - position ? bytes : RING_BYTES - position;

    std::memcpy(slot.ring + position, data, first);
    std::memcpy(slot.ring, (const std::uint8_t*) data + first, bytes - first);
}

// Makes room for a record of bytes in the current slot and returns its offset.
// Caller holds the lock.
std::uint32_t reserve(std::size_t bytes) {
    Header& header = current->header;

    if (header.pinned_open != 0U) {
        if (header.end + bytes <= PINNED_BYTES) return header.end;
        header.pinned_open = 0U;
    }

    // Drop whole records, so the oldest byte kept always starts one.
    while (header.end + bytes - header.ring_oldest > RING_BYTES) {
        std::uint8_t length_bytes[2];

        copy_out(*current, header.ring_oldest, length_bytes, sizeof(length_bytes));

        const std::uint16_t length = read_le16(length_bytes);

        // Cannot happen unless PSRAM was corrupted: give up the whole ring.
        if (length < RECORD_HEADER_BYTES || header.ring_oldest + length > header.end) {
            header.ring_oldest = header.end;
            header.ring_oldest_index = header.end_index;
            break;
        }
        header.ring_oldest += length;
        header.ring_oldest_index++;
    }
    return header.end;
}

// PSRAM a write touched: up to two pieces of a record (the ring wraps) and
// the header. The C5 caches PSRAM and does not write the cache back on a
// reset, so each append is written back at once and a reset of any kind,
// panic included, finds the slot as it was.
struct Written {
    const void* address[3] = {};
    std::size_t bytes[3] = {};
};

// Where a record of bytes at offset lies; caller holds the lock.
Written written_by(std::uint32_t offset, std::size_t bytes) {
    const Header& header = current->header;
    Written       written;

    if (header.pinned_open != 0U || offset < header.pinned_end) {
        written.address[0] = current->pinned + offset;
        written.bytes[0] = bytes;
    } else {
        const std::size_t position = (offset - header.pinned_end) % RING_BYTES;
        const std::size_t first = bytes < RING_BYTES - position ? bytes : RING_BYTES - position;

        written.address[0] = current->ring + position;
        written.bytes[0] = first;
        written.address[1] = current->ring;
        written.bytes[1] = bytes - first;
    }
    written.address[2] = &current->header;
    written.bytes[2] = sizeof(Header);
    return written;
}

// Outside the lock: msync may wait for the cache. A failure is reported once,
// straight to the console: a log line from here would come back through the hook.
void write_back(const Written& written) {
    static std::atomic<bool> reported { false };

    for (std::size_t piece = 0U; piece < 3U; piece++) {
        if (written.bytes[piece] == 0U) continue;

        const esp_err_t error = esp_cache_msync(const_cast<void*>(written.address[piece]),
                                                written.bytes[piece],
                                                ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);

        if (error != ESP_OK && !reported.exchange(true))
            esp_rom_printf("log_ring: PSRAM write-back failed (%s) at %p\n", esp_err_to_name(error), written.address[piece]);
    }
}

// Publishes a record written at offset. Caller holds the lock.
void commit(std::uint32_t offset, std::size_t bytes) {
    Header& header = current->header;

    header.end = offset + (std::uint32_t) bytes;
    header.end_index++;
    if (header.pinned_open != 0U) {
        header.pinned_end = header.end;
        header.pinned_count = header.end_index;
        header.ring_oldest = header.end;
        header.ring_oldest_index = header.end_index;
    }
}

// The longest prefix of text, at most limit bytes, that does not end inside a
// UTF-8 character. Reads only text[0, length): a text vsnprintf cut may itself
// end inside one.
std::size_t utf8_prefix(const char* text, std::size_t length, std::size_t limit) {
    const std::size_t keep = limit < length ? limit : length;
    std::size_t       start = keep;

    // Back up to the first byte of the last character kept.
    while (start > 0U && ((std::uint8_t) text[start - 1U] & 0xC0U) == 0x80U) start--;
    if (start == 0U) return 0U;

    const std::uint8_t lead = (std::uint8_t) text[start - 1U];
    const std::size_t  need = lead < 0x80U              ? 1U
                              : (lead & 0xE0U) == 0xC0U ? 2U
                              : (lead & 0xF0U) == 0xE0U ? 3U
                              : (lead & 0xF8U) == 0xF0U ? 4U
                                                        : 1U;

    return keep - (start - 1U) >= need ? keep : start - 1U;
}

// Stores a LINE record. already_cut says the text was cut before it got here
// (vsnprintf ran out of room), so it gets the mark whatever its length.
void store_line(Source        source,
                std::uint8_t  level,
                std::uint16_t dropped,
                std::uint32_t uptime_ms,
                const char*   text,
                std::size_t   length,
                bool          already_cut) {
    if (current == nullptr) return;

    // A cut line keeps what fits and ends with the mark.
    const bool        cut = already_cut || length > TEXT_MAX_BYTES;
    const std::size_t room = TEXT_MAX_BYTES - CUT_MARK_BYTES;
    const std::size_t keep = cut ? utf8_prefix(text, length, room) : length;
    const std::size_t text_bytes = keep + (cut ? CUT_MARK_BYTES : 0U);
    const std::size_t bytes = LINE_HEADER_BYTES + text_bytes;

    std::uint8_t head[LINE_HEADER_BYTES];

    // length, kind, zero, uptime, source, level, dropped.
    write_le16(head, (std::uint16_t) bytes);
    head[2] = KIND_LINE;
    head[3] = 0U;
    write_le32(head + 4, uptime_ms);
    head[8] = (std::uint8_t) source;
    head[9] = level > 3U ? 3U : level;
    write_le16(head + 10, dropped);

    portENTER_CRITICAL(&lock);
    const std::uint32_t offset = reserve(bytes);

    copy_in(*current, offset, head, sizeof(head));
    copy_in(*current, offset + LINE_HEADER_BYTES, text, keep);
    if (cut) copy_in(*current, offset + LINE_HEADER_BYTES + (std::uint32_t) keep, CUT_MARK, CUT_MARK_BYTES);
    commit(offset, bytes);

    const Written written = written_by(offset, bytes);
    portEXIT_CRITICAL(&lock);

    write_back(written);
}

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

// Stores one esp_log line. Log V1 formats a line as "L (uptime) tag: message\n"
// in one call; the level letter and the text after the uptime are kept, the
// uptime is replaced by the ring's own millisecond clock. Anything else is kept
// whole as an info line. cut says vsnprintf already had to cut the line.
void capture(const char* line, std::size_t length, bool cut) {
    while (length > 0U && (line[length - 1U] == '\n' || line[length - 1U] == '\r')) length--;
    if (length == 0U) return;

    std::uint8_t level = 2U;
    const char*  text = line;

    if (length > 4U && line[1] == ' ' && line[2] == '(') {
        const char* const close = static_cast<const char*>(std::memchr(line, ')', length));

        if (close != nullptr && (std::size_t) (close - line) + 2U <= length) {
            level = level_of(line[0]);
            text = close + 2;
        }
    }

    const std::uint32_t drops = hook_drops.exchange(0U);

    store_line(SOURCE_C5,
               level,
               drops > 0xFFFFU ? 0xFFFFU : (std::uint16_t) drops,
               (std::uint32_t) (esp_timer_get_time() / 1000),
               text,
               length - (std::size_t) (text - line),
               cut);
}

int ring_vprintf(const char* format, va_list arguments) {
    // The buffer is too big for the stacks of the Wi-Fi and timer tasks, so it
    // is shared. Where waiting is not allowed, the line only reaches the console.
    const bool may_wait = !xPortInIsrContext() && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;

    if (may_wait && xSemaphoreTake(format_lock, FORMAT_WAIT) == pdTRUE) {
        // Some callers print one line in several calls; the Wi-Fi driver sends
        // its "W (812) wifi:" prefix first and the message next. A call without
        // a line end waits in the buffer for the rest from the same task; a call
        // from another task first stores it as a line of its own.
        const TaskHandle_t self = xTaskGetCurrentTaskHandle();

        if (pending_bytes != 0U && pending_task != self) {
            capture(formatted, pending_bytes, false);
            pending_bytes = 0U;
        }

        va_list copy;

        va_copy(copy, arguments);
        const int length = std::vsnprintf(formatted + pending_bytes, sizeof(formatted) - pending_bytes, format, copy);
        va_end(copy);

        if (length > 0) {
            const bool        cut = (std::size_t) length >= sizeof(formatted) - pending_bytes;
            const std::size_t total = cut ? sizeof(formatted) - 1U : pending_bytes + (std::size_t) length;

            if (cut || formatted[total - 1U] == '\n') {
                capture(formatted, total, cut);
                pending_bytes = 0U;
            } else {
                pending_bytes = total;
                pending_task = self;
            }
        }
        xSemaphoreGive(format_lock);
    } else {
        hook_drops.fetch_add(1U);
    }

    return console(format, arguments);
}

void init_current(std::uint32_t serial) {
    Header& header = current->header;

    std::memset(&header, 0, sizeof(header));
    header.magic = MAGIC;
    header.version = VERSION;
    header.state = STATE_CURRENT;
    header.serial = serial;
    header.pinned_open = 1U;
}

} // namespace

void install() {
    static bool installed = false;

    if (installed) return;
    installed = true;

    // The slot the last boot wrote becomes the previous boot; the other one is
    // reused. With neither intact the last boot ended in a power cycle.
    // The headers as found, for the report below: this boot changes them.
    const Header found_headers[2] = { slots[0].header, slots[1].header };
    const char*  rejected[2] = { rejection(found_headers[0]), rejection(found_headers[1]) };
    int          found = -1;

    for (int index = 0; index < 2; index++) {
        const Header& header = found_headers[index];

        if (rejected[index] == nullptr && header.state == STATE_CURRENT
            && (found < 0 || header.serial > found_headers[found].serial))
            found = index;
    }

    if (found >= 0) {
        slots[found].header.state = STATE_PREVIOUS;
        previous = &slots[found];
        current = &slots[found ^ 1];
        init_current(previous->header.serial + 1U);
    } else {
        previous = nullptr;
        current = &slots[0];
        slots[1].header.magic = 0U;
        init_current(1U);
    }

    // Both headers changed: one is now the previous boot, the other starts over.
    esp_cache_msync(slots, sizeof(Header), ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    esp_cache_msync(&slots[1].header, sizeof(Header), ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);

    format_lock = xSemaphoreCreateMutex();
    // A line logged while the hook goes in must find a console already.
    console = vprintf;
    console = esp_log_set_vprintf(ring_vprintf);

    // What PSRAM held, so a missing previous boot log can be told apart from
    // a power cycle, which leaves noise in both headers.
    if (previous != nullptr) {
        ESP_LOGI(TAG,
                 "boot log in slot %d; previous boot #%u kept in slot %d, %u bytes",
                 found ^ 1,
                 (unsigned) previous->header.boot_number,
                 found,
                 (unsigned) previous->header.end);
    } else {
        ESP_LOGI(TAG, "boot log in slot 0; no previous boot log");
    }
    for (int index = 0; index < 2; index++) {
        const Header& header = found_headers[index];

        ESP_LOGI(TAG,
                 "slot %d as found: %s; magic 0x%08x version %u state %u serial %u boot %u end %u pinned %u%s",
                 index,
                 rejected[index] != nullptr ? rejected[index] : "intact",
                 (unsigned) header.magic,
                 (unsigned) header.version,
                 (unsigned) header.state,
                 (unsigned) header.serial,
                 (unsigned) header.boot_number,
                 (unsigned) header.end,
                 (unsigned) header.pinned_end,
                 header.pinned_open != 0U ? " open" : "");
    }
}

void end_boot_phase(std::uint32_t delay_ms) {
    static std::atomic<bool> scheduled { false };

    if (current == nullptr || scheduled.exchange(true)) return;

    const esp_timer_create_args_t arguments {
        .callback =
            [](void*) {
                portENTER_CRITICAL(&lock);
                current->header.pinned_open = 0U;
                portEXIT_CRITICAL(&lock);
            },
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "boot_log",
        .skip_unhandled_events = true,
    };
    esp_timer_handle_t timer = nullptr;

    // The timer lives on; one handle for the whole boot is not worth deleting.
    if (esp_timer_create(&arguments, &timer) != ESP_OK
        || esp_timer_start_once(timer, (std::uint64_t) (delay_ms == 0U ? 1U : delay_ms) * 1000U) != ESP_OK) {
        portENTER_CRITICAL(&lock);
        current->header.pinned_open = 0U;
        portEXIT_CRITICAL(&lock);
    }
}

void push(Source        source,
          std::uint8_t  level,
          std::uint16_t dropped,
          std::uint32_t uptime_ms,
          const char*   text,
          std::size_t   length) {
    store_line(source, level, dropped, uptime_ms, text, length, false);
}

void append(const std::uint8_t* record, std::size_t bytes) {
    if (current == nullptr || bytes < RECORD_HEADER_BYTES || bytes > RECORD_MAX_BYTES) return;

    portENTER_CRITICAL(&lock);
    const std::uint32_t offset = reserve(bytes);

    copy_in(*current, offset, record, bytes);
    commit(offset, bytes);

    const Written written = written_by(offset, bytes);
    portEXIT_CRITICAL(&lock);

    write_back(written);
}

Cursor head() {
    if (current == nullptr) return Cursor {};

    portENTER_CRITICAL(&lock);
    const Cursor cursor { current->header.end, current->header.end_index };
    portEXIT_CRITICAL(&lock);

    return cursor;
}

bool read(Cursor& cursor, Line& line, std::uint32_t& skipped) {
    skipped = 0U;
    if (current == nullptr) return false;

    portENTER_CRITICAL(&lock);
    const Header& header = current->header;

    for (;;) {
        if (cursor.offset >= header.pinned_end && cursor.offset < header.ring_oldest) {
            skipped += header.ring_oldest_index - cursor.index;
            cursor = Cursor { header.ring_oldest, header.ring_oldest_index };
        }
        if (cursor.offset >= header.end) break;

        std::uint8_t head[LINE_HEADER_BYTES];

        copy_out(*current, cursor.offset, head, RECORD_HEADER_BYTES);

        const std::uint16_t length = read_le16(head);
        const Cursor        at = cursor;

        // Cannot happen unless PSRAM was corrupted: stop at the end.
        if (length < RECORD_HEADER_BYTES || length > RECORD_MAX_BYTES || at.offset + length > header.end) {
            cursor = Cursor { header.end, header.end_index };
            break;
        }
        cursor.offset += length;
        cursor.index++;
        if (head[2] != KIND_LINE || length < LINE_HEADER_BYTES) continue;

        copy_out(*current, at.offset, head, LINE_HEADER_BYTES);
        line.at = at;
        line.uptime_ms = read_le32(head + 4);
        line.source = head[8];
        line.level = head[9];
        line.dropped = read_le16(head + 10);
        line.length = (std::uint16_t) (length - LINE_HEADER_BYTES);
        copy_out(*current, at.offset + LINE_HEADER_BYTES, (std::uint8_t*) line.text, line.length);
        portEXIT_CRITICAL(&lock);
        return true;
    }

    portEXIT_CRITICAL(&lock);
    return false;
}

std::size_t read_stream(Slot slot, std::uint32_t& offset, std::uint8_t* out, std::size_t capacity) {
    SlotMemory* const memory = slot == SLOT_CURRENT ? current : previous;

    if (memory == nullptr || capacity == 0U) return 0U;

    portENTER_CRITICAL(&lock);
    const Header& header = memory->header;
    std::size_t   bytes = 0U;

    if (offset >= header.pinned_end && offset < header.ring_oldest) offset = header.ring_oldest;
    if (offset < header.end) {
        // One region per call: the pinned area up to its end, or the ring.
        const std::uint32_t limit = offset < header.pinned_end ? header.pinned_end : header.end;

        bytes = limit - offset < capacity ? limit - offset : capacity;
        copy_out(*memory, offset, out, bytes);
    }
    portEXIT_CRITICAL(&lock);

    return bytes;
}

std::size_t read_records(Slot slot, std::uint32_t& offset, std::uint8_t* out, std::size_t capacity) {
    SlotMemory* const memory = slot == SLOT_CURRENT ? current : previous;

    if (memory == nullptr) return 0U;

    portENTER_CRITICAL(&lock);
    const Header& header = memory->header;

    if (offset >= header.pinned_end && offset < header.ring_oldest) offset = header.ring_oldest;

    // Whole records only, and one region per call, as in read_stream().
    const std::uint32_t limit = offset < header.pinned_end ? header.pinned_end : header.end;
    std::uint32_t       at = offset;

    while (at < limit) {
        std::uint8_t length_bytes[2];

        copy_out(*memory, at, length_bytes, sizeof(length_bytes));

        const std::uint16_t length = read_le16(length_bytes);

        if (length < RECORD_HEADER_BYTES || at + length > limit || at + length - offset > capacity) break;
        at += length;
    }

    const std::size_t bytes = at - offset;

    if (bytes != 0U) copy_out(*memory, offset, out, bytes);
    portEXIT_CRITICAL(&lock);

    return bytes;
}

void set_boot_number(std::uint32_t boot_number) {
    if (current == nullptr) return;

    portENTER_CRITICAL(&lock);
    current->header.boot_number = boot_number;
    portEXIT_CRITICAL(&lock);
}

void forget_previous() {
    portENTER_CRITICAL(&lock);
    if (previous != nullptr) previous->header.magic = 0U;
    previous = nullptr;
    portEXIT_CRITICAL(&lock);
}

Extent extent(Slot slot) {
    const SlotMemory* const memory = slot == SLOT_CURRENT ? current : previous;
    Extent                  result;

    if (memory == nullptr) return result;

    portENTER_CRITICAL(&lock);
    const Header& header = memory->header;

    result.valid = true;
    result.serial = header.serial;
    result.boot_number = header.boot_number;
    result.pinned_end = header.pinned_end;
    result.ring_oldest = header.ring_oldest;
    result.end = header.end;
    portEXIT_CRITICAL(&lock);

    return result;
}

} // namespace c5::log_ring
