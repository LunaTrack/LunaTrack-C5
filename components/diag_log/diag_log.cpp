#include "diag_log.hpp"

#include <esp_attr.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_partition.h>
#include <esp_private/panic_internal.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <riscv/rvruntime-frames.h>

#include <atomic>
#include <cstring>

#include "log_ring.hpp"

namespace c5::diag_log {

namespace {

constexpr char TAG[] = "diag";
constexpr char PARTITION[] = "diag";
constexpr char NAMESPACE[] = "diag";
constexpr char LOGS_PARTITION[] = "logs";

constexpr auto LOGS_SUBTYPE = (esp_partition_subtype_t) 0x40;

constexpr char KEY_BOOT[] = "boot";
constexpr char KEY_FAULT_COUNT[] = "faults";
constexpr char KEY_HISTORY[] = "history";
constexpr char KEY_ARMED[] = "armed";
constexpr char KEY_ERASED[] = "erased";
constexpr char KEY_RECORDED_BOOT[] = "rec_boot";
constexpr char KEY_FULL[] = "rec_full";

// Delivered marks of the areas the C5 pushes: faults, recording, previous boot.
constexpr std::size_t DELIVERED_AREAS = 3U;
constexpr char        KEY_DELIVERED[DELIVERED_AREAS][5] = { "dlv0", "dlv1", "dlv2" };

constexpr std::size_t IDENTITY_MAX_BYTES = 32U;

// FAULT record: header, boot, uptime, code, reset reason, zero u16, pc, cause,
// value, identity string.
constexpr std::size_t FAULT_FIXED_BYTES = 29U;
constexpr std::size_t FAULT_MAX_BYTES = FAULT_FIXED_BYTES + IDENTITY_MAX_BYTES;
constexpr std::size_t FAULT_HISTORY = 32U;
constexpr std::size_t HISTORY_MAX_BYTES = FAULT_HISTORY * FAULT_MAX_BYTES;

// BOOT record: header, boot, reset reason, flags, zero u16, two identity
// strings, device id.
constexpr std::size_t BOOT_MAX_BYTES = 12U + 2U * (1U + IDENTITY_MAX_BYTES) + 8U;

// GAP record: header, lines, bytes.
constexpr std::size_t GAP_BYTES = 12U;

// Recording chunks (docs/DIAGNOSTIC_LOGS.md): data bytes u16, CRC-16 of the
// data, the data, padding to 4. A chunk never crosses a sector; a zero length
// says the rest of its sector is unused.
constexpr std::size_t   SECTOR_BYTES = 4096U;
constexpr std::size_t   CHUNK_HEADER_BYTES = 4U;
constexpr std::size_t   CHUNK_DATA_MAX = 1020U;
constexpr std::uint16_t CHUNK_ERASED = 0xFFFFU;
constexpr std::uint16_t CHUNK_SECTOR_END = 0x0000U;

// The writer flushes once this much waits, or this long after the oldest
// waiting byte.
constexpr std::uint32_t WRITE_AT_BYTES = 240U;
constexpr std::int64_t  WRITE_AFTER_US = 500 * 1000;
constexpr TickType_t    WRITER_PERIOD = pdMS_TO_TICKS(100);
constexpr std::uint32_t WRITER_STACK_BYTES = 4096U;
constexpr std::uint32_t ERASER_STACK_BYTES = 3072U;
constexpr UBaseType_t   BACKGROUND_PRIORITY = 2U;

constexpr std::uint32_t PANIC_MAGIC = 0x434E5150U; // "PQNC"

// What the panic handler leaves for the next boot in RTC memory, which a
// reset keeps. Each boot fills in its number and identity at once, so a panic
// only has to add what it knows.
struct PanicNote {
    std::uint32_t magic;
    std::uint32_t boot_number;
    std::uint32_t uptime_ms;
    std::uint32_t pc;
    std::uint32_t cause;
    std::uint32_t value;
    char          identity[IDENTITY_MAX_BYTES + 1U];
};

RTC_NOINIT_ATTR PanicNote panic_note;

SemaphoreHandle_t lock = nullptr;
nvs_handle_t      nvs = 0U;
bool              nvs_ready = false;

std::uint32_t this_boot = 0U;
std::uint8_t  boot_reset_reason = 0U;
char          identity[IDENTITY_MAX_BYTES + 1U] = {};

// The last reset's fault, until record_fault() takes it.
std::uint8_t pending_reset_fault = 0U;
bool         last_panic_valid = false;
PanicNote    last_panic {};

std::uint32_t fault_count = 0U;
std::uint8_t  history[HISTORY_MAX_BYTES];
std::size_t   history_bytes = 0U;
std::uint32_t delivered_marks[DELIVERED_AREAS] = {};

// The recording.
const esp_partition_t*     logs = nullptr;
bool                       armed = false;
bool                       erased = false;
bool                       full = false;
bool                       recording = false; // this boot is recorded
std::uint32_t              recorded_boot = 0U;
std::atomic<bool>          erasing { false };
std::atomic<std::uint32_t> written_bytes { 0U }; // stream bytes in flash
std::atomic<std::uint32_t> written_flash { 0U }; // flash position after the last chunk

// Where the last recording read ended, so sequential reads need not walk the
// chunks from the start.
std::uint32_t read_cache_offset = 0U;
std::uint32_t read_cache_flash = 0U;
std::uint8_t  read_buffer[CHUNK_DATA_MAX];

std::uint16_t read_le16(const std::uint8_t* bytes) {
    return (std::uint16_t) (bytes[0] | (bytes[1] << 8));
}

void write_le16(std::uint8_t* bytes, std::uint16_t value) {
    bytes[0] = (std::uint8_t) value;
    bytes[1] = (std::uint8_t) (value >> 8);
}

void write_le32(std::uint8_t* bytes, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; index++) bytes[index] = (std::uint8_t) (value >> (8U * index));
}

std::size_t pad4(std::size_t bytes) {
    return (bytes + 3U) & ~(std::size_t) 3U;
}

// CRC-16/CCITT-FALSE, as in CONTROL_UART.md.
std::uint16_t crc16(const std::uint8_t* data, std::size_t bytes) {
    std::uint16_t crc = 0xFFFFU;

    for (std::size_t index = 0U; index < bytes; index++) {
        crc ^= (std::uint16_t) (data[index] << 8);
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 0x8000U) != 0U ? (std::uint16_t) ((crc << 1) ^ 0x1021U) : (std::uint16_t) (crc << 1);
    }
    return crc;
}

