#include "record_check.hpp"

#include <cstdio>

namespace hw_test {

namespace {

constexpr std::uint32_t CRC32_POLYNOMIAL = 0xEDB88320U;

// The first records are always dumped, then failures until the dump budget is spent.
constexpr std::uint32_t FIRST_RECORD_DUMPS = 2U;
constexpr std::uint32_t MAX_DUMPS = 8U;
constexpr std::size_t   DUMP_HEAD_BYTES = 40U;
constexpr std::size_t   DUMP_TAIL_BYTES = 8U;

// How far into a record to look for a misplaced magic, which shows how many
// bytes were lost or added in front of the header.
constexpr std::size_t MAGIC_SEARCH_BYTES = 16U;

std::uint16_t read_le16(const std::uint8_t* source) {
    return (std::uint16_t) (source[0] | (source[1] << 8U));
}

std::uint32_t read_le32(const std::uint8_t* source) {
    return (std::uint32_t) source[0] | ((std::uint32_t) source[1] << 8U) | ((std::uint32_t) source[2] << 16U)
           | ((std::uint32_t) source[3] << 24U);
}

} // namespace

std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* data, std::size_t bytes) {
    // Built on first use: 256 entries of the reflected polynomial.
    static std::uint32_t table[256];
    static bool          table_ready = false;

    if (!table_ready) {
        for (std::uint32_t index = 0U; index < 256U; index++) {
            std::uint32_t value = index;

            for (int bit = 0; bit < 8; bit++) value = (value & 1U) != 0U ? (value >> 1U) ^ CRC32_POLYNOMIAL : value >> 1U;

            table[index] = value;
        }

        table_ready = true;
    }

    for (std::size_t index = 0U; index < bytes; index++) crc = table[(crc ^ data[index]) & 0xFFU] ^ (crc >> 8U);

    return crc;
}

std::uint32_t crc32_final(std::uint32_t crc) {
    return crc ^ 0xFFFFFFFFU;
}

void RecordChecker::check(const std::uint8_t* data, std::size_t length) {
    this->totals.received++;
    this->totals.bytes += length;

    if (this->totals.received <= FIRST_RECORD_DUMPS) this->dump("first records", data, length);

    if (length != RECORD_BYTES) {
        this->totals.bad_length++;
        this->dump("wrong length", data, length);
        return;
    }

    const std::uint8_t  stream = data[3];
    const std::uint16_t epoch = read_le16(data + 4);
    const std::uint32_t sequence = read_le32(data + 8);

    if (read_le16(data) != RECORD_MAGIC || data[2] != RECORD_VERSION || stream >= RECORD_STREAMS || read_le16(data + 6) != 0U
        || read_le16(data + 12) != RECORD_PAYLOAD_BYTES) {
        this->totals.bad_header++;
        this->dump("bad header", data, length);
        return;
    }

    // A new epoch restarts every stream's sequence.
    if (!this->epoch_seen || epoch != this->epoch) {
        this->epoch_seen = true;
        this->epoch = epoch;

        for (bool& seen : this->sequence_seen) seen = false;
    }

    if (this->sequence_seen[stream] && sequence != this->next_sequence[stream]) this->totals.sequence_gaps++;

    this->sequence_seen[stream] = true;
    this->next_sequence[stream] = sequence + 1U;

    const std::uint8_t* payload = data + RECORD_HEADER_BYTES;

    for (std::size_t index = 0U; index < RECORD_PAYLOAD_BYTES; index++) {
        if (payload[index] != (std::uint8_t) (index + sequence)) {
            this->totals.bad_pattern++;
            std::printf("pattern: sequence %u differs first at payload byte %u (0x%02X, expected 0x%02X)\n",
                        (unsigned) sequence,
                        (unsigned) index,
                        (unsigned) payload[index],
                        (unsigned) (std::uint8_t) (index + sequence));
            this->dump("bad pattern", data, length);
            return;
        }
    }

    // The CRC comes last: with the header fields and the whole payload already
    // correct, a mismatch points at the AG32's CRC0 result or its 4 bytes on the wire.
    std::uint32_t crc = crc32_update(CRC32_INITIAL, data, RECORD_METADATA_BYTES);

    crc = crc32_final(crc32_update(crc, data + RECORD_HEADER_BYTES, RECORD_PAYLOAD_BYTES));

    if (crc != read_le32(data + RECORD_METADATA_BYTES)) {
        this->totals.bad_crc++;
        std::printf("CRC: sequence %u carries 0x%08X, computed 0x%08X; header and payload intact\n",
                    (unsigned) sequence,
                    (unsigned) read_le32(data + RECORD_METADATA_BYTES),
                    (unsigned) crc);
        this->dump("bad CRC", data, length);
        return;
    }

    this->totals.valid++;
}

void RecordChecker::count(std::size_t length) {
    this->totals.received++;
    this->totals.bytes += length;

    if (length != RECORD_BYTES) this->totals.bad_length++;
}

void RecordChecker::dump(const char* reason, const std::uint8_t* data, std::size_t length) {
    if (this->dumps >= MAX_DUMPS) return;

    this->dumps++;

    std::printf("dump (%s): %u bytes\n  head:", reason, (unsigned) length);
    for (std::size_t index = 0U; index < DUMP_HEAD_BYTES && index < length; index++) std::printf(" %02X", (unsigned) data[index]);

    std::printf("\n  tail:");
    for (std::size_t index = length > DUMP_TAIL_BYTES ? length - DUMP_TAIL_BYTES : 0U; index < length; index++) {
        std::printf(" %02X", (unsigned) data[index]);
    }

    std::printf("\n");

    // The magic is 32 C5 on the wire. Finding it later in the record shows a framing offset.
    if (length >= 2U && read_le16(data) != RECORD_MAGIC) {
        for (std::size_t offset = 1U; offset + 1U < length && offset < MAGIC_SEARCH_BYTES; offset++) {
            if (read_le16(data + offset) == RECORD_MAGIC) {
                std::printf("  magic found at byte %u instead of 0\n", (unsigned) offset);
                break;
            }
        }
    }
}

} // namespace hw_test
