#include "relay_e2ee.h"

#include <string.h>
#include "sodium.h"

enum { NONCE_BYTES = 24, MAC_BYTES = 16, HEADER_BYTES = 42 };
_Static_assert(NONCE_BYTES + MAC_BYTES + HEADER_BYTES == RELAY_FRAME_OVERHEAD, "frame size");

static void put_number(uint8_t *out, size_t length, uint64_t value)
{
    while (length) {
        out[--length] = value & 255;
        value >>= 8;
    }
}

static void transcript_field(crypto_hash_sha256_state *hash, const char *label,
    const void *data, size_t length)
{
    uint8_t size[4];
    put_number(size, sizeof(size), strlen(label));
    crypto_hash_sha256_update(hash, size, sizeof(size));
    crypto_hash_sha256_update(hash, (const uint8_t *)label, strlen(label));
    put_number(size, sizeof(size), length);
    crypto_hash_sha256_update(hash, size, sizeof(size));
    crypto_hash_sha256_update(hash, data, length);
}

#define STRING_FIELD(hash, name, text) transcript_field(hash, name, text, sizeof(text) - 1)

static void transcript_context(crypto_hash_sha256_state *hash, const char *direction,
    const char *host)
{
    char label[64];
    static const char *const names[] = {"protocol", "initiator", "responder", "transport", "relay-host-id"};
    const char *const values[] = {"orca-mobile-e2ee", "mobile", "desktop", "relay", host};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        size_t used = strlen(direction);
        memcpy(label, direction, used);
        memcpy(label + used, ".context.", sizeof(".context.") - 1);
        strcpy(label + used + sizeof(".context.") - 1, names[i]);
        transcript_field(hash, label, values[i], strlen(values[i]));
    }
}

bool relay_e2ee_derive(relay_e2ee_t *state, const char *host, const uint8_t *client_public,
    const uint8_t *client_secret, const uint8_t *server_public, const uint8_t *client_nonce,
    const uint8_t *server_nonce)
{
    uint8_t shared[32];
    if (crypto_box_beforenm(shared, server_public, client_secret) != 0) {
        return false;
    }
    memset(state, 0, sizeof(*state));
    crypto_hash_sha256_state hash;
    crypto_hash_sha256_init(&hash);
    static const uint8_t version[] = {0, 0, 0, 2};
    static const uint8_t framing[] = {0, 0, 0, 1, 0, 0, 0, 2};
    static const uint8_t kinds[] = {0, 0, 0, 2, 0, 0, 0, 4, 't', 'e', 'x', 't',
        0, 0, 0, 6, 'b', 'i', 'n', 'a', 'r', 'y'};
    STRING_FIELD(&hash, "domain", "orca-mobile-e2ee/v2/transcript");
    STRING_FIELD(&hash, "mobile-to-desktop.type", "e2ee_hello");
    transcript_field(&hash, "mobile-to-desktop.version", version, sizeof(version));
    transcript_field(&hash, "mobile-to-desktop.client-public-key", client_public, 32);
    transcript_field(&hash, "mobile-to-desktop.client-nonce", client_nonce, 32);
    transcript_field(&hash, "mobile-to-desktop.capabilities.framing", framing, sizeof(framing));
    transcript_field(&hash, "mobile-to-desktop.capabilities.payload-kinds", kinds, sizeof(kinds));
    transcript_context(&hash, "mobile-to-desktop", host);
    STRING_FIELD(&hash, "desktop-to-mobile.type", "e2ee_ready");
    transcript_field(&hash, "desktop-to-mobile.version", version, sizeof(version));
    transcript_field(&hash, "desktop-to-mobile.desktop-public-key", server_public, 32);
    transcript_field(&hash, "desktop-to-mobile.client-nonce-echo", client_nonce, 32);
    transcript_field(&hash, "desktop-to-mobile.desktop-nonce", server_nonce, 32);
    transcript_field(&hash, "desktop-to-mobile.selection.framing", version, sizeof(version));
    transcript_field(&hash, "desktop-to-mobile.selection.payload-kinds", kinds, sizeof(kinds));
    transcript_context(&hash, "desktop-to-mobile", host);
    crypto_hash_sha256_final(&hash, state->transcript_hash);

    static const char salt_label[] = "orca-mobile-e2ee/v2/salt";
    static const char info_label[] = "orca-mobile-e2ee/v2/session";
    uint8_t salt[32], key[32], expanded[96], info[sizeof(info_label) + 32];
    crypto_hash_sha256_init(&hash);
    crypto_hash_sha256_update(&hash, (const uint8_t *)salt_label, sizeof(salt_label));
    crypto_hash_sha256_update(&hash, client_nonce, 32);
    crypto_hash_sha256_update(&hash, server_nonce, 32);
    crypto_hash_sha256_final(&hash, salt);
    memcpy(info, info_label, sizeof(info_label));
    memcpy(info + sizeof(info_label), state->transcript_hash, 32);
    // HKDF-SHA256 extract and three expand blocks (RFC 5869).
    crypto_auth_hmacsha256(key, shared, sizeof(shared), salt);
    crypto_auth_hmacsha256_state hmac;
    for (uint8_t block = 1; block <= 3; ++block) {
        crypto_auth_hmacsha256_init(&hmac, key, sizeof(key));
        if (block > 1) crypto_auth_hmacsha256_update(&hmac, expanded + (block - 2) * 32, 32);
        crypto_auth_hmacsha256_update(&hmac, info, sizeof(info));
        crypto_auth_hmacsha256_update(&hmac, &block, 1);
        crypto_auth_hmacsha256_final(&hmac, expanded + (block - 1) * 32);
    }
    memcpy(state->send_key, expanded, 32);
    memcpy(state->receive_key, expanded + 32, 32);
    memcpy(state->session_id, expanded + 64, 32);
    sodium_memzero(&hmac, sizeof(hmac));
    sodium_memzero(shared, sizeof(shared));
    sodium_memzero(key, sizeof(key));
    sodium_memzero(expanded, sizeof(expanded));
    return true;
}