std::size_t put_string(std::uint8_t* out, const char* text) {
    const std::size_t length = text != nullptr ? strnlen(text, IDENTITY_MAX_BYTES) : 0U;

    out[0] = (std::uint8_t) length;
    if (length != 0U) std::memcpy(out + 1, text, length);
    return 1U + length;
}

std::uint32_t load_u32(const char* key, std::uint32_t fallback) {
    std::uint32_t value = fallback;

    if (nvs_ready) nvs_get_u32(nvs, key, &value);
    return value;
}

void save_u32(const char* key, std::uint32_t value) {
    if (!nvs_ready) return;
    if (nvs_set_u32(nvs, key, value) != ESP_OK || nvs_commit(nvs) != ESP_OK) ESP_LOGE(TAG, "cannot save %s", key);
}

void save_history() {
    if (!nvs_ready) return;

    const esp_err_t error
        = history_bytes != 0U ? nvs_set_blob(nvs, KEY_HISTORY, history, history_bytes) : nvs_erase_key(nvs, KEY_HISTORY);

    if ((error != ESP_OK && error != ESP_ERR_NVS_NOT_FOUND) || nvs_commit(nvs) != ESP_OK)
        ESP_LOGE(TAG, "cannot save the fault history");
}

// Number of whole records at the start of stream; a damaged tail is cut.
std::size_t whole_records(const std::uint8_t* stream, std::size_t bytes, std::size_t& records) {
    std::size_t offset = 0U;

    records = 0U;
    while (offset + log_ring::RECORD_HEADER_BYTES <= bytes) {
        const std::uint16_t length = read_le16(stream + offset);

        if (length < log_ring::RECORD_HEADER_BYTES || offset + length > bytes) break;
        offset += length;
        records++;
    }
    return offset;
}

// The fault a reset leaves, from its reason and the panic note.
std::uint8_t fault_of(std::uint8_t reason, bool panicked) {
    switch (reason) {
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return FAULT_WATCHDOG;
    case ESP_RST_PANIC:
        return FAULT_PANIC;
    case ESP_RST_BROWNOUT:
        return FAULT_BROWNOUT;
    default:
        return panicked ? FAULT_PANIC : 0U;
    }
}

