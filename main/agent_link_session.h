#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// A busy history is readable, but only the workstation can grant write access.
typedef enum { SESSION_WRITABLE, SESSION_READ_ONLY, SESSION_RECHECK } session_access_t;

static inline bool session_turn_active(const char *state)
{
    return state && (!strcmp(state, "running") || !strcmp(state, "cancelling") ||
        !strcmp(state, "waiting-on-workstation") || !strcmp(state, "waiting-for-input"));
}

#define SESSION_TURN_CAPACITY 513

static inline const char *session_stop_target(const char *state, const char *turn)
{
    return session_turn_active(state) && strcmp(state, "cancelling") && turn &&
        strlen(turn) < SESSION_TURN_CAPACITY ? turn : "";
}

static inline session_access_t session_access(const char *state)
{
    if (!state) return SESSION_RECHECK;
    if (!strcmp(state, "read-only") || !strcmp(state, "read-only-history") ||
        !strcmp(state, "session-unavailable")) return SESSION_READ_ONLY;
    if (!strcmp(state, "idle") || !strcmp(state, "completed") || !strcmp(state, "cancelled") ||
        !strcmp(state, "failed") || session_turn_active(state)) return SESSION_WRITABLE;
    return SESSION_RECHECK;
}

static inline bool session_denied(const char *error)
{
    return error && (!strcmp(error, "busy") || session_access(error) == SESSION_READ_ONLY);
}

// A definitive rejection invalidates the last write grant. A timeout instead
// requires a receipt check and must not invite another submission.
static inline bool session_refresh_required(const char *error)
{
    return error && (!strcmp(error, "stale-workstation") || session_denied(error));
}

typedef struct {
    unsigned delay_s;
    int64_t next_us;
    bool checking;
} session_retry_t;

static inline void session_retry_schedule(session_retry_t *retry, int64_t now)
{
    // Each history read can start a Codex process on the workstation.
    retry->delay_s = retry->delay_s ? retry->delay_s * 2 : 3;
    if (retry->delay_s > 30) retry->delay_s = 30;
    retry->next_us = now + retry->delay_s * 1000000LL;
    retry->checking = false;
}

static inline bool session_retry_due(const session_retry_t *retry, int64_t now)
{
    return retry->next_us && now >= retry->next_us && !retry->checking;
}
