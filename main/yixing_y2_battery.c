#include "es3c40p.h"

#include "esp_log.h"
#include "esp_timer.h"

static i2c_master_dev_handle_t charge_expander;
static i2c_master_bus_handle_t charge_bus;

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

static int read_register(uint8_t reg)
{
    uint8_t value;
    return i2c_master_transmit_receive(charge_expander, &reg, 1, &value, 1, 20) == ESP_OK ? value : -1;
}

y2_charge_signal_t board_y2_charging_sample(void)
{
    static y2_charge_signal_t signal = Y2_CHARGE_INIT;
    // Re-read configuration after a reset or bus error. Other pins control
    // board peripherals, so never change polarity or direction here.
    const bool ready = charge_expander || add_expander();
    const int direction = ready ? read_register(0x03) : -1;
    const int polarity = direction >= 0 ? read_register(0x02) : -1;
    const int inputs = polarity >= 0 ? read_register(0x00) : -1;
    y2_charge_sample(&signal, inputs, polarity, direction, esp_timer_get_time());
    return signal;
}