void erase_recording_area() {
    if (esp_partition_erase_range(logs, 0U, logs->size) != ESP_OK) {
        ESP_LOGE(TAG, "cannot erase the recording area");
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    erased = true;
    save_u32(KEY_ERASED, 1U);
    xSemaphoreGive(lock);
}

void eraser_task(void*) {
    ESP_LOGI(TAG, "erasing the recording area");
    erase_recording_area();
    erasing.store(false);
    ESP_LOGI(TAG, "recording area erased");
    vTaskDelete(nullptr);
}

// Erases the recording area in the background; the caller holds the lock.
void start_erase() {
    erased = false;
    save_u32(KEY_ERASED, 0U);
    written_bytes.store(0U);
    written_flash.store(0U);
    read_cache_offset = 0U;
    read_cache_flash = 0U;
    if (erasing.exchange(true)) return;
    if (xTaskCreate(eraser_task, "log_erase", ERASER_STACK_BYTES, nullptr, BACKGROUND_PRIORITY, nullptr) != pdPASS) {
        erasing.store(false);
        ESP_LOGE(TAG, "cannot start the erase");
    }
}

// The recording ran out of room: kept in NVS, so a later boot knows it.
void mark_full() {
    xSemaphoreTake(lock, portMAX_DELAY);
    full = true;
    save_u32(KEY_FULL, 1U);
    xSemaphoreGive(lock);
    ESP_LOGW(TAG, "recording area full, %u bytes recorded", (unsigned) written_bytes.load());
}

// Writes whole records from stream (the log_ring offset) as one chunk.
// Returns false once the area is full.
bool write_chunk(std::uint32_t& stream) {
    static std::uint8_t chunk[CHUNK_HEADER_BYTES + CHUNK_DATA_MAX];

    const std::uint32_t flash = written_flash.load();

    if (flash >= logs->size) return false;

    const std::size_t room = SECTOR_BYTES - flash % SECTOR_BYTES - CHUNK_HEADER_BYTES;
    const std::size_t capacity = room < CHUNK_DATA_MAX ? room : CHUNK_DATA_MAX;

    // Room for a GAP record first, in case the ring overwrote lines before the
    // writer got to them.
    std::uint8_t* const data = chunk + CHUNK_HEADER_BYTES;
    const std::uint32_t before = stream;
    const std::size_t   records
        = capacity > GAP_BYTES ? log_ring::read_records(log_ring::SLOT_CURRENT, stream, data + GAP_BYTES, capacity - GAP_BYTES)
                               : 0U;
    std::size_t bytes = records;

    if (stream != before) {
        // length, kind, zero, lines (unknown), bytes.
        write_le16(data, (std::uint16_t) GAP_BYTES);
        data[2] = log_ring::KIND_GAP;
        data[3] = 0U;
        write_le32(data + 4, 0U);
        write_le32(data + 8, stream - before);
        bytes += GAP_BYTES;
    } else if (bytes != 0U) {
        std::memmove(data, data + GAP_BYTES, bytes);
    }

    // read_records() moved stream only past overwritten bytes; the records
    // copied are taken now.
    stream += (std::uint32_t) records;

    if (bytes == 0U) {
        // The next record does not fit what is left of this sector.
        const std::uint8_t end_mark[2] = { 0U, 0U };

        if (esp_partition_write(logs, flash, end_mark, sizeof(end_mark)) != ESP_OK) return false;
        written_flash.store(flash - flash % SECTOR_BYTES + SECTOR_BYTES);
        return written_flash.load() < logs->size;
    }

    const std::size_t total = CHUNK_HEADER_BYTES + pad4(bytes);

    write_le16(chunk, (std::uint16_t) bytes);
    write_le16(chunk + 2, crc16(data, bytes));
    std::memset(chunk + CHUNK_HEADER_BYTES + bytes, 0xFF, total - CHUNK_HEADER_BYTES - bytes);
    if (esp_partition_write(logs, flash, chunk, total) != ESP_OK) {
        ESP_LOGE(TAG, "recording write failed at 0x%x", (unsigned) flash);
        return false;
    }

    written_bytes.fetch_add((std::uint32_t) bytes);
    written_flash.store(flash + (std::uint32_t) total);
    return written_flash.load() < logs->size;
}

// Copies this boot's log into the recording area as it grows.
void writer_task(void*) {
    std::uint32_t stream = 0U;
    std::int64_t  waiting_since_us = 0;

    while (true) {
        vTaskDelay(WRITER_PERIOD);

        while (true) {
            const std::uint32_t end = log_ring::extent(log_ring::SLOT_CURRENT).end;
            const std::int64_t  now_us = esp_timer_get_time();

            if (end <= stream) {
                waiting_since_us = 0;
                break;
            }
            if (waiting_since_us == 0) waiting_since_us = now_us;
            if (end - stream < WRITE_AT_BYTES && now_us - waiting_since_us < WRITE_AFTER_US) break;

            if (!write_chunk(stream)) {
                mark_full();
                vTaskDelete(nullptr);
            }
            waiting_since_us = now_us;
        }
    }
}

// Walks the chunks of a recording from where the cache stands. Returns the
// stream bytes copied from offset, at most capacity and within one chunk;
// stops at the end, an erased length or a bad CRC.
std::size_t read_recording(std::uint32_t offset, std::uint8_t* out, std::size_t capacity) {
    const std::uint32_t end_flash = written_flash.load();

    if (read_cache_offset > offset) {
        read_cache_offset = 0U;
        read_cache_flash = 0U;
    }

    while (read_cache_flash + CHUNK_HEADER_BYTES <= end_flash) {
        std::uint8_t header[CHUNK_HEADER_BYTES];

        if (esp_partition_read(logs, read_cache_flash, header, sizeof(header)) != ESP_OK) return 0U;

        const std::uint16_t length = read_le16(header);

        if (length == CHUNK_SECTOR_END) {
            read_cache_flash = read_cache_flash - read_cache_flash % SECTOR_BYTES + SECTOR_BYTES;
            continue;
        }
        if (length == CHUNK_ERASED || length > CHUNK_DATA_MAX) return 0U;

        if (offset < read_cache_offset + length) {
            if (esp_partition_read(logs, read_cache_flash + CHUNK_HEADER_BYTES, read_buffer, length) != ESP_OK) return 0U;
            if (crc16(read_buffer, length) != read_le16(header + 2)) return 0U;

            const std::size_t skip = offset - read_cache_offset;
            const std::size_t bytes = length - skip < capacity ? length - skip : capacity;

            std::memcpy(out, read_buffer + skip, bytes);
            return bytes;
        }
        read_cache_offset += length;
        read_cache_flash += CHUNK_HEADER_BYTES + (std::uint32_t) pad4(length);
    }
    return 0U;
}

// Finds the end of a recording an earlier boot left: the first erased length
// or bad chunk, which is where a power cut stopped it.
void scan_recording() {
    std::uint32_t flash = 0U;
    std::uint32_t bytes = 0U;

    while (flash + CHUNK_HEADER_BYTES <= logs->size) {
        std::uint8_t header[CHUNK_HEADER_BYTES];

        if (esp_partition_read(logs, flash, header, sizeof(header)) != ESP_OK) break;

        const std::uint16_t length = read_le16(header);

        if (length == CHUNK_SECTOR_END) {
            flash = flash - flash % SECTOR_BYTES + SECTOR_BYTES;
            continue;
        }
        if (length == CHUNK_ERASED || length > CHUNK_DATA_MAX) break;
        if (esp_partition_read(logs, flash + CHUNK_HEADER_BYTES, read_buffer, length) != ESP_OK) break;
        if (crc16(read_buffer, length) != read_le16(header + 2)) break;
        bytes += length;
        flash += CHUNK_HEADER_BYTES + (std::uint32_t) pad4(length);
    }

    written_bytes.store(bytes);
    written_flash.store(flash);
}

void append_boot_record() {
    std::uint8_t record[BOOT_MAX_BYTES];
    std::size_t  length = 12U;

    // length (below), kind, zero, boot, reset reason, flags, zero.
    record[2] = log_ring::KIND_BOOT;
    record[3] = 0U;
    write_le32(record + 4, this_boot);
    record[8] = boot_reset_reason;
    record[9] = recording ? 0x01U : 0x00U;
    write_le16(record + 10, 0U);
    length += put_string(record + length, identity);
    length += put_string(record + length, nullptr); // AG32 identity, not known yet

    // device_id: the base MAC and two zero bytes, as in DISCOVERY.
    std::memset(record + length, 0, 8U);
    esp_efuse_mac_get_default(record + length);
    length += 8U;

    write_le16(record, (std::uint16_t) length);
    log_ring::append(record, length);
}

void load_history() {
    std::size_t bytes = sizeof(history);

    history_bytes = 0U;
    if (!nvs_ready || nvs_get_blob(nvs, KEY_HISTORY, history, &bytes) != ESP_OK) return;

    std::size_t records = 0U;

    history_bytes = whole_records(history, bytes, records);
}

} // namespace

