#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    Y2_POWER_UNKNOWN = -1,
    Y2_ON_BATTERY,
    Y2_CHARGING,
    Y2_USB_IDLE,
    Y2_POWER_UNCONFIRMED
} y2_power_state_t;

int y2_filter_battery_adc(int raw);
y2_power_state_t y2_power_state(int charging, int millivolts, bool usb_host);

typedef struct {
    int inputs, polarity, direction; // Raw registers, -1 on read error.
    int candidate, charging;
    unsigned consecutive, errors;
    int64_t last_us, confirmed_us;
} y2_charge_signal_t;

#define Y2_CHARGE_INIT { .inputs = -1, .polarity = -1, .direction = -1, .candidate = -1, \
    .charging = -1, .last_us = -1, .confirmed_us = -1 }
void y2_charge_sample(y2_charge_signal_t *signal, int inputs, int polarity, int direction, int64_t now_us);

typedef struct {
    bool active;
    unsigned count;
    int64_t last_us;
} y2_low_alarm_t;

bool y2_low_voltage(y2_low_alarm_t *alarm, int level, int64_t now_us);
bool y2_low_power_mode(bool current, int level, bool low_alarm, y2_power_state_t power, bool usb_host);
bool y2_critical_voltage(y2_low_alarm_t *critical, int millivolts, y2_power_state_t power, bool usb_host, int64_t now_us);

// History is scoped to this boot. Only accepted measurements refresh its age.
typedef struct {
    y2_power_state_t previous;
    int last_percent;
    int64_t last_us, settle_until_us, drop_since_us;
    int highest_during_drop;
    unsigned full_samples;
    bool can_confirm_full, need_baseline;
    int check_low, check_high;
    unsigned check_count;
    int64_t check_us;
} y2_estimator_t;

#define Y2_ESTIMATOR_INIT { .previous = Y2_POWER_UNKNOWN, .last_percent = -1, .drop_since_us = -1 }

typedef struct {
    int percent;             // -1 when the header must not show a number.
    bool held;
    int history_percent;
    int history_age_s;
    const char *reason;      // NULL for a current estimate.
} y2_estimate_t;

y2_estimate_t y2_update_battery_estimate(y2_estimator_t *state, int level, y2_power_state_t power, int64_t now_us);
