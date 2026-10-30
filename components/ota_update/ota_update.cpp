#include "ota_update.hpp"

#include <esp_log.h>
#include <esp_random.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace c5 {

namespace {

constexpr char TAG[] = "ota";

constexpr std::size_t SHA256_BYTES = 32U;

constexpr std::uint8_t REASON_OK = 0U;
constexpr std::uint8_t REASON_FAILED = 7U;
constexpr std::uint8_t REASON_INVALID_STATE = 9U;
constexpr std::uint8_t REASON_INVALID_PARAM = 10U;
constexpr std::uint8_t REASON_UPDATE_ACTIVE = 12U;

constexpr int           TASK_STACK_BYTES = 6144;
constexpr UBaseType_t   TASK_PRIORITY = 3U;
constexpr std::uint32_t PROGRESS_STEP_BYTES = 64U * 1024U;

// The PC has this long to connect, and the stream may stall for this long.
constexpr int ACCEPT_TIMEOUT_MS = 10000;
constexpr int RECV_TIMEOUT_MS = 10000;

// Blocking calls are cut into slices of this length so that a cancel is seen
// within a fraction of a second.
constexpr int SLICE_MS = 250;

// How long a trailing byte after the announced image is waited for.
constexpr int TRAILING_WAIT_MS = 100;

// Results of reading from the connection, besides a byte count.
constexpr int READ_CLOSED = -1;
constexpr int READ_STALLED = -2;
constexpr int READ_CANCELLED = -3;

// Compares without an early exit so the time does not tell how many bytes of
// a guessed token were right.
bool equal_constant_time(const std::uint8_t* first, const std::uint8_t* second, std::size_t bytes) {
    std::uint8_t difference = 0U;

    for (std::size_t index = 0U; index < bytes; index++) difference |= first[index] ^ second[index];

    return difference == 0U;
}

void set_receive_timeout(int socket_fd, int milliseconds) {
    timeval timeout = {};

    timeout.tv_sec = milliseconds / 1000;
    timeout.tv_usec = (milliseconds % 1000) * 1000;

    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
}

// Closes a socket on every way out of a function.
struct SocketCloser {
    int fd;

    explicit SocketCloser(int fd_) : fd(fd_) {}
    ~SocketCloser() {
        if (this->fd >= 0) close(this->fd);
    }

    SocketCloser(const SocketCloser&) = delete;
    SocketCloser& operator=(const SocketCloser&) = delete;
};

UpdateError read_error(int code) {
    if (code == READ_STALLED) return UpdateError::TIMEOUT;
    if (code == READ_CANCELLED) return UpdateError::CANCELLED;

    return UpdateError::WRONG_LENGTH;
}

} // namespace

void UpdateStatus::encode(std::uint8_t (&out)[UPDATE_STATUS_BYTES]) const {
    out[0] = (std::uint8_t) this->state;

    for (std::size_t index = 0U; index < 4U; index++) {
        out[1U + index] = (std::uint8_t) (this->received >> (8U * index));
        out[5U + index] = (std::uint8_t) (this->image_bytes >> (8U * index));
    }

    out[9] = (std::uint8_t) this->error;
}

bool UpdateStatus::active() const {
    return this->state == UpdateState::WAITING || this->state == UpdateState::RECEIVING || this->state == UpdateState::VERIFYING;
}

std::uint32_t UpdateWriter::capacity() {
    const esp_partition_t* const next = esp_ota_get_next_update_partition(nullptr);

    return next != nullptr ? next->size : 0U;
}

bool UpdateWriter::running_confirmed() {
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;

    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK) return true;
    return state != ESP_OTA_IMG_PENDING_VERIFY;
}

