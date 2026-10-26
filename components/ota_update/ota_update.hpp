#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_ota_ops.h>
#include <psa/crypto.h>

#include <cstddef>
#include <cstdint>

namespace c5 {

// UPDATE_STATUS values (hdl repo protocol/v2/CONTROL_UDP.md).
enum class UpdateState : std::uint8_t {
    IDLE = 0U,
    WAITING = 1U, // for the TCP connection
    RECEIVING = 2U,
    VERIFYING = 3U,
    READY = 4U, // verified, boots on the next restart
    FAILED = 5U,
    // After the reboot into the image (docs/FIRMWARE_UPDATE.md, "Self-test"):
    SELF_TEST = 6U,   // the image runs its self-test
    CONFIRMED = 7U,   // the self-test passed; the image is valid
    ROLLED_BACK = 8U, // the self-test failed; the previous image runs again
};

enum class UpdateError : std::uint8_t {
    NONE = 0U,
    TIMEOUT = 1U,
    WRONG_TOKEN = 2U,
    WRONG_LENGTH = 3U,
    SHA_MISMATCH = 4U,
    INVALID_IMAGE = 5U,
    FLASH_ERROR = 6U,
    CANCELLED = 7U,
    // Why an image was rolled back after its reboot:
    IMAGES_DAMAGED = 8U,          // an embedded AG32 image fails its SHA-256
    AG32_PROGRAMMING = 9U,        // SWD programming of the AG32 failed twice
    AG32_NOT_PAIRED = 10U,        // the AG32 does not report the embedded images
    CAMERA_REGRESSION = 11U,      // a camera that worked before fails; detail is the camera
    CAPTURE_REGRESSION = 12U,     // a stream that delivered before does not; detail is the stream
    WIFI_REGRESSION = 13U,        // the station got an address before, not now
    SELF_TEST_TIMEOUT = 14U,      // the self-test did not finish in time
    RESET_DURING_SELF_TEST = 15U, // a crash or power cut interrupted the self-test
};

constexpr std::size_t UPDATE_STATUS_BYTES = 10U;
constexpr std::size_t UPDATE_TOKEN_BYTES = 16U;

struct UpdateStatus {
    UpdateState   state = UpdateState::IDLE;
    std::uint32_t received = 0U;
    std::uint32_t image_bytes = 0U;
    UpdateError   error = UpdateError::NONE;

    // The UPDATE_STATUS result: state u8, received u32 LE, image_bytes u32 LE, error u8.
    void encode(std::uint8_t (&out)[UPDATE_STATUS_BYTES]) const;

    // WAITING, RECEIVING or VERIFYING.
    bool active() const;
};

// Streams one C5 application image into the inactive OTA slot while hashing it
// (docs/FIRMWARE_UPDATE.md in the hdl repo, "Transfer"). Shared by the TCP
// receiver and the setup page upload. One user at a time.
class UpdateWriter {
public:
    // The largest image the inactive slot takes; 0 if there is none.
    static std::uint32_t capacity();

    // False while the running image still waits for its healthy run
    // (ESP_OTA_IMG_PENDING_VERIFY). ESP-IDF then refuses to write the other
    // slot, because it holds the image a rollback would boot.
    static bool running_confirmed();

    // Erases what the image needs of the inactive slot. image_bytes must be
    // 1..capacity().
    UpdateError begin(std::uint32_t image_bytes);

    // Appends data; more than image_bytes in total is WRONG_LENGTH.
    UpdateError write(const void* data, std::size_t bytes);

    // Checks the length, the SHA-256 (when expected_sha256 is not nullptr) and
    // the ESP image (esp_ota_end), then makes the slot the boot partition.
    // On an error the slot is left unbootable.
    UpdateError finish(const std::uint8_t* expected_sha256);

    // Drops a begun image; harmless when none is.
    void abort();

    std::uint32_t written() const {
        return this->bytes_written;
    }

private:
    esp_ota_handle_t       handle = 0;
    const esp_partition_t* partition = nullptr;
    bool                   open = false;
    std::uint32_t          expected_bytes = 0U;
    std::uint32_t          bytes_written = 0U;
    psa_hash_operation_t   hash = PSA_HASH_OPERATION_INIT;
};

// The PC update path: UPDATE_BEGIN opens a TCP listener, the PC sends the
// token and the image, the receiver task writes it with an UpdateWriter.
class OtaReceiver {
public:
    // Called from the receiver task on every state change and about every
    // 64 KiB received; must not block.
    using Progress = void (*)(const UpdateStatus& status, void* context);

    // Creates the receiver task (idle until begin()).
    void start(Progress progress, void* context);

    // UPDATE_BEGIN from the control server task, with capture already known to
    // be stopped. image_bytes 0 cancels a pending or running update and
    // returns REASON_OK. Otherwise returns REASON_UPDATE_ACTIVE (12) while one
    // is active, REASON_INVALID_STATE (9) while the running image is not
    // confirmed, REASON_INVALID_PARAM (10) if the image does not fit, or
    // REASON_OK with the listening port and a fresh random token.
    std::uint8_t begin(std::uint32_t image_bytes,
                       const std::uint8_t (&sha256)[32],
                       std::uint16_t& port,
                       std::uint8_t (&token)[UPDATE_TOKEN_BYTES]);

    UpdateStatus status() const;

private:
    static void       task_entry(void* self);
    [[noreturn]] void run();

    TaskHandle_t task = nullptr;
    Progress     on_progress = nullptr;
    void*        context = nullptr;

    // Updates the state and error under the lock, then reports progress.
    void set_state(UpdateState state, UpdateError error);

    // Reports the current status to on_progress, outside the lock.
    void report();

    bool cancelled() const;

    // Reads from the connection; a byte count, or a negative READ_* code.
    int read_some(int connection, void* out, std::size_t want);

    // The task side of one update; returns the final error, NONE for success.
    UpdateError receive(int listener);

    // Shared between the control server task and the receiver task, under lock.
    mutable portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    UpdateStatus         current;
    bool                 cancel = false;
    int                  pending_listener = -1;
    std::uint8_t         pending_token[UPDATE_TOKEN_BYTES] = {};
    std::uint8_t         pending_sha256[32] = {};

    // Used only by the receiver task.
    UpdateWriter writer;
    std::uint8_t buffer[4096] = {};
};

} // namespace c5
