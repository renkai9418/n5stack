#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum { Y2_TOUCH_UP, Y2_TOUCH_DOWN, Y2_TOUCH_INVALID } y2_touch_state_t;

// One FT6336 transaction from TD_STATUS through the first contact's YL.
static inline y2_touch_state_t y2_touch_decode(const uint8_t data[5], int *x, int *y)
{
    if (data[0] == 0) return Y2_TOUCH_UP;
    if (data[0] > 2 || (data[1] >> 6) == 3) return Y2_TOUCH_INVALID;
    if ((data[1] >> 6) == 1) return Y2_TOUCH_UP;
    *x = ((data[1] & 15) << 8) | data[2];
    *y = ((data[3] & 15) << 8) | data[4];
    return *x < 240 && *y < 320 ? Y2_TOUCH_DOWN : Y2_TOUCH_INVALID;
}