void init(const char* firmware_identity, std::uint8_t reset_reason) {
    lock = xSemaphoreCreateMutex();
    boot_reset_reason = reset_reason;
    std::strncpy(identity, firmware_identity != nullptr ? firmware_identity : "", IDENTITY_MAX_BYTES);

    // The note the last boot left, before this boot replaces it.
    last_panic_valid = panic_note.magic == PANIC_MAGIC;
    if (last_panic_valid) {
        last_panic = panic_note;
        last_panic.identity[IDENTITY_MAX_BYTES] = '\0';
    }
    pending_reset_fault = fault_of(reset_reason, last_panic_valid);

    esp_err_t error = nvs_flash_init_partition(PARTITION);

    if (error == ESP_ERR_NVS_NO_FREE_PAGES || error == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "diag partition unreadable, erasing it");
        nvs_flash_erase_partition(PARTITION);
        error = nvs_flash_init_partition(PARTITION);
    }
    if (error == ESP_OK) error = nvs_open_from_partition(PARTITION, NAMESPACE, NVS_READWRITE, &nvs);
    nvs_ready = error == ESP_OK;
    if (!nvs_ready) ESP_LOGE(TAG, "no diag partition (%s): no boot number, fault history or recording", esp_err_to_name(error));

    // Counted once per boot, before anything else can fail.
    this_boot = load_u32(KEY_BOOT, 0U) + 1U;
    if (this_boot == 0U) this_boot = 1U;
    save_u32(KEY_BOOT, this_boot);
    log_ring::set_boot_number(this_boot);

    panic_note.magic = 0U;
    panic_note.boot_number = this_boot;
    std::memcpy(panic_note.identity, identity, sizeof(panic_note.identity));

    fault_count = load_u32(KEY_FAULT_COUNT, 0U);
    load_history();
    for (std::size_t area = 0U; area < DELIVERED_AREAS; area++) delivered_marks[area] = load_u32(KEY_DELIVERED[area], 0U);

    armed = load_u32(KEY_ARMED, 0U) != 0U;
    erased = load_u32(KEY_ERASED, 0U) != 0U;
    recorded_boot = load_u32(KEY_RECORDED_BOOT, 0U);
    full = load_u32(KEY_FULL, 0U) != 0U;

    logs = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, LOGS_SUBTYPE, LOGS_PARTITION);
    if (logs == nullptr) ESP_LOGE(TAG, "no logs partition: recording is not possible");

    if (logs != nullptr && armed) {
        // One-shot: cleared first, so a crash in this boot does not record the next.
        armed = false;
        save_u32(KEY_ARMED, 0U);
        if (!erased) {
            ESP_LOGW(TAG, "the recording area was not erased completely, erasing it now");
            erase_recording_area();
        }
        erased = false;
        save_u32(KEY_ERASED, 0U);
        recorded_boot = this_boot;
        save_u32(KEY_RECORDED_BOOT, this_boot);
        full = false;
        save_u32(KEY_FULL, 0U);
        recording = true;
    } else if (logs != nullptr && recorded_boot != 0U) {
        scan_recording();
    }

    append_boot_record();

    if (recording && xTaskCreate(writer_task, "log_rec", WRITER_STACK_BYTES, nullptr, BACKGROUND_PRIORITY, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the recording writer");
        recording = false;
    }

    ESP_LOGI(TAG,
             "boot %u%s; %u faults recorded; %s",
             (unsigned) this_boot,
             recording ? ", recorded to flash" : "",
             (unsigned) fault_count,
             recorded_boot != 0U && !recording ? "a recording of an earlier boot is stored" : "no stored recording");
}

