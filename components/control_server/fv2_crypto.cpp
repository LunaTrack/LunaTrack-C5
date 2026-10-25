#include "fv2_crypto.hpp"

#include <esp_log.h>
#include <psa/crypto.h>

#include <cstring>

namespace c5::fv2_crypto {

namespace {

constexpr char TAG[] = "fv2_crypto";

constexpr std::size_t LABEL_BYTES = 5U;
constexpr std::size_t DIGEST_BYTES = 32U;

constexpr std::uint8_t LABEL_SESSION_KEY[LABEL_BYTES] = { 'F', 'V', '2', 'S', 'K' };
constexpr std::uint8_t LABEL_CONN_KEY[LABEL_BYTES] = { 'F', 'V', '2', 'C', 'K' };
constexpr std::uint8_t LABEL_DATA_KEY[LABEL_BYTES] = { 'F', 'V', '2', 'D', 'K' };
constexpr std::uint8_t LABEL_HANDSHAKE[LABEL_BYTES] = { 'F', 'V', '2', 'H', 'S' };
constexpr std::uint8_t LABEL_MESSAGE[LABEL_BYTES] = { 'F', 'V', '2', 'M', 'S' };

// HMAC(key, label || first || second). mbedtls 4 keeps mbedtls_md_hmac()
// private, so this goes through the public PSA MAC API with a volatile key
// that lives only for the call. The parts are joined in a stack buffer; the
// largest input is a trailer over a full datagram.
bool labelled_hmac(const std::uint8_t* key,
                   std::size_t         key_bytes,
                   const std::uint8_t (&label)[LABEL_BYTES],
                   const std::uint8_t* first,
                   std::size_t         first_bytes,
                   const std::uint8_t* second,
                   std::size_t         second_bytes,
                   std::uint8_t (&out)[DIGEST_BYTES]) {
    std::uint8_t input[LABEL_BYTES + MAX_MESSAGE_BYTES];

    std::memset(out, 0, sizeof(out));
    if (key_bytes == 0U || first_bytes + second_bytes > MAX_MESSAGE_BYTES) return false;

    std::memcpy(input, label, LABEL_BYTES);
    if (first_bytes != 0U) std::memcpy(input + LABEL_BYTES, first, first_bytes);
    if (second_bytes != 0U) std::memcpy(input + LABEL_BYTES + first_bytes, second, second_bytes);

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t         id = PSA_KEY_ID_NULL;

    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));

    psa_status_t status = psa_import_key(&attributes, key, key_bytes, &id);
    std::size_t  length = 0U;

    if (status == PSA_SUCCESS) {
        status = psa_mac_compute(id,
                                 PSA_ALG_HMAC(PSA_ALG_SHA_256),
                                 input,
                                 LABEL_BYTES + first_bytes + second_bytes,
                                 out,
                                 sizeof(out),
                                 &length);
        psa_destroy_key(id);
    }
    psa_reset_key_attributes(&attributes);

    if (status != PSA_SUCCESS || length != DIGEST_BYTES) {
        wipe(out, sizeof(out));
        return false;
    }
    return true;
}

// Keeps the first 16 bytes of a digest and clears the rest.
template <std::size_t N> void keep_prefix(std::uint8_t (&digest)[DIGEST_BYTES], std::uint8_t (&out)[N]) {
    static_assert(N <= DIGEST_BYTES);
    std::memcpy(out, digest, N);
    wipe(digest, sizeof(digest));
}

bool parse_hex(const char* hex, std::uint8_t* out, std::size_t bytes) {
    auto nibble = [](char letter) -> int {
        if (letter >= '0' && letter <= '9') return letter - '0';
        if (letter >= 'a' && letter <= 'f') return letter - 'a' + 10;
        if (letter >= 'A' && letter <= 'F') return letter - 'A' + 10;
        return -1;
    };

    if (std::strlen(hex) != bytes * 2U) return false;
    for (std::size_t index = 0U; index < bytes; index++) {
        const int high = nibble(hex[2U * index]);
        const int low = nibble(hex[2U * index + 1U]);

        if (high < 0 || low < 0) return false;
        out[index] = (std::uint8_t) ((high << 4) | low);
    }
    return true;
}

bool check(const char* name, const std::uint8_t* actual, const char* expected_hex, std::size_t bytes) {
    std::uint8_t expected[DIGEST_BYTES];

    if (bytes > sizeof(expected) || !parse_hex(expected_hex, expected, bytes) || !equal(actual, expected, bytes)) {
        ESP_LOGE(TAG, "self-test: %s does not match the golden vector", name);
        return false;
    }
    return true;
}

} // namespace

bool session_key(const std::uint8_t* key,
                 std::size_t         key_bytes,
                 const std::uint8_t (&device_id)[DEVICE_ID_BYTES],
                 const std::uint8_t (&session_id)[ID_BYTES],
                 std::uint8_t (&out)[KEY_BYTES]) {
    return labelled_hmac(key, key_bytes, LABEL_SESSION_KEY, device_id, DEVICE_ID_BYTES, session_id, ID_BYTES, out);
}

bool conn_key(const std::uint8_t (&session_key)[KEY_BYTES],
              const std::uint8_t (&c5_nonce)[NONCE_BYTES],
              const std::uint8_t (&pc_nonce)[NONCE_BYTES],
              std::uint8_t (&out)[KEY_BYTES]) {
    return labelled_hmac(session_key, KEY_BYTES, LABEL_CONN_KEY, c5_nonce, NONCE_BYTES, pc_nonce, NONCE_BYTES, out);
}

