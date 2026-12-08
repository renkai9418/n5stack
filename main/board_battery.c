#include "es3c40p.h"

#include <stdatomic.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#if CONFIG_MAGEAI_YIXING_Y2
#include "esp_timer.h"
#include "nvs.h"
#include "yixing_y2_battery_estimate.h"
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
static atomic_int battery_mv = -1;
#if CONFIG_MAGEAI_YIXING_Y2
static atomic_int battery_estimate = -1;
// Single snapshot so serial readers see the same value and held flag as the UI.
#define BATTERY_PERCENT_HELD (1 << 8)
static int last_known_percent = -1;
static nvs_handle_t battery_nvs;
static int persisted_percent = -1;

static void open_battery_history(void)
{
    if (battery_nvs) return;
    // Wi-Fi initializes NVS after the screen task starts.
    if (nvs_open("y2_battery", NVS_READWRITE, &battery_nvs) == ESP_OK) {
        uint8_t stored;
        if (nvs_get_u8(battery_nvs, "percent", &stored) == ESP_OK && stored <= 100) {
            persisted_percent = stored;
            if (last_known_percent < 0) last_known_percent = stored;
        }
    }
}

int board_y2_display_percent(bool *held)
{
    const int snapshot = atomic_load(&battery_estimate);
    *held = snapshot >= 0 && (snapshot & BATTERY_PERCENT_HELD);
    return snapshot < 0 ? -1 : snapshot & ~BATTERY_PERCENT_HELD;
}

static void remember_percent(int percent, int64_t now)
{
    static int64_t retry_after;
    if (percent < 0) return;
    last_known_percent = percent;
    if (!battery_nvs || percent == persisted_percent || now < retry_after) return;
    if (nvs_set_u8(battery_nvs, "percent", percent) == ESP_OK && nvs_commit(battery_nvs) == ESP_OK) {
        persisted_percent = percent;
    } else {
        retry_after = now + 30000000LL;
    }
}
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
    return atomic_load(&battery_mv);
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
    bool held;
    const int percent = board_y2_display_percent(&held);
    return held ? -1 : percent;
#else
    return estimate_percent(board_battery_millivolts());
#endif
}

int board_battery_sample(void)
{
    int millivolts = -1;
#if CONFIG_MAGEAI_YIXING_Y2
    open_battery_history();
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
    atomic_store(&battery_mv, millivolts);
    const int charging = board_y2_charging_state();
    const bool invalid_voltage = millivolts > BATTERY_ESTIMATE_MAX_MV || (charging == 1 && millivolts < 3400);
    const int64_t now = esp_timer_get_time();
    int held;
    const int level = y2_update_battery_estimate(invalid_voltage ? -1 : estimate_percent(millivolts),
        y2_power_state(charging, millivolts), last_known_percent, now, &held);
    remember_percent(level, now);
    int snapshot = level;
    if (level < 0 && held >= 0) snapshot = held | BATTERY_PERCENT_HELD;
    atomic_store(&battery_estimate, snapshot);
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