UpdateError UpdateWriter::begin(std::uint32_t image_bytes) {
    this->abort();

    if (image_bytes == 0U || image_bytes > UpdateWriter::capacity()) return UpdateError::WRONG_LENGTH;

    this->partition = esp_ota_get_next_update_partition(nullptr);

    // esp_ota_begin erases the sectors the image needs, which takes a while for
    // a large one.
    const esp_err_t began = esp_ota_begin(this->partition, image_bytes, &this->handle);

    if (began != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(began));
        return UpdateError::FLASH_ERROR;
    }

    this->open = true;
    this->hash = PSA_HASH_OPERATION_INIT;

    // psa_crypto_init is idempotent; the control server has usually run it.
    if (psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&this->hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        ESP_LOGE(TAG, "SHA-256 setup failed");
        this->abort();
        return UpdateError::FLASH_ERROR;
    }

    this->expected_bytes = image_bytes;
    this->bytes_written = 0U;

    ESP_LOGI(TAG, "writing %u bytes to %s", (unsigned) image_bytes, this->partition->label);
    return UpdateError::NONE;
}

UpdateError UpdateWriter::write(const void* data, std::size_t bytes) {
    if (!this->open) return UpdateError::FLASH_ERROR;

    if (bytes > this->expected_bytes - this->bytes_written) {
        this->abort();
        return UpdateError::WRONG_LENGTH;
    }

    if (bytes == 0U) return UpdateError::NONE;

    const esp_err_t written = esp_ota_write(this->handle, data, bytes);

    if (written != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(written));
        this->abort();
        // The first write checks the image magic: not an application image.
        return written == ESP_ERR_OTA_VALIDATE_FAILED ? UpdateError::INVALID_IMAGE : UpdateError::FLASH_ERROR;
    }

    if (psa_hash_update(&this->hash, (const std::uint8_t*) data, bytes) != PSA_SUCCESS) {
        this->abort();
        return UpdateError::FLASH_ERROR;
    }

    this->bytes_written += (std::uint32_t) bytes;
    return UpdateError::NONE;
}

UpdateError UpdateWriter::finish(const std::uint8_t* expected_sha256) {
    if (!this->open) return UpdateError::FLASH_ERROR;

    if (this->bytes_written != this->expected_bytes) {
        ESP_LOGE(TAG, "got %u of %u bytes", (unsigned) this->bytes_written, (unsigned) this->expected_bytes);
        this->abort();
        return UpdateError::WRONG_LENGTH;
    }

    std::uint8_t digest[SHA256_BYTES];
    std::size_t  digest_bytes = 0U;

    if (psa_hash_finish(&this->hash, digest, sizeof digest, &digest_bytes) != PSA_SUCCESS) {
        this->abort();
        return UpdateError::FLASH_ERROR;
    }

    if (expected_sha256 != nullptr && !equal_constant_time(digest, expected_sha256, SHA256_BYTES)) {
        ESP_LOGE(TAG, "SHA-256 mismatch");
        this->abort();
        return UpdateError::SHA_MISMATCH;
    }

    // esp_ota_end checks the image header and its own checksum and frees the
    // handle whatever the result, so the writer is closed from here on.
    const esp_err_t ended = esp_ota_end(this->handle);

    this->open = false;

    if (ended != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(ended));
        this->abort();
        return UpdateError::INVALID_IMAGE;
    }

    const esp_err_t selected = esp_ota_set_boot_partition(this->partition);

    if (selected != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(selected));
        this->abort();
        return UpdateError::FLASH_ERROR;
    }

    ESP_LOGI(TAG, "image of %u bytes verified, %s boots next", (unsigned) this->bytes_written, this->partition->label);
    this->abort();
    return UpdateError::NONE;
}

void UpdateWriter::abort() {
    if (this->open) {
        esp_ota_abort(this->handle);
        psa_hash_abort(&this->hash);
    }

    this->open = false;
    this->handle = 0;
    this->expected_bytes = 0U;
    this->bytes_written = 0U;
}

void OtaReceiver::start(Progress progress, void* context_) {
    this->on_progress = progress;
    this->context = context_;

    xTaskCreate(&OtaReceiver::task_entry, "ota", TASK_STACK_BYTES, this, TASK_PRIORITY, &this->task);
}

