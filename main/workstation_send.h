#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define REQUEST_ID_CAPACITY 47

static inline bool operation_id_valid(const char *id)
{
    return id && strlen(id) == REQUEST_ID_CAPACITY - 1 && id[13] == '-' &&
        strspn(id, "0123456789") == 13 && strspn(id + 14, "0123456789abcdef") == 32;
}

// The queue producer and network task access this only under send_lock.
// A timeout wins either before dispatch (no POST) or after publication of the ID.
typedef struct {
    uint32_t seq;
    char id[REQUEST_ID_CAPACITY];
} send_gate_t;

static inline bool send_publish(send_gate_t *gate, uint32_t seq, const char *id)
{
    if (!seq || gate->seq != seq || gate->id[0] || strlen(id) != sizeof(gate->id) - 1) return false;
    memcpy(gate->id, id, sizeof(gate->id));
    return true;
}

static inline bool send_close(send_gate_t *gate, uint32_t seq, char *id)
{
    if (!seq || gate->seq != seq) return false;
    const bool dispatched = gate->id[0] != '\0';
    if (id) memcpy(id, gate->id, sizeof(gate->id));
    *gate = (send_gate_t){0};
    return dispatched;
}

typedef enum { SEND_UNKNOWN, SEND_ACCEPTED, SEND_FAILED } send_outcome_t;

static inline send_outcome_t send_outcome(const char *expected, const char *received,
                                         const char *state)
{
    if (!expected[0] || !received || strcmp(expected, received) || !state) return SEND_UNKNOWN;
    if (!strcmp(state, "accepted")) return SEND_ACCEPTED;
    if (!strcmp(state, "failed")) return SEND_FAILED;
    return SEND_UNKNOWN;
}
