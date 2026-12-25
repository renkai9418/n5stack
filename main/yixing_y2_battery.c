#include "es3c40p.h"
#include "yixing_y2_keys.h"

#include <stdatomic.h>
#include "esp_log.h"
#include "esp_timer.h"

#define Y2_I2C_RECOVER_COOLDOWN_US 5000000LL

static i2c_master_dev_handle_t charge_expander;
static i2c_master_bus_handle_t charge_bus;
static int64_t last_i2c_recover_us;
static atomic_uint i2c_recoveries;

static bool add_expander(void)
{
    if (!charge_bus) return false;
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x19, .scl_speed_hz = 100000,
    };
    return i2c_master_bus_add_device(charge_bus, &config, &charge_expander) == ESP_OK;
}

void board_y2_charging_init(i2c_master_bus_handle_t bus)
{
    charge_bus = bus;
    if (!add_expander()) ESP_LOGW("y2-battery", "Charge input unavailable, will retry");
}

esp_err_t board_y2_i2c_recover(void)
{
    if (!charge_bus) return ESP_ERR_INVALID_STATE;
    const int64_t now = esp_timer_get_time();
    if (last_i2c_recover_us && now - last_i2c_recover_us < Y2_I2C_RECOVER_COOLDOWN_US) {
        return ESP_ERR_INVALID_STATE;
    }
    last_i2c_recover_us = now;
    const esp_err_t err = i2c_master_bus_reset(charge_bus);
    if (err == ESP_OK) {
        atomic_fetch_add(&i2c_recoveries, 1);
        ESP_LOGW("y2-i2c", "Recovered shared I2C bus");
    } else {
        ESP_LOGW("y2-i2c", "I2C bus recovery failed: %s", esp_err_to_name(err));
    }
    return err;
}

unsigned board_y2_i2c_recoveries(void)
{
    return atomic_load(&i2c_recoveries);
}

static int read_register(uint8_t reg)
{
    uint8_t value;
    return i2c_master_transmit_receive(charge_expander, &reg, 1, &value, 1, 20) == ESP_OK ? value : -1;
}

y2_charge_signal_t board_y2_charging_sample(void)
{
    static y2_charge_signal_t signal = Y2_CHARGE_INIT;
    static unsigned consecutive_errors;
    // Re-read configuration after a reset or bus error. Other pins control
    // board peripherals, so never change polarity or direction here.
    const bool ready = charge_expander || add_expander();
    const int direction = ready ? read_register(0x03) : -1;
    const int polarity = direction >= 0 ? read_register(0x02) : -1;
    const int inputs = polarity >= 0 ? read_register(0x00) : -1;
    if (inputs < 0) {
        if (++consecutive_errors >= 3) {
            consecutive_errors = 0;
            board_y2_i2c_recover();
        }
    } else {
        consecutive_errors = 0;
    }
    y2_charge_sample(&signal, inputs, polarity, direction, esp_timer_get_time());
    return signal;
}

bool board_y2_side_keys_read(bool *up_pressed, bool *down_pressed)
{
    *up_pressed = *down_pressed = false;
    const bool ready = charge_expander || add_expander();
    const int direction = ready ? read_register(0x03) : -1;
    const int polarity = direction >= 0 ? read_register(0x02) : -1;
    const int inputs = polarity >= 0 ? read_register(0x00) : -1;
    return y2_side_keys_decode(inputs, polarity, direction, up_pressed, down_pressed);
}
