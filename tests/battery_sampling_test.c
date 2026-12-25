// Production PCA9557 / ADC sampling, display snapshot and diagnostic ring.
// Only the bus, clock, voltage calibration and host presence are simulated.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "yixing_y2_battery_estimate.h"
#include "yixing_y2_keys.h"

#define CONFIG_MAGEAI_YIXING_Y2 1
#define ESP_OK 0
#define ESP_ERR_TIMEOUT 263
#define vTaskDelay(t) (++adc_delays)
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define esp_timer_get_time() (seconds * 1000000LL)
#define usb_serial_jtag_is_connected() usb_present
#define adc_oneshot_read(a,b,c) fake_adc_read((c))
#define adc_cali_raw_to_voltage(a,b,c) (*(c)=(b),cal_error)
static int charge_expander=1, adc=1, calibration=1;
static bool usb_present, bus_error, adc_error, cal_error;
static int seconds, pin_mv, input=16, polarity, direction=16;
static int adc_timeouts, adc_delays, i2c_recover_calls;
static int board_y2_i2c_recover(void)
{
    ++i2c_recover_calls;
    return ESP_OK;
}
static int fake_adc_read(int *c)
{
    if (adc_timeouts > 0) {
        --adc_timeouts;
        return ESP_ERR_TIMEOUT;
    }
    *c = pin_mv;
    return adc_error;
}
static bool add_expander(void) { return true; }

static int i2c_master_transmit_receive(int handle, const uint8_t *reg, int n, uint8_t *value, int m, int ms)
{
    assert(handle && n == 1 && m == 1 && ms == 20);
    assert(*reg == 0 || *reg == 2 || *reg == 3);
    *value = *reg == 0 ? input : *reg == 2 ? polarity : direction;
    return bus_error;
}

#include "battery_sampling.inc"

