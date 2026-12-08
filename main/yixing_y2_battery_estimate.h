#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    Y2_POWER_UNKNOWN = -1,
    Y2_ON_BATTERY,
    Y2_CHARGING,
    Y2_USB_IDLE
} y2_power_state_t;

int y2_filter_battery_adc(int raw);
y2_power_state_t y2_power_state(int charging, int millivolts);
// A negative result means that no new SOC is available from these samples.
int y2_update_battery_estimate(int level, y2_power_state_t power, int last_known, int64_t now_us, int *held);
