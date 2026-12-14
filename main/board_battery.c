#include "es3c40p.h"

#include <stdatomic.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#if CONFIG_MAGEAI_YIXING_Y2
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#endif

#if CONFIG_MAGEAI_YIXING_Y2
#define BATTERY_UNIT ADC_UNIT_2
#define BATTERY_CHANNEL ADC_CHANNEL_6  // GPIO17
#define BATTERY_OFFSET_MV 7
#define BATTERY_FULL_MV 4160
// Upper bound for accepting a voltage-based estimate on this Y2 profile.
#define BATTERY_ESTIMATE_MAX_MV 4200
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
    .raw = -1, .filtered = -1, .millivolts = -1, .charging = -1, .power = Y2_POWER_UNKNOWN,
    .estimate = {.percent = -1, .history_percent = -1, .history_age_s = -1, .reason = "startup"},
};
static y2_estimator_t estimator = Y2_ESTIMATOR_INIT;

board_y2_battery_t board_y2_battery_snapshot(void)
{
    portENTER_CRITICAL(&snapshot_lock);
    const board_y2_battery_t sample = snapshot;
    portEXIT_CRITICAL(&snapshot_lock);
    return sample;
}
#else
static atomic_int battery_mv = -1;
#endif

void board_battery_init(void)
{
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
            ESP_LOGW("board-battery", "ADC calibration unavailable (%s), using linear estimate", esp_err_to_name(error));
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
    board_y2_charging_sample();
    int raw;
    const bool valid = adc && adc_oneshot_read(adc, BATTERY_CHANNEL, &raw) == ESP_OK;
    const int filtered = y2_filter_battery_adc(valid ? raw : -1);
    if (filtered >= 0) {
        int pin_mv;
        if (!calibration || adc_cali_raw_to_voltage(calibration, filtered, &pin_mv) != ESP_OK) {
            pin_mv = filtered * 3300 / 4095;
        }
        const int measured = 2 * pin_mv + BATTERY_OFFSET_MV;
        if (measured >= 2500) millivolts = measured;
    }
    const int charging = board_y2_charging_state();
    const y2_power_state_t power = y2_power_state(charging, millivolts);
    const bool invalid_voltage = millivolts > BATTERY_ESTIMATE_MAX_MV || (charging == 1 && millivolts < 3400);
    const int level = invalid_voltage ? -1 : estimate_percent(millivolts);
    board_y2_battery_t sample = {
        .raw = valid ? raw : -1, .filtered = filtered, .millivolts = millivolts, .charging = charging,
        .power = power, .estimate = y2_update_battery_estimate(&estimator, level, power, esp_timer_get_time()),
    };
    if (!valid) sample.estimate.reason = "adc-error";
    else if (filtered < 0) sample.estimate.reason = "adc-warmup";
    else if (charging < 0) sample.estimate.reason = "charge-signal";
    else if (power == Y2_POWER_UNKNOWN) sample.estimate.reason = "voltage-range";
    portENTER_CRITICAL(&snapshot_lock);
    snapshot = sample;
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
