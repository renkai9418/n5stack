#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "es3c40p_voice.h"
#include "es3c40p_wifi.h"
#include "mageai_studio.h"
#include "sdkconfig.h"

#if CONFIG_MAGEAI_YIXING_Y2
#include "yixing_y2_battery_estimate.h"
#define BOARD_NAME "Yixing Y2"
#define BOARD_SCREEN_WIDTH 240
#define BOARD_SCREEN_HEIGHT 320
#define BOARD_Y2_SDA_PIN GPIO_NUM_1
#define BOARD_Y2_SCL_PIN GPIO_NUM_2
#define BOARD_Y2_SHARED_RESET_PIN GPIO_NUM_7
#define BOARD_Y2_LCD_CS_PIN GPIO_NUM_10
#define BOARD_Y2_BACKLIGHT_PIN GPIO_NUM_12

void board_y2_charging_init(i2c_master_bus_handle_t bus);
y2_charge_signal_t board_y2_charging_sample(void);
esp_err_t board_y2_i2c_recover(void);
unsigned board_y2_i2c_recoveries(void);
bool board_y2_side_keys_read(bool *up_pressed, bool *down_pressed);
void board_y2_touch_stats(cJSON *frame);
typedef struct {
    int raw, filtered, millivolts;
    bool calibrated, usb_host, low, low_power, critical;
    int64_t time_us;
    y2_charge_signal_t signal;
    y2_power_state_t power;
    y2_estimate_t estimate;
} board_y2_battery_t;

board_y2_battery_t board_y2_battery_snapshot(void);
#define Y2_BATTERY_TRACE_SIZE 90
unsigned board_y2_battery_sequence(void);
bool board_y2_battery_read(unsigned sequence, board_y2_battery_t *sample);
#else
#define BOARD_NAME "ES3C40P"
#define BOARD_SCREEN_WIDTH 320
#define BOARD_SCREEN_HEIGHT 480
#endif

void board_battery_init(void);
int board_battery_sample(void);
int board_battery_millivolts(void);
int board_battery_percent(void);

#define BOARD_AUDIO_RATE 16000
#define BOARD_AUDIO_MAX_BYTES (BOARD_AUDIO_RATE * 2 * 8)

typedef bool (*board_command_fn)(const char *command);
typedef void (*board_record_fn)(int16_t *pcm, size_t bytes, esp_err_t error, bool diagnostic,
    bool streamed);
typedef bool (*board_voice_segment_fn)(board_voice_stream_t *stream);

esp_err_t board_screen_start(i2c_master_bus_handle_t i2c, board_command_fn command);
bool board_screen_has_unsaved_text(void);
void board_screen_status(const char *status, const char *detail);
int64_t board_screen_voice_presented(void);
void board_screen_wifi_setup(const char *ssid, const char *password);
void board_screen_wifi_network(const char *ssid);
void board_screen_wifi_scan_result(const board_wifi_network_t *networks, size_t count);
bool board_screen_wifi_credentials(char ssid[33], char password[64], bool *use_saved);
void board_screen_settings(bool open);
void board_screen_touch(int x, int y, bool pressed);
void board_screen_toggle(void);
void board_screen_set_powered(bool powered);
void board_screen_idle_status(bool *awake, uint16_t *seconds);
bool board_screen_is_awake(void);
bool board_screen_agent_visible(void);
#if CONFIG_MAGEAI_YIXING_Y2
bool board_screen_page_retrying(void);
void board_screen_schedule_page_sync(void);
const char *board_screen_take_page_sync(bool host);
void board_screen_page_sync_missed(void);
#else
static inline bool board_screen_page_retrying(void) { return false; }
#endif
void board_screen_load_preferences(void);
bool board_screen_command(const char *command);
void board_screen_pairing(const char *code);
void board_screen_request(const char *action, bool wifi, bool quiet, const char *session);
void board_screen_navigate(const char *session);
bool board_screen_draft_action(unsigned ticket, const char *session, const char *text, bool send, bool deferred);
unsigned board_screen_stop_target(const char *session, char *turn, size_t capacity);
void board_screen_message_result(const char *session, const cJSON *messages);
void board_screen_history_result(const char *session, const cJSON *page);
void board_screen_record(const cJSON *record);
void board_screen_studio_result(const studio_result_t *result);
unsigned board_screen_app_import_session(void);
void board_screen_app_import_link(unsigned session, const char *url);
bool board_screen_app_import_preview(unsigned session, cJSON *app);
bool board_screen_note_can_start(void);
void board_screen_note_progress(note_progress_t progress);
bool board_screen_note_append(const char *text);
int64_t board_screen_benchmark(unsigned frames);
esp_err_t board_screen_test(const char *mode);
uint8_t *board_screen_snapshot(size_t *size);

esp_err_t board_mic_init(i2c_master_bus_handle_t i2c);
esp_err_t board_mic_begin(bool diagnostic, board_voice_stream_t *stream, board_record_fn finished);
esp_err_t board_mic_begin_note(board_voice_stream_t *stream, board_voice_segment_fn segment, board_record_fn finished);
void board_mic_end(void);
