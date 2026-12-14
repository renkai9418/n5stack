#include <assert.h>
#include <string.h>
#include "yixing_y2_battery_estimate.h"

static y2_estimator_t state = Y2_ESTIMATOR_INIT;

static y2_estimate_t sample(int seconds, int level, y2_power_state_t power, int expected)
{
    const y2_estimate_t result = y2_update_battery_estimate(&state, level, power, seconds * 1000000LL);
    assert((result.held ? -1 : result.percent) == expected);
    assert((expected < 0) == (result.reason != NULL));
    return result;
}

static void test_history_and_change(void)
{
    // Reproduce the 5% -> invalid charging voltage -> 91% sequence from the Y2 review.
    for (int t = 0; t < 20; ++t) sample(t, 5, Y2_ON_BATTERY, -1);
    sample(20, 5, Y2_ON_BATTERY, 5);
    for (int t = 21; t < 821; ++t) {
        y2_estimate_t r = sample(t, -1, y2_power_state(1, 4455), -1);
        assert(r.percent < 0 && !r.held && !strcmp(r.reason, "voltage-range"));
        assert(r.history_percent == 5 && r.history_age_s == t - 20);
    }
    for (int t = 821; t < 851; ++t) {
        y2_estimate_t r = sample(t, 91, y2_power_state(0, 4055), -1);
        assert(r.percent < 0 && !strcmp(r.reason, "settling"));
    }
    for (int t = 851; t < 860; ++t) {
        y2_estimate_t r = sample(t, 91, Y2_ON_BATTERY, -1);
        assert(r.percent < 0 && !strcmp(r.reason, "checking-change"));
    }
    sample(860, 91, Y2_ON_BATTERY, 91);
    assert(sample(861, -1, Y2_CHARGING, -1).percent < 0);
    // A short ADC failure can show a recent estimate, never an unbounded one.
    state = (y2_estimator_t)Y2_ESTIMATOR_INIT;
    assert(sample(0, -1, Y2_POWER_UNKNOWN, -1).history_percent < 0);
    sample(1, 56, Y2_ON_BATTERY, -1);
    sample(21, 56, Y2_ON_BATTERY, 56);
    for (int t = 22; t < 81; ++t) {
        y2_estimate_t r = sample(t, -1, Y2_POWER_UNKNOWN, -1);
        assert(r.held && r.percent == 56 && r.history_age_s == t - 21);
    }
    y2_estimate_t expired = sample(81, -1, Y2_POWER_UNKNOWN, -1);
    assert(!expired.held && expired.percent < 0 && expired.history_age_s == 60);
    sample(82, 58, Y2_ON_BATTERY, 58);

    // A downward correction of exactly 15 points also requires a stable window.
    sample(83, -1, Y2_CHARGING, -1);
    for (int t = 84; t < 114; ++t) assert(sample(t, 43, Y2_ON_BATTERY, -1).percent < 0);
    for (int t = 114; t <= 122; ++t) sample(t, 43, Y2_ON_BATTERY, -1);
    sample(123, 39, Y2_ON_BATTERY, -1);  // Outside the three-point band.
    for (int t = 124; t < 130; ++t) sample(t, 39, Y2_ON_BATTERY, -1);
    sample(130, -1, Y2_POWER_UNKNOWN, -1);
    for (int t = 131; t < 140; ++t) sample(t, 39, Y2_ON_BATTERY, -1);
    for (int t = 143; t < 152; ++t) {
        sample(t, 39 + t % 4, Y2_ON_BATTERY, -1); // A sampling gap restarts confirmation.
        sample(t, 39, Y2_ON_BATTERY, -1);         // Duplicate timestamps do not count.
    }
    sample(152, 39, Y2_ON_BATTERY, 39);

    // Invalid charging samples cannot preserve a stale internal ramp baseline.
    for (int t = 153; t < 220; ++t) assert(sample(t, -1, Y2_CHARGING, -1).percent < 0);
    for (int t = 220; t < 233; ++t) sample(t, 88, Y2_CHARGING, -1);
    sample(233, 88, Y2_CHARGING, 88);

    // Once rechecking starts, jitter around the 15-point threshold cannot bypass the window.
    sample(234, 73, Y2_ON_BATTERY, -1);
    for (int t = 264; t < 273; ++t) sample(t, 73 + t % 2, Y2_ON_BATTERY, -1);
    sample(273, 74, Y2_ON_BATTERY, 74);
}