std::uint8_t OtaReceiver::begin(std::uint32_t image_bytes,
                                const std::uint8_t (&sha256)[32],
                                std::uint16_t& port,
                                std::uint8_t (&token)[UPDATE_TOKEN_BYTES]) {
    portENTER_CRITICAL(&this->lock);
    const bool active = this->current.active();

    if (image_bytes == 0U && active) this->cancel = true;
    portEXIT_CRITICAL(&this->lock);

    // A cancel without a running update is accepted and does nothing.
    if (image_bytes == 0U) return REASON_OK;
    if (active) return REASON_UPDATE_ACTIVE;
    if (!UpdateWriter::running_confirmed()) return REASON_INVALID_STATE;
    if (image_bytes > UpdateWriter::capacity()) return REASON_INVALID_PARAM;

    // The socket is made here so that the port is known for the reply.
    const int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);

    if (listener < 0) return REASON_FAILED;

    const int reuse = 1;

    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);

    sockaddr_in address = {};

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = 0U; // the stack picks a free port

    socklen_t address_bytes = sizeof address;

    if (bind(listener, (const sockaddr*) &address, sizeof address) != 0 || listen(listener, 1) != 0
        || getsockname(listener, (sockaddr*) &address, &address_bytes) != 0) {
        ESP_LOGE(TAG, "listener setup failed: errno %d", errno);
        close(listener);
        return REASON_FAILED;
    }

    port = ntohs(address.sin_port);
    esp_fill_random(token, UPDATE_TOKEN_BYTES);

    portENTER_CRITICAL(&this->lock);

    // Checked again under the lock so that claiming the receiver is atomic.
    const bool raced = this->current.active();

    if (!raced) {
        this->cancel = false;
        this->pending_listener = listener;
        std::memcpy(this->pending_token, token, UPDATE_TOKEN_BYTES);
        std::memcpy(this->pending_sha256, sha256, SHA256_BYTES);

        this->current.state = UpdateState::WAITING;
        this->current.received = 0U;
        this->current.image_bytes = image_bytes;
        this->current.error = UpdateError::NONE;
    }
    portEXIT_CRITICAL(&this->lock);

    if (raced) {
        close(listener);
        return REASON_UPDATE_ACTIVE;
    }

    ESP_LOGI(TAG, "update of %u bytes announced on port %u", (unsigned) image_bytes, (unsigned) port);

    this->report();
    xTaskNotifyGive(this->task);
    return REASON_OK;
}

UpdateStatus OtaReceiver::status() const {
    portENTER_CRITICAL(&this->lock);
    const UpdateStatus copy = this->current;
    portEXIT_CRITICAL(&this->lock);

    return copy;
}

void OtaReceiver::task_entry(void* self) {
    ((OtaReceiver*) self)->run();
}

void OtaReceiver::report() {
    if (this->on_progress == nullptr) return;

    this->on_progress(this->status(), this->context);
}

void OtaReceiver::set_state(UpdateState state, UpdateError error) {
    portENTER_CRITICAL(&this->lock);
    this->current.state = state;
    this->current.error = error;
    portEXIT_CRITICAL(&this->lock);

    this->report();
}

bool OtaReceiver::cancelled() const {
    portENTER_CRITICAL(&this->lock);
    const bool value = this->cancel;
    portEXIT_CRITICAL(&this->lock);

    return value;
}

// Reads up to want bytes. Gives up after RECV_TIMEOUT_MS without data, in
// SLICE_MS steps that also look for a cancel. Returns the count or a READ_*
// code.
int OtaReceiver::read_some(int connection, void* out, std::size_t want) {
    int idle_ms = 0;

    for (;;) {
        if (this->cancelled()) return READ_CANCELLED;

        const int count = recv(connection, out, want, 0);

        if (count > 0) return count;
        if (count == 0) return READ_CLOSED;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return READ_CLOSED;

        idle_ms += SLICE_MS;

        if (idle_ms >= RECV_TIMEOUT_MS) return READ_STALLED;
    }
}

