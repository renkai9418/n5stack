#include "es3c40p.h"

#include <stdatomic.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#if CONFIG_MAGEAI_YIXING_Y2
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#endif

#if CONFIG_MAGEAI_YIXING_Y2
#define BATTERY_UNIT ADC_UNIT_2
#define BATTERY_CHANNEL ADC_CHANNEL_6  // GPIO17
#define BATTERY_OFFSET_MV 7
#define BATTERY_FULL_MV 4160
// Upper bound for accepting a voltage-based estimate on this Y2 profile.
// Allow modest headroom above 4200 mV for a freshly charged cell + ADC offset,
// while staying well below the 4350 mV external-power floor.
#define BATTERY_ESTIMATE_MAX_MV 4260
#else
#define BATTERY_UNIT ADC_UNIT_1
#define BATTERY_CHANNEL ADC_CHANNEL_8  // GPIO9
#define BATTERY_OFFSET_MV 0
#define BATTERY_FULL_MV 4200
#endif

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t calibration;
#if CONFIG_MAGEAI_YIXING_Y2
// The UI is the sole producer. Keep ADC, charging signal and estimate from one tick together.
static portMUX_TYPE snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
static board_y2_battery_t snapshot = {
    .raw = -1, .filtered = -1, .millivolts = -1, .signal = Y2_CHARGE_INIT, .power = Y2_POWER_UNKNOWN,
    .estimate = {.percent = -1, .history_percent = -1, .history_age_s = -1, .reason = "startup"},
};
static y2_estimator_t estimator = Y2_ESTIMATOR_INIT;
static y2_low_alarm_t alarm_state;
static y2_low_alarm_t critical_state;
static bool low_power_state;
static board_y2_battery_t *trace;
static unsigned sequence;

unsigned board_y2_battery_sequence(void)
{
    portENTER_CRITICAL(&snapshot_lock);
    const unsigned latest = sequence;
    portEXIT_CRITICAL(&snapshot_lock);
    return latest;
}

bool board_y2_battery_read(unsigned index, board_y2_battery_t *sample)
{
    portENTER_CRITICAL(&snapshot_lock);
    const bool found = trace && index && sequence - index < Y2_BATTERY_TRACE_SIZE;
    if (found) *sample = trace[index % Y2_BATTERY_TRACE_SIZE];
    portEXIT_CRITICAL(&snapshot_lock);
    return found;
}

board_y2_battery_t board_y2_battery_snapshot(void)
{
    portENTER_CRITICAL(&snapshot_lock);
    board_y2_battery_t sample = snapshot;
    portEXIT_CRITICAL(&snapshot_lock);
    if (sample.time_us && esp_timer_get_time() - sample.time_us > 2500000LL) {
        sample.power = Y2_POWER_UNKNOWN;
        sample.signal.charging = -1;
        sample.estimate.percent = -1;
        sample.estimate.held = false;
        sample.estimate.reason = "stale";
    }
    return sample;
}
#else
static atomic_int battery_mv = -1;
#endif

void board_battery_init(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    trace = heap_caps_calloc(Y2_BATTERY_TRACE_SIZE, sizeof(*trace), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = BATTERY_UNIT};
    const adc_oneshot_chan_cfg_t channel = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    const adc_cali_curve_fitting_config_t curve = {
        .unit_id = BATTERY_UNIT, .chan = BATTERY_CHANNEL,
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12,
    };
    esp_err_t error = adc_oneshot_new_unit(&unit, &adc);
    if (error == ESP_OK) error = adc_oneshot_config_channel(adc, BATTERY_CHANNEL, &channel);
    if (error == ESP_OK) {
        error = adc_cali_create_scheme_curve_fitting(&curve, &calibration);
#if CONFIG_MAGEAI_YIXING_Y2
        if (error != ESP_OK) {
            ESP_LOGW("board-battery", "ADC calibration unavailable (%s), suppressing voltage estimate", esp_err_to_name(error));
            calibration = NULL;
            return;
        }
#endif
    }
    if (error != ESP_OK) {
        if (adc) adc_oneshot_del_unit(adc);
        adc = NULL;
        ESP_LOGW("board-battery", "Battery ADC unavailable: %s", esp_err_to_name(error));
    }
}

int board_battery_millivolts(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    return board_y2_battery_snapshot().millivolts;
#else
    return atomic_load(&battery_mv);
#endif
}

