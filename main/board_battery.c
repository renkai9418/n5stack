#include "es3c40p.h"

#include <stdatomic.h>
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#if CONFIG_MAGEAI_YIXING_Y2
#include "esp_timer.h"
#endif

#if CONFIG_MAGEAI_YIXING_Y2
#define BATTERY_UNIT ADC_UNIT_2
#define BATTERY_CHANNEL ADC_CHANNEL_6  // GPIO17
#define BATTERY_OFFSET_MV 7
#define BATTERY_FULL_MV 4160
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
#define DISCHARGE_SETTLE_US 30000000LL
static atomic_int battery_estimate = -1;
static int previous_charge_state = -1;
static int64_t discharge_settle_until;
static int discharge_readings[3];
static unsigned discharge_reading_count;
static unsigned next_discharge_reading;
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
    if (error == ESP_OK) error = adc_cali_create_scheme_curve_fitting(&curve, &calibration);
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
            return points[i - 1].percent + (gain + span / 2) / span;
        }
    }
    return 100;
}

int board_battery_percent(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    return board_battery_millivolts() < 0 ? -1 : atomic_load(&battery_estimate);
#else
    return estimate_percent(board_battery_millivolts());
#endif
}

#if CONFIG_MAGEAI_YIXING_Y2
static void update_discharge_estimate(int millivolts)
{
    const int charging = board_y2_charging_state();
    const int64_t now = esp_timer_get_time();
    if (charging != previous_charge_state) {
        discharge_settle_until = previous_charge_state > 0 && charging == 0 ? now + DISCHARGE_SETTLE_US : 0;
        discharge_reading_count = next_discharge_reading = 0;
        previous_charge_state = charging;
        atomic_store(&battery_estimate, -1);
    }
    if (charging != 0 || now < discharge_settle_until || millivolts < 0) return;

    discharge_readings[next_discharge_reading] = millivolts;
    next_discharge_reading = (next_discharge_reading + 1) % 3;
    if (discharge_reading_count < 3) discharge_reading_count++;
    if (discharge_reading_count == 3) {
        const int a = discharge_readings[0];
        const int b = discharge_readings[1];
        const int c = discharge_readings[2];
        const int lower = a < b ? a : b;
        const int upper = a > b ? a : b;
        millivolts = c < lower ? lower : c > upper ? upper : c;
    }
    atomic_store(&battery_estimate, estimate_percent(millivolts));
}
#endif

int board_battery_sample(void)
{
    int millivolts = -1;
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
#if CONFIG_MAGEAI_YIXING_Y2
    update_discharge_estimate(millivolts);
#endif
    return board_battery_percent();
}
