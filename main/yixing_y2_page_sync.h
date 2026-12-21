#pragma once

#include <stdbool.h>
#include <stdint.h>

// One foreground page, one sequence of idempotent reads. The caller serializes
// access with the display lock. A transport timeout is still owned by its seq.
typedef struct {
    int64_t due_us, started_us, last_ok_us;
    unsigned retries;
} y2_page_sync_t;

typedef struct {
    bool pending, legacy;
    unsigned retry_ms;
} y2_page_observation_t;

static inline void y2_page_begin(y2_page_sync_t *sync, int64_t now)
{
    *sync = (y2_page_sync_t){.started_us = now, .last_ok_us = sync->last_ok_us};
}

static inline bool y2_page_complete(y2_page_sync_t *sync, int64_t now,
    y2_page_observation_t result, unsigned periodic_s)
{
    static const unsigned retry_ms[] = {1000, 3000, 8000};
    sync->due_us = 0;
    if (!result.pending && (!result.legacy || sync->retries)) {
        *sync = (y2_page_sync_t){.last_ok_us = now, .due_us = periodic_s ? now + periodic_s * 1000000LL : 0};
        return true;
    }

    // Allow a fresh retry window after a slow initial read. Do not keep a
    // page alive forever in the face of repeated timeouts or server backoff.
    if (!sync->retries) sync->started_us = now;
    if (sync->retries >= sizeof(retry_ms) / sizeof(*retry_ms)) return false;
    unsigned delay = retry_ms[sync->retries];
    if (result.retry_ms > delay) delay = result.retry_ms;
    int64_t next = now + delay * 1000LL;
    if (next - sync->started_us > 25000000) return false;
    sync->retries++;
    sync->due_us = next;
    return true;
}