std::uint32_t boot_number() {
    return this_boot;
}

std::uint8_t reset_fault() {
    return pending_reset_fault;
}

void record_fault(std::uint8_t code) {
    if (lock == nullptr) return;

    std::uint8_t  record[FAULT_MAX_BYTES];
    std::uint32_t boot = this_boot;
    std::uint32_t uptime_ms = (std::uint32_t) (esp_timer_get_time() / 1000);
    std::uint32_t pc = 0U;
    std::uint32_t cause = 0U;
    std::uint32_t value = 0U;
    const char*   fault_identity = identity;

    xSemaphoreTake(lock, portMAX_DELAY);

    // A reset fault belongs to the boot that died.
    if (code != 0U && code == pending_reset_fault) {
        pending_reset_fault = 0U;
        boot = this_boot > 1U ? this_boot - 1U : 0U;
        uptime_ms = 0U;
        if (last_panic_valid) {
            boot = last_panic.boot_number;
            uptime_ms = last_panic.uptime_ms;
            pc = last_panic.pc;
            cause = last_panic.cause;
            value = last_panic.value;
            fault_identity = last_panic.identity;
        }
    }

    // length (below), kind, zero, boot, uptime, code, reset reason, zero, pc,
    // cause, value, identity.
    record[2] = log_ring::KIND_FAULT;
    record[3] = 0U;
    write_le32(record + 4, boot);
    write_le32(record + 8, uptime_ms);
    record[12] = code;
    record[13] = boot_reset_reason;
    write_le16(record + 14, 0U);
    write_le32(record + 16, pc);
    write_le32(record + 20, cause);
    write_le32(record + 24, value);

    const std::size_t length = 28U + put_string(record + 28, fault_identity);

    write_le16(record, (std::uint16_t) length);

    // The newest 32 records; the oldest go first.
    std::size_t records = 0U;

    whole_records(history, history_bytes, records);
    while (history_bytes != 0U && (records >= FAULT_HISTORY || history_bytes + length > sizeof(history))) {
        const std::uint16_t oldest = read_le16(history);

        std::memmove(history, history + oldest, history_bytes - oldest);
        history_bytes -= oldest;
        records--;
    }
    std::memcpy(history + history_bytes, record, length);
    history_bytes += length;
    fault_count++;
    save_history();
    save_u32(KEY_FAULT_COUNT, fault_count);
    xSemaphoreGive(lock);

    log_ring::append(record, length);
}

