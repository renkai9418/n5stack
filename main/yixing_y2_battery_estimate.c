#include "yixing_y2_battery_estimate.h"

#include <stdbool.h>

#define SAMPLE_COUNT 5
#define BOOT_SETTLE_US 20000000LL
#define UNPLUG_SETTLE_US 30000000LL
#define CONFIRM_DROP_US 30000000LL
#define CHARGE_RISE_SAMPLES 30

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

int y2_update_battery_estimate(int level, y2_power_state_t power, int last_known, int64_t now_us, int *held)
{
    static y2_power_state_t previous = Y2_POWER_UNKNOWN;
    static int displayed = -1, highest_during_drop;
    static int64_t settle_until_us, drop_since_us = -1;
    static unsigned charge_valid_samples, charge_rise_samples, full_samples;
    static bool can_confirm_full;
    static bool hold_during_confirmation;
    static bool settling_from_full;
    const int previous_percent = last_known == 100 ? 99 : last_known;
    // A saved value can bridge a power transition but never qualifies a new sample.
    *held = last_known;
    if (power == Y2_POWER_UNKNOWN) {
        if (previous == Y2_CHARGING || hold_during_confirmation) *held = previous_percent;
        full_samples = charge_valid_samples = charge_rise_samples = 0;
        drop_since_us = -1;
        return -1;
    }
    if (power != previous) {
        settling_from_full = power == Y2_ON_BATTERY && previous == Y2_USB_IDLE && displayed == 100;
        can_confirm_full = (power == Y2_ON_BATTERY && !settling_from_full) ||
            (power == Y2_USB_IDLE && (previous == Y2_CHARGING || last_known == 100));
        hold_during_confirmation = power == Y2_USB_IDLE && previous == Y2_CHARGING;
        const bool leaving_usb = previous == Y2_CHARGING || previous == Y2_USB_IDLE;
        settle_until_us = now_us + (leaving_usb ? UNPLUG_SETTLE_US : BOOT_SETTLE_US);
        full_samples = charge_valid_samples = charge_rise_samples = 0;
        drop_since_us = -1;
        if (!settling_from_full) displayed = power == Y2_CHARGING ? last_known : -1;
        previous = power;
    }
    if (power == Y2_USB_IDLE) {
        if (can_confirm_full && now_us >= settle_until_us && ++full_samples >= SAMPLE_COUNT) {
            full_samples = SAMPLE_COUNT;
            hold_during_confirmation = false;
            *held = -1;
            displayed = 100;
            return displayed;
        }
        if (hold_during_confirmation) *held = previous_percent;
        return -1;
    }
    if (power == Y2_CHARGING) *held = previous_percent;
    if (level < 0 || now_us < settle_until_us) {
        full_samples = 0;
        drop_since_us = -1;
        charge_valid_samples = charge_rise_samples = 0;
        return -1;
    }
    if (power == Y2_CHARGING) {
        if (charge_valid_samples < SAMPLE_COUNT) charge_valid_samples++;
        if (charge_valid_samples < SAMPLE_COUNT) return -1;
        if (level > 99) level = 99;
        if (displayed < 0 || displayed > 99) displayed = level;
        if (level <= displayed) {
            charge_rise_samples = 0;
        } else if (++charge_rise_samples >= CHARGE_RISE_SAMPLES) {
            displayed++;
            charge_rise_samples = 0;
        }
        *held = -1;
        return displayed;
    }
    // P4 also goes inactive when USB is unplugged. Require a full-voltage
    // window after settling, and never promote a later discharge rebound.
    if (level < 99) can_confirm_full = false;
    if (level == 100 && can_confirm_full) {
        if (++full_samples == SAMPLE_COUNT) {
            displayed = 100;
            can_confirm_full = false;
        }
    } else {
        full_samples = 0;
    }
    if (level == 100 && displayed != 100) level = 99;
    if (displayed < 0) {
        displayed = level;
    } else if (level >= displayed) {
        drop_since_us = -1;
    } else if (drop_since_us < 0) {
        drop_since_us = now_us;
        highest_during_drop = level;
    } else {
        if (level > highest_during_drop) highest_during_drop = level;
        if (now_us - drop_since_us >= CONFIRM_DROP_US) {
            // Reconcile a USB-confirmed full reading one point per window.
            // A confirmed empty battery takes precedence over display smoothing.
            if (settling_from_full && highest_during_drop > 0 && highest_during_drop < displayed - 1) {
                displayed--;
            } else {
                displayed = highest_during_drop;
                settling_from_full = false;
            }
            drop_since_us = -1;
        }
    }
    *held = -1;
    return displayed;
}
