#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "yixing_y2_touch.h"

#define CONFIG_MAGEAI_YIXING_Y2 1
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 259
typedef int esp_err_t;
typedef int lv_indev_t;
typedef struct { int x, y; } lv_point_t;
typedef struct { lv_point_t point; int state; } lv_indev_data_t;
typedef struct { bool down, consumed; } screen_touch_t;
enum { LV_INDEV_STATE_RELEASED, LV_INDEV_STATE_PRESSED };
static bool screen_awake, screen_powered = true;
static int screen_activity_us, y2_touch, error, cancels;
static int recover_calls, recover_result, tx_calls;
static atomic_uint touch_reads, touch_errors, touch_presses, touch_recoveries;
static uint8_t sample[5];
static screen_touch_t physical_touch;
static void set_screen_awake(bool awake) { screen_awake = awake; }
static int esp_timer_get_time(void) { return 1; }
static void lv_indev_wait_release(lv_indev_t *input) { cancels++; }
static esp_err_t board_y2_i2c_recover(void)
{
    ++recover_calls;
    return recover_result;
}
static int i2c_master_transmit(int handle, const uint8_t *buf, size_t len, int timeout)
{
    assert(len == 2 && timeout == 20 && buf[0] >= 0x80 && buf[0] <= 0x89);
    ++tx_calls;
    return ESP_OK;
}
static int i2c_master_transmit_receive(int handle, const uint8_t *reg, size_t len, uint8_t *data, size_t n, int timeout)
{
    assert(*reg == 2 && len == 1 && n == 5 && timeout == 20);
    memcpy(data, sample, n);
    return error;
}
#include "y2_touch.inc"

int main(void)
{
    lv_indev_data_t point = {0};
    memcpy(sample, (uint8_t[]){1,0,239,0x21,63}, 5);
    screen_touch_read(NULL, &point);
    assert(screen_awake && !point.state);
    screen_touch_read(NULL, &point);
    assert(!point.state);
    sample[0] = 0;
    screen_touch_read(NULL, &point);
    sample[0] = 1;
    screen_touch_read(NULL, &point);
    assert(point.state && point.point.x == 239 && point.point.y == 319);
    error = 1;
    for (int i = 0; i < 12; i++) screen_touch_read(NULL, &point);
    assert(!point.state && cancels == 1 && touch_errors == 12);
    // 12 consecutive errors -> 2 recovery attempts (at error 5 and 10), each re-applying 9 FT6336 regs.
    assert(recover_calls == 2 && touch_recoveries == 2 && tx_calls == 18);
    // When bus recovery is throttled by cooldown, touch_recoveries does not falsely increment.
    recover_result = ESP_ERR_INVALID_STATE;
    for (int i = 0; i < 5; i++) screen_touch_read(NULL, &point);
    assert(recover_calls == 3 && touch_recoveries == 2 && tx_calls == 18);
    recover_result = ESP_OK;
    error = 0;
    screen_touch_read(NULL, &point);
    assert(!point.state);
    sample[0] = 0;
    screen_touch_read(NULL, &point);
    sample[0] = 1;
    screen_touch_read(NULL, &point);
    assert(point.state && touch_presses == 3);
    sample[2] = 240;
    screen_touch_read(NULL, &point);
    assert(!point.state && cancels == 2 && touch_errors == 18);
    puts("PASS Y2 touch wake, held key cancellation, timeouts, I2C bus recovery and bounds");
}