static void nonce(const relay_e2ee_t *state, bool inbound, bool binary, uint64_t count, uint8_t *out)
{
    memcpy(out, state->session_id, 12);
    out[12] = 2;
    out[13] = inbound;
    out[14] = binary;
    out[15] = 0;
    put_number(out + 16, 8, count);
}

static void header(const relay_e2ee_t *state, bool inbound, bool binary, uint64_t count, uint8_t *out)
{
    memcpy(out, state->session_id, 32);
    out[32] = inbound;
    out[33] = binary;
    put_number(out + 34, 8, count);
}

bool relay_e2ee_seal(relay_e2ee_t *state, bool binary, const void *data, size_t length,
    uint8_t *frame)
{
    if (state->sent == UINT64_MAX) return false;
    uint8_t *plaintext = frame + NONCE_BYTES + MAC_BYTES;
    nonce(state, false, binary, state->sent, frame);
    header(state, false, binary, state->sent, plaintext);
    memcpy(plaintext + HEADER_BYTES, data, length);
    if (crypto_secretbox_easy(frame + NONCE_BYTES, plaintext, HEADER_BYTES + length,
        frame, state->send_key) != 0) return false;
    ++state->sent;
    return true;
}

uint8_t *relay_e2ee_open(relay_e2ee_t *state, bool binary, uint8_t *frame, size_t length,
    size_t *plaintext_length)
{
    if (length < RELAY_FRAME_OVERHEAD || state->received == UINT64_MAX) return NULL;
    uint8_t expected_nonce[NONCE_BYTES], expected_header[HEADER_BYTES];
    nonce(state, true, binary, state->received, expected_nonce);
    uint8_t *plaintext = frame + NONCE_BYTES + MAC_BYTES;
    if (sodium_memcmp(frame, expected_nonce, sizeof(expected_nonce)) != 0 ||
        crypto_secretbox_open_easy(plaintext, frame + NONCE_BYTES, length - NONCE_BYTES,
            expected_nonce, state->receive_key) != 0) return NULL;
    header(state, true, binary, state->received, expected_header);
    if (sodium_memcmp(plaintext, expected_header, sizeof(expected_header)) != 0) return NULL;
    ++state->received;
    *plaintext_length = length - RELAY_FRAME_OVERHEAD;
    return plaintext + HEADER_BYTES;
}
