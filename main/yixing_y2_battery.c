#include "es3c40p.h"

#include <stdatomic.h>
#include "esp_log.h"

#define CHARGE_INPUT_MASK (1U << 4)  // PCA9557 P4 is low during charging

static i2c_master_dev_handle_t charge_expander;
static uint8_t input_polarity;
static atomic_int charging_state = -1;

void board_y2_charging_init(i2c_master_bus_handle_t bus)
{
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x19, .scl_speed_hz = 100000,
    };
    esp_err_t error = i2c_master_bus_add_device(bus, &config, &charge_expander);
    if (error == ESP_OK) {
        // Recover the physical pin level even if the expander inverts P4.
        const uint8_t polarity_register = 0x02;
        error = i2c_master_transmit_receive(charge_expander, &polarity_register, 1, &input_polarity, 1, 20);
    }
    if (error != ESP_OK) {
        if (charge_expander) i2c_master_bus_rm_device(charge_expander);
        charge_expander = NULL;
        ESP_LOGW("y2-battery", "Charging status unavailable: %s", esp_err_to_name(error));
    }
}

void board_y2_charging_sample(void)
{
    static int previous_input = -1;
    if (!charge_expander) return;
    const uint8_t input_register = 0x00;
    uint8_t inputs;
    if (i2c_master_transmit_receive(charge_expander, &input_register, 1, &inputs, 1, 20) == ESP_OK) {
        const int charging = ((inputs ^ input_polarity) & CHARGE_INPUT_MASK) == 0;
        if (charging == previous_input) atomic_store(&charging_state, charging);
        previous_input = charging;
    } else {
        previous_input = -1;
        atomic_store(&charging_state, -1);
    }
}

int board_y2_charging_state(void)
{
    return atomic_load(&charging_state);
}
