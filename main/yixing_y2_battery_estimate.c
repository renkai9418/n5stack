#include "yixing_y2_battery_estimate.h"

#include <stdlib.h>

#define SAMPLE_COUNT 5
#define BOOT_SETTLE_US 20000000LL
#define UNPLUG_SETTLE_US 30000000LL
#define CONFIRM_DROP_US 30000000LL
#define P4_MASK (1 << 4)
#define HISTORY_TTL_US 60000000LL
#define LARGE_CHANGE 15
#define CHECK_SAMPLES 10
#define CHECK_SPREAD 3
#define CHECK_MIN_INTERVAL_US 750000LL
#define CHECK_MAX_INTERVAL_US 2000000LL

// Called exactly once per battery timer tick, before calibration.
int y2_filter_battery_adc(int raw)
{
    static int samples[SAMPLE_COUNT];
    static unsigned count, next;
    if (raw < 0 || raw > 4095) {
        count = next = 0;
        return -1;
    }
    samples[next] = raw;
    next = (next + 1) % SAMPLE_COUNT;
    if (count < SAMPLE_COUNT) count++;
    if (count < SAMPLE_COUNT) return -1;

    int low = samples[0], high = samples[0], sum = 0;
    for (unsigned i = 0; i < SAMPLE_COUNT; i++) {
        if (samples[i] < low) low = samples[i];
        if (samples[i] > high) high = samples[i];
        sum += samples[i];
    }
    return (sum - low - high) / (SAMPLE_COUNT - 2);
}

void y2_charge_sample(y2_charge_signal_t *s, int inputs, int polarity, int direction, int64_t now_us)
{
    const bool read_ok = inputs >= 0 && polarity >= 0 && direction >= 0;
    const bool valid = read_ok && (direction & P4_MASK);
    const int current = valid ? (((inputs ^ polarity) & P4_MASK) == 0) : -1;
    const int64_t elapsed = now_us - s->last_us;
    // Only an input with the same physical level and configuration on two
    // successive ticks is usable. Never latch a previous result through chatter.
    if (!read_ok) s->errors++;
    if (!valid || current != s->candidate || ((polarity ^ s->polarity) & P4_MASK) ||
        s->last_us < 0 || elapsed < 0 || elapsed > CHECK_MAX_INTERVAL_US) {
        s->consecutive = valid ? 1 : 0;
        s->charging = -1;
    } else if (elapsed < CHECK_MIN_INTERVAL_US) {
        return;
    } else {
        if (s->consecutive < 65535) s->consecutive++;
        s->charging = current;
        s->confirmed_us = now_us;
    }
    s->inputs = inputs;
    s->polarity = polarity;
    s->direction = direction;
    s->candidate = current;
    s->last_us = now_us;
}

y2_power_state_t y2_power_state(int charging, int millivolts, bool usb_host)
{
    if (charging < 0) return Y2_POWER_UNKNOWN;
    // The supplier board measured 4415..4477 mV on external power. A USB host
    // is positive evidence only: a wall charger need not enumerate.
    const bool external = usb_host || (millivolts >= 4350 && millivolts <= 4550);
    if (external) return charging ? Y2_CHARGING : Y2_USB_IDLE;
    if (charging) return Y2_POWER_UNCONFIRMED;
    if (millivolts < 2500 || millivolts > 4260) return Y2_POWER_UNKNOWN;
    return Y2_ON_BATTERY;
}

// Use the filtered instantaneous curve, never the 30 s smoothed percentage.
// This is a UI warning with hysteresis, not an electrical cutoff.
bool y2_low_voltage(y2_low_alarm_t *alarm, int level, int64_t now_us)
{
    const int64_t elapsed = now_us - alarm->last_us;
    if (elapsed > CHECK_MAX_INTERVAL_US || elapsed < 0) alarm->count = 0;
    if (level < 0 || (alarm->active ? level < 15 : level > 10)) {
        alarm->count = 0;
    } else if (alarm->count && elapsed < CHECK_MIN_INTERVAL_US) {
        return alarm->active;
    } else if (++alarm->count == 3) {
        alarm->active = !alarm->active;
        alarm->count = 0;
    }
    alarm->last_us = now_us;
    return alarm->active;
}

// Shed display/RF load below ~20% on battery (hysteresis 20% -> 25%) to prevent
// voltage-sag I2C/touch lockups when cell internal resistance rises.
bool y2_low_power_mode(bool current, int level, bool low_alarm, y2_power_state_t power, bool usb_host)
{
    if (usb_host || power != Y2_ON_BATTERY) return false;
    if (low_alarm) return true;
    if (level < 0) return current;
    if (!current && level <= 20) return true;
    if (current && level >= 25) return false;
    return current;
}

// Clean software cutoff after 10 consecutive 1 Hz battery readings <= 3380 mV
// (below the 0% 3400 mV floor), avoiding brownout hangs during deep discharge.
bool y2_critical_voltage(y2_low_alarm_t *critical, int millivolts, y2_power_state_t power, bool usb_host, int64_t now_us)
{
    const int64_t elapsed = now_us - critical->last_us;
    if (elapsed > CHECK_MAX_INTERVAL_US || elapsed < 0) critical->count = 0;
    if (usb_host || power != Y2_ON_BATTERY || millivolts < 2500 || millivolts > 3380) {
        critical->count = 0;
        critical->active = false;
    } else if (critical->count && elapsed < CHECK_MIN_INTERVAL_US) {
        return critical->active;
    } else if (++critical->count >= 10) {
        critical->count = 10;
        critical->active = true;
    }
    critical->last_us = now_us;
    return critical->active;
}

