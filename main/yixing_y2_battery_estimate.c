#include "yixing_y2_battery_estimate.h"

#include <stdlib.h>

#define SAMPLE_COUNT 5
#define BOOT_SETTLE_US 20000000LL
#define UNPLUG_SETTLE_US 30000000LL
#define CONFIRM_DROP_US 30000000LL
#define CHARGE_RISE_SAMPLES 30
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

y2_power_state_t y2_power_state(int charging, int millivolts)
{
    if (charging < 0) return Y2_POWER_UNKNOWN;
    if (charging) return Y2_CHARGING;
    // On the supplier Y2 this ADC band was observed with USB attached
    // (4415..4477 mV observed). Do not map it through the cell's SOC curve.
    if (millivolts >= 4350 && millivolts <= 4550) return Y2_USB_IDLE;
    if (millivolts < 0 || millivolts > 4200) return Y2_POWER_UNKNOWN;
    return Y2_ON_BATTERY;
}

static void reset_confirmation(y2_estimator_t *state)
{
    state->full_samples = state->charge_valid_samples = state->charge_rise_samples = 0;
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
    if (!fresh) {
        state->need_baseline = true;
        state->settling_from_full = false;
    }
    if (power == Y2_POWER_UNKNOWN) {
        reset_confirmation(state);
        return pending(state, now_us, "power-unknown", state->previous == Y2_ON_BATTERY && !state->need_baseline);
    }
    if (power != state->previous) {
        const bool leaving_usb = state->previous == Y2_CHARGING || state->previous == Y2_USB_IDLE;
        state->settling_from_full = power == Y2_ON_BATTERY && state->previous == Y2_USB_IDLE &&
            fresh && last == 100;
        state->can_confirm_full = (power == Y2_ON_BATTERY && !state->settling_from_full) ||
            (power == Y2_USB_IDLE && (state->previous == Y2_CHARGING || (fresh && last == 100)));
        state->settle_until_us = now_us + (leaving_usb ? UNPLUG_SETTLE_US : BOOT_SETTLE_US);
        state->need_baseline = power != Y2_CHARGING || !fresh || last == 100;
        reset_confirmation(state);
        state->previous = power;
    }
    if (power == Y2_USB_IDLE) {
        if (state->can_confirm_full && now_us >= state->settle_until_us && ++state->full_samples >= SAMPLE_COUNT) {
            state->full_samples = SAMPLE_COUNT;
            return accept(state, 100, now_us);
        }
        return pending(state, now_us, state->can_confirm_full ? "checking-full" : "usb-idle", !state->can_confirm_full);
    }
    if (level < 0 || now_us < state->settle_until_us) {
        reset_confirmation(state);
        const bool hold = power == Y2_ON_BATTERY && !state->need_baseline;
        return pending(state, now_us, level < 0 ? "voltage-range" : "settling", hold);
    }

    if (power == Y2_CHARGING) {
        if (level > 99) level = 99;
        if (state->charge_valid_samples < SAMPLE_COUNT) ++state->charge_valid_samples;
        if (state->charge_valid_samples < SAMPLE_COUNT) return pending(state, now_us, "checking-charge", false);
    }
    // Expired history can trigger rechecking but never supplies the new percentage.
    if (state->need_baseline && last >= 0 && (state->check_count || abs(level - last) >= LARGE_CHANGE)) {
        if (!change_confirmed(state, level, now_us)) return pending(state, now_us, "checking-change", false);
        state->settling_from_full = false;
    }

    if (power == Y2_CHARGING) {
        int displayed = state->need_baseline ? level : last;
        if (level <= displayed) {
            state->charge_rise_samples = 0;
        } else if (++state->charge_rise_samples >= CHARGE_RISE_SAMPLES) {
            displayed++;
            state->charge_rise_samples = 0;
        }
        return accept(state, displayed, now_us);
    }

    // P4 also goes inactive when USB is unplugged. Require a full-voltage
    // window after settling, and never promote a later discharge rebound.
    int displayed = state->need_baseline && !state->settling_from_full ? -1 : last;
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
            // Smooth small corrections after a full charge, but never mask a confirmed empty battery.
            if (state->settling_from_full && state->highest_during_drop > 0 &&
                state->highest_during_drop < displayed - 1) {
                displayed--;
            } else {
                displayed = state->highest_during_drop;
                state->settling_from_full = false;
            }
            state->drop_since_us = -1;
        }
    }
    return accept(state, displayed, now_us);
}