UpdateError OtaReceiver::receive(int listener_fd) {
    SocketCloser listener(listener_fd);

    // Wait for the PC's connection.
    int connection_fd = -1;
    int waited_ms = 0;

    while (connection_fd < 0) {
        if (this->cancelled()) return UpdateError::CANCELLED;
        if (waited_ms >= ACCEPT_TIMEOUT_MS) return UpdateError::TIMEOUT;

        fd_set  readable;
        timeval slice = {};

        FD_ZERO(&readable);
        FD_SET(listener.fd, &readable);
        slice.tv_usec = SLICE_MS * 1000;

        const int ready = select(listener.fd + 1, &readable, nullptr, nullptr, &slice);

        waited_ms += SLICE_MS;

        if (ready > 0) connection_fd = accept(listener.fd, nullptr, nullptr);
    }

    SocketCloser connection(connection_fd);

    // Only one connection is taken; a second PC finds the port closed.
    close(listener.fd);
    listener.fd = -1;

    set_receive_timeout(connection.fd, SLICE_MS);

    std::uint8_t  expected_token[UPDATE_TOKEN_BYTES];
    std::uint8_t  expected_sha256[SHA256_BYTES];
    std::uint32_t image_bytes = 0U;

    portENTER_CRITICAL(&this->lock);
    std::memcpy(expected_token, this->pending_token, UPDATE_TOKEN_BYTES);
    std::memcpy(expected_sha256, this->pending_sha256, SHA256_BYTES);
    image_bytes = this->current.image_bytes;
    portEXIT_CRITICAL(&this->lock);

    // The token comes first.
    std::uint8_t token[UPDATE_TOKEN_BYTES];
    std::size_t  token_read = 0U;

    while (token_read < UPDATE_TOKEN_BYTES) {
        const int count = this->read_some(connection.fd, token + token_read, UPDATE_TOKEN_BYTES - token_read);

        if (count == READ_CLOSED) return UpdateError::WRONG_TOKEN;
        if (count < 0) return read_error(count);

        token_read += (std::size_t) count;
    }

    if (!equal_constant_time(token, expected_token, UPDATE_TOKEN_BYTES)) return UpdateError::WRONG_TOKEN;

    this->set_state(UpdateState::RECEIVING, UpdateError::NONE);

    const UpdateError began = this->writer.begin(image_bytes);

    if (began != UpdateError::NONE) return began;

    std::uint32_t received = 0U;
    std::uint32_t reported = 0U;

    while (received < image_bytes) {
        const std::size_t want = std::min<std::size_t>(sizeof this->buffer, image_bytes - received);
        const int         count = this->read_some(connection.fd, this->buffer, want);

        if (count < 0) return read_error(count);

        const UpdateError written = this->writer.write(this->buffer, (std::size_t) count);

        if (written != UpdateError::NONE) return written;

        received += (std::uint32_t) count;

        portENTER_CRITICAL(&this->lock);
        this->current.received = received;
        portEXIT_CRITICAL(&this->lock);

        if (received - reported >= PROGRESS_STEP_BYTES) {
            reported = received;
            this->report();
        }
    }

    // A byte beyond the announced length means the PC and the device disagree
    // on the image; a quiet connection is the normal case.
    set_receive_timeout(connection.fd, TRAILING_WAIT_MS);

    std::uint8_t extra = 0U;

    if (recv(connection.fd, &extra, 1U, 0) > 0) {
        ESP_LOGE(TAG, "data beyond the announced %u bytes", (unsigned) image_bytes);
        return UpdateError::WRONG_LENGTH;
    }

    this->set_state(UpdateState::VERIFYING, UpdateError::NONE);

    return this->writer.finish(expected_sha256);
}

void OtaReceiver::run() {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        portENTER_CRITICAL(&this->lock);
        const int listener = this->pending_listener;

        this->pending_listener = -1;
        portEXIT_CRITICAL(&this->lock);

        if (listener < 0) continue;

        // receive() closes both sockets before it returns, so the final state
        // below is published after the close the PC waits for.
        const UpdateError error = this->receive(listener);

        // A no-op after a finished image; drops a partial one otherwise.
        this->writer.abort();

        if (error == UpdateError::NONE) {
            this->set_state(UpdateState::READY, UpdateError::NONE);
        } else {
            ESP_LOGW(TAG, "update failed: error %u", (unsigned) error);
            this->set_state(UpdateState::FAILED, error);
        }
    }
}

} // namespace c5