std::uint8_t flags() {
    std::uint8_t result = 0U;

    if (lock == nullptr) return result;

    xSemaphoreTake(lock, portMAX_DELAY);
    if (armed) result |= FLAG_ARMED;
    if (recording) result |= FLAG_RECORDING;
    if (recorded_boot != 0U && !recording) result |= FLAG_STORED;
    if (full) result |= FLAG_FULL;
    if (erasing.load()) result |= FLAG_ERASING;
    xSemaphoreGive(lock);

    return result;
}

bool arm(bool on) {
    if (lock == nullptr || logs == nullptr || recording) return false;

    xSemaphoreTake(lock, portMAX_DELAY);
    if (on && !armed) {
        // The recording of the armed boot replaces any stored one.
        recorded_boot = 0U;
        save_u32(KEY_RECORDED_BOOT, 0U);
        full = false;
        save_u32(KEY_FULL, 0U);
        start_erase();
    }
    armed = on;
    save_u32(KEY_ARMED, on ? 1U : 0U);
    xSemaphoreGive(lock);

    ESP_LOGI(TAG, "%s", on ? "the next boot will be recorded to flash" : "recording of the next boot cancelled");
    return true;
}

bool clear() {
    if (lock == nullptr || recording) return false;

    xSemaphoreTake(lock, portMAX_DELAY);
    history_bytes = 0U;
    save_history();
    for (std::size_t area = 0U; area < DELIVERED_AREAS; area++) {
        delivered_marks[area] = 0U;
        save_u32(KEY_DELIVERED[area], 0U);
    }
    if (logs != nullptr) {
        recorded_boot = 0U;
        save_u32(KEY_RECORDED_BOOT, 0U);
        full = false;
        save_u32(KEY_FULL, 0U);
        start_erase();
    }
    xSemaphoreGive(lock);

    log_ring::forget_previous();
    ESP_LOGW(TAG, "stored logs cleared");
    return true;
}

namespace {

// The generation an area holds now; the caller holds the lock.
std::uint32_t generation_of(std::uint8_t area) {
    switch (area) {
    case AREA_FAULTS:
        return fault_count;
    case AREA_RECORDING:
        return recorded_boot;
    case AREA_PREVIOUS_BOOT:
        return log_ring::extent(log_ring::SLOT_PREVIOUS).boot_number;
    case AREA_CURRENT_BOOT:
        return this_boot;
    default:
        return 0U;
    }
}

} // namespace

