#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    Y2_SIDE_KEY_NONE = 0,
    Y2_SIDE_KEY_UP = -1,
    Y2_SIDE_KEY_DOWN = 1,
} y2_side_key_action_t;

typedef struct {
    bool initialized;
    bool wait_release;
    int held_dir;
    int64_t next_repeat_us;
} y2_side_keys_t;

#define Y2_SIDE_KEY_UP_MASK (1 << 3)    // PCA9557 P3 (active-low)
#define Y2_SIDE_KEY_DOWN_MASK (1 << 2)  // PCA9557 P2 (active-low)
#define Y2_SIDE_KEY_REPEAT_DELAY_US 450000LL
#define Y2_SIDE_KEY_REPEAT_STEP_US 200000LL

// Decode PCA9557 P3 (top/up) and P2 (bottom/down) physical active-low levels.
static inline bool y2_side_keys_decode(int inputs, int polarity, int direction, bool *up, bool *down)
{
    *up = *down = false;
    if (inputs < 0 || polarity < 0 || direction < 0) return false;
    const int mask = Y2_SIDE_KEY_UP_MASK | Y2_SIDE_KEY_DOWN_MASK;
    if ((direction & mask) != mask) return false;
    const int physical = inputs ^ polarity;
    *up = (physical & Y2_SIDE_KEY_UP_MASK) == 0;
    *down = (physical & Y2_SIDE_KEY_DOWN_MASK) == 0;
    return true;
}

static inline void y2_side_keys_reset(y2_side_keys_t *state)
{
    *state = (y2_side_keys_t){.wait_release = true};
}

static inline y2_side_key_action_t y2_side_keys_update(
    y2_side_keys_t *state, bool valid, bool up, bool down, int64_t now_us)
{
    if (!valid) {
        state->wait_release = true;
        state->held_dir = 0;
        return Y2_SIDE_KEY_NONE;
    }
    const int dir = (up && !down) ? Y2_SIDE_KEY_UP : (down && !up) ? Y2_SIDE_KEY_DOWN : 0;
    if (!state->initialized) {
        state->initialized = true;
        if (up || down) {
            state->wait_release = true;
            return Y2_SIDE_KEY_NONE;
        }
    }
    if (state->wait_release) {
        if (!up && !down) state->wait_release = false;
        state->held_dir = 0;
        return Y2_SIDE_KEY_NONE;
    }
    if (up && down) {
        state->wait_release = true;
        state->held_dir = 0;
        return Y2_SIDE_KEY_NONE;
    }
    if (!dir) {
        state->held_dir = 0;
        return Y2_SIDE_KEY_NONE;
    }
    if (dir != state->held_dir) {
        state->held_dir = dir;
        state->next_repeat_us = now_us + Y2_SIDE_KEY_REPEAT_DELAY_US;
        return (y2_side_key_action_t)dir;
    }
    if (now_us >= state->next_repeat_us) {
        state->next_repeat_us = now_us + Y2_SIDE_KEY_REPEAT_STEP_US;
        return (y2_side_key_action_t)dir;
    }
    return Y2_SIDE_KEY_NONE;
}