bool data_key(const std::uint8_t (&conn_key)[KEY_BYTES], std::uint8_t (&out)[DATA_KEY_BYTES]) {
    std::uint8_t digest[DIGEST_BYTES];
    const bool   ok = labelled_hmac(conn_key, KEY_BYTES, LABEL_DATA_KEY, nullptr, 0U, nullptr, 0U, digest);

    keep_prefix(digest, out);
    return ok;
}

bool handshake_trailer(const std::uint8_t* credential,
                       std::size_t         credential_bytes,
                       const std::uint8_t* message,
                       std::size_t         message_bytes,
                       std::uint8_t (&out)[TRAILER_BYTES]) {
    std::uint8_t digest[DIGEST_BYTES];
    const bool   ok = labelled_hmac(credential, credential_bytes, LABEL_HANDSHAKE, message, message_bytes, nullptr, 0U, digest);

    keep_prefix(digest, out);
    return ok;
}

bool message_trailer(const std::uint8_t (&conn_key)[KEY_BYTES],
                     const std::uint8_t* message,
                     std::size_t         message_bytes,
                     std::uint8_t (&out)[TRAILER_BYTES]) {
    std::uint8_t digest[DIGEST_BYTES];
    const bool   ok = labelled_hmac(conn_key, KEY_BYTES, LABEL_MESSAGE, message, message_bytes, nullptr, 0U, digest);

    keep_prefix(digest, out);
    return ok;
}

bool equal(const std::uint8_t* a, const std::uint8_t* b, std::size_t bytes) {
    std::uint8_t difference = 0U;

    for (std::size_t index = 0U; index < bytes; index++) difference |= (std::uint8_t) (a[index] ^ b[index]);
    return difference == 0U;
}

void wipe(void* target, std::size_t bytes) {
    volatile auto* bytes_to_clear = static_cast<volatile std::uint8_t*>(target);

    while (bytes-- != 0U) *bytes_to_clear++ = 0U;
}

bool self_test() {
    // control_golden_vectors.json "inputs", "derived" and message ping_1.
    constexpr char KEY[] = "FV2TESTKEYABCDEFGHJKMNPQRS";

    std::uint8_t device_id[DEVICE_ID_BYTES];
    std::uint8_t session_id[ID_BYTES];
    std::uint8_t c5_nonce_1[NONCE_BYTES];
    std::uint8_t pc_nonce_1[NONCE_BYTES];
    std::uint8_t c5_nonce_2[NONCE_BYTES];
    std::uint8_t pc_nonce_2[NONCE_BYTES];
    std::uint8_t ping_1[12U + 4U];

    parse_hex("0102030405060708", device_id, sizeof(device_id));
    parse_hex("a1a2a3a4a5a6a7a8", session_id, sizeof(session_id));
    parse_hex("000102030405060708090a0b0c0d0e0f", c5_nonce_1, sizeof(c5_nonce_1));
    parse_hex("101112131415161718191a1b1c1d1e1f", pc_nonce_1, sizeof(pc_nonce_1));
    parse_hex("202122232425262728292a2b2c2d2e2f", c5_nonce_2, sizeof(c5_nonce_2));
    parse_hex("303132333435363738393a3b3c3d3e3f", pc_nonce_2, sizeof(pc_nonce_2));
    parse_hex("43c50222000102000000040044332211", ping_1, sizeof(ping_1));

    std::uint8_t session[KEY_BYTES];
    std::uint8_t conn_1[KEY_BYTES];
    std::uint8_t conn_2[KEY_BYTES];
    std::uint8_t data_2[DATA_KEY_BYTES];
    std::uint8_t trailer[TRAILER_BYTES];

    bool ok = session_key((const std::uint8_t*) KEY, sizeof(KEY) - 1U, device_id, session_id, session);

    ok = conn_key(session, c5_nonce_1, pc_nonce_1, conn_1) && ok;
    ok = conn_key(session, c5_nonce_2, pc_nonce_2, conn_2) && ok;
    ok = data_key(conn_2, data_2) && ok;
    ok = message_trailer(conn_1, ping_1, sizeof(ping_1), trailer) && ok;
    if (!ok) ESP_LOGE(TAG, "self-test: PSA HMAC-SHA256 failed");

    ok = check("session_key", session, "3a757bf9bfcfc67d03a6a3081126f330bbc2664d9ae87b0500bef86bc42676b3", KEY_BYTES) && ok;
    ok = check("conn_key_1", conn_1, "6585887a9fe60098f865bb6ccfc94e40bacc95e66b64dce783e98db14e2d223c", KEY_BYTES) && ok;
    ok = check("conn_key_2", conn_2, "57e31d56e739d92f2260380023e39f6928585125d305cc04fd9a954b3cdba91d", KEY_BYTES) && ok;
    ok = check("data_key_2", data_2, "0fd6b8ce99e9cc7aa6094cfd6e908da8", DATA_KEY_BYTES) && ok;
    ok = check("ping_1 trailer", trailer, "05b26571585621a302005eb002c7eee7", TRAILER_BYTES) && ok;
    return ok;
}

} // namespace c5::fv2_crypto