int main(int argc, char **argv)
{
    assert(y2_power_state(1, 4451) == Y2_CHARGING);
    assert(y2_power_state(0, 4427) == Y2_USB_IDLE);
    assert(y2_power_state(0, 4001) == Y2_ON_BATTERY);
    assert(y2_power_state(0, 4650) == Y2_POWER_UNKNOWN);
    assert(y2_power_state(-1, 4427) == Y2_POWER_UNKNOWN);
    if (argc > 1 && argv[1][0] == 'r') {
        test_history_and_change();
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'h') {
        sample(0, 96, Y2_ON_BATTERY, -1);
        sample(20, 96, Y2_ON_BATTERY, 96);
        assert(sample(21, -1, Y2_CHARGING, -1).percent < 0);
        assert(sample(22, -1, Y2_POWER_UNKNOWN, -1).percent < 0);
        for (int t = 23; t < 57; t++) {
            y2_estimate_t r = sample(t, -1, Y2_USB_IDLE, -1);
            assert(r.percent < 0 && !strcmp(r.reason, "checking-full"));
        }
        sample(57, -1, Y2_USB_IDLE, 100);
        for (int t = 58; t < 88; t++) {
            assert(sample(t, 96, Y2_ON_BATTERY, -1).percent < 0);
        }
        int percent = 100;
        for (int t = 88; t <= 221; t++) {
            if (t == 118 || t == 149 || t == 180 || t == 211) percent--;
            sample(t, 96, Y2_ON_BATTERY, percent);
        }
        assert(percent == 96);
        // Reconnecting USB without a charging edge must not promote 96 to full.
        for (int t = 222; t < 281; t++) {
            y2_estimate_t r = sample(t, -1, Y2_USB_IDLE, -1);
            assert(r.held && r.percent == 96);
        }
        assert(sample(281, -1, Y2_USB_IDLE, -1).percent < 0);
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'u') {
        for (int t = 0; t < 40; t++) sample(t, -1, Y2_USB_IDLE, -1);
        for (int t = 40; t < 80; t++) sample(t, -1, Y2_CHARGING, -1);
        for (int t = 80; t < 114; t++) sample(t, -1, Y2_USB_IDLE, -1);
        sample(114, -1, Y2_USB_IDLE, 100);
        for (int t = 115; t < 145; t++) sample(t, 88, Y2_ON_BATTERY, -1);
        for (int t = 145; t < 174; t++) sample(t, 88, Y2_ON_BATTERY, 100);
        sample(174, -1, Y2_POWER_UNKNOWN, -1);
        for (int t = 175; t < 205; t++) sample(t, 88, Y2_ON_BATTERY, 100);
        sample(205, 88, Y2_ON_BATTERY, 99);
        for (int t = 206; t < 216; t++) sample(t, 100, Y2_ON_BATTERY, 99);
        for (int t = 216; t < 246; t++) sample(t, 0, Y2_ON_BATTERY, 99);
        sample(246, 0, Y2_ON_BATTERY, 0);
        return 0;
    }
    if (argc > 1) {
        // Charging from power-up: no earlier percentage to use as a baseline.
        for (int t = 0; t < 60; t++) sample(t, -1, 1, -1);
        for (int t = 60; t < 64; t++) sample(t, 98, 1, -1);
        sample(64, 98, 1, 98);
        for (int t = 65; t < 94; t++) sample(t, 100, 1, 98);
        sample(94, 100, 1, 99);
        for (int t = 95; t < 135; t++) sample(t, 100, 1, 99);
        // Charge termination: a transient full reading or an invalid sample
        // cannot confirm completion. Five fresh full readings can.
        for (int t = 135; t < 165; t++) sample(t, 100, 0, -1);
        sample(165, 99, 0, 99);
        for (int t = 166; t < 170; t++) sample(t, 100, 0, 99);
        sample(170, -1, 0, -1);
        for (int t = 171; t < 175; t++) sample(t, 100, 0, 99);
        sample(175, 100, 0, 100);
        for (int t = 176; t < 206; t++) sample(t, 98, 0, 100);
        sample(206, 98, 0, 98);
        for (int t = 207; t < 218; t++) sample(t, 100, 0, 98);
        return 0;
    }
    // Remove one high and one low raw ADC sample, then advance the window.
    assert(y2_filter_battery_adc(2600) == -1);
    assert(y2_filter_battery_adc(0) == -1);
    assert(y2_filter_battery_adc(2500) == -1);
    assert(y2_filter_battery_adc(4095) == -1);
    assert(y2_filter_battery_adc(2400) == 2500);
    assert(y2_filter_battery_adc(2480) == 2460);
    assert(y2_filter_battery_adc(-1) == -1);
    for (int i = 0; i < 4; i++) assert(y2_filter_battery_adc(2500) == -1);
    assert(y2_filter_battery_adc(2500) == 2500);

    sample(0, -1, -1, -1);
    for (int t = 1; t <= 20; t++) sample(t, t < 15 ? 91 : 88, 0, -1);
    sample(21, 88, 0, 88);
    for (int t = 22; t <= 44; t++) sample(t, 86, 0, 88);
    sample(45, 89, 0, 88);
    for (int t = 46; t <= 62; t++) sample(t, 85, 0, 88);
    sample(63, -1, 0, -1);  // A missing value interrupts drop confirmation.
    for (int t = 64; t <= 93; t++) sample(t, 86, 0, 88);
    sample(94, 86, 0, 86);
    sample(95, 89, -1, -1);
    sample(96, 89, 0, 86);  // A status read error alone must not raise SOC.
    sample(97, 100, 1, -1);
    sample(98, 100, -1, -1);
    for (int t = 99; t <= 128; t++) sample(t, 100, 0, -1);
    sample(129, 94, 0, 94);
    for (int t = 130; t < 160; t++) sample(t, 0, 0, 94);
    sample(160, 0, 0, 0);

    // A plug-in voltage step must not immediately lift the previous display.
    for (int t = 161; t < 185; t++) sample(t, 90, 1, -1);
    for (int t = 185; t < 213; t++) sample(t, 90, 1, 0);
    sample(213, -1, 1, -1);
    for (int t = 214; t < 218; t++) sample(t, 90, 1, -1);
    for (int t = 218; t < 247; t++) sample(t, 90, 1, 0);
    sample(247, 90, 1, 1);
    return 0;
}
