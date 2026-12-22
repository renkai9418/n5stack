#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "es3c40p_voice.h"

// Prefer a pause after 6 s. Even with the 20 ms Opus tail, stay under 8 s.
#define NOTE_MAX_FRAMES 132U
typedef struct {
    uint32_t floor, min_power, peak_power;
    unsigned active_until;
} note_boundary_t;

static inline bool note_end_frame(note_boundary_t *state, unsigned frame, const int16_t *pcm, unsigned count)
{
    int32_t dc = 0;
    for (unsigned i = 0; i < count; ++i) dc += pcm[i];
    dc /= (int32_t)count;
    uint32_t sum = 0;
    uint64_t squares = 0;
    for (unsigned i = 0; i < count; ++i) {
        int delta = (int)pcm[i] - dc;
        sum += delta < 0 ? -delta : delta;
        squares += (int32_t)pcm[i] * pcm[i];
    }
    const uint32_t power = squares / count;
    if (frame == 1 || power < state->min_power) state->min_power = power;
    if (power > state->peak_power) state->peak_power = power;
    const uint32_t level = sum / count;
    if (frame == 1 || level < state->floor) state->floor = level;
    if (level > state->floor + state->floor / 2 + 5) state->active_until = frame + 6;
    return frame >= NOTE_MAX_FRAMES || (frame >= 100 && frame >= state->active_until);
}

static inline bool note_steady_noise(const note_boundary_t *state, unsigned samples)
{
    // Use all real microphone frames, including the partial tail but not codec padding.
    return samples >= 16000 && state->peak_power < 32 * 32 &&
        state->peak_power * 100 <= state->min_power * 180;
}
