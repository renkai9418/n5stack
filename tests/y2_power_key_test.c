// Execute the real key/ISR logic with a deterministic GPIO trace and RTOS clock.
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef unsigned TickType_t;
typedef int BaseType_t, esp_err_t, gpio_num_t;
enum { GPIO_NUM_1 = 1, GPIO_NUM_2 = 2, GPIO_NUM_7 = 7, GPIO_NUM_10 = 10, GPIO_NUM_12 = 12 };
#define CONFIG_PM_ENABLE 1
#define CONFIG_FREERTOS_USE_TICKLESS_IDLE 1
#define CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION 1
#define CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ 240
#define ESP_LOGW(...) ((void)0)
typedef struct { bool held; } y2_activity_t;
typedef struct { int max_freq_mhz, min_freq_mhz; bool light_sleep_enable; } esp_pm_config_t;
static y2_activity_t foreground;
static bool idle_pm_enabled, fail_pin;
static uint32_t retained;
#define y2_activity_init(...) ((void)0)
#define y2_activity_set(lock, value) ((lock)->held = (value))
static int gpio_sleep_sel_dis(int pin)
{
    if (pin == 7 && fail_pin) return 2;
    retained |= 1U << pin;
    return 0;
}
static int esp_pm_configure(const esp_pm_config_t *config)
{
    assert(foreground.held && config->light_sleep_enable);
    const int pins[] = {1, 2, 7, 10, 12, 18, 21};
    for (unsigned i = 0; i < sizeof(pins) / sizeof(*pins); ++i) assert(retained & (1U << pins[i]));
    return 0;
}
typedef void *TaskHandle_t;
enum { GPIO_NUM_18 = 18, GPIO_NUM_21 = 21, GPIO_INTR_LOW_LEVEL = 4, pdFALSE = 0, pdTRUE = 1,
       ESP_OK = 0, ESP_ERR_INVALID_STATE = 1 };
#define pdMS_TO_TICKS(x) (x)
#define pdTICKS_TO_MS(x) (x)
#define xTaskGetTickCount() now
#define xTaskGetCurrentTaskHandle() (&now)
#define esp_timer_get_time() (now * 1000LL)
#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)
#define portYIELD_FROM_ISR() ((void)0)

static atomic_bool power_key_wakeup, power_latched;
static atomic_uint power_key_ms, power_key_at_ms;
static unsigned now, mode, toggles, changes, irq_count;
static bool irq_enabled, wake_enabled, power, pending;
static jmp_buf done;
static void (*handler)(void *);
static void *argument;
static int gpio_get_level(int pin)
{
    assert(pin == 21);
    // A long boot press, a transient, one short key, one sustained key and a USB restart.
    return !(now < 2500 || (now >= 4000 && now < 4020) || (now >= 4500 && now < 4600) ||
             (now >= 5000 && now < 7750) || (now >= 8000 && now < 8100));
}
static int gpio_set_level(int pin, bool high)
{
    assert(pin == 18);
    power = high;
    return ESP_OK;
}
static int gpio_hold_dis(int pin) { assert(pin == 18); return ESP_OK; }
static int gpio_hold_en(int pin) { assert(pin == 18); return ESP_OK; }
static int gpio_install_isr_service(int flags) { return mode == 1 ? 2 : ESP_ERR_INVALID_STATE; }
static int gpio_wakeup_enable(int pin, int type)
{
    assert(pin == 21 && type == GPIO_INTR_LOW_LEVEL);
    wake_enabled = true;
    return ESP_OK;
}
static int esp_sleep_enable_gpio_wakeup(void) { return mode == 2 ? 2 : ESP_OK; }
static void gpio_wakeup_disable(int pin) { wake_enabled = false; }
static int gpio_isr_handler_add(int pin, void (*callback)(void *), void *arg)
{
    assert(pin == 21);
    if (mode == 3) return 2;
    handler = callback;
    argument = arg;
    return ESP_OK;
}
static void gpio_intr_enable(int pin) { assert(pin == 21); irq_enabled = true; }
static void gpio_intr_disable(int pin) { assert(pin == 21); irq_enabled = false; }
static void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *wake)
{
    assert(task == &now && !irq_enabled);
    ++irq_count;
    pending = true;
    *wake = pdTRUE;
}
static void advance_clock(void)
{
    if (++now >= 8500) longjmp(done, 1);
    if (irq_enabled && !gpio_get_level(21)) handler(argument);
}
static void vTaskDelay(unsigned ticks)
{
    assert(ticks == 25);
    while (ticks--) advance_clock();
}
static unsigned ulTaskNotifyTake(bool clear, unsigned ticks)
{
    while (!pending && ticks--) advance_clock();
    const unsigned result = pending;
    if (clear) pending = false;
    return result;
}
static void board_screen_toggle(void)
{
    assert(now == 4600 && power && atomic_load(&power_key_ms) == 100);
    ++toggles;
}
static void board_screen_set_powered(bool on)
{
    assert(on == power && on == atomic_load(&power_latched));
    if (!changes) assert(!on && now == 7000 && atomic_load(&power_key_ms) == 2000);
    else assert(on && now == 8100);
    ++changes;
}
#include "y2_power_key.inc"

int main(void)
{
    fail_pin = true;
    y2_start_power_management();
    assert(!idle_pm_enabled);
    fail_pin = false;
    y2_start_power_management();
    assert(idle_pm_enabled);
    for (mode = 0; mode < 4; ++mode) {
        now = toggles = changes = irq_count = 0;
        irq_enabled = wake_enabled = pending = false;
        handler = NULL;
        y2_latch_power(true);
        if (!setjmp(done)) y2_power_key_task(NULL);
        assert(toggles == 1 && changes == 2 && power);
        assert(atomic_load(&power_key_at_ms) == 8100);
        assert(atomic_load(&power_key_wakeup) == (mode == 0) && wake_enabled == (mode == 0));
        assert(irq_count == (mode == 0 ? 4 : 0));
    }
    puts("PASS Y2 sleep pin retention and fallback, key boot hold, noise, short/long press, power latch, GPIO IRQ and three polling fallbacks");
}