bool mark_delivered(std::uint8_t area, std::uint32_t generation) {
    if (lock == nullptr || area >= DELIVERED_AREAS) return false;

    xSemaphoreTake(lock, portMAX_DELAY);
    const bool current = generation != 0U && generation == generation_of(area);

    if (current && delivered_marks[area] != generation) {
        delivered_marks[area] = generation;
        save_u32(KEY_DELIVERED[area], generation);
    }
    xSemaphoreGive(lock);

    return current;
}

bool delivered(std::uint8_t area, std::uint32_t generation) {
    if (lock == nullptr || area >= DELIVERED_AREAS) return false;

    xSemaphoreTake(lock, portMAX_DELAY);
    const bool result = delivered_marks[area] == generation;
    xSemaphoreGive(lock);

    return result;
}

std::uint32_t push_generation(std::uint8_t area) {
    if (lock == nullptr || area >= DELIVERED_AREAS) return 0U;

    xSemaphoreTake(lock, portMAX_DELAY);
    std::uint32_t generation = generation_of(area);

    switch (area) {
    case AREA_FAULTS:
        if (history_bytes == 0U) generation = 0U;
        break;
    case AREA_RECORDING:
        // A recording still being written is not pushed; it is read live.
        if (recording) generation = 0U;
        break;
    case AREA_PREVIOUS_BOOT:
        // Only a boot that died: its log shows what led to the crash.
        if (fault_of(boot_reset_reason, last_panic_valid) == 0U) generation = 0U;
        break;
    default:
        break;
    }
    if (generation != 0U && delivered_marks[area] == generation) generation = 0U;
    xSemaphoreGive(lock);

    return generation;
}

bool read_area(std::uint8_t  area,
               std::uint32_t generation,
               std::uint32_t offset,
               std::uint8_t* out,
               std::size_t   capacity,
               Chunk&        chunk) {
    if (lock == nullptr || area > AREA_CURRENT_BOOT) return false;

    xSemaphoreTake(lock, portMAX_DELAY);
    const std::uint32_t held = generation_of(area);

    if (generation != 0U && generation != held) {
        xSemaphoreGive(lock);
        return false;
    }

    chunk = Chunk {};
    chunk.generation = held;
    switch (area) {
    case AREA_FAULTS:
        chunk.total = (std::uint32_t) history_bytes;
        if (offset < history_bytes) {
            chunk.bytes = history_bytes - offset < capacity ? history_bytes - offset : capacity;
            std::memcpy(out, history + offset, chunk.bytes);
        }
        break;

    case AREA_RECORDING:
        chunk.total = held != 0U ? written_bytes.load() : 0U;
        if (held != 0U && logs != nullptr) chunk.bytes = read_recording(offset, out, capacity);
        break;

    default: {
        const log_ring::Slot slot = area == AREA_CURRENT_BOOT ? log_ring::SLOT_CURRENT : log_ring::SLOT_PREVIOUS;

        chunk.bytes = log_ring::read_stream(slot, offset, out, capacity);

        // The end after the copy, so a growing area never ends before the data.
        chunk.total = log_ring::extent(slot).end;
        break;
    }
    }
    xSemaphoreGive(lock);

    chunk.offset = offset;
    return true;
}

} // namespace c5::diag_log

// The panic handler's first step: keep what the next boot reports as a FAULT
// record. It runs with interrupts off and maybe the flash cache disabled, so
// it stays in IRAM, calls only IRAM code and touches only RTC memory. The boot
// log needs nothing here: log_ring writes each record back to PSRAM at once.
extern "C" void __real_esp_panic_handler(panic_info_t* info);

extern "C" IRAM_ATTR void __wrap_esp_panic_handler(panic_info_t* info) {
    using c5::diag_log::panic_note;

    const auto* frame = static_cast<const RvExcFrame*>(info->frame);

    panic_note.uptime_ms = (std::uint32_t) (esp_timer_get_time() / 1000);
    if (frame != nullptr) {
        panic_note.pc = (std::uint32_t) frame->mepc;
        panic_note.cause = (std::uint32_t) frame->mcause;
        panic_note.value = (std::uint32_t) frame->mtval;
    }
    panic_note.magic = c5::diag_log::PANIC_MAGIC;

    __real_esp_panic_handler(info);
}