static int estimate_percent(int millivolts)
{
    if (millivolts < 0) return -1;
    // Approximate single-cell lithium battery level from terminal voltage.
    static const struct { int mv; int percent; } points[] = {
        {3400, 0}, {3500, 5}, {3600, 20}, {3700, 35}, {3800, 55},
        {3900, 72}, {4000, 87}, {4100, 96}, {BATTERY_FULL_MV, 100},
    };
    if (millivolts <= points[0].mv) return points[0].percent;
    for (size_t i = 1; i < sizeof(points) / sizeof(points[0]); i++) {
        if (millivolts <= points[i].mv) {
            const int span = points[i].mv - points[i - 1].mv;
            const int gain = (millivolts - points[i - 1].mv) * (points[i].percent - points[i - 1].percent);
#if CONFIG_MAGEAI_YIXING_Y2
            return points[i - 1].percent + gain / span;
#else
            return points[i - 1].percent + (gain + span / 2) / span;
#endif
        }
    }
    return 100;
}

int board_battery_percent(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    const y2_estimate_t estimate = board_y2_battery_snapshot().estimate;
    return estimate.held ? -1 : estimate.percent;
#else
    return estimate_percent(board_battery_millivolts());
#endif
}

int board_battery_sample(void)
{
    int millivolts = -1;
#if CONFIG_MAGEAI_YIXING_Y2
    const y2_charge_signal_t signal = board_y2_charging_sample();
    const int64_t now = esp_timer_get_time();
    static int64_t last_sample;
    if (now - last_sample > 2500000LL) y2_filter_battery_adc(-1);
    last_sample = now;
    int raw;
    bool valid = false;
    if (adc) {
        // Y2 reads battery voltage on ADC2, which shares arbitration with Wi-Fi.
        // Retry briefly on transient timeout so a single TX burst does not reset the filter.
        for (int attempt = 0; attempt < 3; ++attempt) {
            const int read_err = adc_oneshot_read(adc, BATTERY_CHANNEL, &raw);
            if (read_err == ESP_OK) {
                valid = true;
                break;
            }
#ifdef ESP_ERR_TIMEOUT
            if (read_err != ESP_ERR_TIMEOUT) break;
            if (attempt < 2) vTaskDelay(1);
#else
            break;
#endif
        }
    }
    const int filtered = y2_filter_battery_adc(valid ? raw : -1);
    int pin_mv;
    const bool calibrated = filtered >= 0 && calibration && adc_cali_raw_to_voltage(calibration, filtered, &pin_mv) == ESP_OK;
    if (calibrated) {
        const int measured = 2 * pin_mv + BATTERY_OFFSET_MV;
        if (measured >= 2500) millivolts = measured;
    }
    const bool host = usb_serial_jtag_is_connected();
    const y2_power_state_t power = y2_power_state(signal.charging, millivolts, host);
    const int level = millivolts > BATTERY_ESTIMATE_MAX_MV ? -1 : estimate_percent(millivolts);
    const bool low = y2_low_voltage(&alarm_state, level, now);
    low_power_state = y2_low_power_mode(low_power_state, level, low, power, host);
    const bool critical = y2_critical_voltage(&critical_state, millivolts, power, host, now);
    board_y2_battery_t sample = {
        .raw = valid ? raw : -1, .filtered = filtered, .millivolts = millivolts,
        .time_us = now, .signal = signal, .usb_host = host, .calibrated = calibrated,
        .low = low, .low_power = low_power_state, .critical = critical,
        .power = power, .estimate = y2_update_battery_estimate(&estimator, level, power, now),
    };
    if (!valid) sample.estimate.reason = "adc-error";
    else if (filtered < 0) sample.estimate.reason = "adc-warmup";
    else if (!calibrated) sample.estimate.reason = "adc-calibration";
    else if (signal.charging < 0) sample.estimate.reason = "charge-signal";
    else if (power == Y2_POWER_UNKNOWN) sample.estimate.reason = "voltage-range";
    portENTER_CRITICAL(&snapshot_lock);
    snapshot = sample;
    if (trace) trace[(++sequence) % Y2_BATTERY_TRACE_SIZE] = sample;
    portEXIT_CRITICAL(&snapshot_lock);
#else
    if (adc) {
        int sum = 0;
        int count = 0;
        for (int i = 0; i < 5; i++) {
            int voltage;
            if (adc_oneshot_get_calibrated_result(adc, calibration, BATTERY_CHANNEL, &voltage) == ESP_OK) {
                sum += voltage;
                count++;
            }
        }
        if (count) {
            // Both board dividers halve the cell voltage before the ADC.
            const int measured = (2 * sum + count / 2) / count + BATTERY_OFFSET_MV;
            millivolts = measured >= 2500 ? measured : -1;
            atomic_store(&battery_mv, millivolts);
        }
    }
#endif
    return board_battery_percent();
}
