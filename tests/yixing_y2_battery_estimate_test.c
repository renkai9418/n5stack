#include <assert.h>
#include "yixing_y2_battery_estimate.h"

static void sample(int seconds, int level, y2_power_state_t charging, int expected)
{
    static int last_known = -1;
    int held;
    int result = y2_update_battery_estimate(level, charging, last_known, seconds * 1000000LL, &held);
    assert(result == expected);
    if (result >= 0) last_known = result;
}

int main(int argc, char **argv)
{
    assert(y2_power_state(1, 4451) == Y2_CHARGING);
    assert(y2_power_state(0, 4427) == Y2_USB_IDLE);
    assert(y2_power_state(0, 4001) == Y2_ON_BATTERY);
    assert(y2_power_state(0, 4650) == Y2_POWER_UNKNOWN);
    assert(y2_power_state(-1, 4427) == Y2_POWER_UNKNOWN);
    if (argc > 1 && argv[1][0] == 'h') {
        int held;
        assert(y2_update_battery_estimate(-1, Y2_CHARGING, 96, 0, &held) == -1 && held == 96);
        assert(y2_update_battery_estimate(-1, Y2_POWER_UNKNOWN, 96, 500000, &held) == -1 && held == 96);
        for (int t = 1; t < 35; t++) {
            assert(y2_update_battery_estimate(-1, Y2_USB_IDLE, 96, t * 1000000LL, &held) == -1);
            assert(held == 96);
        }
        assert(y2_update_battery_estimate(-1, Y2_USB_IDLE, 96, 35000000, &held) == 100 && held < 0);
        assert(y2_update_battery_estimate(-1, Y2_POWER_UNKNOWN, 100, 35500000, &held) == -1 && held == 100);
        for (int t = 36; t < 66; t++) {
            assert(y2_update_battery_estimate(96, Y2_ON_BATTERY, 100, t * 1000000LL, &held) == -1);
            assert(held == 100);
        }
        int percent = 100;
        for (int t = 66; t <= 199; t++) {
            int next = y2_update_battery_estimate(96, Y2_ON_BATTERY, percent, t * 1000000LL, &held);
            if (t == 96 || t == 127 || t == 158 || t == 189) percent--;
            assert(next == percent && held < 0);
        }
        assert(percent == 96);
        // Reconnecting USB without a charging edge must not promote 96 to full.
        for (int t = 200; t <= 245; t++) {
            assert(y2_update_battery_estimate(-1, Y2_USB_IDLE, 96, t * 1000000LL, &held) == -1);
            assert(held == 96);
        }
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
