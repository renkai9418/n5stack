#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RELAY_KEY_BYTES 32
#define RELAY_FRAME_OVERHEAD 82

typedef struct {
    uint8_t send_key[32], receive_key[32], session_id[32], transcript_hash[32];
    uint64_t sent, received;
} relay_e2ee_t;

bool relay_e2ee_derive(relay_e2ee_t *state, const char *host, const uint8_t *client_public,
    const uint8_t *client_secret, const uint8_t *server_public, const uint8_t *client_nonce,
    const uint8_t *server_nonce);
bool relay_e2ee_seal(relay_e2ee_t *state, bool binary, const void *data, size_t length,
    uint8_t *frame);
uint8_t *relay_e2ee_open(relay_e2ee_t *state, bool binary, uint8_t *frame, size_t length,
    size_t *plaintext_length);