static void tick(int mv)
{
    assert(mv % 2 == 1);
    seconds++;
    pin_mv = (mv - 7) / 2;
    board_battery_sample();
}
static void repeat(int mv, int count)
{
    while (count--) tick(mv);
}
static void show(const char *name)
{
    printf("%s t=%ds mv=%d state=%d low=%d percent=%d%s reason=%s\n",
        name, seconds, snapshot.millivolts, snapshot.power, snapshot.low, snapshot.estimate.percent,
        snapshot.estimate.held ? "*" : "", snapshot.estimate.reason ? snapshot.estimate.reason : "valid");
}
int main(int argc, char **argv)
{
    board_y2_battery_t samples[Y2_BATTERY_TRACE_SIZE], out;
    trace = samples;
    assert(!board_y2_battery_read(0, &out));
    if (argc > 1 && argv[1][0] == 'c') {
        input = 0;
        repeat(4177, 85);
        assert(snapshot.power == Y2_POWER_UNCONFIRMED && snapshot.estimate.percent < 0);
        usb_present = true;
        repeat(4177, 26);
        assert(snapshot.power == Y2_CHARGING && snapshot.estimate.percent < 0);
        show("boot on USB");
        input = 16;
        repeat(4455, 45);
        assert(snapshot.power == Y2_USB_IDLE && snapshot.estimate.percent < 0);
        show("USB idle");
        usb_present = false;
        repeat(3775, 50);
        assert(board_battery_percent() == 50 && snapshot.power == Y2_ON_BATTERY);
        show("settled unplug");
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'p') {
        input = 0;
        repeat(3955, 30);
        assert(snapshot.power == Y2_POWER_UNCONFIRMED && snapshot.estimate.percent < 0);
        for (int i = 0; i < 70; i++) {
            input ^= 16;
            tick(3955);
            assert(snapshot.power != Y2_CHARGING && snapshot.signal.charging < 0);
        }
        show("P4 unstable");
        polarity = 16;
        repeat(3955, 2);
        assert(snapshot.power == Y2_ON_BATTERY && snapshot.signal.charging == 0);
        direction = 0;
        tick(3955);
        assert(snapshot.signal.charging < 0);
        direction = 16;
        repeat(3955, 2);
        bus_error = true;
        i2c_recover_calls = 0;
        tick(3955);
        assert(snapshot.power == Y2_POWER_UNKNOWN && snapshot.signal.errors == 1 && i2c_recover_calls == 0);
        tick(3955);
        tick(3955);
        assert(snapshot.signal.errors == 3 && i2c_recover_calls == 1);
        bus_error = false;
        repeat(3955, 35);
        assert(board_battery_percent() == 80);
        show("P4 restored");
        cal_error = true;
        repeat(3955, 61);
        assert(snapshot.estimate.percent < 0 && !strcmp(snapshot.estimate.reason, "adc-calibration"));
        cal_error = false;
        adc_error = true;
        tick(3955);
        assert(snapshot.raw == -1 && !strcmp(snapshot.estimate.reason, "adc-error"));
        adc_error = false;
        repeat(3955, 4);
        assert(snapshot.filtered < 0);
        tick(3955);
        assert(snapshot.filtered >= 0);
        // Transient ESP32-S3 ADC2 Wi-Fi timeouts retry without wiping the 5-sample filter.
        adc_timeouts = 2;
        adc_delays = 0;
        tick(3955);
        assert(snapshot.filtered >= 0 && adc_timeouts == 0 && adc_delays == 2);
        seconds += 3;
        assert(!strcmp(board_y2_battery_snapshot().estimate.reason, "stale"));
        tick(3955);
        assert(snapshot.signal.charging < 0 && snapshot.filtered < 0);
        return 0;
    }
    if (argc > 1 && argv[1][0] == 'l') {
        assert(estimate_percent(3534) == 10 && estimate_percent(3539) == 10 && estimate_percent(3500) == 5);
        repeat(3775, 30);
        tick(3481);
        assert(!snapshot.low);
        repeat(3481, 6);
        assert(snapshot.low && snapshot.estimate.percent == 50);
        show("short-window low alert");
        repeat(3537, 20);
        assert(snapshot.low && snapshot.low_power && !snapshot.critical);
        repeat(3701, 7);
        assert(!snapshot.low && !snapshot.low_power);
        show("low alert cleared");
        // <= 20% (3599 mV) enters low-power shedding, stays until >= 25% (3635+ mV).
        repeat(3599, 6);
        assert(snapshot.low_power && !snapshot.critical);
        repeat(3615, 6);
        assert(snapshot.low_power);
        repeat(3665, 6);
        assert(!snapshot.low_power);
        // Critical voltage cutoff requires 10 consecutive ticks <= 3380 mV on battery
        // (after 3 ticks for the 5-sample trimmed mean to settle from 3665 mV to 3375 mV).
        repeat(3375, 12);
        assert(!snapshot.critical);
        tick(3375);
        assert(snapshot.critical);
        usb_present = true;
        tick(3375);
        assert(!snapshot.critical && !snapshot.low_power);
        usb_present = false;
        // Verify PCA9557 P3 (up) & P2 (down) side-key decoding and debounce/repeat.
        bool up = false, down = false;
        assert(y2_side_keys_decode(0xFC, 0xF0, 0xFF, &up, &down) && !up && !down);
        assert(y2_side_keys_decode(0xF4, 0xF0, 0xFF, &up, &down) && up && !down);
        assert(y2_side_keys_decode(0xF8, 0xF0, 0xFF, &up, &down) && !up && down);
        assert(y2_side_keys_decode(0xF0, 0xF0, 0xFF, &up, &down) && up && down);
        assert(!y2_side_keys_decode(0xF0, 0xF0, 0xF3, &up, &down));
        y2_side_keys_t keys = {0};
        y2_side_keys_reset(&keys);
        assert(y2_side_keys_update(&keys, true, true, false, 1000000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, false, false, 1040000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, true, false, 1080000LL) == Y2_SIDE_KEY_UP);
        assert(y2_side_keys_update(&keys, true, true, false, 1400000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, true, false, 1530000LL) == Y2_SIDE_KEY_UP);
        assert(y2_side_keys_update(&keys, true, true, true, 1570000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, false, true, 1610000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, false, false, 1650000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, false, true, 1690000LL) == Y2_SIDE_KEY_DOWN);
        assert(y2_side_keys_update(&keys, false, false, false, 1730000LL) == Y2_SIDE_KEY_NONE);
        assert(y2_side_keys_update(&keys, true, false, true, 1770000LL) == Y2_SIDE_KEY_NONE);
        return 0;
    }
    repeat(3775, 30);
    assert(board_battery_percent() == 50);
    input = 0;
    for (int i = 0; i < 1800; i++) {
        tick(4177);
        assert(snapshot.estimate.percent <= 50);
    }
    show("sustained elevated reading");
    repeat(4455, 75);
    assert(snapshot.power == Y2_CHARGING && snapshot.estimate.percent < 0);
    repeat(4177, 50);
    assert(snapshot.estimate.percent < 0);
    show("history expired");
    input = 16;
    repeat(4455, 50);
    assert(snapshot.power == Y2_USB_IDLE && snapshot.estimate.percent < 0);
    const unsigned last = board_y2_battery_sequence();
    assert(!board_y2_battery_read(last + 1, &out) && !board_y2_battery_read(last - 90, &out));
    for (unsigned index = last - 89; index <= last; ++index) {
        assert(board_y2_battery_read(index, &out) && out.time_us == index * 1000000LL);
    }
    puts("PASS 50% to 4177 mV for 1800 s, USB idle and ring wrap");
}