static void reset_confirmation(y2_estimator_t *state)
{
    state->full_samples = 0;
    state->check_count = 0;
    state->drop_since_us = -1;
}

// New baselines far from the previous reading need a cluster of fresh 1 Hz samples.
// A gap or an outlier restarts the window. Repeated UI redraws do not count.
static bool change_confirmed(y2_estimator_t *state, int level, int64_t now_us)
{
    const int64_t elapsed = now_us - state->check_us;
    if (!state->check_count || elapsed > CHECK_MAX_INTERVAL_US || level < state->check_high - CHECK_SPREAD ||
        level > state->check_low + CHECK_SPREAD) {
        state->check_low = state->check_high = level;
        state->check_count = 1;
    } else {
        if (elapsed < CHECK_MIN_INTERVAL_US) return false;
        if (level < state->check_low) state->check_low = level;
        if (level > state->check_high) state->check_high = level;
        ++state->check_count;
    }
    state->check_us = now_us;
    return state->check_count >= CHECK_SAMPLES;
}

static bool history_fresh(const y2_estimator_t *state, int64_t now_us)
{
    const int64_t age = now_us - state->last_us;
    return state->last_percent >= 0 && age >= 0 && age < HISTORY_TTL_US;
}

static y2_estimate_t pending(const y2_estimator_t *state, int64_t now_us, const char *reason, bool allow_hold)
{
    const int64_t age = now_us - state->last_us;
    const bool held = allow_hold && history_fresh(state, now_us);
    return (y2_estimate_t){
        .percent = held ? state->last_percent : -1, .held = held, .reason = reason,
        .history_percent = state->last_percent, .history_age_s = state->last_percent < 0 ? -1 : (int)(age / 1000000),
    };
}

static y2_estimate_t accept(y2_estimator_t *state, int percent, int64_t now_us)
{
    state->last_percent = percent;
    state->last_us = now_us;
    state->need_baseline = false;
    state->check_count = 0;
    return (y2_estimate_t){.percent = percent, .history_percent = percent};
}

y2_estimate_t y2_update_battery_estimate(y2_estimator_t *state, int level, y2_power_state_t power, int64_t now_us)
{
    const int last = state->last_percent;
    const bool fresh = history_fresh(state, now_us);
    if (!fresh) state->need_baseline = true;
    if (power == Y2_POWER_UNKNOWN) {
        reset_confirmation(state);
        return pending(state, now_us, "power-unknown", state->previous == Y2_ON_BATTERY && !state->need_baseline);
    }
    if (power != state->previous) {
        const bool leaving_usb = state->previous != Y2_POWER_UNKNOWN && state->previous != Y2_ON_BATTERY;
        state->can_confirm_full = power == Y2_ON_BATTERY;
        state->settle_until_us = now_us + (leaving_usb ? UNPLUG_SETTLE_US : BOOT_SETTLE_US);
        state->need_baseline = true;
        reset_confirmation(state);
        state->previous = power;
    }
    // No calibrated state-of-charge curve under external power. An inactive
    // charge line may also mean termination, unplug or an interrupted charger.
    if (power != Y2_ON_BATTERY) {
        if (power == Y2_POWER_UNCONFIRMED) return pending(state, now_us, "power-unconfirmed", true);
        return pending(state, now_us, power == Y2_CHARGING ? "charging" : "usb-idle", false);
    }
    if (level < 0 || now_us < state->settle_until_us) {
        reset_confirmation(state);
        const bool hold = power == Y2_ON_BATTERY && !state->need_baseline;
        return pending(state, now_us, level < 0 ? "voltage-range" : "settling", hold);
    }

    // Expired history can trigger rechecking but never supplies the new percentage.
    if (state->need_baseline && last >= 0 && (state->check_count || abs(level - last) >= LARGE_CHANGE)) {
        if (!change_confirmed(state, level, now_us)) return pending(state, now_us, "checking-change", false);
    }
    // Require a settled battery-only window. A later rebound cannot promote
    // a discharging cell to full.
    int displayed = state->need_baseline ? -1 : last;
    if (level < 99) state->can_confirm_full = false;
    if (level == 100 && state->can_confirm_full) {
        if (++state->full_samples == SAMPLE_COUNT) {
            displayed = 100;
            state->can_confirm_full = false;
        }
    } else {
        state->full_samples = 0;
    }
    if (level == 100 && displayed != 100) level = 99;
    if (displayed < 0) {
        displayed = level;
    } else if (level >= displayed) {
        state->drop_since_us = -1;
    } else if (state->drop_since_us < 0) {
        state->drop_since_us = now_us;
        state->highest_during_drop = level;
    } else {
        if (level > state->highest_during_drop) state->highest_during_drop = level;
        if (now_us - state->drop_since_us >= CONFIRM_DROP_US) {
            displayed = state->highest_during_drop;
            state->drop_since_us = -1;
        }
    }
    return accept(state, displayed, now_us);
}
