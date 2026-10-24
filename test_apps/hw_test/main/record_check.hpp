#pragma once

#include <cstddef>
#include <cstdint>

namespace hw_test {

// v2 data record from the AG32 (facial_v2_hdl protocol/v2/DATA_RECORD.md): an
// 18-byte header and a 1,400-byte payload, all little-endian.
//   0  magic 0xC532     2  version 2      3  stream 0-2     4  capture epoch
//   6  flags, zero      8  sequence       12 payload bytes  14 CRC-32 of 0-13 + payload
constexpr std::size_t   RECORD_HEADER_BYTES = 18U;
constexpr std::size_t   RECORD_PAYLOAD_BYTES = 1400U;
constexpr std::size_t   RECORD_BYTES = RECORD_HEADER_BYTES + RECORD_PAYLOAD_BYTES;
constexpr std::size_t   RECORD_METADATA_BYTES = 14U;
constexpr std::uint16_t RECORD_MAGIC = 0xC532U;
constexpr std::uint8_t  RECORD_VERSION = 2U;
constexpr std::uint8_t  RECORD_STREAMS = 3U;

// CRC-32/ISO-HDLC (reflected 0xEDB88320, init and final XOR 0xFFFFFFFF), the
// record CRC. crc32_update() chains: start from CRC32_INITIAL, finish with
// crc32_final().
constexpr std::uint32_t CRC32_INITIAL = 0xFFFFFFFFU;
std::uint32_t           crc32_update(std::uint32_t crc, const std::uint8_t* data, std::size_t bytes);
std::uint32_t           crc32_final(std::uint32_t crc);

// Counters for every record received over SPI. Only the receiver task writes
// them; the report task reads them once a second, and a torn read only skews one
// line of the report.
struct RecordCounters {
    std::uint32_t received = 0U;
    std::uint32_t valid = 0U;
    std::uint32_t bad_length = 0U;
    std::uint32_t bad_header = 0U;
    std::uint32_t bad_crc = 0U;
    std::uint32_t sequence_gaps = 0U;
    std::uint32_t bad_pattern = 0U;
    std::uint64_t bytes = 0U;
};

// Checks each received record: length, header fields, sequence continuity per
// stream within an epoch, the hw-test payload pattern (payload byte i = i +
// sequence, modulo 256) and last the CRC, which the AG32's CRC0 computed. Prints
// the raw bytes of the first records and of the first failures so the wire
// framing can be read from the log.
class RecordChecker {
public:
    void check(const std::uint8_t* data, std::size_t length);

    // Counts a record that is forwarded to the PC unchecked (the PC checks it),
    // with only its length checked.
    void count(std::size_t length);

    const RecordCounters& counters() const {
        return this->totals;
    }

private:
    void dump(const char* reason, const std::uint8_t* data, std::size_t length);

    RecordCounters totals {};

    bool          epoch_seen = false;
    std::uint16_t epoch = 0U;
    bool          sequence_seen[RECORD_STREAMS] = {};
    std::uint32_t next_sequence[RECORD_STREAMS] = {};

    std::uint32_t dumps = 0U;
};

} // namespace hw_test
