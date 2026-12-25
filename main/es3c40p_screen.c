#include "es3c40p.h"

#include <stdatomic.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "agent_link_session.h"
#include "yixing_y2_page_sync.h"
#include "agent_link_choice.h"
#include "chat_markdown.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#if CONFIG_MAGEAI_YIXING_Y2
#include "driver/ledc.h"
#include "esp_lcd_panel_vendor.h"
#include "yixing_y2_keys.h"
#include "yixing_y2_touch.h"
#else
#include "esp_lcd_st7796.h"
#endif
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lvgl_port.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "es3c40p_strings.h"
#include "es3c40p_portal.h"
#include "es3c40p_wifi.h"
#include "mageai_app_import.h"
#if CONFIG_MAGEAI_OTA_UPDATES
#include "mageai_ota.h"
#endif
#include "nvs.h"
#include "note_drafts.h"
#include "message_reader.h"
#include "tile_stack.h"
#if CONFIG_MAGEAI_ES3C40P
#include "sd_media.h"
#endif

LV_FONT_DECLARE(mageai_cjk_11);
LV_FONT_DECLARE(mageai_cjk_14);
LV_FONT_DECLARE(mageai_cjk_14_bold);
LV_FONT_DECLARE(mageai_cjk_17);
LV_FONT_DECLARE(relay_symbols);
LV_FONT_DECLARE(mageai_chat_mono);

#define SCREEN_W BOARD_SCREEN_WIDTH
#define SCREEN_H BOARD_SCREEN_HEIGHT
#define PAGE_INSET 12
#if CONFIG_MAGEAI_YIXING_Y2
// Two 16-row RGB565 strips leave 45 KiB more internal DMA RAM for Wi-Fi and TLS.
#define BUFFER_ROWS 16
#define BACKLIGHT_PIN BOARD_Y2_BACKLIGHT_PIN
#define DEFAULT_SCREEN_IDLE_SECONDS 30
#else
#define BUFFER_ROWS 64
#define BACKLIGHT_PIN GPIO_NUM_45
#define DEFAULT_SCREEN_IDLE_SECONDS 60
#endif

static const char *TAG = "es3c40p-screen";
static board_command_fn post;
static lv_display_t *display_handle;
static esp_lcd_panel_handle_t lcd_panel;
static esp_lcd_panel_io_handle_t lcd_panel_io;
static lv_timer_t *panel_test_timer;
static atomic_bool screen_awake;
static atomic_bool agent_page_visible;
#if CONFIG_MAGEAI_YIXING_Y2
static atomic_bool page_sync_pending, page_retrying;
static atomic_uint page_generation = 1, page_due_ms;
static y2_page_sync_t page_sync;
static unsigned dispatch_generation, pending_generation;
static y2_page_observation_t pending_observation;
static void reset_page_sync(bool requested, bool same_page);
static lv_timer_t *touch_timer, *side_keys_timer;
static y2_side_keys_t side_keys;
static bool backlight_pwm, backlight_dim;

static uint32_t screen_tick_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void y2_backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t channel = {
        .gpio_num = BACKLIGHT_PIN, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0, .hpoint = 0,
    };
    if (ledc_timer_config(&timer) == ESP_OK && ledc_channel_config(&channel) == ESP_OK) {
        backlight_pwm = true;
    } else {
        ESP_LOGW(TAG, "Backlight PWM unavailable, using digital GPIO");
    }
}

static esp_err_t y2_set_backlight(bool on, bool dim)
{
    if (!backlight_pwm) return gpio_set_level(BACKLIGHT_PIN, on ? 1 : 0);
    if (!on) return ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    // ~45% duty when battery <= 20% cuts LED current and voltage sag while remaining readable.
    const uint32_t duty = dim ? 460 : 1023;
    const esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    return err == ESP_OK ? ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) : err;
}
#endif
static bool screen_powered = true;
static uint16_t screen_idle_seconds = DEFAULT_SCREEN_IDLE_SECONDS;
static int64_t screen_activity_us;
#if CONFIG_MAGEAI_YIXING_Y2
static i2c_master_dev_handle_t y2_touch;
static atomic_uint touch_reads, touch_errors, touch_presses, touch_recoveries;

void board_y2_touch_stats(cJSON *frame)
{
    cJSON_AddNumberToObject(frame, "touchReads", atomic_load(&touch_reads));
    cJSON_AddNumberToObject(frame, "touchErrors", atomic_load(&touch_errors));
    cJSON_AddNumberToObject(frame, "touchPresses", atomic_load(&touch_presses));
    cJSON_AddNumberToObject(frame, "touchRecoveries", atomic_load(&touch_recoveries));
    cJSON_AddNumberToObject(frame, "i2cRecoveries", board_y2_i2c_recoveries());
}

static void y2_touch_configure(void)
{
    // Same thresholds and scan periods as the board's FT5x06 driver.
    static const uint8_t settings[][2] = {
        {0x80, 70}, {0x81, 60}, {0x82, 16}, {0x83, 60}, {0x84, 10},
        {0x85, 20}, {0x87, 2}, {0x88, 12}, {0x89, 40},
    };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        if (i2c_master_transmit(y2_touch, settings[i], 2, 20) != ESP_OK)
            atomic_fetch_add(&touch_errors, 1);
    }
}
#else
static lv_indev_read_cb_t touch_driver_read;
#endif
typedef struct { bool down, consumed; } screen_touch_t;
static screen_touch_t physical_touch, simulated_touch;

static const struct { uint16_t seconds; const char *name; } idle_choices[] = {
    {30, "30 秒"}, {60, "1 分钟"}, {120, "2 分钟"}, {300, "5 分钟"}, {0, "保持亮屏"},
};

static void close_approval_confirmation(lv_event_t *event);
static void close_note_confirmation(void);
static void stop_agent_refresh(bool success);
static void refresh_agent_chrome(void);

// Draft actions refer to one uninterrupted review, even if the next draft has identical text.
static unsigned draft_ticket = 1;
static unsigned pressed_draft_ticket;
static bool pressed_draft_send;
static bool draft_action_queued;

static void invalidate_draft_action(void)
{
    if (++draft_ticket == 0) ++draft_ticket;
    pressed_draft_ticket = 0;
    draft_action_queued = false;
}

static void set_screen_awake(bool awake)
{
    if (awake && !screen_powered) return;
    if (awake) screen_activity_us = esp_timer_get_time();
    if (screen_awake == awake) return;
    lv_timer_t *refresh = lv_display_get_refr_timer(display_handle);
    if (!awake) {
#if CONFIG_MAGEAI_YIXING_Y2
        if (y2_set_backlight(false, false) != ESP_OK) return;
#else
        if (gpio_set_level(BACKLIGHT_PIN, 0) != ESP_OK) return;
#endif
        close_approval_confirmation(NULL);
        close_note_confirmation();
        invalidate_draft_action();
        stop_agent_refresh(false);
        lv_timer_pause(refresh);
    }
    const esp_err_t err = esp_lcd_panel_disp_on_off(lcd_panel, awake);
    if (err != ESP_OK) ESP_LOGW(TAG, "LCD power change: %s", esp_err_to_name(err));
    if (awake) {
#if CONFIG_MAGEAI_YIXING_Y2
        if (y2_set_backlight(true, backlight_dim) != ESP_OK) return;
#else
        if (gpio_set_level(BACKLIGHT_PIN, 1) != ESP_OK) return;
#endif
        if (!panel_test_timer) {
            lv_obj_invalidate(lv_display_get_screen_active(display_handle));
            lv_timer_resume(refresh);
        }
    }
    screen_awake = awake;
#if CONFIG_MAGEAI_YIXING_Y2
    if (touch_timer) lv_timer_set_period(touch_timer, awake ? 12 : 36);
    if (side_keys_timer) {
        if (awake) {
            y2_side_keys_reset(&side_keys);
            lv_timer_resume(side_keys_timer);
        } else {
            lv_timer_pause(side_keys_timer);
        }
    }
    reset_page_sync(awake, true);
    refresh_agent_chrome();
#endif
}

static void filter_screen_touch(lv_indev_data_t *data, screen_touch_t *touch)
{
    const bool was_down = touch->down;
    touch->down = data->state == LV_INDEV_STATE_PRESSED;
    if (!touch->down) {
        touch->consumed = false;
        if (was_down && screen_awake) screen_activity_us = esp_timer_get_time();
        return;
    }
    if (!screen_awake || !screen_powered) {
        touch->consumed = true;
        if (!was_down && screen_powered) set_screen_awake(true);
    }
    if (touch->consumed) data->state = LV_INDEV_STATE_RELEASED;
    if (screen_awake) screen_activity_us = esp_timer_get_time();
}

static void screen_touch_read(lv_indev_t *input, lv_indev_data_t *data)
{
#if CONFIG_MAGEAI_YIXING_Y2
    static bool wait_up;
    static unsigned consecutive_errors;
    const uint8_t reg = 0x02;
    uint8_t packet[5];
    int x = 0, y = 0;
    const esp_err_t err = i2c_master_transmit_receive(y2_touch, &reg, 1, packet, sizeof(packet), 20);
    const y2_touch_state_t state = err == ESP_OK ? y2_touch_decode(packet, &x, &y) : Y2_TOUCH_INVALID;
    atomic_fetch_add(&touch_reads, 1);
    data->state = LV_INDEV_STATE_RELEASED;
    if (state == Y2_TOUCH_INVALID) {
        atomic_fetch_add(&touch_errors, 1);
        // A failed read must never confirm the button under a held finger.
        if (physical_touch.down) lv_indev_wait_release(input);
        wait_up = true;
        if (++consecutive_errors >= 5) {
            consecutive_errors = 0;
            // Recover stuck I2C/FT6336 without touching shared LCD reset GPIO7.
            if (board_y2_i2c_recover() == ESP_OK) {
                y2_touch_configure();
                atomic_fetch_add(&touch_recoveries, 1);
            }
        }
    } else if (state == Y2_TOUCH_UP) {
        consecutive_errors = 0;
        wait_up = false;
    } else if (!wait_up) {
        consecutive_errors = 0;
        if (!physical_touch.down) atomic_fetch_add(&touch_presses, 1);
        data->point = (lv_point_t){x, y};
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        consecutive_errors = 0;
    }
#else
    touch_driver_read(input, data);
#endif
    filter_screen_touch(data, &physical_touch);
}

void board_screen_idle_status(bool *awake, uint16_t *seconds)
{
    if (!display_handle || !lvgl_port_lock(0)) return;
    *awake = screen_awake;
    *seconds = screen_idle_seconds;
    lvgl_port_unlock();
}

bool board_screen_is_awake(void)
{
    return atomic_load(&screen_awake);
}

bool board_screen_agent_visible(void)
{
    return atomic_load(&agent_page_visible);
}

#if CONFIG_MAGEAI_YIXING_Y2
bool board_screen_page_retrying(void)
{
    return atomic_load(&page_sync_pending) || atomic_load(&page_retrying);
}

void board_screen_schedule_page_sync(void)
{
    atomic_store(&page_sync_pending, true);
}
#endif
static bool voice_refresh_pending;
static int64_t voice_presented_us;

static void voice_refresh_ready(lv_event_t *event)
{
    if (!voice_refresh_pending) return;
    voice_refresh_pending = false;
    esp_lcd_panel_io_handle_t io = lv_event_get_user_data(event);
    // A parameter write with no command or data waits for the LCD SPI transfers.
    if (esp_lcd_panel_io_tx_param(io, -1, NULL, 0) == ESP_OK) voice_presented_us = esp_timer_get_time();
}

int64_t board_screen_voice_presented(void)
{
    if (!display_handle || !lvgl_port_lock(0)) return 0;
    const int64_t presented = voice_presented_us;
    lvgl_port_unlock();
    return presented;
}
static lv_obj_t *state_label;
static lv_obj_t *connection_label;
static lv_obj_t *items;
static lv_obj_t *draft_label;
static lv_obj_t *draft_view;
static lv_obj_t *send_button;
static lv_obj_t *discard_button;
static lv_obj_t *redo_button;
static lv_obj_t *record_button;
static lv_obj_t *session_retry_button;
static lv_obj_t *stop_button;
static lv_obj_t *confirmation;
static lv_obj_t *choice_panel;
static lv_obj_t *choice_overlay;
static lv_obj_t *choice_sheet;
static lv_obj_t *choice_sheet_title;
static lv_obj_t *choice_collapse_label;
static lv_obj_t *choice_expand;
static lv_obj_t *choice_keyboard;
static lv_obj_t *choice_entry;
static lv_obj_t *choice_voice_label;
static lv_obj_t *choice_voice_button;
static bool choice_collapsed;
static char answer_recording_choice[25];
static lv_obj_t *approval_confirmation;
static char approval_ticket[CHOICE_TICKET_BYTES];
static int64_t approval_opened_us;
static lv_obj_t *wifi_setup_panel;
static lv_obj_t *wifi_password;
static lv_obj_t *wifi_device_feedback;
static lv_obj_t *wifi_device_submit;
static lv_obj_t *wifi_device_keyboard;
static lv_obj_t *wifi_device_reveal_label;
static board_wifi_network_t wifi_devices[BOARD_WIFI_SCAN_MAX];
static board_wifi_network_t wifi_selected;
static board_wifi_network_t saved_networks[BOARD_KNOWN_NETWORKS];
static size_t saved_network_count;
static size_t wifi_device_count;
static bool wifi_device_scanning;
static bool wifi_device_connecting;
static lv_obj_t *pairing_panel;

typedef enum { VIEW_NONE, VIEW_SESSIONS, VIEW_HISTORY } view_kind_t;
static view_kind_t pending_view;
static view_kind_t visible_view;
static cJSON *pending_items;
static cJSON *visible_items;
static cJSON *home_cache;
static cJSON *chat_cache;
static lv_obj_t *usage_content;
static cJSON *pending_choice;
static cJSON *visible_choice;
static bool pending_incomplete;
static char pending_turn[48], pending_phase[48];
static char pending_turn_id[SESSION_TURN_CAPACITY];
static char stop_turn[SESSION_TURN_CAPACITY];
static unsigned stop_ticket, pressed_stop_ticket;
static char pending_reason[160];
static char pending_title[363];
static char pending_session_id[33];
static char visible_session_id[33];
static char reading_id[128];
static char *reading_text;
static unsigned reading_page, reading_pages;
static bool reading_history, history_waiting, reading_truncated;
static const char *reading_author;
static char history_next[171];
static char unconfirmed_session_id[33];
static char cached_chat_id[33];
static char cached_chat_title[363];
static bool cached_chat_active;
static bool cached_chat_title_is_placeholder;
static session_access_t cached_chat_access;
static bool waiting_history;
static bool chat_title_is_placeholder;
static lv_font_t font_small;
static lv_font_t font_body;
static lv_font_t font_title;
static lv_font_t font_chat_bold;
static lv_font_t font_chat_code;
static bool draft_visible;
static bool redo_armed;
static bool turn_active;
static session_access_t turn_access;
static session_retry_t session_retry;
static bool recording_active;
static bool transcription_pending;

void board_screen_toggle(void)
{
    if (!display_handle || !lvgl_port_lock(0)) return;
    if (screen_powered && (!screen_awake || (!physical_touch.down && !simulated_touch.down && !recording_active))) {
        set_screen_awake(!screen_awake);
    }
    lvgl_port_unlock();
}

void board_screen_set_powered(bool powered)
{
    if (!display_handle || !lvgl_port_lock(0)) return;
    screen_powered = powered;
    set_screen_awake(powered);
    lvgl_port_unlock();
}
static bool send_pending;
static bool stop_pending;
static bool choice_pending;
static bool sync_failed;
static bool pending_request_quiet;
static char displayed_turn[48];
static char displayed_reason[160];

enum {
    PAPER = 0x0B0D0E, INK = 0xF0F1EE, DIM = 0xAEB8B7, LINE = 0x343C3D,
    PANEL = 0x181C1E, SOFT = 0x242B2D, ACCENT = 0x9CE8CA, ACCENT_SOFT = 0x192D27,
    GOOD = 0x9CE8CA, GOOD_SOFT = 0x192D27, WARN = 0xECCE93, WARN_SOFT = 0x30271A,
    BAD = 0xF3A6A6, BAD_SOFT = 0x352125,
};

typedef enum {
    SHELL_HOME, SHELL_AGENT, SHELL_MESSAGE, SHELL_USAGE, SHELL_SETTINGS, SHELL_WIFI, SHELL_WORKSTATION,
    SHELL_WIFI_DEVICE, SHELL_WIFI_PASSWORD,
    SHELL_LANGUAGE, SHELL_TIME_ZONE, SHELL_SCREEN_IDLE, SHELL_ABOUT, SHELL_STORE, SHELL_APP, SHELL_REMOVE, SHELL_TIMER,
    SHELL_STUDIO_VOICE, SHELL_NOTE_HISTORY, SHELL_NOTE_DETAIL, SHELL_STUDIO_APP, SHELL_STUDIO_RUN, SHELL_APP_IMPORT,
} shell_page_t;

typedef struct {
    const char *id;
    const char *label;
    const char *rule;
} time_zone_t;

// Newlib uses POSIX TZ rules rather than a zoneinfo database.
static const time_zone_t time_zones[] = {
    {"Asia/Shanghai", "中国标准时间", "CST-8"},
    {"Asia/Tokyo", "日本标准时间", "JST-9"},
    {"Asia/Seoul", "首尔", "KST-9"},
    {"Asia/Singapore", "新加坡", "SGT-8"},
    {"Asia/Bangkok", "曼谷", "ICT-7"},
    {"Asia/Kolkata", "印度标准时间", "IST-5:30"},
    {"Asia/Dubai", "迪拜", "GST-4"},
    {"Australia/Perth", "珀斯", "AWST-8"},
    {"Australia/Sydney", "悉尼", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Pacific/Auckland", "奥克兰", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"Europe/London", "伦敦", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Europe/Paris", "中欧时间", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Helsinki", "东欧时间", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"America/New_York", "美国东部时间", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Chicago", "美国中部时间", "CST6CDT,M3.2.0,M11.1.0"},
    {"America/Denver", "美国山地时间", "MST7MDT,M3.2.0,M11.1.0"},
    {"America/Phoenix", "凤凰城", "MST7"},
    {"America/Los_Angeles", "美国太平洋时间", "PST8PDT,M3.2.0,M11.1.0"},
    {"America/Sao_Paulo", "圣保罗", "BRT3"},
    {"Pacific/Honolulu", "檀香山", "HST10"},
    {"UTC", "UTC", "UTC0"},
};

static const time_zone_t *time_zone = &time_zones[0];
static shell_page_t shell_page;
static lv_obj_t *body;
static lv_obj_t *connection_icon;
static lv_obj_t *clock_label;
static lv_obj_t *battery_icon;
static lv_obj_t *battery_label;
#if CONFIG_MAGEAI_YIXING_Y2
static lv_obj_t *charge_icon;
#endif
static lv_obj_t *chat_title;
static lv_obj_t *agent_back_icon;
static lv_obj_t *state_dot;
static lv_obj_t *agent_sync;
static lv_obj_t *agent_sync_icon;
static bool agent_refreshing;
static bool auto_refresh_spinning;
static lv_obj_t *agent_connection;
static lv_obj_t *agent_pair;
static lv_obj_t *chat_state;
static lv_obj_t *workstation_status;
static lv_obj_t *discard_text;
static lv_obj_t *redo_text;
static lv_obj_t *draft_heading;
static const char *state_copy;
static bool workstation_reachable;
static bool wifi_online;
static bool workstation_bound;
static uint32_t current_state_color;
static lv_obj_t *composer;
static lv_obj_t *record_text;
static lv_obj_t *send_text;
static lv_obj_t *stop_text;
static lv_obj_t *toast_box;
static lv_obj_t *toast_title;
static lv_obj_t *toast_detail;
static lv_timer_t *toast_timer;
static lv_obj_t *shell;
static lv_obj_t *wifi_settings_label;
static lv_obj_t *timer_value;
static bool timer_installed;
static bool installed_tab = true;
static cJSON *studio_catalog;
static cJSON *studio_installed;
static cJSON *studio_app;
static char studio_slug[33];
#define APP_IMPORT_TIMEOUT_US (180 * 1000000LL)
static atomic_uint app_import_session;
static int64_t app_import_deadline;
static char app_import_url[APP_IMPORT_URL_BYTES];
static bool app_import_link_ready;
static cJSON *app_import_package;
#define NOTE_PAGE_BYTES 1440
static note_book_t notes;
static lv_obj_t *note_switch_button, *note_menu, *note_more, *note_heading;
static bool note_menu_open, note_discard_armed;
static note_progress_t note_progress;
#ifdef MAGEAI_USB_NOTE_QA
static bool usb_note_ready;
#endif
static bool studio_note_recording, studio_note_finalizing;
static bool note_buffering, note_buffer_full;
#if CONFIG_MAGEAI_ES3C40P
static bool note_sd_busy;
#endif
static unsigned studio_next;
#if CONFIG_MAGEAI_YIXING_Y2
static unsigned studio_before, studio_requested_before, studio_read_id;
#endif
typedef enum { FETCH_NONE, FETCH_PENDING, FETCH_READY, FETCH_ERROR } fetch_state_t;
static fetch_state_t studio_catalog_state;
static fetch_state_t studio_app_state;
static shell_page_t studio_run_parent = SHELL_STUDIO_APP;
#define STUDIO_APP_LIMIT 6
typedef struct {
    char slug[sizeof(studio_slug)];
    int64_t end_us;
} studio_timer_t;
static studio_timer_t studio_timers[STUDIO_APP_LIMIT];

static studio_timer_t *studio_timer_for(const char *slug)
{
    for (size_t i = 0; i < STUDIO_APP_LIMIT; ++i) {
        if (!strcmp(studio_timers[i].slug, slug)) return &studio_timers[i];
    }
    return NULL;
}

static lv_obj_t *studio_timer_value;
static tile_stack_t studio_game;
static bool studio_game_started;
static bool studio_game_2048;
static lv_obj_t *studio_game_tiles[16];
static lv_obj_t *studio_game_score, *studio_game_status;
static lv_obj_t *studio_voice_button;
static lv_obj_t *studio_voice_label;
static lv_obj_t *studio_note_label;
static lv_obj_t *studio_note_status, *studio_note_view, *studio_note_pages;
static lv_obj_t *studio_note_prev, *studio_note_next, *studio_note_discard;
static lv_obj_t *shell_content;
#if CONFIG_MAGEAI_ES3C40P
static lv_obj_t *studio_note_save, *studio_note_history;
#endif
static int64_t timer_end_us;
static char connected_ssid[33];

static void show_shell(shell_page_t page);
static void sync_choice_sheet(void);
static void close_choice_sheet(lv_event_t *event);
static void open_choice_sheet(lv_event_t *event);
static void choice_keyboard_event(lv_event_t *event);
static const char *field(const cJSON *record, const char *name);
static const char *studio_text(const cJSON *app, const char *name);
static void open_launcher_app(lv_event_t *event);
static void disable_control(lv_obj_t *control, bool disabled);
#if CONFIG_MAGEAI_ES3C40P
static void note_open_history(lv_event_t *event);
#endif

static size_t note_boundary(const note_draft_t *draft, size_t offset)
{
    while (offset < draft->length && ((unsigned char)draft->text[offset] & 0xc0) == 0x80) ++offset;
    return offset;
}

static void refresh_studio_voice(void)
{
    if (!studio_voice_button) return;
    const note_draft_t *draft = note_current(&notes);
    const bool active = studio_note_recording || studio_note_finalizing;
    const bool has_text = draft->length != 0;
    const bool paused = active && note_progress.paused;
    const bool live = active && !paused;
    const bool full = notes.count == NOTE_DRAFT_LIMIT;
    bool sd_busy = false;
#if CONFIG_MAGEAI_ES3C40P
    sd_busy = note_sd_busy;
    disable_control(studio_note_save, sd_busy || active || !has_text);
    disable_control(studio_note_history, sd_busy || active);
#endif
#if CONFIG_MAGEAI_ES3C40P
    const bool can_more = !live; // Allow opening saved SD notes with no in-memory draft.
#else
    const bool can_more = !live && (has_text || paused);
#endif
    if (!can_more) note_menu_open = false;
    const bool can_discard = paused || (!active && has_text);
    lv_obj_set_flag(note_menu, LV_OBJ_FLAG_HIDDEN, !note_menu_open);
    lv_obj_set_flag(studio_note_view, LV_OBJ_FLAG_HIDDEN, note_menu_open);
    lv_obj_set_flag(note_more, LV_OBJ_FLAG_HIDDEN, !can_more);
    lv_label_set_text(lv_obj_get_child(note_more, 0), tr(note_menu_open ? "返回" : "更多"));
    const bool waiting_reply = paused && note_progress.waiting_reply;
    lv_label_set_text(studio_voice_label, tr(waiting_reply ? "核对中" : paused ? "补传" : studio_note_recording ? "结束" :
        studio_note_finalizing ? "转写中" : has_text ? "新录" : "开始录音"));
    disable_control(studio_voice_button, sd_busy || waiting_reply || (paused ? !note_progress.can_retry :
        !studio_note_recording && (live || full || !board_studio_voice_configured())));
    lv_obj_set_flag(note_switch_button, LV_OBJ_FLAG_HIDDEN, active || notes.count < 2);
    disable_control(note_switch_button, sd_busy);
    if (!active && notes.count > 1)
        lv_label_set_text_fmt(lv_obj_get_child(note_switch_button, 0), tr("切换草稿 %u/%u"),
            notes.selected + 1, notes.count);
    lv_obj_set_flag(studio_note_discard, LV_OBJ_FLAG_HIDDEN, !can_discard);
    disable_control(studio_note_discard, sd_busy || !can_discard);
    lv_label_set_text(lv_obj_get_child(studio_note_discard, 0), tr(note_discard_armed ? "确认丢弃" :
        paused ? "放弃剩余音频" : "丢弃草稿"));

    unsigned pages = draft->length ? (draft->length - 1) / NOTE_PAGE_BYTES + 1 : 1;
    if (pages > 1 && note_boundary(draft, (pages - 1) * NOTE_PAGE_BYTES) >= draft->length) --pages;
    if (active) {
        lv_label_set_text_fmt(note_heading, tr("已转 %u  待转 %u  失败 %u  空段 %u"),
            note_progress.converted, note_progress.pending, note_progress.failed, note_progress.empty);
    } else if (has_text) {
        lv_label_set_text_fmt(note_heading, tr("草稿 %u/%u   第 %u/%u 页   %u 字"),
            notes.selected + 1, notes.count, draft->page + 1, pages, draft->characters);
    }
    lv_obj_set_flag(note_heading, LV_OBJ_FLAG_HIDDEN, !active && !has_text);
    const char *message =
#ifdef MAGEAI_USB_NOTE_QA
        usb_note_ready && !paused ? "USB 本地转写" :
#endif
        waiting_reply ? "等待转写结果，重启后清除" :
        paused ? (note_progress.can_retry ? "待补传，重启后清除" : "补传受阻，重启后清除") :
        note_buffer_full ? "缓存已满，录音已停止。正在处理余下录音。" :
        note_buffering && studio_note_finalizing ? "录音已停止，等待补传。" :
        note_buffering ? "录音中，音频暂存，等待补传。" :
        studio_note_recording ? "录音转写中" : studio_note_finalizing ? "正在处理余下录音" :
        !board_studio_voice_configured() && !has_text ? "请先绑定工作站" :
        full ? "草稿已满，请先处理一条。" : draft->interrupted ? "录音中断，已转写的文字仍可查看" :
        "临时草稿，重启后清除";
    if (draft->empty && !active)
        lv_label_set_text_fmt(studio_note_status, tr("%u 段未识别，重启后清除"), draft->empty);
    else lv_label_set_text(studio_note_status, tr(message));
    const bool paged = !live && pages > 1 && !note_menu_open;
    lv_obj_set_flag(studio_note_prev, LV_OBJ_FLAG_HIDDEN, !paged);
    lv_obj_set_flag(studio_note_next, LV_OBJ_FLAG_HIDDEN, !paged);
    disable_control(studio_note_prev, draft->page == 0);
    disable_control(studio_note_next, draft->page + 1 >= pages);
    size_t start = live && draft->length > NOTE_PAGE_BYTES ? draft->length - NOTE_PAGE_BYTES :
        (size_t)draft->page * NOTE_PAGE_BYTES;
    size_t end = live ? draft->length : start + NOTE_PAGE_BYTES;
    if (end > draft->length) end = draft->length;
    start = note_boundary(draft, start);
    end = note_boundary(draft, end);
    if (has_text && end > start) {
        char page[NOTE_PAGE_BYTES + 4];
        memcpy(page, draft->text + start, end - start);
        page[end - start] = '\0';
        lv_label_set_text(studio_note_label, page);
        if (live) lv_obj_scroll_to_y(studio_note_view, lv_obj_get_scroll_y(studio_note_view) +
            lv_obj_get_scroll_bottom(studio_note_view), LV_ANIM_OFF);
    } else {
        lv_label_set_text(studio_note_label, tr("草稿会显示在这里"));
    }
}

static bool note_available(void)
{
#if CONFIG_MAGEAI_ES3C40P
    if (note_sd_busy) return false;
#endif
    return notes.count < NOTE_DRAFT_LIMIT && !studio_note_recording && !studio_note_finalizing;
}

bool board_screen_note_can_start(void)
{
    if (!display_handle || !lvgl_port_lock(0)) return false;
    const bool ready = note_available();
    lvgl_port_unlock();
    return ready;
}

static void *note_allocate(size_t bytes)
{
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

bool board_screen_note_append(const char *text)
{
    if (!display_handle || !lvgl_port_lock(0)) return false;
    const bool ok = (studio_note_recording || studio_note_finalizing) && note_append(&notes, text, note_allocate);
    if (ok) refresh_studio_voice();
    lvgl_port_unlock();
    return ok;
}

void board_screen_note_progress(note_progress_t progress)
{
    if (!display_handle || !lvgl_port_lock(0)) return;
    if (studio_note_recording || studio_note_finalizing) {
        if (progress.paused != note_progress.paused || progress.waiting_reply != note_progress.waiting_reply) {
            note_menu_open = note_discard_armed = false;
            if (studio_voice_button) lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
            note_current(&notes)->page = 0;
        }
        note_progress = progress;
        note_draft_t *draft = note_current(&notes);
        draft->converted = progress.converted;
        draft->empty = progress.empty;
        draft->silent = progress.silent;
        refresh_studio_voice();
    }
    lvgl_port_unlock();
}

static void close_note_confirmation(void)
{
    if (!note_discard_armed) return;
    note_menu_open = note_discard_armed = false;
    refresh_studio_voice();
}

static void reset_note_controls(void)
{
    note_menu_open = note_discard_armed = false;
    if (!studio_voice_button) return;
    lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
}

static void note_erase_draft(void)
{
    note_remove(&notes);
    reset_note_controls();
}

static void switch_note(lv_event_t *event)
{
    (void)event;
    if (studio_note_recording || studio_note_finalizing || notes.count < 2) return;
#if CONFIG_MAGEAI_ES3C40P
    if (note_sd_busy) return;
#endif
    notes.selected = (notes.selected + 1) % notes.count;
    note_current(&notes)->page = 0;
    reset_note_controls();
    refresh_studio_voice();
    lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
}

static void refresh_agent_chrome(void);
static void refresh_language(void);
static void render_usage(lv_obj_t *parent);
static void render_home(const cJSON *records);

static lv_obj_t *plain(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void fill(lv_obj_t *obj, uint32_t color, int32_t radius)
{
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
}

static void outline(lv_obj_t *obj, lv_border_side_t side)
{
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(LINE), 0);
    lv_obj_set_style_border_side(obj, side, 0);
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(color), 0);
    lv_label_set_text(obj, text);
    return obj;
}

static void label_width(lv_obj_t *obj, lv_label_long_mode_t mode)
{
    lv_obj_set_width(obj, lv_pct(100));
    lv_label_set_long_mode(obj, mode);
}

static void draw_qr(lv_obj_t *parent, const char *payload, int size, int border)
{
    // Reserve the quiet zone outside the QR canvas so no modules are covered.
    lv_obj_t *frame = plain(parent);
    lv_obj_set_size(frame, size + border * 2, size + border * 2);
    fill(frame, 0xFFFFFF, 0);
    lv_obj_t *qr = lv_qrcode_create(frame);
    lv_qrcode_set_size(qr, size);
    lv_obj_center(qr);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    if (lv_qrcode_update(qr, payload, strlen(payload)) != LV_RESULT_OK) lv_obj_delete(frame);
}

static lv_obj_t *column(lv_obj_t *parent, int32_t gap)
{
    lv_obj_t *obj = plain(parent);
    lv_obj_set_size(obj, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(obj, gap, 0);
    return obj;
}

static lv_obj_t *row(lv_obj_t *parent)
{
    lv_obj_t *obj = plain(parent);
    lv_obj_set_size(obj, lv_pct(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return obj;
}

static lv_obj_t *inline_row(lv_obj_t *parent, int32_t gap)
{
    lv_obj_t *obj = row(parent);
    lv_obj_set_width(obj, LV_SIZE_CONTENT);
    lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(obj, gap, 0);
    return obj;
}

static lv_obj_t *dot(lv_obj_t *parent, int size, uint32_t color)
{
    lv_obj_t *obj = plain(parent);
    lv_obj_set_size(obj, size, size);
    fill(obj, color, LV_RADIUS_CIRCLE);
    return obj;
}

static void disable_control(lv_obj_t *control, bool disabled)
{
    if (disabled) lv_obj_add_state(control, LV_STATE_DISABLED);
    else lv_obj_remove_state(control, LV_STATE_DISABLED);
}

static void show_toast(const char *title, const char *detail, uint32_t background);

static bool can_record_draft(void)
{
    if (waiting_history || turn_active || unconfirmed_session_id[0]) return false;
    if (turn_access == SESSION_WRITABLE) return true;
    return turn_access == SESSION_RECHECK && !sync_failed && session_occupied(displayed_turn);
}

static void show_composer(void)
{
    const bool chat = visible_view == VIEW_HISTORY;
    refresh_agent_chrome();
    lv_obj_set_flag(composer, LV_OBJ_FLAG_HIDDEN, !chat);
    const bool voice = recording_active || transcription_pending;
    const bool locked = turn_access != SESSION_WRITABLE || waiting_history;
    const bool can_record = can_record_draft();
    if (!chat || !draft_visible || !can_record) redo_armed = false;
    lv_obj_set_flag(draft_view, LV_OBJ_FLAG_HIDDEN, !chat || !draft_visible || voice || redo_armed);
    lv_obj_set_flag(confirmation, LV_OBJ_FLAG_HIDDEN, !chat || !draft_visible || voice);
    lv_obj_set_flag(discard_button, LV_OBJ_FLAG_HIDDEN, redo_armed);
    lv_obj_set_flag(send_button, LV_OBJ_FLAG_HIDDEN, redo_armed);
    const char *redo_label = tr(redo_armed ? "取消" : "重录");
    if (strcmp(lv_label_get_text(redo_text), redo_label)) lv_label_set_text_static(redo_text, redo_label);
    const bool record = chat && (voice || ((!draft_visible || redo_armed) && can_record));
    lv_obj_set_flag(record_button, LV_OBJ_FLAG_HIDDEN, !record);
    lv_obj_set_flag(stop_button, LV_OBJ_FLAG_HIDDEN, !chat || !turn_active || voice || locked);
    const bool retry = chat && !voice && turn_access == SESSION_RECHECK;
    lv_obj_set_flag(session_retry_button, LV_OBJ_FLAG_HIDDEN, !retry);
    if (retry) {
        disable_control(session_retry_button, session_retry.checking);
        lv_label_set_text_static(lv_obj_get_child(session_retry_button, 0),
            tr(session_retry.checking ? "正在刷新会话" : "重新检查会话"));
    }
    sync_choice_sheet();
    disable_control(record_button, transcription_pending);
    const bool checking = unconfirmed_session_id[0] != '\0';
    disable_control(send_button, !draft_visible || draft_action_queued || send_pending || checking ||
        locked || turn_active || voice || redo_armed);
    disable_control(discard_button, draft_action_queued || send_pending);
    disable_control(redo_button, draft_action_queued || send_pending || !can_record || voice);
    disable_control(stop_button, stop_pending || !stop_turn[0]);
    const char *send_label = checking ? tr("待核对") : send_pending ? tr("发送中") : tr("发送");
    const char *stop_label = stop_pending ? tr("正在停止") : tr("停止");
    if (strcmp(lv_label_get_text(send_text), send_label)) lv_label_set_text_static(send_text, send_label);
    if (strcmp(lv_label_get_text(stop_text), stop_label)) lv_label_set_text_static(stop_text, stop_label);
}

// A touch belongs to the turn on screen at press time, even if a poll
// completes before release or before the application drains its queue.
static void set_stop_turn(const char *turn)
{
    if (!strcmp(stop_turn, turn)) return;
    strlcpy(stop_turn, turn, sizeof(stop_turn));
    if (++stop_ticket == 0) ++stop_ticket;
    pressed_stop_ticket = 0;
    stop_pending = false;
}

unsigned board_screen_stop_target(const char *session, char *turn, size_t capacity)
{
    if (!state_label || !lvgl_port_lock(0)) return 0;
    unsigned ticket = 0;
    if (visible_view == VIEW_HISTORY && !strcmp(session, visible_session_id) &&
        turn_active && !waiting_history && turn_access == SESSION_WRITABLE &&
        stop_turn[0] && strlen(stop_turn) < capacity) {
        strcpy(turn, stop_turn);
        ticket = stop_ticket;
    }
    lvgl_port_unlock();
    return ticket;
}

static void on_stop(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        pressed_stop_ticket = stop_pending || !stop_turn[0] ? 0 : stop_ticket;
    } else if (code == LV_EVENT_PRESS_LOST) {
        pressed_stop_ticket = 0;
    } else if (code == LV_EVENT_CLICKED && pressed_stop_ticket && !stop_pending) {
        char line[24];
        snprintf(line, sizeof(line), "stop %u", pressed_stop_ticket);
        pressed_stop_ticket = 0;
        if (!post(line)) {
            show_toast("请稍等", "请稍后重试。", WARN_SOFT);
            return;
        }
        stop_pending = true;
        show_composer();
    }
}

static bool draft_action_ready(bool send)
{
    if (!screen_awake || shell_page != SHELL_AGENT || visible_view != VIEW_HISTORY ||
        !draft_visible || !visible_session_id[0] || recording_active || transcription_pending || redo_armed) return false;
    // An inaccessible session still allows the user to discard its local copy.
    return !send || (!waiting_history && turn_access == SESSION_WRITABLE && !turn_active &&
        !unconfirmed_session_id[0] && !choice_pending);
}

static void on_draft_action(lv_event_t *event)
{
    const bool send = lv_event_get_user_data(event) != NULL;
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        pressed_draft_send = send;
        pressed_draft_ticket = !send_pending && !draft_action_queued && draft_action_ready(send) ? draft_ticket : 0;
    } else if (code == LV_EVENT_PRESS_LOST) {
        pressed_draft_ticket = 0;
    } else if (code == LV_EVENT_CLICKED) {
        const unsigned ticket = pressed_draft_ticket;
        pressed_draft_ticket = 0;
        if (ticket != draft_ticket || pressed_draft_send != send || send_pending ||
            draft_action_queued || !draft_action_ready(send)) return;
        char line[32];
        snprintf(line, sizeof(line), "%s %u", send ? "confirm" : "discard", ticket);
        draft_action_queued = post(line);
        if (!draft_action_queued) show_toast("请稍等", "请稍后重试。", WARN_SOFT);
        show_composer();
    }
}

bool board_screen_draft_action(unsigned ticket, const char *session, const char *text, bool send, bool deferred)
{
    if (!state_label || !lvgl_port_lock(0)) return false;
    const bool valid = ticket == draft_ticket && draft_action_ready(send) &&
        (deferred ? send_pending : draft_action_queued && !send_pending) &&
        !strcmp(session, visible_session_id) && text[0] && !strcmp(text, lv_label_get_text(draft_label));
    if (!deferred && ticket == draft_ticket) {
        draft_action_queued = false;
        show_composer();
    }
    lvgl_port_unlock();
    return valid;
}

static void on_action(lv_event_t *event)
{
    const char *command = lv_event_get_user_data(event);
    if (strcmp(command, "record") == 0) {
        switch (lv_event_get_code(event)) {
            case LV_EVENT_PRESSED:
                if (post("record-start")) {
                    lv_label_set_text(record_text, tr("准备录音"));
                }
                break;
            case LV_EVENT_RELEASED:
            case LV_EVENT_PRESS_LOST: post("record-stop"); break;
            default: break;
        }
    } else if (lv_event_get_code(event) == LV_EVENT_CLICKED) {
        post(command);
    }
}

static void choose_session(lv_event_t *event)
{
    const char *id = lv_event_get_user_data(event);
    char command[40];
    snprintf(command, sizeof(command), "open %s", id);
    post(command);
}

static void free_session(lv_event_t *event)
{
    free(lv_event_get_user_data(event));
}

static lv_obj_t *control(lv_obj_t *parent, uint32_t background, bool border)
{
    lv_obj_t *obj = lv_button_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, LV_SIZE_CONTENT, 44);
    lv_obj_set_style_min_width(obj, 44, 0);
    lv_obj_set_style_min_height(obj, 44, 0);
    lv_obj_set_style_pad_hor(obj, 10, 0);
    lv_obj_set_style_pad_ver(obj, 5, 0);
    lv_obj_set_style_pad_column(obj, 6, 0);
    fill(obj, background, 8);
    if (border) outline(obj, LV_BORDER_SIDE_FULL);
    lv_obj_set_style_bg_color(obj, lv_color_hex(SOFT), LV_STATE_PRESSED);
    lv_obj_set_style_opa(obj, LV_OPA_60, LV_STATE_DISABLED);
    lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, const char *command)
{
    lv_obj_t *obj = control(parent, PAPER, true);
    label(obj, text, &font_body, INK);
    lv_obj_add_event_cb(obj, on_action, LV_EVENT_ALL, (void *)command);
    return obj;
}

static void dismiss_toast(void)
{
    lv_obj_add_flag(toast_box, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(toast_timer);
}

static void toast_expired(lv_timer_t *timer)
{
    (void)timer;
    dismiss_toast();
}

static void show_toast(const char *title, const char *detail, uint32_t background)
{
    if (!title || !title[0]) return;
    fill(toast_box, background, 10);
    lv_label_set_text(toast_title, tr(title));
    lv_label_set_text(toast_detail, detail ? tr(detail) : "");
    lv_obj_set_flag(toast_detail, LV_OBJ_FLAG_HIDDEN, !detail || !detail[0]);
    lv_obj_move_foreground(toast_box);
    lv_obj_remove_flag(toast_box, LV_OBJ_FLAG_HIDDEN);
    lv_timer_reset(toast_timer);
    lv_timer_resume(toast_timer);
}

static void update_network_labels(void)
{
    const char *state = tr(wifi_online ? "已联网" : "离线");
    if (strcmp(lv_label_get_text(connection_label), state)) {
        lv_label_set_text_static(connection_label, state);
    }
    const lv_color_t color = lv_color_hex(wifi_online ? ACCENT : DIM);
    lv_obj_set_style_text_color(connection_icon, color, 0);
    lv_obj_set_style_text_color(connection_label, color, 0);
    if (wifi_settings_label) {
        const char *network = connected_ssid[0] ? connected_ssid : tr("未连接");
        lv_label_set_text_fmt(wifi_settings_label, shell_page == SHELL_WIFI ? "%s" : "Wi-Fi · %s", network);
    }
}

static void update_clock_label(void)
{
    time_t now = time(NULL);
    char text[6] = "--:--";
    struct tm local;
    if (now >= 1735689600 && localtime_r(&now, &local)) strftime(text, sizeof(text), "%H:%M", &local);
    if (strcmp(lv_label_get_text(clock_label), text)) lv_label_set_text(clock_label, text);
}

static void update_battery_icon(int percent, bool charging)
{
    static const char *const icons[] = {
        LV_SYMBOL_BATTERY_EMPTY, LV_SYMBOL_BATTERY_1, LV_SYMBOL_BATTERY_2,
        LV_SYMBOL_BATTERY_3, LV_SYMBOL_BATTERY_FULL,
    };
#if CONFIG_MAGEAI_YIXING_Y2
    lv_obj_set_flag(battery_icon, LV_OBJ_FLAG_HIDDEN, !charging && percent < 0);
    lv_obj_set_flag(charge_icon, LV_OBJ_FLAG_HIDDEN, !charging);
#endif
    const int level = percent >= 0 && !charging ? (percent + 12) / 25 : 0;
    if (strcmp(lv_label_get_text(battery_icon), icons[level])) lv_label_set_text(battery_icon, icons[level]);
}

static void update_battery(lv_timer_t *timer)
{
    (void)timer;
    char text[16] = "--%";
#if CONFIG_MAGEAI_YIXING_Y2
    // A language change should only repaint the last sample.
    if (timer) board_battery_sample();
    const board_y2_battery_t sample = board_y2_battery_snapshot();
    if (sample.low_power != backlight_dim) {
        backlight_dim = sample.low_power;
        if (screen_awake) y2_set_backlight(true, backlight_dim);
    }
    const int percent = sample.estimate.percent;
    const bool charging = sample.power == Y2_CHARGING;
    const char *label_text = text;
    if (percent < 0 && charging) label_text = tr("充电中");
    else if (percent < 0 && sample.power == Y2_USB_IDLE) label_text = "USB";
    else if (sample.low && !sample.usb_host && sample.calibrated && sample.millivolts >= 2500 &&
             sample.millivolts <= 4260) label_text = tr("电量低");
    else if (percent >= 0) snprintf(text, sizeof(text), "%d%%%s", percent, sample.estimate.held ? "*" : "");
#else
    const bool charging = false;
    const int percent = board_battery_sample();
    if (percent >= 0) snprintf(text, sizeof(text), "%d%%", percent);
    const char *label_text = text;
#endif
    if (strcmp(lv_label_get_text(battery_label), label_text)) lv_label_set_text(battery_label, label_text);
    update_battery_icon(percent, charging);
}

static void check_screen_idle(void)
{
    if (screen_awake && screen_idle_seconds && !physical_touch.down && !simulated_touch.down &&
        !recording_active && !panel_test_timer && shell_page != SHELL_APP_IMPORT && !wifi_setup_panel &&
        esp_timer_get_time() - screen_activity_us >= (int64_t)screen_idle_seconds * 1000000) {
        set_screen_awake(false);
    }
}

static void recheck_session(lv_event_t *event)
{
#if CONFIG_MAGEAI_YIXING_Y2
    if (!event && board_screen_page_retrying()) return;
#endif
    if (shell_page != SHELL_AGENT || !screen_awake || visible_view != VIEW_HISTORY ||
        !visible_session_id[0] || turn_access != SESSION_RECHECK || session_retry.checking ||
        recording_active || transcription_pending || send_pending || choice_pending) return;
    if (board_wifi_configured() && !wifi_online) {
        if (event) show_toast("请先连接 Wi-Fi", NULL, WARN_SOFT);
        return;
    }
    char command[sizeof(visible_session_id) + sizeof("retry-session ")];
    snprintf(command, sizeof(command), "retry-session %s", visible_session_id);
    if (post(command)) {
        session_retry.checking = true;
        show_composer();
    } else {
        session_retry.next_us = esp_timer_get_time() + 1000000;
        if (event) show_toast("请稍等", "请稍后重试。", WARN_SOFT);
    }
}

static void update_clock(lv_timer_t *timer)
{
    (void)timer;
    update_clock_label();
    if (shell_page == SHELL_APP_IMPORT && esp_timer_get_time() >= app_import_deadline) {
        show_shell(SHELL_STORE);
        if (screen_awake) show_toast("导入已超时", NULL, WARN_SOFT);
    }
    const int64_t now = esp_timer_get_time();
    if (session_retry_due(&session_retry, now)) recheck_session(NULL);
    const int64_t remaining_us = timer_end_us - now;
    for (size_t i = 0; i < STUDIO_APP_LIMIT; ++i) {
        studio_timer_t *countdown = &studio_timers[i];
        if (!countdown->end_us) continue;
        const bool visible = studio_timer_value && !strcmp(countdown->slug, studio_slug);
        const int64_t remaining = countdown->end_us - now;
        if (remaining <= 0) {
            *countdown = (studio_timer_t){0};
            set_screen_awake(true);
            if (visible) show_shell(SHELL_STUDIO_RUN);
            show_toast("计时结束", NULL, GOOD_SOFT);
        } else if (visible) {
            const unsigned seconds = (unsigned)((remaining + 999999) / 1000000);
            char text[12];
            snprintf(text, sizeof(text), "%02u:%02u", seconds / 60, seconds % 60);
            if (strcmp(lv_label_get_text(studio_timer_value), text)) lv_label_set_text(studio_timer_value, text);
        }
    }
    if (timer_end_us && remaining_us <= 0) {
        timer_end_us = 0;
        set_screen_awake(true);
        if (shell_page == SHELL_TIMER) show_shell(SHELL_TIMER);
        show_toast("计时结束", NULL, GOOD_SOFT);
    } else if (timer_value && timer_end_us) {
        const uint16_t seconds = (uint16_t)((remaining_us + 999999) / 1000000);
        char remaining[12];
        snprintf(remaining, sizeof(remaining), "%02u:%02u", (unsigned)seconds / 60, (unsigned)seconds % 60);
        if (strcmp(lv_label_get_text(timer_value), remaining)) lv_label_set_text(timer_value, remaining);
    }
    check_screen_idle();
}

static void on_agent_back(lv_event_t *event)
{
    (void)event;
    if (visible_view == VIEW_HISTORY) post("list");
    else show_shell(SHELL_HOME);
}

static void rotate_refresh_icon(void *icon, int32_t angle)
{
    lv_obj_set_style_transform_rotation(icon, angle % 3600, 0);
}

static void on_agent_refresh(lv_event_t *event)
{
    (void)event;
    if (lv_obj_has_state(agent_sync, LV_STATE_DISABLED)) return;
    if (!post("agent-refresh")) {
        show_toast("刷新失败", "暂时无法加载，请重试。", WARN_SOFT);
        return;
    }
    // Wait for the command loop to associate the tap with a list request.
    // A background reply can still arrive while the tap is queued.
    disable_control(agent_sync, true);
    dismiss_toast();
}

static void start_sync_spin(void)
{
    if (!agent_sync_icon) return;
    lv_obj_set_style_text_color(agent_sync_icon, lv_color_hex(ACCENT), 0);
    if (lv_anim_get(agent_sync_icon, rotate_refresh_icon)) return;
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, agent_sync_icon);
    lv_anim_set_exec_cb(&anim, rotate_refresh_icon);
    lv_anim_set_values(&anim, 0, 3600);
    lv_anim_set_duration(&anim, 700);
    lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&anim);
}

static void stop_sync_spin(bool smooth)
{
    if (!agent_sync_icon) return;
    lv_obj_set_style_text_color(agent_sync_icon, lv_color_hex(DIM), 0);
    lv_anim_t *anim = lv_anim_get(agent_sync_icon, rotate_refresh_icon);
    if (smooth && anim) {
        // Finish the current revolution even for a fast local reply.
        lv_anim_set_repeat_count(anim, 1);
    } else {
        lv_anim_delete(agent_sync_icon, rotate_refresh_icon);
        rotate_refresh_icon(agent_sync_icon, 0);
    }
}

static void start_agent_refresh(void)
{
    auto_refresh_spinning = false;
    agent_refreshing = true;
    start_sync_spin();
}

static void stop_agent_refresh(bool success)
{
    const bool was_active = agent_refreshing || auto_refresh_spinning;
    agent_refreshing = false;
    auto_refresh_spinning = false;
    if (agent_sync) disable_control(agent_sync, false);
    if (was_active) stop_sync_spin(success);
}

static bool checking_workstation(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    return wifi_online && workstation_bound && !workstation_reachable &&
        (agent_refreshing || page_sync.in_flight || board_screen_page_retrying());
#else
    return false;
#endif
}

static void refresh_agent_chrome(void)
{
    if (!agent_back_icon || !agent_sync || !agent_connection || !agent_pair) return;
    const bool chat = visible_view == VIEW_HISTORY;
    if (chat && agent_refreshing) stop_agent_refresh(false);
#if CONFIG_MAGEAI_YIXING_Y2
    const bool auto_spin = !chat && !agent_refreshing && screen_awake &&
        shell_page == SHELL_AGENT && page_sync.in_flight;
    if (auto_spin != auto_refresh_spinning) {
        auto_refresh_spinning = auto_spin;
        if (auto_spin) start_sync_spin();
        else if (!agent_refreshing) stop_sync_spin(screen_awake && !chat);
    }
#endif
    const char *icon = chat ? LV_SYMBOL_LEFT : LV_SYMBOL_HOME;
    if (strcmp(lv_label_get_text(agent_back_icon), icon)) lv_label_set_text_static(agent_back_icon, icon);
    if (!chat && strcmp(lv_label_get_text(chat_title), "Agent Link")) {
        // LV_LABEL_LONG_DOT modifies the label's text when it truncates.
        lv_label_set_text(chat_title, "Agent Link");
    }
    lv_obj_set_flag(chat_state, LV_OBJ_FLAG_HIDDEN, !chat);
    lv_obj_set_flag(agent_connection, LV_OBJ_FLAG_HIDDEN, chat);
    lv_obj_set_flag(agent_sync, LV_OBJ_FLAG_HIDDEN, chat);
    const bool checking = checking_workstation();
    lv_obj_set_flag(agent_pair, LV_OBJ_FLAG_HIDDEN, chat || !wifi_online || workstation_reachable || checking);
    lv_obj_t *pair_label = lv_obj_get_child(agent_pair, 0);
    const char *pair_text = tr(workstation_bound ? "重新配对" : "绑定工作站");
    if (strcmp(lv_label_get_text(pair_label), pair_text)) lv_label_set_text_static(pair_label, pair_text);
    const char *state = tr(workstation_bound ?
        (workstation_reachable ? "在线" : checking ? "同步中" : "离线") : "尚未绑定");
    if (workstation_status) {
        lv_label_set_text_static(workstation_status, state);
    }
    if (strcmp(lv_label_get_text(agent_connection), state)) {
        lv_label_set_text_static(agent_connection, state);
        lv_obj_set_style_text_color(agent_connection, lv_color_hex(workstation_reachable ? ACCENT : DIM), 0);
    }
}

static void on_shell_page(lv_event_t *event)
{
    const shell_page_t page = (shell_page_t)(intptr_t)lv_event_get_user_data(event);
#if CONFIG_MAGEAI_ES3C40P
    if (page == SHELL_NOTE_HISTORY) {
        note_open_history(event);
        return;
    }
#endif
    if ((shell_page == SHELL_WIFI_DEVICE && page == SHELL_WIFI) ||
        (shell_page == SHELL_WIFI_PASSWORD && wifi_device_connecting)) {
        post("wifi-device-cancel");
        return;
    }
    show_shell(page);
    if (page == SHELL_STUDIO_VOICE) board_studio_warm_voice();
#if CONFIG_MAGEAI_YIXING_Y2
    if (page == SHELL_AGENT || page == SHELL_USAGE || page == SHELL_WORKSTATION) board_screen_schedule_page_sync();
#else
    if (page == SHELL_AGENT && visible_view == VIEW_SESSIONS) post("list");
#endif
}

static void nav_action(lv_obj_t *obj, shell_page_t page)
{
    lv_obj_add_event_cb(obj, on_shell_page, LV_EVENT_CLICKED, (void *)(intptr_t)page);
}

typedef enum {
    ICON_AGENT, ICON_SETTINGS, ICON_STORE, ICON_TIMER, ICON_STUDIO_VOICE,
    ICON_GAME, ICON_DOCUMENT, ICON_PHOTO
} icon_kind_t;

static void icon_line(lv_obj_t *parent, uint32_t color, const lv_point_precise_t *points, size_t count)
{
    lv_obj_t *line = lv_line_create(parent);
    lv_obj_remove_style_all(line);
    lv_obj_set_style_line_width(line, 3, 0);
    lv_obj_set_style_line_color(line, lv_color_hex(color), 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    lv_line_set_points(line, points, count);
    lv_obj_clear_flag(line, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
}

#define ICON_LINE(canvas, color, ...) do { \
    static const lv_point_precise_t points[] = {__VA_ARGS__}; \
    icon_line(canvas, color, points, sizeof(points) / sizeof(points[0])); \
} while (0)

static void draw_app_icon(lv_obj_t *parent, icon_kind_t kind)
{
    lv_obj_t *canvas = plain(parent);
    lv_obj_set_size(canvas, 34, 34);
    lv_obj_center(canvas);
    switch (kind) {
        case ICON_AGENT:
            ICON_LINE(canvas, ACCENT, {4,14},{4,20});
            ICON_LINE(canvas, ACCENT, {10,9},{10,25});
            ICON_LINE(canvas, ACCENT, {17,4},{17,30});
            ICON_LINE(canvas, ACCENT, {24,9},{24,25});
            ICON_LINE(canvas, ACCENT, {30,14},{30,20});
            break;
        case ICON_SETTINGS:
            ICON_LINE(canvas, INK, {13,4},{20,4},{21,8},{24,10},{28,9},{32,15},{29,18},
                {29,21},{31,24},{27,29},{23,28},{20,30},{19,33},{13,33},{12,29},{9,27},
                {5,28},{2,22},{5,19},{5,16},{2,13},{6,8},{10,9},{12,8},{13,4});
            ICON_LINE(canvas, INK, {16,13},{20,14},{22,17},{22,20},{19,23},{15,23},{12,21},
                {11,17},{13,14},{16,13});
            break;
        case ICON_STORE:
            ICON_LINE(canvas, WARN, {17,3},{30,10},{30,24},{17,31},{4,24},{4,10},{17,3});
            ICON_LINE(canvas, WARN, {4,10},{17,17},{30,10});
            ICON_LINE(canvas, WARN, {17,17},{17,31});
            ICON_LINE(canvas, WARN, {11,7},{24,14});
            break;
        case ICON_TIMER:
            ICON_LINE(canvas, 0xABCAE9, {17,7},{23,9},{28,14},{30,20},{28,26},{23,30},
                {17,32},{11,30},{6,26},{4,20},{6,14},{11,9},{17,7},{17,3});
            ICON_LINE(canvas, 0xABCAE9, {13,3},{21,3});
            ICON_LINE(canvas, 0xABCAE9, {17,12},{17,20},{22,23});
            break;
        case ICON_STUDIO_VOICE:
            ICON_LINE(canvas, ACCENT, {12,15},{12,8},{15,5},{19,5},{22,8},{22,15},{19,19},{15,19},{12,15});
            ICON_LINE(canvas, ACCENT, {8,13},{8,16},{11,21},{17,23},{23,21},{26,16},{26,13});
            ICON_LINE(canvas, ACCENT, {17,23},{17,30});
            ICON_LINE(canvas, ACCENT, {13,30},{21,30});
            break;
        case ICON_GAME:
            ICON_LINE(canvas, WARN, {5,5},{14,5},{14,14},{5,14},{5,5});
            ICON_LINE(canvas, WARN, {20,5},{29,5},{29,14},{20,14},{20,5});
            ICON_LINE(canvas, WARN, {5,20},{14,20},{14,29},{5,29},{5,20});
            ICON_LINE(canvas, WARN, {20,20},{29,20},{29,29},{20,29},{20,20});
            break;
        case ICON_DOCUMENT:
            ICON_LINE(canvas, 0xABCAE9, {8,4},{20,4},{27,11},{27,30},{8,30},{8,4});
            ICON_LINE(canvas, 0xABCAE9, {20,4},{20,11},{27,11});
            ICON_LINE(canvas, 0xABCAE9, {13,17},{22,17});
            ICON_LINE(canvas, 0xABCAE9, {13,23},{22,23});
            break;
        case ICON_PHOTO:
            ICON_LINE(canvas, ACCENT, {4,6},{30,6},{30,28},{4,28},{4,6});
            ICON_LINE(canvas, ACCENT, {5,24},{13,16},{19,22},{23,18},{29,24});
            ICON_LINE(canvas, ACCENT, {22,12},{24,12});
            break;
    }
}

#undef ICON_LINE

static lv_obj_t *app_tile(lv_obj_t *parent, icon_kind_t kind, int size)
{
    static const uint32_t wells[] = {
        ACCENT_SOFT, 0x202526, WARN_SOFT, 0x1D2A36, ACCENT_SOFT, WARN_SOFT, 0x1D2A36, ACCENT_SOFT
    };
    static const uint32_t edges[] = {
        0x365447, LINE, 0x54472F, 0x374D63, 0x365447, 0x54472F, 0x374D63, 0x365447
    };
    lv_obj_t *tile = plain(parent);
    lv_obj_set_size(tile, size, size);
    fill(tile, wells[kind], size == 76 ? 17 : 12);
    outline(tile, LV_BORDER_SIDE_FULL);
    lv_obj_set_style_border_color(tile, lv_color_hex(edges[kind]), 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(SOFT), LV_STATE_PRESSED);
    draw_app_icon(tile, kind);
    return tile;
}

static icon_kind_t installed_icon(const cJSON *app)
{
    const char *kind = field(app, "kind");
    if (!strcmp(kind, "merge-2048") || !strcmp(kind, "tile-stack")) return ICON_GAME;
    if (!strcmp(kind, "sd-images")) return ICON_PHOTO;
    if (!strcmp(kind, "timer")) return ICON_TIMER;
    return ICON_DOCUMENT;
}

static void render_launcher(void)
{
    static const struct { shell_page_t page; icon_kind_t icon; } apps[] = {
        {SHELL_AGENT, ICON_AGENT}, {SHELL_SETTINGS, ICON_SETTINGS},
        {SHELL_STORE, ICON_STORE}, {SHELL_STUDIO_VOICE, ICON_STUDIO_VOICE}, {SHELL_TIMER, ICON_TIMER},
    };
    lv_obj_set_style_pad_hor(shell, 0, 0);
    lv_obj_t *grid = plain(shell);
    shell_content = grid;
    lv_obj_set_size(grid, SCREEN_W, 0);
    lv_obj_set_flex_grow(grid, 1);
    lv_obj_add_flag(grid, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(grid, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_OFF);
    const int tile_size = SCREEN_W == 240 ? 60 : 76;
    const int margin = SCREEN_W == 240 ? 16 : 29;
    const int column_step = (SCREEN_W - 2 * margin - tile_size) / 2;
    const int row_step = tile_size + font_small.line_height + 16;
    unsigned index = 0;
    for (size_t i = 0; i < sizeof(apps) / sizeof(apps[0]); ++i) {
        if (apps[i].page == SHELL_TIMER && !timer_installed) continue;
        lv_obj_t *tile = app_tile(grid, apps[i].icon, tile_size);
        lv_obj_set_pos(tile, margin + (index % 3) * column_step, 24 + (index / 3) * row_step);
        lv_obj_add_flag(tile, LV_OBJ_FLAG_CLICKABLE);
        nav_action(tile, apps[i].page);
        ++index;
    }

    const int label_width_px = column_step - 4;
    const int inset = (label_width_px - tile_size) / 2;
    const cJSON *item;
    cJSON_ArrayForEach(item, studio_installed) {
        if (!board_app_package_valid(item)) continue;
        lv_obj_t *shortcut = column(grid, 4);
        lv_obj_set_size(shortcut, label_width_px, LV_SIZE_CONTENT);
        lv_obj_set_flex_align(shortcut, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
        lv_obj_set_pos(shortcut, margin + (index % 3) * column_step - inset,
                       24 + (index / 3) * row_step);
        lv_obj_add_flag(shortcut, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(shortcut, open_launcher_app, LV_EVENT_CLICKED, (void *)field(item, "slug"));
        app_tile(shortcut, installed_icon(item), tile_size);
        lv_obj_t *name = label(shortcut, studio_text(item, "title"), &font_small, INK);
        lv_obj_set_size(name, lv_pct(100), font_small.line_height);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        ++index;
    }
}

static lv_obj_t *header_back_button(lv_obj_t *bar)
{
    lv_obj_t *back = control(bar, PAPER, false);
    lv_obj_set_style_pad_all(back, 0, 0);
#if CONFIG_MAGEAI_YIXING_Y2
    // Include the left gutter in the tap target while keeping the icon and title in place.
    lv_obj_set_style_margin_left(bar, -PAGE_INSET, 0);
    lv_obj_set_width(bar, SCREEN_W - PAGE_INSET);
    lv_obj_set_width(back, 44 + PAGE_INSET);
    lv_obj_set_style_pad_left(back, PAGE_INSET, 0);
#endif
    lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, LV_STATE_PRESSED);
    return back;
}

static void shell_header(const char *title, shell_page_t parent)
{
    lv_obj_t *bar = inline_row(shell, 5);
    lv_obj_set_size(bar, lv_pct(100), 44);
    outline(bar, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *back = header_back_button(bar);
    label(back, parent == SHELL_HOME ? LV_SYMBOL_HOME : LV_SYMBOL_LEFT, &lv_font_montserrat_14, INK);
    nav_action(back, parent);
    lv_obj_t *heading = label(bar, title, &font_title, INK);
    lv_obj_set_width(heading, 0);
    lv_obj_set_flex_grow(heading, 1);
    lv_obj_set_height(heading, font_title.line_height);
    lv_label_set_long_mode(heading, LV_LABEL_LONG_DOT);
}

static lv_obj_t *menu_item(lv_obj_t *parent, const char *text, const char *end, uint32_t color)
{
    lv_obj_t *item = control(parent, PANEL, true);
    lv_obj_set_width(item, lv_pct(100));
    lv_obj_set_flex_align(item, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *name = label(item, text, &font_body, INK);
    lv_obj_set_width(name, 0);
    lv_obj_set_flex_grow(name, 1);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    if (end) label(item, end, &lv_font_montserrat_14, color);
    return item;
}

static lv_obj_t *menu_page(lv_obj_t *parent, const char *text, shell_page_t page)
{
    lv_obj_t *item = menu_item(parent, text, LV_SYMBOL_RIGHT, DIM);
    nav_action(item, page);
    return item;
}

static lv_obj_t *detail(lv_obj_t *parent, const char *title, const char *value)
{
    lv_obj_t *entry = column(parent, 2);
    outline(entry, LV_BORDER_SIDE_BOTTOM);
    lv_obj_set_style_pad_ver(entry, 6, 0);
    label(entry, title, &font_small, DIM);
    lv_obj_t *copy = label(entry, value, &font_body, INK);
    label_width(copy, LV_LABEL_LONG_WRAP);
    return copy;
}

static lv_obj_t *shell_button(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *obj = control(parent, color, color == PANEL);
    if (color == ACCENT) lv_obj_set_style_bg_color(obj, lv_color_hex(0x7DC9AD), LV_STATE_PRESSED);
    lv_obj_set_width(obj, lv_pct(100));
    label(obj, text, &font_body, color == ACCENT ? PAPER : color == BAD_SOFT ? BAD : INK);
    return obj;
}

static void note_more_toggle(lv_event_t *event)
{
    (void)event;
    note_discard_armed = false;
    note_menu_open = !note_menu_open;
    refresh_studio_voice();
}

static void note_control_post(bool discard)
{
    char command[48];
    snprintf(command, sizeof(command), "%s %u", discard ? "note-discard-confirm" : "note-retry", note_progress.draft);
    if (!post(command)) show_toast("请稍等", NULL, WARN_SOFT);
    note_menu_open = note_discard_armed = false;
    refresh_studio_voice();
}

static void note_record_toggle(lv_event_t *event)
{
    (void)event;
    if (note_progress.paused) note_control_post(false);
    else if (!post(studio_note_recording ? "note-stop" : "note-start")) show_toast("请稍等", NULL, WARN_SOFT);
}

static void note_draft_page(lv_event_t *event)
{
    note_draft_t *draft = note_current(&notes);
    const intptr_t delta = (intptr_t)lv_event_get_user_data(event);
    if (delta < 0 ? !draft->page : note_boundary(draft, (draft->page + 1) * NOTE_PAGE_BYTES) >= draft->length) return;
    draft->page += delta;
    refresh_studio_voice();
    lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
}

static bool scroll_vertical_step(lv_obj_t *target, int delta)
{
    if (!target || !lv_obj_has_flag(target, LV_OBJ_FLAG_SCROLLABLE) || !delta) return false;
    lv_obj_update_layout(target);
    const int32_t avail = delta > 0 ? lv_obj_get_scroll_bottom(target) : lv_obj_get_scroll_top(target);
    if (avail <= 0) return false;
    int32_t step = (lv_obj_get_content_height(target) * 3) / 4;
    if (step < 48) step = 48;
    if (step > 240) step = 240;
    if (step > avail) step = avail;
    const int32_t cur = lv_obj_get_scroll_y(target);
    const int32_t next = delta > 0 ? cur + step : (cur > step ? cur - step : 0);
    lv_obj_scroll_to_y(target, next, LV_ANIM_OFF);
    return true;
}

static bool side_key_scroll_reader(int delta)
{
    if (shell_page == SHELL_STUDIO_VOICE) {
        if (note_menu_open) return scroll_vertical_step(note_menu, delta);
        if (scroll_vertical_step(studio_note_view, delta)) return true;
        note_draft_t *draft = note_current(&notes);
        if (delta < 0 ? !draft->page : note_boundary(draft, (draft->page + 1) * NOTE_PAGE_BYTES) >= draft->length)
            return false;
        draft->page += delta;
        refresh_studio_voice();
        lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
        return true;
    }
    if (shell_page == SHELL_MESSAGE) {
        if (scroll_vertical_step(shell_content, delta)) return true;
        if (!reading_text || (delta < 0 ? !reading_page : reading_page + 1 >= reading_pages)) return false;
        reading_page += delta;
        show_shell(SHELL_MESSAGE);
        return true;
    }
    return false;
}

static void note_discard(lv_event_t *event)
{
    (void)event;
    if (!note_menu_open || studio_note_recording || (studio_note_finalizing && !note_progress.paused)) return;
#if CONFIG_MAGEAI_ES3C40P
    if (note_sd_busy) return;
#endif
    if (!note_discard_armed) {
        note_discard_armed = true;
        refresh_studio_voice();
    } else if (note_progress.paused) note_control_post(true);
    else {
        note_erase_draft();
        refresh_studio_voice();
    }
}

static void select_screen_idle(lv_event_t *event)
{
    const uint16_t seconds = (uint16_t)(uintptr_t)lv_event_get_user_data(event);
    nvs_handle_t settings;
    esp_err_t err = nvs_open("mageai_ui", NVS_READWRITE, &settings);
    if (err == ESP_OK) {
        err = nvs_set_u16(settings, "screen_idle", seconds);
        if (err == ESP_OK) err = nvs_commit(settings);
        nvs_close(settings);
    }
    if (err == ESP_OK) {
        screen_idle_seconds = seconds;
        screen_activity_us = esp_timer_get_time();
        show_shell(SHELL_SCREEN_IDLE);
    } else {
        show_toast("保存失败", NULL, WARN_SOFT);
    }
}

#if CONFIG_MAGEAI_YIXING_Y2
// UI work is serialized with the display lock. Only the cheap wake/deadline
// hints and request generation are shared with the command loop.
static void reset_page_sync(bool requested, bool same_page)
{
    if (atomic_fetch_add(&page_generation, 1) == UINT_MAX) atomic_store(&page_generation, 1);
    page_sync = (y2_page_sync_t){.last_ok_us = same_page ? page_sync.last_ok_us : 0};
    session_retry = (session_retry_t){0};
    atomic_store(&page_due_ms, 0);
    atomic_store(&page_retrying, false);
    atomic_store(&page_sync_pending, requested);
    if (studio_catalog_state == FETCH_PENDING) studio_catalog_state = studio_catalog ? FETCH_READY : FETCH_NONE;
    if (studio_app_state == FETCH_PENDING) studio_app_state = studio_app ? FETCH_READY : FETCH_NONE;
    studio_read_id = 0;
}

static void finish_page_sync(y2_page_observation_t result, unsigned periodic_s)
{
    const int64_t now = esp_timer_get_time();
    const bool periodic_only = page_sync.periodic_only;
    const bool within_budget = y2_page_complete(&page_sync, now, result, periodic_s);
    atomic_store(&page_retrying, page_sync.retries != 0);
    const unsigned ms = (unsigned)(page_sync.due_us / 1000);
    atomic_store(&page_due_ms, page_sync.due_us ? (ms ? ms : 1) : 0);
    if (!within_budget && (!periodic_only || !periodic_s)) {
        show_toast("数据未更新", page_sync.last_ok_us ? "已保留上次内容，请稍后重试。" : "请稍后重试。", WARN_SOFT);
    }
}

static unsigned next_studio_read(void)
{
    static unsigned next;
    if (!++next) ++next;
    return next;
}
#endif

static void on_tab(lv_event_t *event)
{
#if CONFIG_MAGEAI_YIXING_Y2
    reset_page_sync(false, false);
#endif
    installed_tab = lv_event_get_user_data(event) != NULL;
    show_shell(SHELL_STORE);
}

static void toggle_timer(lv_event_t *event)
{
    (void)event;
    timer_end_us = timer_end_us ? 0 : esp_timer_get_time() + 25LL * 60 * 1000000;
    show_shell(SHELL_TIMER);
}

static const cJSON *installed_package(const char *slug)
{
    const cJSON *item;
    cJSON_ArrayForEach(item, studio_installed) {
        if (!strcmp(field(item, "slug"), slug)) return item;
    }
    return NULL;
}

static const char *studio_text(const cJSON *app, const char *name)
{
    if (!strcmp(name, "title") && !strcmp(field(app, "kind"), "merge-2048") &&
        !strcmp(field(app, "slug"), "mageai-2048")) return "2048";
    const board_ui_language_t current = board_ui_language();
    if (current == BOARD_UI_JA) {
        const char *japanese = field(cJSON_GetObjectItemCaseSensitive(app, "japanese"), name);
        if (japanese[0]) return japanese;
    }
    if (current != BOARD_UI_ZH) {
        const char *english = field(cJSON_GetObjectItemCaseSensitive(app, "english"), name);
        if (english[0]) return english;
    }
    return field(app, name);
}

static void request_catalog(unsigned before)
{
    if (studio_catalog_state == FETCH_PENDING) return;
#if CONFIG_MAGEAI_YIXING_Y2
    studio_requested_before = before;
    studio_read_id = next_studio_read();
    studio_catalog_state = board_studio_catalog(before, studio_read_id) ? FETCH_PENDING : FETCH_ERROR;
    if (studio_catalog_state == FETCH_ERROR) finish_page_sync((y2_page_observation_t){.pending = true}, 0);
#else
    char command[40];
    snprintf(command, sizeof(command), "studio-catalog %u", before);
    studio_catalog_state = post(command) ? FETCH_PENDING : FETCH_ERROR;
#endif
}

static void catalog_button(lv_event_t *event)
{
#if CONFIG_MAGEAI_YIXING_Y2
    if (studio_catalog_state == FETCH_PENDING) return;
    reset_page_sync(false, false);
#endif
    request_catalog(lv_event_get_user_data(event) ? studio_next : 0);
    show_shell(SHELL_STORE);
}

static bool select_studio_slug(const char *slug)
{
    if (!slug || !slug[0] || strlen(slug) > 32) return false;
    if (strcmp(studio_slug, slug)) {
        studio_game_started = false;
    }
    strlcpy(studio_slug, slug, sizeof(studio_slug));
    cJSON_Delete(studio_app);
    studio_app = NULL;
    return true;
}

static void request_studio_app(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    studio_read_id = next_studio_read();
    studio_app_state = board_studio_app(studio_slug, studio_read_id) ? FETCH_PENDING : FETCH_ERROR;
    if (studio_app_state == FETCH_ERROR) finish_page_sync((y2_page_observation_t){.pending = true}, 0);
#else
    char command[48];
    snprintf(command, sizeof(command), "studio-app %s", studio_slug);
    studio_app_state = post(command) ? FETCH_PENDING : FETCH_ERROR;
#endif
}

static void open_launcher_app(lv_event_t *event)
{
    const char *slug = lv_event_get_user_data(event);
    if (!slug || !board_app_package_valid(installed_package(slug)) || !select_studio_slug(slug)) return;
    studio_run_parent = SHELL_HOME;
    show_shell(SHELL_STUDIO_RUN);
}

static void select_studio_app(lv_event_t *event)
{
    if (!select_studio_slug(lv_event_get_user_data(event))) return;
    studio_run_parent = SHELL_STUDIO_APP;
    if (installed_tab) {
        studio_app = cJSON_Duplicate(installed_package(studio_slug), true);
        studio_app_state = studio_app ? FETCH_READY : FETCH_ERROR;
    } else {
        studio_app_state = FETCH_NONE;
    }
    show_shell(SHELL_STUDIO_APP);
}

#if CONFIG_MAGEAI_YIXING_Y2
const char *board_screen_take_page_sync(bool host)
{
    const unsigned due = atomic_load(&page_due_ms);
    if (!atomic_load(&page_sync_pending) && (!due || (int32_t)(screen_tick_ms() - due) < 0)) return NULL;
    if (!display_handle || !lvgl_port_lock(0)) return NULL;
    const char *action = NULL;
    const int64_t now = esp_timer_get_time();
    const bool fresh = screen_awake && atomic_exchange(&page_sync_pending, false);
    if (screen_awake && (fresh || (page_sync.due_us && now >= page_sync.due_us))) {
        if (fresh || (!page_sync.retries && !page_sync.periodic_only)) y2_page_begin(&page_sync, now);
        page_sync.due_us = 0;
        atomic_store(&page_due_ms, 0);
        switch (shell_page) {
        case SHELL_AGENT:
            if (host) action = visible_view == VIEW_HISTORY ? "history" : "list";
            break;
        case SHELL_USAGE:
        case SHELL_WORKSTATION:
            if (host) action = "list";
            break;
        case SHELL_STORE:
            if (!installed_tab) request_catalog(fresh ? studio_before : studio_requested_before);
            break;
        case SHELL_STUDIO_APP:
            if (!installed_tab && studio_slug[0] && studio_app_state != FETCH_PENDING) request_studio_app();
            break;
        default:
            break;
        }
        if (action) {
            dispatch_generation = atomic_load(&page_generation);
            page_sync.in_flight = true;
            refresh_agent_chrome();
        }
    }
    lvgl_port_unlock();
    return action;
}

void board_screen_page_sync_missed(void)
{
    if (display_handle && lvgl_port_lock(0)) {
        if (screen_awake && dispatch_generation == atomic_load(&page_generation)) {
            finish_page_sync((y2_page_observation_t){.pending = true}, 0);
            refresh_agent_chrome();
        }
        lvgl_port_unlock();
    }
    dispatch_generation = 0;
}
#endif

static void list_studio_apps(lv_obj_t *content, const cJSON *apps)
{
    const cJSON *item;
    cJSON_ArrayForEach(item, apps) {
        const char *slug = field(item, "slug");
        if (!slug[0]) continue;
        lv_obj_t *line = menu_item(content, studio_text(item, "title"), installed_package(slug) ? LV_SYMBOL_OK : LV_SYMBOL_RIGHT, ACCENT);
        lv_obj_add_event_cb(line, select_studio_app, LV_EVENT_CLICKED, (void *)slug);
    }
}

// A missing key is a first install. A failed read must never become an empty catalog.
static bool studio_storage_ready;

static void load_studio_installed(void)
{
    studio_storage_ready = false;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mageai_ui", NVS_READONLY, &nvs);
    cJSON *apps = NULL;
    if (err == ESP_OK) {
        size_t length = 0;
        err = nvs_get_blob(nvs, "studio_apps", NULL, &length);
        if (err == ESP_OK && length > 0 && length <= 10000) {
            char *bytes = malloc(length + 1);
            if (bytes && nvs_get_blob(nvs, "studio_apps", bytes, &length) == ESP_OK) {
                apps = board_app_json_parse(bytes, length, true);
            }
            free(bytes);
        }
        nvs_close(nvs);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) apps = cJSON_CreateArray();
    bool valid = cJSON_IsArray(apps) && cJSON_GetArraySize(apps) <= STUDIO_APP_LIMIT;
    const cJSON *item;
    cJSON_ArrayForEach(item, apps) {
        if (!valid || !board_app_package_valid(item)) {
            valid = false;
            break;
        }
        for (const cJSON *other = item->next; other; other = other->next) {
            if (!strcmp(field(item, "slug"), field(other, "slug"))) valid = false;
        }
    }
    if (!valid) {
        cJSON_Delete(apps);
        return;
    }
    cJSON_Delete(studio_installed);
    studio_installed = apps;
    studio_storage_ready = true;
}

static int app_version(const cJSON *app)
{
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    return cJSON_IsNumber(version) ? version->valueint : 0;
}

static void reader_key(const char *slug, char key[16])
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)slug; *p; ++p) {
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    }
    snprintf(key, 16, "r%012llx", (unsigned long long)(hash & UINT64_C(0xffffffffffff)));
}

static esp_err_t save_studio_app(const cJSON *app, bool install)
{
    if (!studio_storage_ready) return ESP_ERR_INVALID_STATE;
    if (!board_app_package_valid(app)) return ESP_ERR_INVALID_ARG;
    const char *slug = field(app, "slug");
    const cJSON *saved = installed_package(slug);
    if ((!install && !saved) || (install && app_version(app) < app_version(saved))) return ESP_ERR_INVALID_ARG;
    const bool remove_bookmark = !strcmp(field(saved, "kind"), "reader") &&
        (!install || strcmp(field(app, "kind"), "reader"));
    cJSON *next = cJSON_CreateArray();
    if (!next) return ESP_ERR_NO_MEM;
    const cJSON *item;
    cJSON_ArrayForEach(item, studio_installed) {
        if (strcmp(field(item, "slug"), slug)) {
            cJSON *copy = cJSON_Duplicate(item, true);
            if (!copy || !cJSON_AddItemToArray(next, copy)) {
                cJSON_Delete(copy);
                cJSON_Delete(next);
                return ESP_ERR_NO_MEM;
            }
        }
    }
    if (install && cJSON_GetArraySize(next) >= STUDIO_APP_LIMIT) {
        cJSON_Delete(next);
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    if (install) {
        cJSON *copy = cJSON_Duplicate(app, true);
        if (!copy || !cJSON_AddItemToArray(next, copy)) {
            cJSON_Delete(copy);
            cJSON_Delete(next);
            return ESP_ERR_NO_MEM;
        }
    }
    char *bytes = cJSON_PrintUnformatted(next);
    nvs_handle_t nvs;
    const size_t length = bytes ? strlen(bytes) : 0;
    esp_err_t err = !bytes ? ESP_ERR_NO_MEM : length > 10000 ? ESP_ERR_NVS_NOT_ENOUGH_SPACE :
        nvs_open("mageai_ui", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, "studio_apps", bytes, length);
        if (err == ESP_OK) err = nvs_commit(nvs);
        // NVS may already have written the blob even if commit reports an error.
        // Reload before any further change. Never erase a bookmark before commit.
        if (err != ESP_OK) studio_storage_ready = false;
        if (err == ESP_OK && remove_bookmark) {
            char key[16];
            reader_key(slug, key);
            esp_err_t cleanup = nvs_erase_key(nvs, key);
            if (cleanup == ESP_OK) cleanup = nvs_commit(nvs);
            if (cleanup != ESP_OK && cleanup != ESP_ERR_NVS_NOT_FOUND) {
                ESP_LOGW(TAG, "Bookmark cleanup: %s", esp_err_to_name(cleanup));
            }
        }
        nvs_close(nvs);
    }
    free(bytes);
    if (err != ESP_OK) {
        cJSON_Delete(next);
        return err;
    }
    studio_timer_t *countdown = studio_timer_for(slug);
    if (countdown && (!install || strcmp(field(app, "kind"), "timer"))) *countdown = (studio_timer_t){0};
    cJSON_Delete(studio_installed);
    studio_installed = next;
    studio_game_started = false;
    return ESP_OK;
}

static void studio_save_failed(esp_err_t err)
{
    if (!studio_storage_ready) show_shell(SHELL_STORE);
    show_toast(err == ESP_ERR_NVS_NOT_ENOUGH_SPACE ? "应用存储空间不足" : "保存失败", NULL, WARN_SOFT);
}

static void change_studio_install(lv_event_t *event)
{
    const bool install = lv_event_get_user_data(event) != NULL;
    if (shell_page != SHELL_STUDIO_APP || !studio_app || strcmp(studio_slug, field(studio_app, "slug"))) return;
    const cJSON *saved = installed_package(studio_slug);
    if (install && (installed_tab || app_version(studio_app) <= app_version(saved))) return;
    const esp_err_t err = save_studio_app(install ? studio_app : saved, install);
    if (err != ESP_OK) {
        studio_save_failed(err);
        return;
    }
    show_shell(install ? SHELL_STUDIO_APP : SHELL_STORE);
}

static void open_app_import(lv_event_t *event)
{
    (void)event;
    unsigned session = esp_random();
    if (!session) session = 1;
    app_import_link_ready = false;
    app_import_url[0] = '\0';
    app_import_deadline = esp_timer_get_time() + APP_IMPORT_TIMEOUT_US;
    atomic_store(&app_import_session, session);
    show_shell(SHELL_APP_IMPORT);
}

unsigned board_screen_app_import_session(void)
{
    return atomic_load(&app_import_session);
}

void board_screen_app_import_link(unsigned session, const char *url)
{
    if (!lvgl_port_lock(0)) return;
    if (session && shell_page == SHELL_APP_IMPORT && board_screen_app_import_session() == session &&
        !app_import_package && esp_timer_get_time() < app_import_deadline) {
        app_import_link_ready = true;
        strlcpy(app_import_url, url ? url : "", sizeof(app_import_url));
        show_shell(SHELL_APP_IMPORT);
    }
    lvgl_port_unlock();
}

bool board_screen_app_import_preview(unsigned session, cJSON *app)
{
    if (!lvgl_port_lock(0)) return false;
    const bool accepted = app && session && shell_page == SHELL_APP_IMPORT &&
        board_screen_app_import_session() == session && !app_import_package &&
        esp_timer_get_time() < app_import_deadline;
    if (accepted) {
        app_import_package = app;
        app_import_deadline = esp_timer_get_time() + APP_IMPORT_TIMEOUT_US;
        if (screen_powered) set_screen_awake(true);
        show_shell(SHELL_APP_IMPORT);
    }
    lvgl_port_unlock();
    return accepted;
}

static void confirm_app_import(lv_event_t *event)
{
    const unsigned session = (unsigned)(uintptr_t)lv_event_get_user_data(event);
    if (!session || session != board_screen_app_import_session() ||
        shell_page != SHELL_APP_IMPORT || !app_import_package) return;
    if (esp_timer_get_time() >= app_import_deadline) {
        show_shell(SHELL_STORE);
        show_toast("导入已超时", NULL, WARN_SOFT);
        return;
    }
    const int previous = app_version(installed_package(field(app_import_package, "slug")));
    const int next = app_version(app_import_package);
    const esp_err_t err = save_studio_app(app_import_package, true);
    if (err != ESP_OK) {
        studio_save_failed(err);
        return;
    }
    installed_tab = true;
    show_shell(SHELL_STORE);
    show_toast(previous && previous < next ? "已更新" : "应用已安装", NULL, GOOD_SOFT);
}

static void render_app_import(lv_obj_t *content)
{
    if (app_import_package) {
        const cJSON *previous = installed_package(field(app_import_package, "slug"));
        const int current = app_version(previous);
        char version[32];
        const int next = app_version(app_import_package);
        if (current) snprintf(version, sizeof(version), "%d → %d", current, next);
        else snprintf(version, sizeof(version), "%d", next);
        label_width(label(content, studio_text(app_import_package, "title"), &font_title, INK), LV_LABEL_LONG_WRAP);
        detail(content, tr("版本"), version);
        detail(content, "ID", field(app_import_package, "slug"));
        if (next < current) {
            label_width(label(content, tr("已安装更高版本"), &font_body, WARN), LV_LABEL_LONG_WRAP);
            return;
        }
        const char *action_text = !previous ? "安装" : next == current ? "重新安装" : "更新";
        lv_obj_t *action = shell_button(content, tr(action_text), ACCENT);
        lv_obj_add_event_cb(action, confirm_app_import, LV_EVENT_CLICKED,
            (void *)(uintptr_t)board_screen_app_import_session());
        return;
    }
    if (!app_import_url[0]) {
        label_width(label(content, tr(app_import_link_ready ? "连接 Wi-Fi 后重试，或通过 USB 导入。" :
            "正在准备导入"), &font_body, DIM), LV_LABEL_LONG_WRAP);
        return;
    }
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *prompt = label(content, tr("扫码，或在同一 Wi-Fi 打开地址"), &font_body, DIM);
    label_width(prompt, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(prompt, LV_TEXT_ALIGN_CENTER, 0);
    draw_qr(content, app_import_url, SCREEN_W == 240 ? 116 : 152, SCREEN_W == 240 ? 16 : 20);
    lv_obj_t *address = label(content, app_import_url, &font_small, INK);
    label_width(address, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(address, LV_TEXT_ALIGN_CENTER, 0);
}

static void toggle_studio_timer(lv_event_t *event)
{
    (void)event;
    const cJSON *saved = installed_package(studio_slug);
    const cJSON *seconds = cJSON_GetObjectItemCaseSensitive(saved, "seconds");
    if (!board_app_package_valid(saved) || !cJSON_IsNumber(seconds)) return;
    studio_timer_t *countdown = studio_timer_for(studio_slug);
    if (countdown) {
        *countdown = (studio_timer_t){0};
    } else {
        countdown = studio_timer_for("");
        if (!countdown) return;
        strlcpy(countdown->slug, studio_slug, sizeof(countdown->slug));
        countdown->end_us = esp_timer_get_time() + seconds->valueint * 1000000LL;
    }
    show_shell(SHELL_STUDIO_RUN);
}

static unsigned reader_page(const cJSON *app, unsigned count)
{
    char key[16];
    reader_key(field(app, "slug"), key);
    uint64_t mark = 0;
    nvs_handle_t nvs;
    if (nvs_open("mageai_ui", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u64(nvs, key, &mark);
        nvs_close(nvs);
    }
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    return (mark >> 32) == (uint64_t)version->valueint && (uint32_t)mark < count ? (uint32_t)mark : 0;
}

static void reader_turn(lv_event_t *event)
{
    const cJSON *app = installed_package(studio_slug);
    const cJSON *pages = cJSON_GetObjectItemCaseSensitive(app, "pages");
    const unsigned count = (unsigned)cJSON_GetArraySize(pages);
    if (!board_app_package_valid(app) || !count) return;
    const int step = lv_event_get_user_data(event) ? 1 : -1;
    const int next = (int)reader_page(app, count) + step;
    if (next < 0 || (unsigned)next >= count) return;

    char key[16];
    reader_key(field(app, "slug"), key);
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mageai_ui", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u64(nvs, key, ((uint64_t)version->valueint << 32) | (unsigned)next);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err == ESP_OK) show_shell(SHELL_STUDIO_RUN);
    else show_toast("保存失败", NULL, WARN_SOFT);
}

static void render_reader(lv_obj_t *content, const cJSON *app)
{
    const cJSON *pages = cJSON_GetObjectItemCaseSensitive(app, "pages");
    const unsigned count = (unsigned)cJSON_GetArraySize(pages);
    const unsigned index = reader_page(app, count);
    char progress[24];
    snprintf(progress, sizeof(progress), "%u / %u", index + 1, count);
    label(content, progress, &font_small, DIM);
    lv_obj_t *nav = row(content);
    lv_obj_t *prev = shell_button(nav, tr("上一页"), PANEL);
    lv_obj_t *next = shell_button(nav, tr("下一页"), ACCENT);
    lv_obj_set_width(prev, lv_pct(48));
    lv_obj_set_width(next, lv_pct(48));
    disable_control(prev, index == 0);
    disable_control(next, index + 1 == count);
    lv_obj_add_event_cb(prev, reader_turn, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(next, reader_turn, LV_EVENT_CLICKED, (void *)1);
    label_width(label(content, cJSON_GetArrayItem(pages, (int)index)->valuestring, &font_body, INK),
        LV_LABEL_LONG_WRAP);
}

static void update_tile_stack(void)
{
    const uint8_t target = studio_game_2048 ? 11 : 8;
    for (unsigned i = 0; i < 16; ++i) {
        const uint8_t value = studio_game.cells[i];
        lv_obj_t *tile = studio_game_tiles[i];
        if (value) lv_label_set_text_fmt(tile, "%u", 1U << value);
        else lv_label_set_text(tile, "");
        lv_obj_set_style_bg_color(lv_obj_get_parent(tile),
            lv_color_hex(value >= target ? WARN_SOFT : value >= 3 ? ACCENT_SOFT : PANEL), 0);
    }
    lv_label_set_text_fmt(studio_game_score, "%s %u", tr("得分"), (unsigned)studio_game.score);
    const bool reached = tile_stack_has_target(&studio_game, target);
    lv_label_set_text(studio_game_status, tr(!tile_stack_has_moves(&studio_game) ? "本局结束" :
        studio_game_2048 ? (reached ? "已达成 2048" : "滑动合并至 2048") :
        (reached ? "已达成 256" : "滑动合并至 256")));
}

static void start_tile_stack(void)
{
    tile_stack_start(&studio_game, esp_random(), esp_random());
    studio_game_started = true;
}

static void restart_tile_stack(lv_event_t *event)
{
    (void)event;
    start_tile_stack();
    update_tile_stack();
}

static void swipe_tile_stack(lv_event_t *event)
{
    static lv_point_t start;
    static bool moved;
    const lv_event_code_t code = lv_event_get_code(event);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING && code != LV_EVENT_RELEASED) return;
    lv_indev_t *input = lv_indev_active();
    if (!input) return;
    lv_point_t point;
    lv_indev_get_point(input, &point);
    if (code == LV_EVENT_PRESSED) {
        start = point;
        moved = false;
        return;
    }
    const int dx = point.x - start.x, dy = point.y - start.y;
    if (moved || (abs(dx) < 28 && abs(dy) < 28)) return;
    moved = true;
    const tile_direction_t direction = abs(dx) >= abs(dy)
        ? (dx < 0 ? TILE_LEFT : TILE_RIGHT) : (dy < 0 ? TILE_UP : TILE_DOWN);
    if (tile_stack_move(&studio_game, direction, esp_random())) update_tile_stack();
}

static void render_tile_stack(lv_obj_t *content, bool goal_2048)
{
    lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_t *bar = row(content);
    studio_game_score = label(bar, "", &font_body, INK);
    lv_obj_t *restart = shell_button(bar, tr("重开"), PANEL);
    lv_obj_set_size(restart, 67, 32);
    lv_obj_add_event_cb(restart, restart_tile_stack, LV_EVENT_CLICKED, NULL);
    studio_game_status = label(content, "", &font_small, DIM);
    lv_obj_t *board = column(content, 4);
    const int size = SCREEN_W <= 240 ? 39 : 49;
    lv_obj_set_width(board, 4 * size + 12);
    lv_obj_add_flag(board, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(board, swipe_tile_stack, LV_EVENT_ALL, NULL);
    for (unsigned y = 0; y < 4; ++y) {
        lv_obj_t *line = row(board);
        for (unsigned x = 0; x < 4; ++x) {
            lv_obj_t *tile = plain(line);
            lv_obj_set_size(tile, size, size);
            fill(tile, PANEL, 5);
            lv_obj_t *number = label(tile, "", &font_body, INK);
            lv_obj_center(number);
            studio_game_tiles[y * 4 + x] = number;
        }
    }
    if (!studio_game_started || goal_2048 != studio_game_2048) {
        studio_game_2048 = goal_2048;
        start_tile_stack();
    }
    update_tile_stack();
}

#if CONFIG_MAGEAI_ES3C40P
static sd_media_result_t *sd_result;
static sd_media_request_t sd_job;
static char sd_directory[SD_MEDIA_PATH];
static uint32_t sd_list_page;
static bool sd_open, sd_images, sd_busy;
static lv_timer_t *sd_poll;
static lv_image_dsc_t sd_image;
static sd_media_result_t *note_sd_result;
static uint32_t note_sd_ticket, note_history_page, note_read_page;
static char note_file[SD_MEDIA_NAME];
static bool note_delete_confirm;
static void sd_poll_results(lv_timer_t *timer);

static bool note_queue(sd_media_op_t op, char *text)
{
    if (note_sd_busy) return false;
    if (!sd_poll) sd_poll = lv_timer_create(sd_poll_results, 120, NULL);
    if (!sd_poll) return false;
    sd_media_request_t request = {.ticket = ++note_sd_ticket, .op = op, .note = text};
    if (op == SD_LIST_NOTES) {
        strcpy(request.path, SD_NOTES_ROOT);
        request.page = note_history_page;
    } else if (op == SD_SAVE_NOTE) {
        char date[24] = "note";
        const time_t now = time(NULL);
        struct tm local;
        if (now >= 1735689600 && localtime_r(&now, &local)) strftime(date, sizeof(date), "%Y%m%d-%H%M%S", &local);
        snprintf(request.path, sizeof(request.path), SD_NOTES_ROOT "/%s-%08lx.txt", date, (unsigned long)esp_random());
    } else {
        snprintf(request.path, sizeof(request.path), SD_NOTES_ROOT "/%s", note_file);
        request.page = note_read_page;
    }
    note_sd_busy = sd_media_request(&request);
    if (note_sd_busy) {
        sd_media_free(note_sd_result);
        note_sd_result = NULL;
    }
    return note_sd_busy;
}

static void note_save(lv_event_t *event)
{
    (void)event;
    const note_draft_t *draft = note_current(&notes);
    if (note_sd_busy || studio_note_recording || studio_note_finalizing || !draft->length) return;
    char *copy = heap_caps_malloc(draft->length + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy) memcpy(copy, draft->text, draft->length + 1);
    if (!copy || !note_queue(SD_SAVE_NOTE, copy)) {
        free(copy);
        show_toast("保存失败", NULL, WARN_SOFT);
        return;
    }
    refresh_studio_voice();
}

static void note_open_history(lv_event_t *event)
{
    (void)event;
    if (shell_page != SHELL_NOTE_DETAIL) note_history_page = 0;
    note_queue(SD_LIST_NOTES, NULL);
    show_shell(SHELL_NOTE_HISTORY);
}

static void note_open_file(lv_event_t *event)
{
    strlcpy(note_file, lv_event_get_user_data(event), sizeof(note_file));
    note_read_page = 0;
    note_delete_confirm = false;
    if (note_queue(SD_READ_NOTE, NULL)) show_shell(SHELL_NOTE_DETAIL);
}

static void note_sd_page(lv_event_t *event)
{
    const int delta = (intptr_t)lv_event_get_user_data(event);
    if (shell_page == SHELL_NOTE_HISTORY) {
        note_history_page += delta;
        note_queue(SD_LIST_NOTES, NULL);
    } else {
        note_read_page += delta;
        note_delete_confirm = false;
        note_queue(SD_READ_NOTE, NULL);
    }
    show_shell(shell_page);
}

static void note_delete(lv_event_t *event)
{
    if (!note_delete_confirm) {
        note_delete_confirm = true;
        lv_label_set_text(lv_obj_get_child(lv_event_get_target_obj(event), 0), tr("确认删除"));
        return;
    }
    if (note_queue(SD_DELETE_NOTE, NULL)) show_shell(SHELL_NOTE_DETAIL);
}

static void note_sd_complete(sd_media_result_t *done)
{
    if (done->ticket != note_sd_ticket) {
        sd_media_free(done);
        return;
    }
    note_sd_busy = false;
    if (done->op == SD_SAVE_NOTE) {
        if (done->status == SD_OK) note_erase_draft();
        show_toast(done->status == SD_OK ? "速记已保存" : done->status == SD_NO_CARD ? "请插入 SD 卡" : "保存失败",
            NULL, done->status == SD_OK ? GOOD_SOFT : WARN_SOFT);
        sd_media_free(done);
        refresh_studio_voice();
        return;
    }
    if (done->op == SD_DELETE_NOTE && done->status == SD_OK) {
        sd_media_free(done);
        note_history_page = 0;
        if (shell_page == SHELL_NOTE_DETAIL || shell_page == SHELL_NOTE_HISTORY) {
            note_queue(SD_LIST_NOTES, NULL);
            show_shell(SHELL_NOTE_HISTORY);
        }
        return;
    }
    if (shell_page == SHELL_NOTE_HISTORY && done->op != SD_LIST_NOTES) {
        sd_media_free(done);
        note_queue(SD_LIST_NOTES, NULL);
        show_shell(SHELL_NOTE_HISTORY);
        return;
    }
    sd_media_free(note_sd_result);
    note_sd_result = done;
    if (shell_page == SHELL_NOTE_HISTORY || shell_page == SHELL_NOTE_DETAIL) show_shell(shell_page);
}

static void render_saved_notes(lv_obj_t *content, bool history)
{
    if (note_sd_busy) {
        label(content, tr("正在读取 SD 卡"), &font_small, DIM);
        return;
    }
    if (!note_sd_result || note_sd_result->status != SD_OK ||
        note_sd_result->op != (history ? SD_LIST_NOTES : SD_READ_NOTE)) {
        label_width(label(content, tr(note_sd_result && note_sd_result->status == SD_NO_CARD ?
            "请插入 SD 卡" : "无法读取速记"), &font_body, WARN), LV_LABEL_LONG_WRAP);
        lv_obj_add_event_cb(shell_button(content, tr("重试"), ACCENT), note_sd_page, LV_EVENT_CLICKED, NULL);
        return;
    }
    if (history) {
        if (!note_sd_result->data.list.count) label(content, tr("还没有速记"), &font_body, DIM);
        for (unsigned i = 0; i < note_sd_result->data.list.count; ++i) {
            const char *name = note_sd_result->data.list.items[i].name;
            lv_obj_t *item = menu_item(content, name, LV_SYMBOL_RIGHT, DIM);
            lv_obj_add_event_cb(item, note_open_file, LV_EVENT_CLICKED, (void *)name);
        }
    } else {
        lv_obj_add_event_cb(shell_button(content, tr("删除速记"), BAD_SOFT), note_delete, LV_EVENT_CLICKED, NULL);
    }
    const unsigned page = history ? note_history_page : note_read_page;
    if (page || note_sd_result->more) {
        lv_obj_t *bar = row(content);
        lv_obj_t *prev = shell_button(bar, tr("上一页"), PANEL);
        lv_obj_t *next = shell_button(bar, tr("下一页"), PANEL);
        lv_obj_set_width(prev, lv_pct(47));
        lv_obj_set_width(next, lv_pct(47));
        disable_control(prev, page == 0);
        disable_control(next, !note_sd_result->more);
        lv_obj_add_event_cb(prev, note_sd_page, LV_EVENT_CLICKED, (void *)-1);
        lv_obj_add_event_cb(next, note_sd_page, LV_EVENT_CLICKED, (void *)1);
    }
    if (!history) label_width(label(content, note_sd_result->data.text, &font_body, INK), LV_LABEL_LONG_WRAP);
}

static void sd_leave(void)
{
    ++sd_job.ticket;
    sd_open = sd_busy = false;
    sd_media_free(sd_result);
    sd_result = NULL;
}

static void sd_poll_results(lv_timer_t *timer)
{
    (void)timer;
    sd_media_result_t *done;
    while ((done = sd_media_take()) != NULL) {
        if (done->op >= SD_SAVE_NOTE) {
            note_sd_complete(done);
        } else if (sd_open && shell_page == SHELL_STUDIO_RUN && done->ticket == sd_job.ticket) {
            sd_media_result_t *old = sd_result;
            sd_result = done;
            sd_busy = false;
            show_shell(SHELL_STUDIO_RUN);
            sd_media_free(old);
        } else {
            sd_media_free(done);
        }
    }
}

static void sd_queue(void)
{
    ++sd_job.ticket;
    sd_job.width = SCREEN_W - 24;
    sd_job.height = SCREEN_H - 128;
    sd_busy = sd_poll && sd_media_request(&sd_job);
}

static void sd_request_page(void)
{
    sd_media_result_t *old = sd_result;
    sd_result = NULL;
    sd_queue();
    show_shell(SHELL_STUDIO_RUN);
    sd_media_free(old);
}

static void sd_list_directory(void)
{
    sd_job.op = sd_images ? SD_LIST_IMAGES : SD_LIST_TEXT;
    memcpy(sd_job.path, sd_directory, sizeof(sd_job.path));
    sd_job.page = sd_list_page;
}

static void sd_retry(lv_event_t *event)
{
    (void)event;
    sd_request_page();
}

static void sd_back_to_list(lv_event_t *event)
{
    (void)event;
    sd_list_directory();
    sd_request_page();
}

static void sd_parent_directory(lv_event_t *event)
{
    (void)event;
    char *slash = strrchr(sd_directory, '/');
    if (!slash || slash <= sd_directory + strlen(SD_MEDIA_ROOT) - 1) return;
    *slash = '\0';
    sd_list_page = 0;
    sd_list_directory();
    sd_request_page();
}

static void sd_open_entry(lv_event_t *event)
{
    const unsigned index = (unsigned)(uintptr_t)lv_event_get_user_data(event);
    const sd_media_entry_t *entry = &sd_result->data.list.items[index];
    const int bytes = snprintf(sd_job.path, sizeof(sd_job.path), "%s/%s", sd_directory, entry->name);
    if (bytes < 1 || bytes >= (int)sizeof(sd_job.path)) return;
    if (entry->directory) {
        memcpy(sd_directory, sd_job.path, sizeof(sd_directory));
        sd_list_page = 0;
        sd_list_directory();
    } else {
        sd_job.op = sd_images ? SD_READ_IMAGE : SD_READ_TEXT;
        sd_job.page = 0;
    }
    sd_request_page();
}

static void sd_turn_page(lv_event_t *event)
{
    if (lv_event_get_user_data(event)) ++sd_job.page;
    else if (sd_job.page) --sd_job.page;
    if (sd_job.op == SD_LIST_TEXT || sd_job.op == SD_LIST_IMAGES) sd_list_page = sd_job.page;
    sd_request_page();
}

static void sd_page_controls(lv_obj_t *content)
{
    lv_obj_t *nav = row(content);
    lv_obj_t *prev = shell_button(nav, tr("上一页"), PANEL);
    lv_obj_t *next = shell_button(nav, tr("下一页"), ACCENT);
    lv_obj_set_width(prev, lv_pct(48));
    lv_obj_set_width(next, lv_pct(48));
    disable_control(prev, sd_job.page == 0);
    disable_control(next, !sd_result->more);
    lv_obj_add_event_cb(prev, sd_turn_page, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(next, sd_turn_page, LV_EVENT_CLICKED, (void *)1);
}

static void render_sd_browser(lv_obj_t *content, bool images)
{
    if (!sd_open) {
        sd_open = true;
        sd_images = images;
        strcpy(sd_directory, SD_MEDIA_ROOT);
        sd_list_page = 0;
        sd_list_directory();
        if (!sd_poll) sd_poll = lv_timer_create(sd_poll_results, 120, NULL);
        sd_queue();
    }
    if (sd_busy) {
        label(content, tr("正在读取存储卡"), &font_small, DIM);
        return;
    }
    const bool browsing = sd_job.op == SD_LIST_TEXT || sd_job.op == SD_LIST_IMAGES;
    if (!browsing) {
        lv_obj_t *back = shell_button(content, tr("返回文件列表"), PANEL);
        lv_obj_add_event_cb(back, sd_back_to_list, LV_EVENT_CLICKED, NULL);
        label_width(label(content, strrchr(sd_job.path, '/') + 1, &font_small, DIM), LV_LABEL_LONG_WRAP);
    }
    const sd_media_status_t status = sd_result ? sd_result->status : SD_NO_MEMORY;
    if (status != SD_OK) {
        const char *message = status == SD_NO_CARD ? "请插入 FAT32 存储卡" :
            status == SD_TOO_LARGE ? "图片尺寸超出设备限制" :
            status == SD_FORMAT ? "文件格式不支持或已损坏" :
            status == SD_NO_MEMORY ? "内存不足，无法打开文件" : "无法读取文件";
        label_width(label(content, tr(message), &font_body, DIM), LV_LABEL_LONG_WRAP);
        lv_obj_add_event_cb(shell_button(content, tr("重试"), ACCENT), sd_retry, LV_EVENT_CLICKED, NULL);
        return;
    }
    if (browsing) {
        const bool root = !strcmp(sd_directory, SD_MEDIA_ROOT);
        label_width(label(content, root ? tr("存储卡") : sd_directory + strlen(SD_MEDIA_ROOT),
            &font_small, DIM), LV_LABEL_LONG_WRAP);
        if (!root) lv_obj_add_event_cb(shell_button(content, tr("上一级目录"), PANEL),
            sd_parent_directory, LV_EVENT_CLICKED, NULL);
        for (unsigned i = 0; i < sd_result->data.list.count; ++i) {
            const sd_media_entry_t *entry = &sd_result->data.list.items[i];
            char title[SD_MEDIA_NAME + 4];
            snprintf(title, sizeof(title), "%s%s", entry->directory ? "›  " : "", entry->name);
            lv_obj_t *row = shell_button(content, title, PANEL);
            label_width(lv_obj_get_child(row, 0), LV_LABEL_LONG_MODE_DOTS);
            lv_obj_add_event_cb(row, sd_open_entry, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
        }
        if (!sd_result->data.list.count) label(content, tr("没有支持的文件"), &font_body, DIM);
        if (sd_job.page || sd_result->more) sd_page_controls(content);
        else lv_obj_add_event_cb(shell_button(content, tr("刷新"), PANEL), sd_retry, LV_EVENT_CLICKED, NULL);
    } else if (sd_job.op == SD_READ_TEXT) {
        if (sd_job.page || sd_result->more) sd_page_controls(content);
        label_width(label(content, sd_result->data.text[0] ? sd_result->data.text : tr("空文件"),
            &font_body, INK), LV_LABEL_LONG_WRAP);
    } else {
        sd_image = (lv_image_dsc_t){
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                .w = sd_result->data.image.width, .h = sd_result->data.image.height,
                .stride = sd_result->data.image.stride},
            .data_size = sd_result->data.image.stride * sd_result->data.image.height,
            .data = (const unsigned char *)sd_result->data.image.pixels,
        };
        lv_obj_t *picture = lv_image_create(content);
        lv_image_set_src(picture, &sd_image);
        lv_obj_set_style_align(picture, LV_ALIGN_CENTER, 0);
    }
}
#endif

void board_screen_studio_result(const studio_result_t *result)
{
    if (!shell || !lvgl_port_lock(0)) return;
#if CONFIG_MAGEAI_YIXING_Y2
    if (result->read_id && (result->read_id != studio_read_id || !screen_awake || installed_tab ||
        (result->kind == STUDIO_CATALOG ? shell_page != SHELL_STORE : shell_page != SHELL_STUDIO_APP))) {
        lvgl_port_unlock();
        return;
    }
    if (!result->read_id && studio_read_id) {
        lvgl_port_unlock();
        return;
    }
    studio_read_id = 0;
#endif
    if (result->kind == STUDIO_CATALOG) {
        const cJSON *items = cJSON_GetObjectItemCaseSensitive(result->data, "apps");
        const cJSON *next = cJSON_GetObjectItemCaseSensitive(result->data, "nextCursor");
        cJSON *copy = cJSON_IsArray(items) ? cJSON_Duplicate(items, true) : NULL;
        if (copy) {
            cJSON_Delete(studio_catalog);
            studio_catalog = copy;
            studio_next = cJSON_IsNumber(next) && next->valueint > 0 ? (unsigned)next->valueint : 0;
        }
        studio_catalog_state = copy ? FETCH_READY : FETCH_ERROR;
        if (shell_page == SHELL_STORE && !installed_tab) show_shell(SHELL_STORE);
#if CONFIG_MAGEAI_YIXING_Y2
        if (copy) studio_before = studio_requested_before;
        if (result->read_id) finish_page_sync((y2_page_observation_t){.pending = !copy}, 0);
#endif
    } else if (result->kind == STUDIO_APP && !strcmp(result->slug, studio_slug) && !installed_tab) {
        cJSON *copy = board_app_package_valid(result->data) && !strcmp(field(result->data, "slug"), studio_slug) ?
            cJSON_Duplicate(result->data, true) : NULL;
        if (copy) {
            cJSON_Delete(studio_app);
            studio_app = copy;
        }
        studio_app_state = copy ? FETCH_READY : FETCH_ERROR;
        if (shell_page == SHELL_STUDIO_APP) show_shell(SHELL_STUDIO_APP);
#if CONFIG_MAGEAI_YIXING_Y2
        if (result->read_id) finish_page_sync((y2_page_observation_t){.pending = !copy}, 0);
#endif
    }
    lvgl_port_unlock();
}

static const char *const language_names[] = {"English", "简体中文", "日本語"};
static const char *const language_actions[] = {"ui-lang-en", "ui-lang-zh", "ui-lang-ja"};

static const time_zone_t *find_time_zone(const char *id)
{
    for (size_t i = 0; i < sizeof(time_zones) / sizeof(time_zones[0]); ++i) {
        if (!strcmp(id, time_zones[i].id)) return &time_zones[i];
    }
    return NULL;
}

static bool apply_time_zone(const time_zone_t *zone)
{
    if (setenv("TZ", zone->rule, 1) != 0) return false;
    tzset();
    time_zone = zone;
    update_clock_label();
    return true;
}

static void select_time_zone(lv_event_t *event)
{
    const time_zone_t *zone = lv_event_get_user_data(event);
    if (zone == time_zone) return;
    char command[48];
    snprintf(command, sizeof(command), "ui-tz %s", zone->id);
    if (!post(command)) show_toast("请稍等", NULL, WARN_SOFT);
}

static void render_time_zones(lv_obj_t *content)
{
    lv_obj_t *selected = NULL;
    for (size_t i = 0; i < sizeof(time_zones) / sizeof(time_zones[0]); ++i) {
        const time_zone_t *zone = &time_zones[i];
        const bool active = zone == time_zone;
        lv_obj_t *item = menu_item(content, tr(zone->label), active ? LV_SYMBOL_OK : NULL, ACCENT);
        lv_obj_add_event_cb(item, select_time_zone, LV_EVENT_CLICKED, (void *)zone);
        if (active) selected = item;
    }
    if (selected) lv_obj_scroll_to_view(selected, LV_ANIM_OFF);
}

static const char *const wifi_keys_lower[] = {
    "q","w","e","r","t","y","u","\n", "i","o","p","a","s","d","f","\n",
    "g","h","j","k","l","z","x","\n", "c","v","b","n","m","-","_", "\n",
    "ABC","123","#+="," ",LV_SYMBOL_BACKSPACE,""
};
static const char *const wifi_keys_upper[] = {
    "Q","W","E","R","T","Y","U","\n", "I","O","P","A","S","D","F","\n",
    "G","H","J","K","L","Z","X","\n", "C","V","B","N","M","-","_", "\n",
    "abc","123","#+="," ",LV_SYMBOL_BACKSPACE,""
};
static const char *const wifi_keys_numbers[] = {
    "1","2","3","4","5","6","7","\n", "8","9","0",".",",",":",";", "\n",
    "!","?","@","#","$","%","&","\n", "*","(",")","+","-","_","=", "\n",
    "abc","ABC","#+="," ",LV_SYMBOL_BACKSPACE,""
};
static const char *const wifi_keys_symbols[] = {
    "~","`","!","@","#","$","%","\n", "^","&","*","(",")","-","_", "\n",
    "+","=","[","]","{","}","\\", "\n", "|",":",";","\"","'","<",">","\n",
    ",",".","?","/"," ","123","\n", "abc","ABC",LV_SYMBOL_BACKSPACE,""
};

static void wifi_device_keymap(lv_obj_t *keyboard, const char *const *keys)
{
    lv_buttonmatrix_set_map(keyboard, keys);
    lv_buttonmatrix_set_button_ctrl_all(keyboard, LV_BUTTONMATRIX_CTRL_CLICK_TRIG | LV_BUTTONMATRIX_CTRL_NO_REPEAT);
}

static void wifi_device_key(lv_event_t *event)
{
    if (!wifi_password || wifi_device_connecting) return;
    lv_obj_t *keyboard = lv_event_get_target(event);
    const uint32_t button = lv_buttonmatrix_get_selected_button(keyboard);
    const char *key = lv_buttonmatrix_get_button_text(keyboard, button);
    if (!key) return;
    if (!strcmp(key, "abc")) wifi_device_keymap(keyboard, wifi_keys_lower);
    else if (!strcmp(key, "ABC")) wifi_device_keymap(keyboard, wifi_keys_upper);
    else if (!strcmp(key, "123")) wifi_device_keymap(keyboard, wifi_keys_numbers);
    else if (!strcmp(key, "#+=")) wifi_device_keymap(keyboard, wifi_keys_symbols);
    else if (!strcmp(key, LV_SYMBOL_BACKSPACE)) lv_textarea_delete_char(wifi_password);
    else lv_textarea_add_text(wifi_password, key);
}

static void wifi_device_reveal(lv_event_t *event)
{
    if (!wifi_password) return;
    const bool hidden = lv_textarea_get_password_mode(wifi_password);
    lv_textarea_set_password_mode(wifi_password, !hidden);
    lv_obj_t *button = lv_event_get_target(event);
    lv_label_set_text(lv_obj_get_child(button, 0), tr(hidden ? "隐藏密码" : "显示密码"));
}

static void wifi_device_choose(lv_event_t *event)
{
    const size_t index = (size_t)(uintptr_t)lv_event_get_user_data(event);
    if (index >= wifi_device_count) return;
    wifi_selected = wifi_devices[index];
    show_shell(SHELL_WIFI_PASSWORD);
}

static void wifi_device_rescan(lv_event_t *event)
{
    (void)event;
    if (post("wifi-device-scan")) {
        wifi_device_scanning = true;
        wifi_device_count = 0;
        show_shell(SHELL_WIFI_DEVICE);
    }
}

static bool has_saved_password(void)
{
    for (size_t i = 0; i < saved_network_count; ++i) {
        if (saved_networks[i].secured && !strcmp(saved_networks[i].ssid, wifi_selected.ssid)) return true;
    }
    return false;
}

bool board_screen_wifi_credentials(char ssid[33], char password[64], bool *use_saved)
{
    if (!lvgl_port_lock(0)) return false;
    bool valid = false;
    if (shell_page == SHELL_WIFI_PASSWORD && !wifi_device_connecting && wifi_selected.ssid[0]) {
        const char *text = wifi_password ? lv_textarea_get_text(wifi_password) : "";
        const size_t length = strlen(text);
        *use_saved = wifi_selected.secured && !length && has_saved_password();
        if (length < 64 && (!wifi_selected.secured || length >= 8 || *use_saved)) {
            strlcpy(ssid, wifi_selected.ssid, 33);
            strlcpy(password, text, 64);
            valid = true;
        } else if (wifi_device_feedback) {
            lv_label_set_text(wifi_device_feedback, tr("密码需要 8–63 位"));
        }
    }
    lvgl_port_unlock();
    return valid;
}

void board_screen_wifi_scan_result(const board_wifi_network_t *networks, size_t count)
{
    if (!lvgl_port_lock(0)) return;
    wifi_device_count = count;
    memcpy(wifi_devices, networks, count * sizeof(*networks));
    wifi_device_scanning = false;
    if (shell_page == SHELL_WIFI_DEVICE) show_shell(SHELL_WIFI_DEVICE);
    lvgl_port_unlock();
}

static void change_message_page(lv_event_t *event)
{
    const int delta = (intptr_t)lv_event_get_user_data(event);
    if (!reading_text || (delta < 0 && !reading_page) ||
        (delta > 0 && reading_page + 1 >= reading_pages)) return;
    reading_page += delta;
    show_shell(SHELL_MESSAGE);
}

static void browse_history(lv_event_t *event)
{
    if (history_waiting || reading_id[0] || recording_active || transcription_pending || visible_view != VIEW_HISTORY) return;
    const char *cursor = shell_page == SHELL_MESSAGE ? history_next : "start";
    if (!cursor[0]) return;
    char command[sizeof(visible_session_id) + sizeof(history_next) + sizeof("browse-history ")];
    snprintf(command, sizeof(command), "browse-history %s %s", visible_session_id, cursor);
    if (!post(command)) {
        show_toast("请稍等", "请稍后重试。", WARN_SOFT);
        return;
    }
    history_waiting = true;
    show_toast("正在加载原文", NULL, SOFT);
}

static void style_chat_span(lv_span_t *span, chat_markdown_style_t style)
{
    lv_style_t *span_style = lv_span_get_style(span);
    switch (style) {
    case CHAT_MD_STRONG:
        lv_style_set_text_font(span_style, &font_chat_bold);
        break;
    case CHAT_MD_HEADING:
        lv_style_set_text_font(span_style, &font_title);
        break;
    case CHAT_MD_CODE:
        lv_style_set_text_font(span_style, &font_chat_code);
        lv_style_set_text_color(span_style, lv_color_hex(ACCENT));
        break;
    case CHAT_MD_QUOTE:
        lv_style_set_text_color(span_style, lv_color_hex(DIM));
        break;
    case CHAT_MD_BODY:
        break;
    }
}

// Twelve Markdown previews and an expanded page can coexist. Keep the
// normal internal pool. LVGL's TLSF block limit follows the configured
// heap size, so add PSRAM in bounded chunks for the display lifetime.
static void extend_display_pool(void)
{
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    const size_t size = 64 * 1024;
    for (unsigned i = 0; i < 3; ++i) {
        void *pool = heap_caps_malloc(size, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
        if (pool && lv_mem_add_pool(pool, size)) continue;
        free(pool);
        ESP_LOGW(TAG, "Limited LVGL pool, showing only what fits");
        break;
    }
#endif
}

static bool display_space_for_card(void)
{
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    lv_mem_monitor_t memory;
    lv_mem_monitor(&memory);
    return memory.free_size > 20 * 1024 && memory.free_biggest_size > 4096;
#else
    return true;
#endif
}

static bool chat_spans_fit(const chat_markdown_t *rich)
{
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
    lv_mem_monitor_t memory;
    lv_mem_monitor(&memory);
    const size_t last = rich->runs[rich->count - 1].offset;
    const size_t text_size = last + strlen(rich->text + last) + 1;
    // Reserve space for the composer, the expansion button and sheet.
    return memory.free_size > text_size + 192 * rich->count + 12 * 1024 &&
        memory.free_biggest_size > text_size;
#else
    (void)rich;
    return true;
#endif
}

static lv_obj_t *chat_group(lv_obj_t *item)
{
    lv_obj_t *message = lv_spangroup_create(item);
    lv_obj_remove_style_all(message);
    lv_obj_set_width(message, lv_pct(100));
    lv_obj_set_style_text_font(message, &font_body, 0);
    lv_obj_set_style_text_color(message, lv_color_hex(INK), 0);
    lv_obj_set_height(message, LV_SIZE_CONTENT);
    return message;
}

static void render_chat_spans(lv_obj_t *message, const chat_markdown_t *rich)
{
    for (size_t i = 0; i < rich->count; ++i) {
        lv_span_t *span = lv_spangroup_add_span(message);
        style_chat_span(span, rich->runs[i].style);
        lv_span_set_text(span, rich->text + rich->runs[i].offset);
    }
}

static void render_message_page(lv_obj_t *content)
{
    if (reading_history && history_next[0]) {
        lv_obj_t *older = shell_button(content, tr("更早消息"), PANEL);
        lv_obj_add_event_cb(older, browse_history, LV_EVENT_CLICKED, NULL);
    }
    if (reading_author) label(content, tr(reading_author), &font_small, DIM);
    const size_t length = strlen(reading_text);
    chat_markdown_t rich;
    const chat_markdown_result_t mode = chat_markdown_page(reading_text, reading_page, &rich, &reading_pages);
    if (mode != CHAT_MD_FORMATTED) {
        reading_pages = (unsigned)((length + MESSAGE_PAGE_BYTES - 1) / MESSAGE_PAGE_BYTES);
        if (!reading_pages) reading_pages = 1;
        if (reading_page >= reading_pages) reading_page = 0;
    }
    if (reading_pages > 1) {
        lv_obj_t *bar = row(content);
        lv_obj_t *prev = control(bar, PANEL, true);
        label(prev, LV_SYMBOL_LEFT, &lv_font_montserrat_14, INK);
        lv_obj_add_event_cb(prev, change_message_page, LV_EVENT_CLICKED, (void *)-1);
        disable_control(prev, !reading_page);
        lv_label_set_text_fmt(label(bar, "", &font_small, DIM), "%u / %u", reading_page + 1, reading_pages);
        lv_obj_t *next = control(bar, PANEL, true);
        label(next, LV_SYMBOL_RIGHT, &lv_font_montserrat_14, INK);
        lv_obj_add_event_cb(next, change_message_page, LV_EVENT_CLICKED, (void *)1);
        disable_control(next, reading_page + 1 >= reading_pages);
    }
    if (mode == CHAT_MD_FORMATTED && chat_spans_fit(&rich)) {
        lv_obj_t *message = chat_group(content);
        render_chat_spans(message, &rich);
        lv_spangroup_refresh(message);
    } else {
        if (mode != CHAT_MD_PLAIN)
            label_width(label(content, tr("当前页简化显示"), &font_small, DIM), LV_LABEL_LONG_WRAP);
        char page[MESSAGE_PAGE_BYTES + 4];
        if (mode == CHAT_MD_FORMATTED) {
            // Preserve the same page boundaries when the LVGL heap is tight.
            size_t used = 0;
            for (size_t i = 0; i < rich.count; ++i) {
                const char *run = rich.text + rich.runs[i].offset;
                const size_t bytes = strlen(run);
                memcpy(page + used, run, bytes);
                used += bytes;
            }
            page[used] = 0;
        } else {
            const size_t start = message_boundary(reading_text, length, reading_page * MESSAGE_PAGE_BYTES);
            const size_t end = message_boundary(reading_text, length, (reading_page + 1) * MESSAGE_PAGE_BYTES);
            memcpy(page, reading_text + start, end - start);
            page[end - start] = 0;
        }
        label_width(label(content, page, &font_body, INK), LV_LABEL_LONG_WRAP);
    }
    chat_markdown_free(&rich);
    if (reading_truncated && reading_page + 1 == reading_pages) {
        label_width(label(content, tr("其余内容请在工作站查看"), &font_small, DIM), LV_LABEL_LONG_WRAP);
    }
}

static void show_shell(shell_page_t page)
{
#if CONFIG_MAGEAI_OTA_UPDATES
    if (page != SHELL_ABOUT && mageai_ota_installing()) page = SHELL_ABOUT;
#endif
    if (page != SHELL_MESSAGE) {
        free(reading_text);
        reading_text = NULL;
        reading_history = reading_truncated = history_waiting = false;
        reading_author = NULL;
        history_next[0] = 0;
    }
    if (page != SHELL_AGENT) reading_id[0] = 0;
    const bool entering_agent = shell_page != SHELL_AGENT && page == SHELL_AGENT;
    if (page != SHELL_AGENT && agent_refreshing) stop_agent_refresh(false);
    if (page == SHELL_TIMER && !timer_installed) page = SHELL_HOME;
    if (shell_page == SHELL_APP_IMPORT && page != SHELL_APP_IMPORT) {
        atomic_store(&app_import_session, 0);
        cJSON_Delete(app_import_package);
        app_import_package = NULL;
        screen_activity_us = esp_timer_get_time();
    }
    if (shell_page == SHELL_AGENT && page != SHELL_AGENT) invalidate_draft_action();
#if CONFIG_MAGEAI_YIXING_Y2
    if (shell_page != page) reset_page_sync(page == SHELL_AGENT || page == SHELL_WORKSTATION || page == SHELL_USAGE, false);
#endif
    shell_page = page;
    atomic_store(&agent_page_visible, page == SHELL_AGENT);
    sync_choice_sheet();
    wifi_settings_label = NULL;
    usage_content = NULL;
    shell_content = NULL;
    if (wifi_password) lv_textarea_set_text(wifi_password, "");
    wifi_password = wifi_device_feedback = wifi_device_submit = wifi_device_keyboard = wifi_device_reveal_label = NULL;
    workstation_status = NULL;
    timer_value = NULL;
    studio_timer_value = NULL;
    studio_voice_button = studio_voice_label = studio_note_label = NULL;
    studio_note_discard = note_switch_button = NULL;
    dismiss_toast();
    lv_obj_set_flag(body, LV_OBJ_FLAG_HIDDEN, page != SHELL_AGENT);
    lv_obj_set_flag(shell, LV_OBJ_FLAG_HIDDEN, page == SHELL_AGENT);
    lv_obj_clean(shell);
#if CONFIG_MAGEAI_ES3C40P
    if (sd_open) {
        lv_image_cache_drop(&sd_image);
        if (page != SHELL_STUDIO_RUN) sd_leave();
    }
#endif
    // Repaint the status bar and content together when replacing a page.
    lv_obj_invalidate(lv_obj_get_parent(shell));
    if (page == SHELL_HOME) {
        render_launcher();
        return;
    }
    if (page == SHELL_AGENT) {
        refresh_agent_chrome();
        if (entering_agent && !visible_items && visible_view == VIEW_SESSIONS) {
            lv_obj_clean(items);
            render_home(NULL);
        }
        return;
    }

    lv_obj_set_style_pad_hor(shell, PAGE_INSET, 0);
    static const struct { const char *title; shell_page_t parent; } pages[] = {
        [SHELL_MESSAGE] = {"消息原文", SHELL_AGENT},
        [SHELL_USAGE] = {"Agent 用量", SHELL_AGENT},
        [SHELL_SETTINGS] = {"设置", SHELL_HOME},
        [SHELL_WIFI] = {"Wi-Fi", SHELL_SETTINGS},
        [SHELL_WIFI_DEVICE] = {"选择 Wi-Fi", SHELL_WIFI},
        [SHELL_WIFI_PASSWORD] = {"连接 Wi-Fi", SHELL_WIFI_DEVICE},
        [SHELL_WORKSTATION] = {"绑定工作站", SHELL_SETTINGS},
        [SHELL_LANGUAGE] = {"语言", SHELL_SETTINGS},
        [SHELL_TIME_ZONE] = {"时区", SHELL_SETTINGS},
        [SHELL_SCREEN_IDLE] = {"自动息屏", SHELL_SETTINGS},
        [SHELL_ABOUT] = {"关于与更新", SHELL_SETTINGS},
        [SHELL_STORE] = {"我的应用", SHELL_HOME},
        [SHELL_APP_IMPORT] = {"导入应用", SHELL_STORE},
        [SHELL_APP] = {"应用详情", SHELL_STORE},
        [SHELL_REMOVE] = {"卸载应用", SHELL_APP},
        [SHELL_TIMER] = {"专注计时", SHELL_HOME},
        [SHELL_STUDIO_VOICE] = {"语音速记", SHELL_HOME},
        [SHELL_NOTE_HISTORY] = {"速记历史", SHELL_STUDIO_VOICE},
        [SHELL_NOTE_DETAIL] = {"速记内容", SHELL_NOTE_HISTORY},
        [SHELL_STUDIO_APP] = {"应用详情", SHELL_STORE},
        [SHELL_STUDIO_RUN] = {"运行应用", SHELL_STUDIO_APP},
    };
    const cJSON *opened = page == SHELL_STUDIO_RUN ? installed_package(studio_slug) : NULL;
    const char *kind = field(opened, "kind");
    const bool named_app = opened && (!strcmp(kind, "reader") || !strcmp(kind, "tile-stack") ||
        !strcmp(kind, "merge-2048") || !strcmp(kind, "sd-text") || !strcmp(kind, "sd-images"));
    const char *title = page == SHELL_MESSAGE && reading_history ? "会话历史" : pages[page].title;
    shell_header(named_app ? studio_text(opened, "title") : tr(title),
        page == SHELL_STUDIO_RUN ? studio_run_parent : pages[page].parent);
    lv_obj_t *content = column(shell, 7);
    shell_content = content;
    lv_obj_set_style_pad_top(content, 8, 0);
    lv_obj_set_style_pad_bottom(content, 9, 0);
    lv_obj_set_flex_grow(content, 1);
    lv_obj_add_flag(content, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_t *action;
    switch (page) {
        case SHELL_MESSAGE:
            render_message_page(content);
            break;
        case SHELL_USAGE:
            usage_content = content;
            render_usage(content);
            break;
        case SHELL_SETTINGS: {
            wifi_settings_label = lv_obj_get_child(menu_page(content, "", SHELL_WIFI), 0);
            menu_page(content, tr("绑定工作站"), SHELL_WORKSTATION);
            menu_page(content, tr("语言"), SHELL_LANGUAGE);
            menu_page(content, tr("自动息屏"), SHELL_SCREEN_IDLE);
            char zone_label[96];
            snprintf(zone_label, sizeof(zone_label), "%s · %s", tr("时区"), tr(time_zone->label));
            menu_page(content, zone_label, SHELL_TIME_ZONE);
            menu_page(content, tr("关于与更新"), SHELL_ABOUT);
            update_network_labels();
            break;
        }
        case SHELL_WIFI:
            wifi_settings_label = detail(content, tr("当前连接"), "");
            update_network_labels();
            action = shell_button(content, tr("用手机重新配网"), ACCENT);
            lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, "wifi-setup");
            action = shell_button(content, tr("在设备上连接"), PANEL);
            lv_obj_add_event_cb(action, wifi_device_rescan, LV_EVENT_CLICKED, NULL);
            if (saved_network_count) label(content, tr("已保存网络"), &font_small, DIM);
            for (size_t i = 0; i < saved_network_count; ++i) {
                label_width(label(content, saved_networks[i].ssid, &font_body, INK), LV_LABEL_LONG_WRAP);
            }
            break;
        case SHELL_WIFI_DEVICE:
            if (wifi_device_scanning) {
                label(content, tr("正在扫描 Wi-Fi"), &font_body, DIM);
                break;
            }
            if (!wifi_device_count) label(content, tr("未找到 Wi-Fi"), &font_body, DIM);
            for (size_t i = 0; i < wifi_device_count; ++i) {
                action = menu_item(content, wifi_devices[i].ssid,
                    wifi_devices[i].secured ? LV_SYMBOL_EDIT : NULL, DIM);
                lv_obj_add_event_cb(action, wifi_device_choose, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
            }
            action = shell_button(content, tr("重新扫描"), PANEL);
            lv_obj_add_event_cb(action, wifi_device_rescan, LV_EVENT_CLICKED, NULL);
            break;
        case SHELL_WIFI_PASSWORD: {
            lv_obj_set_style_pad_top(content, 4, 0);
            lv_obj_set_style_pad_bottom(content, 4, 0);
            lv_obj_set_style_pad_row(content, 4, 0);
            wifi_device_feedback = label(content, wifi_selected.ssid, &font_small, DIM);
            label_width(wifi_device_feedback, LV_LABEL_LONG_DOT);
            if (wifi_selected.secured) {
                lv_obj_t *credentials = row(content);
                wifi_password = lv_textarea_create(credentials);
                lv_obj_set_size(wifi_password, 0, 36);
                lv_obj_set_flex_grow(wifi_password, 1);
                lv_obj_set_style_text_font(wifi_password, &font_body, 0);
                lv_obj_set_style_pad_all(wifi_password, 8, 0);
                lv_textarea_set_one_line(wifi_password, true);
                lv_textarea_set_max_length(wifi_password, 63);
                lv_textarea_set_placeholder_text(wifi_password, tr(has_saved_password() ? "留空用已存密码" : "输入密码"));
                lv_textarea_set_password_mode(wifi_password, true);
                lv_textarea_set_password_show_time(wifi_password, 0);
                lv_obj_t *reveal = control(credentials, PANEL, true);
                wifi_device_reveal_label = label(reveal, tr("显示密码"), &font_small, INK);
                lv_obj_add_event_cb(reveal, wifi_device_reveal, LV_EVENT_CLICKED, NULL);
                wifi_device_keyboard = lv_buttonmatrix_create(content);
                lv_obj_set_size(wifi_device_keyboard, lv_pct(100), 0);
                lv_obj_set_flex_grow(wifi_device_keyboard, 1);
                lv_obj_set_style_text_font(wifi_device_keyboard, &lv_font_montserrat_14, LV_PART_ITEMS);
                lv_obj_set_style_pad_all(wifi_device_keyboard, 3, 0);
                lv_obj_set_style_pad_row(wifi_device_keyboard, 3, 0);
                lv_obj_set_style_pad_column(wifi_device_keyboard, 3, 0);
                wifi_device_keymap(wifi_device_keyboard, wifi_keys_lower);
                lv_obj_add_event_cb(wifi_device_keyboard, wifi_device_key, LV_EVENT_VALUE_CHANGED, NULL);
            }
            wifi_device_submit = shell_button(content, tr("连接"), ACCENT);
            lv_obj_add_event_cb(wifi_device_submit, on_action, LV_EVENT_CLICKED, "wifi-device-submit");
            break;
        }
        case SHELL_WORKSTATION:
            workstation_status = detail(content, tr("连接状态"), "");
            refresh_agent_chrome();
            action = shell_button(content, tr("显示配对码"), ACCENT);
            lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, "pair-online");
            break;
        case SHELL_LANGUAGE:
            for (size_t i = 0; i < sizeof(language_names) / sizeof(language_names[0]); ++i) {
                action = menu_item(content, language_names[i], i == board_ui_language() ? LV_SYMBOL_OK : NULL, ACCENT);
                lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, (void *)language_actions[i]);
            }
            break;
        case SHELL_TIME_ZONE:
            render_time_zones(content);
            break;
        case SHELL_SCREEN_IDLE:
#if CONFIG_MAGEAI_YIXING_Y2
            label_width(label(content, tr("轻触屏幕或短按电源键唤醒"), &font_small, DIM), LV_LABEL_LONG_WRAP);
#else
            label_width(label(content, tr("轻触屏幕唤醒"), &font_small, DIM), LV_LABEL_LONG_WRAP);
#endif
            for (size_t i = 0; i < sizeof(idle_choices) / sizeof(idle_choices[0]); ++i) {
                action = menu_item(content, tr(idle_choices[i].name),
                    idle_choices[i].seconds == screen_idle_seconds ? LV_SYMBOL_OK : NULL, ACCENT);
                lv_obj_add_event_cb(action, select_screen_idle, LV_EVENT_CLICKED,
                    (void *)(uintptr_t)idle_choices[i].seconds);
            }
            break;
        case SHELL_ABOUT:
            detail(content, tr("设备型号"), BOARD_NAME);
            detail(content, tr("系统版本"), esp_app_get_description()->version);
#if CONFIG_MAGEAI_OTA_UPDATES
            {
                const mageai_ota_status_t ota = mageai_ota_status();
                if (ota.state == OTA_AVAILABLE) {
                    detail(content, tr("可用更新"), ota.version);
                    action = shell_button(content, tr("安装并重启"), ACCENT);
                    lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, "ota-install");
                } else if (ota.state == OTA_DOWNLOADING || ota.state == OTA_REBOOTING) {
                    char progress[16];
                    snprintf(progress, sizeof(progress), "%u%%", ota.percent);
                    detail(content, tr(ota.state == OTA_DOWNLOADING ? "正在安装更新" : "正在重启"), progress);
                } else if (ota.state == OTA_CHECKING) {
                    detail(content, tr("系统更新"), tr("正在检查更新"));
                } else {
                    if (ota.state == OTA_CURRENT) detail(content, tr("系统更新"), tr("已是最新版本"));
                    if (ota.state == OTA_ERROR) detail(content, tr("系统更新"), tr("更新失败，请重试"));
                    action = shell_button(content, tr("检查更新"), ACCENT);
                    lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, "ota-check");
                }
            }
#else
            detail(content, tr("系统更新"), tr("请通过 USB 更新固件。"));
#endif
            break;
        case SHELL_STORE: {
            if (!studio_storage_ready) load_studio_installed();
            if (!studio_storage_ready) {
                label_width(label(content, tr("无法读取已安装的应用"), &font_body, WARN), LV_LABEL_LONG_WRAP);
                nav_action(shell_button(content, tr("重试"), PANEL), SHELL_STORE);
                break;
            }
            action = menu_item(content, tr("导入应用"), LV_SYMBOL_RIGHT, DIM);
            lv_obj_add_event_cb(action, open_app_import, LV_EVENT_CLICKED, NULL);
            lv_obj_t *tabs = row(content);
            lv_obj_set_style_pad_column(tabs, 7, 0);
            lv_obj_t *browse = shell_button(tabs, tr("浏览"), installed_tab ? PANEL : ACCENT);
            lv_obj_t *installed = shell_button(tabs, tr("已安装"), installed_tab ? ACCENT : PANEL);
            lv_obj_set_width(browse, 0);
            lv_obj_set_width(installed, 0);
            lv_obj_set_flex_grow(browse, 1);
            lv_obj_set_flex_grow(installed, 1);
            lv_obj_add_event_cb(browse, on_tab, LV_EVENT_CLICKED, NULL);
            lv_obj_add_event_cb(installed, on_tab, LV_EVENT_CLICKED, (void *)1);
            if (installed_tab) {
                if (timer_installed) menu_page(content, tr("专注计时"), SHELL_APP);
                list_studio_apps(content, studio_installed);
                if (!timer_installed && !cJSON_GetArraySize(studio_installed)) {
                    label_width(label(content, tr("还没有已安装的应用"), &font_body, DIM), LV_LABEL_LONG_WRAP);
                }
                break;
            }
            if (!timer_installed) menu_page(content, tr("专注计时"), SHELL_APP);
            if (studio_catalog_state == FETCH_NONE) request_catalog(0);
            if (studio_catalog_state == FETCH_PENDING) label(content, tr("正在加载应用市场"), &font_small, DIM);
            if (studio_catalog_state == FETCH_ERROR) label(content, tr("应用市场暂不可用"), &font_small, WARN);
            list_studio_apps(content, studio_catalog);
            if (studio_catalog_state == FETCH_READY && !cJSON_GetArraySize(studio_catalog)) {
                label(content, tr("暂无上架应用"), &font_small, DIM);
            }
            action = shell_button(content, tr(studio_next ? "加载下一页" : "刷新"), PANEL);
            lv_obj_add_event_cb(action, catalog_button, LV_EVENT_CLICKED, studio_next ? (void *)1 : NULL);
            if (studio_next) {
                action = shell_button(content, tr("刷新"), PANEL);
                lv_obj_add_event_cb(action, catalog_button, LV_EVENT_CLICKED, NULL);
            }
            break;
        }
        case SHELL_APP_IMPORT:
            render_app_import(content);
            break;
        case SHELL_APP: {
            lv_obj_t *product = inline_row(content, 10);
            app_tile(product, ICON_TIMER, 51);
            lv_obj_t *copy = column(product, 2);
            lv_obj_set_width(copy, LV_SIZE_CONTENT);
            label(copy, tr("专注计时"), &font_title, INK);
            label(copy, tr("声递 · 离线计时"), &font_small, DIM);
            detail(content, tr("版本"), "1.0.0");
            detail(content, tr("权限"), tr("定时 · 本地设置"));
            detail(content, tr("网络访问"), tr("无需"));
            if (timer_installed) {
                nav_action(shell_button(content, tr("打开"), ACCENT), SHELL_TIMER);
                nav_action(shell_button(content, tr("卸载"), BAD_SOFT), SHELL_REMOVE);
            } else {
                action = shell_button(content, tr("安装"), ACCENT);
                lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, "ui-install");
            }
            break;
        }
        case SHELL_REMOVE:
            label_width(label(content, tr("应用和本地设置将从设备移除。"), &font_body, DIM),
                LV_LABEL_LONG_WRAP);
            nav_action(shell_button(content, tr("取消"), PANEL), SHELL_APP);
            action = shell_button(content, tr("卸载"), BAD_SOFT);
            lv_obj_add_event_cb(action, on_action, LV_EVENT_CLICKED, "ui-uninstall");
            break;
        case SHELL_TIMER:
            timer_value = label(content, "25:00", &lv_font_montserrat_24, ACCENT);
            lv_obj_set_style_pad_ver(timer_value, 16, 0);
            if (timer_end_us > esp_timer_get_time()) update_clock(NULL);
            action = shell_button(content, tr(timer_end_us ? "停止计时" : "开始 25 分钟"),
                timer_end_us ? PANEL : ACCENT);
            lv_obj_add_event_cb(action, toggle_timer, LV_EVENT_CLICKED, NULL);
            break;
        case SHELL_STUDIO_VOICE: {
            note_menu_open = note_discard_armed = false;
            lv_obj_remove_flag(content, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_style_pad_row(content, 4, 0);
            note_heading = label(content, "", &font_small, ACCENT);
            label_width(note_heading, LV_LABEL_LONG_WRAP);
            studio_note_status = label(content, "", &font_small, DIM);
            label_width(studio_note_status, LV_LABEL_LONG_WRAP);
            studio_note_view = column(content, 0);
            lv_obj_set_height(studio_note_view, 0);
            lv_obj_set_flex_grow(studio_note_view, 1);
            lv_obj_add_flag(studio_note_view, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_scroll_dir(studio_note_view, LV_DIR_VER);
            studio_note_label = label(studio_note_view, "", &font_body, INK);
            label_width(studio_note_label, LV_LABEL_LONG_WRAP);
            note_menu = column(content, 5);
            lv_obj_set_height(note_menu, 0);
            lv_obj_set_flex_grow(note_menu, 1);
            lv_obj_add_flag(note_menu, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
            note_switch_button = shell_button(note_menu, "", PANEL);
            lv_obj_add_event_cb(note_switch_button, switch_note, LV_EVENT_CLICKED, NULL);
#if CONFIG_MAGEAI_ES3C40P
            studio_note_save = shell_button(note_menu, tr("保存"), PANEL);
            studio_note_history = shell_button(note_menu, tr("历史"), PANEL);
            lv_obj_add_event_cb(studio_note_save, note_save, LV_EVENT_CLICKED, NULL);
            lv_obj_add_event_cb(studio_note_history, note_open_history, LV_EVENT_CLICKED, NULL);
#endif
            studio_note_discard = shell_button(note_menu, tr("丢弃"), BAD_SOFT);
            lv_obj_add_event_cb(studio_note_discard, note_discard, LV_EVENT_CLICKED, NULL);

            studio_note_pages = row(content);
            lv_obj_set_style_pad_column(studio_note_pages, 4, 0);
            studio_note_prev = control(studio_note_pages, PANEL, true);
            studio_note_next = control(studio_note_pages, PANEL, true);
            label(studio_note_prev, LV_SYMBOL_LEFT, &lv_font_montserrat_14, INK);
            label(studio_note_next, LV_SYMBOL_RIGHT, &lv_font_montserrat_14, INK);
            lv_obj_add_event_cb(studio_note_prev, note_draft_page, LV_EVENT_CLICKED, (void *)-1);
            lv_obj_add_event_cb(studio_note_next, note_draft_page, LV_EVENT_CLICKED, (void *)1);
            note_more = shell_button(studio_note_pages, tr("更多"), PANEL);
            lv_obj_set_width(note_more, SCREEN_W == 240 ? 54 : 76);
            lv_obj_set_style_pad_hor(note_more, 3, 0);
            lv_obj_add_event_cb(note_more, note_more_toggle, LV_EVENT_CLICKED, NULL);
            studio_voice_button = shell_button(studio_note_pages, tr("开始录音"), ACCENT);
            lv_obj_set_width(studio_voice_button, 0);
            lv_obj_set_flex_grow(studio_voice_button, 1);
            lv_obj_set_style_pad_hor(studio_voice_button, 3, 0);
            studio_voice_label = lv_obj_get_child(studio_voice_button, 0);
            lv_obj_add_event_cb(studio_voice_button, note_record_toggle, LV_EVENT_CLICKED, NULL);
            refresh_studio_voice();
            break;
        }
#if CONFIG_MAGEAI_ES3C40P
        case SHELL_NOTE_HISTORY:
            render_saved_notes(content, true);
            break;
        case SHELL_NOTE_DETAIL:
            render_saved_notes(content, false);
            break;
#endif
        case SHELL_STUDIO_APP: {
            if (!installed_tab && studio_app_state == FETCH_NONE) request_studio_app();
            if (!studio_app) {
                label_width(label(content, tr(studio_app_state == FETCH_PENDING ? "正在加载应用" : "应用暂不可用"),
                    &font_body, DIM), LV_LABEL_LONG_WRAP);
                break;
            }
            detail(content, studio_text(studio_app, "title"), studio_text(studio_app, "description"));
            const cJSON *saved = installed_package(studio_slug);
            const int version = app_version(studio_app);
            const int installed_version = app_version(saved);
            char number[16];
            snprintf(number, sizeof(number), "%d", version);
            detail(content, tr("版本"), number);
            if (installed_tab) {
                label_width(label(content, tr("在「浏览」查看市场更新，本地应用请重新导入。"), &font_small, DIM),
                    LV_LABEL_LONG_WRAP);
            } else if (saved) {
                snprintf(number, sizeof(number), "%d", installed_version);
                detail(content, tr("已安装"), number);
                if (installed_version == version) label(content, tr("已是最新版本"), &font_small, GOOD);
                if (installed_version > version) label(content, tr("已安装更高版本"), &font_small, DIM);
            }
            if (!saved || (!installed_tab && installed_version < version)) {
                action = shell_button(content, tr(saved ? "更新" : "安装"), ACCENT);
                lv_obj_add_event_cb(action, change_studio_install, LV_EVENT_CLICKED, (void *)1);
            }
            if (saved) {
                nav_action(shell_button(content, tr("打开"), ACCENT), SHELL_STUDIO_RUN);
                action = shell_button(content, tr("卸载"), BAD_SOFT);
                lv_obj_add_event_cb(action, change_studio_install, LV_EVENT_CLICKED, NULL);
            }
            break;
        }
        case SHELL_STUDIO_RUN: {
            const cJSON *saved = installed_package(studio_slug);
            if (!board_app_package_valid(saved)) break;
            if (!strcmp(kind, "reader")) {
                render_reader(content, saved);
                break;
            }
            if (!strcmp(kind, "tile-stack") || !strcmp(kind, "merge-2048")) {
                render_tile_stack(content, !strcmp(kind, "merge-2048"));
                break;
            }
#if CONFIG_MAGEAI_ES3C40P
            if (!strcmp(kind, "sd-text") || !strcmp(kind, "sd-images")) {
                render_sd_browser(content, !strcmp(kind, "sd-images"));
                break;
            }
#endif
            detail(content, studio_text(saved, "title"), studio_text(saved, "description"));
            if (!strcmp(field(saved, "kind"), "page")) {
                label_width(label(content, studio_text(saved, "content"), &font_body, INK), LV_LABEL_LONG_WRAP);
            } else {
                const cJSON *seconds = cJSON_GetObjectItemCaseSensitive(saved, "seconds");
                const studio_timer_t *countdown = studio_timer_for(studio_slug);
                const int64_t remaining = countdown ? countdown->end_us - esp_timer_get_time() : 0;
                const unsigned value = countdown ? (unsigned)((remaining > 0 ? remaining + 999999 : 0) / 1000000) :
                    (unsigned)seconds->valueint;
                char time[12];
                snprintf(time, sizeof(time), "%02u:%02u", value / 60, value % 60);
                studio_timer_value = label(content, time, &lv_font_montserrat_24, ACCENT);
                action = shell_button(content, tr(countdown ? "停止计时" : "开始计时"), ACCENT);
                lv_obj_add_event_cb(action, toggle_studio_timer, LV_EVENT_CLICKED, NULL);
            }
            break;
        }
        default:
            break;
    }
}

void board_screen_settings(bool open)
{
    if (!shell || !lvgl_port_lock(0)) return;
    show_shell(open ? SHELL_SETTINGS : SHELL_HOME);
    lvgl_port_unlock();
}

bool board_screen_has_unsaved_text(void)
{
    if (!state_label || !lvgl_port_lock(0)) return true;
    const bool unsaved = notes.count || (choice_entry && lv_textarea_get_text(choice_entry)[0]);
    lvgl_port_unlock();
    return unsaved;
}

#if CONFIG_MAGEAI_OTA_UPDATES
void board_screen_ota_changed(void)
{
    if (!state_label || !lvgl_port_lock(0)) return;
    if (shell_page == SHELL_ABOUT || mageai_ota_installing()) show_shell(SHELL_ABOUT);
    lvgl_port_unlock();
}
#endif

void board_screen_wifi_network(const char *ssid)
{
    if (!shell || !lvgl_port_lock(0)) return;
    strlcpy(connected_ssid, ssid ? ssid : "", sizeof(connected_ssid));
    saved_network_count = board_wifi_saved_networks(saved_networks, BOARD_KNOWN_NETWORKS);
    if (shell_page == SHELL_WIFI && !wifi_setup_panel) show_shell(SHELL_WIFI);
    update_network_labels();
    lvgl_port_unlock();
}

void board_screen_load_preferences(void)
{
    uint8_t language = BOARD_UI_EN, installed = 0;
    uint16_t idle = DEFAULT_SCREEN_IDLE_SECONDS;
    char zone_id[32] = "";
    size_t zone_id_length = sizeof(zone_id);
    nvs_handle_t settings;
    if (nvs_open("mageai_ui", NVS_READONLY, &settings) == ESP_OK) {
        nvs_get_u8(settings, "language", &language);
        nvs_get_u8(settings, "timer", &installed);
        nvs_get_u16(settings, "screen_idle", &idle);
        nvs_get_str(settings, "timezone", zone_id, &zone_id_length);
        nvs_close(settings);
    }
    if (!shell || !lvgl_port_lock(0)) return;
    for (size_t i = 0; i < sizeof(idle_choices) / sizeof(idle_choices[0]); ++i) {
        if (idle == idle_choices[i].seconds) {
            screen_idle_seconds = idle;
            break;
        }
    }
    const time_zone_t *saved_zone = find_time_zone(zone_id);
    apply_time_zone(saved_zone ? saved_zone : &time_zones[0]);
    board_ui_set_language(language);
    workstation_bound = board_wifi_configured();
    load_studio_installed();
    timer_installed = installed == 1;
    refresh_language();
    lvgl_port_unlock();
}

bool board_screen_command(const char *command)
{
    const time_zone_t *zone = !strncmp(command, "ui-tz ", 6) ? find_time_zone(command + 6) : NULL;
    size_t language = 0;
    while (language < sizeof(language_actions) / sizeof(language_actions[0]) &&
        strcmp(command, language_actions[language])) ++language;
    const bool change_language = language < sizeof(language_actions) / sizeof(language_actions[0]);
    const bool install = !strcmp(command, "ui-install");
    if (!zone && !change_language && !install && strcmp(command, "ui-uninstall")) return false;

    nvs_handle_t settings;
    esp_err_t err = nvs_open("mageai_ui", NVS_READWRITE, &settings);
    if (err == ESP_OK) {
        if (zone) err = nvs_set_str(settings, "timezone", zone->id);
        else err = nvs_set_u8(settings, change_language ? "language" : "timer", change_language ? language : install);
        if (err == ESP_OK) err = nvs_commit(settings);
        nvs_close(settings);
    }
    if (!shell || !lvgl_port_lock(0)) return true;
    if (err != ESP_OK || (zone && !apply_time_zone(zone))) {
        show_toast("保存失败", NULL, WARN_SOFT);
    } else if (zone) {
        if (shell_page == SHELL_TIME_ZONE || shell_page == SHELL_SETTINGS) show_shell(shell_page);
    } else if (change_language) {
        board_ui_set_language(language);
        refresh_language();
    } else {
        timer_installed = install;
        if (!install) timer_end_us = 0;
        show_shell(install ? SHELL_APP : SHELL_STORE);
        show_toast(install ? "专注计时已就绪" : "应用已卸载", NULL, GOOD_SOFT);
    }
    lvgl_port_unlock();
    return true;
}

static void create_ui(void)
{
    font_small = mageai_cjk_11;
    font_body = mageai_cjk_14;
    font_title = mageai_cjk_17;
    font_small.line_height = 15;
    font_small.base_line = 3;
    font_body.line_height = 19;
    font_body.base_line = 4;
    font_title.line_height = 23;
    font_title.base_line = 5;
    font_body.fallback = &relay_symbols;
    font_small.fallback = &font_body;
    font_title.fallback = &font_body;
    font_chat_bold = mageai_cjk_14_bold;
    font_chat_bold.line_height = font_body.line_height;
    font_chat_bold.base_line = font_body.base_line;
    font_chat_bold.fallback = &font_body;
    font_chat_code = mageai_chat_mono;
    font_chat_code.fallback = &font_body;
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_style_all(screen);
    fill(screen, PAPER, 0);
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *header = row(screen);
    lv_obj_set_height(header, 30);
    lv_obj_set_style_pad_hor(header, 14, 0);
    outline(header, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *header_left = inline_row(header, 8);
    lv_obj_t *battery = inline_row(header_left, 3);
    battery_icon = label(battery, LV_SYMBOL_BATTERY_EMPTY, &lv_font_montserrat_14, DIM);
#if CONFIG_MAGEAI_YIXING_Y2
    charge_icon = label(battery_icon, LV_SYMBOL_CHARGE, &lv_font_montserrat_14, WARN);
    lv_obj_add_flag(charge_icon, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_HIDDEN);
    lv_obj_center(charge_icon);
#endif
    battery_label = label(battery, "--%", &font_small, DIM);
#if CONFIG_MAGEAI_YIXING_Y2
    board_battery_sample();
    lv_timer_create(update_battery, 1000, NULL);
#else
    lv_timer_create(update_battery, 15000, NULL);
#endif
    update_battery(NULL);
    clock_label = label(header_left, "--:--", &font_small, DIM);
    lv_obj_t *header_right = inline_row(header, 6);
    connection_icon = label(header_right, LV_SYMBOL_WIFI, &lv_font_montserrat_14, DIM);
    connection_label = label(header_right, "", &font_small, DIM);

    body = column(screen, 4);
    fill(body, PAPER, 0);
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_style_pad_hor(body, PAGE_INSET, 0);
    lv_obj_set_style_pad_bottom(body, 8, 0);

    lv_obj_t *nav = inline_row(body, 5);
    lv_obj_set_width(nav, lv_pct(100));
    lv_obj_set_height(nav, 44);
    outline(nav, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *home = header_back_button(nav);
    agent_back_icon = label(home, LV_SYMBOL_HOME, &lv_font_montserrat_14, INK);
    lv_obj_add_event_cb(home, on_agent_back, LV_EVENT_CLICKED, NULL);
    chat_title = label(nav, "Agent Link", &font_title, INK);
    lv_obj_set_width(chat_title, 0);
    lv_obj_set_flex_grow(chat_title, 1);
    lv_obj_set_height(chat_title, font_title.line_height);
    lv_label_set_long_mode(chat_title, LV_LABEL_LONG_DOT);

    chat_state = inline_row(nav, 4);
    state_dot = dot(chat_state, 5, GOOD);
    state_copy = "就绪";
    current_state_color = GOOD;
    state_label = label(chat_state, tr(state_copy), &font_small, GOOD);
    choice_expand = label(chat_state, LV_SYMBOL_UP, &lv_font_montserrat_14, ACCENT);
    lv_obj_add_flag(choice_expand, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(chat_state, open_choice_sheet, LV_EVENT_CLICKED, NULL);
    agent_connection = label(nav, "", &font_small, DIM);
    agent_sync = control(nav, PAPER, false);
    lv_obj_set_style_pad_all(agent_sync, 0, 0);
    lv_obj_set_style_bg_opa(agent_sync, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(agent_sync, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_opa(agent_sync, LV_OPA_COVER, LV_STATE_DISABLED);
    agent_sync_icon = label(agent_sync, LV_SYMBOL_REFRESH, &lv_font_montserrat_14, DIM);
    lv_obj_set_style_transform_pivot_x(agent_sync_icon, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(agent_sync_icon, lv_pct(50), 0);
    lv_obj_add_event_cb(agent_sync, on_agent_refresh, LV_EVENT_CLICKED, NULL);

    agent_pair = shell_button(body, tr("绑定工作站"), ACCENT);
    lv_obj_add_flag(agent_pair, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(agent_pair, on_action, LV_EVENT_CLICKED, "pair-online");

    items = column(body, 4);
    lv_obj_set_flex_grow(items, 1);
    lv_obj_add_flag(items, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(items, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(items, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(items, 2, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(items, lv_color_hex(LINE), LV_PART_SCROLLBAR);

    composer = column(body, 4);
    outline(composer, LV_BORDER_SIDE_TOP);
    lv_obj_set_style_pad_top(composer, 5, 0);

    draft_view = column(composer, 2);
    fill(draft_view, ACCENT_SOFT, 10);
    lv_obj_set_style_pad_hor(draft_view, 9, 0);
    lv_obj_set_style_pad_ver(draft_view, 7, 0);
    lv_obj_set_style_max_height(draft_view, SCREEN_H / 4, 0);
    lv_obj_add_flag(draft_view, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(draft_view, LV_DIR_VER);
    draft_heading = label(draft_view, tr("转写草稿"), &font_small, DIM);
    draft_label = label(draft_view, "", &font_body, INK);
    label_width(draft_label, LV_LABEL_LONG_WRAP);

    record_button = control(composer, ACCENT, false);
    lv_obj_set_size(record_button, lv_pct(100), 48);
    lv_obj_set_style_bg_color(record_button, lv_color_hex(0x7DC9AD), LV_STATE_PRESSED);
    lv_obj_t *mic = plain(record_button);
    lv_obj_set_size(mic, 10, 13);
    lv_obj_t *capsule = plain(mic);
    lv_obj_set_size(capsule, 5, 8);
    lv_obj_align(capsule, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_radius(capsule, 3, 0);
    lv_obj_set_style_border_width(capsule, 1, 0);
    lv_obj_set_style_border_color(capsule, lv_color_hex(PAPER), 0);
    lv_obj_t *stand = plain(mic);
    lv_obj_set_size(stand, 1, 4);
    lv_obj_align(stand, LV_ALIGN_BOTTOM_MID, 0, -1);
    fill(stand, PAPER, 0);
    lv_obj_t *base = plain(mic);
    lv_obj_set_size(base, 5, 1);
    lv_obj_align(base, LV_ALIGN_BOTTOM_MID, 0, 0);
    fill(base, PAPER, 0);
    record_text = label(record_button, tr("按住说话"), &font_body, PAPER);
    lv_obj_add_event_cb(record_button, on_action, LV_EVENT_ALL, "record");

    session_retry_button = control(composer, PANEL, true);
    lv_obj_set_width(session_retry_button, lv_pct(100));
    label(session_retry_button, tr("重新检查会话"), &font_body, INK);
    lv_obj_add_event_cb(session_retry_button, recheck_session, LV_EVENT_CLICKED, NULL);

    stop_button = control(composer, BAD_SOFT, false);
    lv_obj_set_width(stop_button, lv_pct(100));
    label(stop_button, LV_SYMBOL_STOP, &lv_font_montserrat_14, BAD);
    stop_text = label(stop_button, tr("停止"), &font_body, BAD);
    lv_obj_add_event_cb(stop_button, on_stop, LV_EVENT_ALL, NULL);

    confirmation = row(composer);
    lv_obj_set_style_pad_column(confirmation, 7, 0);
    discard_button = control(confirmation, PAPER, false);
    discard_text = label(discard_button, tr("放弃"), &font_body, DIM);
    lv_obj_add_event_cb(discard_button, on_draft_action, LV_EVENT_ALL, NULL);
    lv_obj_set_flex_grow(discard_button, 1);
    redo_button = button(confirmation, tr("重录"), "redo");
    redo_text = lv_obj_get_child(redo_button, 0);
    lv_obj_set_flex_grow(redo_button, 1);
    send_button = control(confirmation, ACCENT, false);
    lv_obj_set_style_bg_color(send_button, lv_color_hex(0x7DC9AD), LV_STATE_PRESSED);
    label(send_button, LV_SYMBOL_UPLOAD, &lv_font_montserrat_14, PAPER);
    send_text = label(send_button, tr("发送"), &font_body, PAPER);
    lv_obj_add_event_cb(send_button, on_draft_action, LV_EVENT_ALL, (void *)1);
    lv_obj_set_flex_grow(send_button, 1);
    lv_obj_add_state(send_button, LV_STATE_DISABLED);

    shell = column(screen, 0);
    fill(shell, PAPER, 0);
    lv_obj_set_flex_grow(shell, 1);

    toast_box = column(screen, 2);
    lv_obj_add_flag(toast_box, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_width(toast_box, SCREEN_W - 24);
    lv_obj_align(toast_box, LV_ALIGN_TOP_MID, 0, 77);
    lv_obj_set_style_pad_all(toast_box, 9, 0);
    outline(toast_box, LV_BORDER_SIDE_FULL);
    toast_title = label(toast_box, "", &font_body, INK);
    toast_detail = label(toast_box, "", &font_small, DIM);
    label_width(toast_title, LV_LABEL_LONG_WRAP);
    label_width(toast_detail, LV_LABEL_LONG_WRAP);
    toast_timer = lv_timer_create(toast_expired, 3000, NULL);
    dismiss_toast();

    choice_overlay = plain(screen);
    lv_obj_add_flag(choice_overlay, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT |
        LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(choice_overlay, SCREEN_W, SCREEN_H);
    lv_obj_add_event_cb(choice_overlay, close_choice_sheet, LV_EVENT_CLICKED, NULL);
    choice_sheet = column(choice_overlay, 8);
    lv_obj_set_style_pad_all(choice_sheet, 12, 0);
    fill(choice_sheet, PANEL, 0);
    outline(choice_sheet, LV_BORDER_SIDE_TOP);
    lv_obj_add_flag(choice_sheet, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *sheet_header = row(choice_sheet);
    choice_sheet_title = label(sheet_header, "", &font_title, INK);
    lv_obj_t *collapse = control(sheet_header, PANEL, true);
    choice_collapse_label = label(collapse, tr("收起"), &font_small, INK);
    lv_obj_add_event_cb(collapse, close_choice_sheet, LV_EVENT_CLICKED, NULL);
    choice_panel = column(choice_sheet, 8);
    lv_obj_set_flex_grow(choice_panel, 1);
    lv_obj_add_flag(choice_panel, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(choice_panel, LV_DIR_VER);
    choice_keyboard = lv_keyboard_create(choice_sheet);
    lv_obj_set_size(choice_keyboard, lv_pct(100), SCREEN_H > 320 ? 144 : 104);
    lv_obj_set_style_text_font(choice_keyboard, &lv_font_montserrat_14, LV_PART_ITEMS);
    lv_obj_add_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(choice_keyboard, choice_keyboard_event, LV_EVENT_ALL, NULL);

    visible_view = VIEW_SESSIONS;
    show_shell(SHELL_HOME);
    refresh_language();
    lv_timer_create(update_clock, 500, NULL);
}

#if CONFIG_MAGEAI_YIXING_Y2
static void poll_side_keys(lv_timer_t *timer)
{
    (void)timer;
    if (!screen_awake || !screen_powered || panel_test_timer || recording_active ||
        wifi_setup_panel || pairing_panel) return;
    bool up = false, down = false;
    const bool ok = board_y2_side_keys_read(&up, &down);
    const int64_t now = esp_timer_get_time();
    const y2_side_key_action_t action = y2_side_keys_update(&side_keys, ok, up, down, now);
    if (action == Y2_SIDE_KEY_NONE) return;
    screen_activity_us = now;
    const int delta = (int)action;
    if (shell_page == SHELL_STUDIO_VOICE || shell_page == SHELL_MESSAGE) {
        side_key_scroll_reader(delta);
    } else if (shell_page == SHELL_AGENT) {
        if (choice_overlay && !lv_obj_has_flag(choice_overlay, LV_OBJ_FLAG_HIDDEN)) {
            scroll_vertical_step(choice_panel, delta);
        } else if (draft_visible && draft_view && !lv_obj_has_flag(draft_view, LV_OBJ_FLAG_HIDDEN)) {
            scroll_vertical_step(draft_view, delta);
        } else {
            scroll_vertical_step(items, delta);
        }
    } else {
        scroll_vertical_step(shell_content, delta);
    }
}
#endif

esp_err_t board_screen_start(i2c_master_bus_handle_t i2c, board_command_fn command)
{
    post = command;
#if CONFIG_MAGEAI_YIXING_Y2
    const spi_host_device_t host = SPI3_HOST;
    const gpio_config_t reset = {.pin_bit_mask = 1ULL << BOARD_Y2_SHARED_RESET_PIN, .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_config(&reset), TAG, "shared LCD and touch reset");
    ESP_RETURN_ON_ERROR(gpio_set_level(BOARD_Y2_SHARED_RESET_PIN, 0), TAG, "assert shared reset");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(gpio_set_level(BOARD_Y2_SHARED_RESET_PIN, 1), TAG, "release shared reset");
    vTaskDelay(pdMS_TO_TICKS(100));
#else
    const spi_host_device_t host = SPI2_HOST;
#endif
    gpio_config_t backlight = {.pin_bit_mask = 1ULL << BACKLIGHT_PIN, .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_config(&backlight), TAG, "backlight");
#if CONFIG_MAGEAI_YIXING_Y2
    y2_backlight_init();
#endif
    const spi_bus_config_t spi = {
#if CONFIG_MAGEAI_YIXING_Y2
        .mosi_io_num = GPIO_NUM_8, .miso_io_num = GPIO_NUM_NC, .sclk_io_num = GPIO_NUM_9,
#else
        .mosi_io_num = 11, .miso_io_num = 13, .sclk_io_num = 12,
#endif
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = SCREEN_W * BUFFER_ROWS * 2,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(host, &spi, SPI_DMA_CH_AUTO), TAG, "LCD SPI");
    const esp_lcd_panel_io_spi_config_t lcd_io = {
#if CONFIG_MAGEAI_YIXING_Y2
        .cs_gpio_num = BOARD_Y2_LCD_CS_PIN, .dc_gpio_num = GPIO_NUM_11, .spi_mode = 3, .pclk_hz = 80000000,
#else
        .cs_gpio_num = 10, .dc_gpio_num = 46, .spi_mode = 0, .pclk_hz = 40000000,
#endif
        .trans_queue_depth = 4, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(host, &lcd_io, &io), TAG, "LCD IO");
    const esp_lcd_panel_dev_config_t lcd = {
#if CONFIG_MAGEAI_YIXING_Y2
        .reset_gpio_num = GPIO_NUM_NC, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB, .bits_per_pixel = 16,
#else
        .reset_gpio_num = -1, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR, .bits_per_pixel = 16,
#endif
    };
    esp_lcd_panel_handle_t panel;
#if CONFIG_MAGEAI_YIXING_Y2
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &lcd, &panel), TAG, "LCD create");
#else
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7796(io, &lcd, &panel), TAG, "LCD create");
#endif
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "LCD reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "LCD initialize");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(panel, true), TAG, "LCD inversion");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "LCD display on");

    lvgl_port_cfg_t lvgl = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl.task_stack = 16 * 1024;
#if CONFIG_MAGEAI_YIXING_Y2
    // The port still creates a tick timer. Read monotonic time directly so
    // 2 ms periodic interrupts are unnecessary even during a countdown.
    lvgl.timer_period_ms = 1000;
#else
    lvgl.timer_period_ms = 2;
#endif
    ESP_RETURN_ON_ERROR(lvgl_port_init(&lvgl), TAG, "LVGL start");
#if CONFIG_MAGEAI_YIXING_Y2
    if (!lvgl_port_lock(0)) return ESP_FAIL;
    lv_tick_set_cb(screen_tick_ms);
    lvgl_port_unlock();
#endif
    const lvgl_port_display_cfg_t display = {
        .io_handle = io, .panel_handle = panel, .hres = SCREEN_W, .vres = SCREEN_H,
        .buffer_size = SCREEN_W * BUFFER_ROWS, .double_buffer = true,
        .color_format = LV_COLOR_FORMAT_RGB565,
#if CONFIG_MAGEAI_ES3C40P
        .rotation = {.mirror_x = true},
#endif
        .flags = {.buff_dma = true, .swap_bytes = true},
    };
    lv_display_t *disp = lvgl_port_add_disp(&display);
    if (!disp) {
        return ESP_ERR_NO_MEM;
    }
    display_handle = disp;
    lcd_panel = panel;
    lcd_panel_io = io;
    if (lvgl_port_lock(0)) {
        lv_display_add_event_cb(disp, voice_refresh_ready, LV_EVENT_REFR_READY, io);
        extend_display_pool();
        create_ui();
        set_screen_awake(true);
        lvgl_port_unlock();
    }
    if (!screen_awake) return ESP_FAIL;

#if CONFIG_MAGEAI_YIXING_Y2
    // Use bounded I2C transactions at 100 kHz (matching PCA9557 on the shared
    // internal-pullup bus). GPIO7 also resets the LCD, so never toggle it here.
    const i2c_device_config_t touch_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ESP_LCD_TOUCH_IO_I2C_FT5x06_ADDRESS, .scl_speed_hz = 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(i2c, &touch_cfg, &y2_touch), TAG, "touch IO");
    y2_touch_configure();
    if (!lvgl_port_lock(0)) return ESP_FAIL;
    lv_indev_t *indev = lv_indev_create();
    if (!indev) {
        lvgl_port_unlock();
        return ESP_ERR_NO_MEM;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(indev, disp);
    touch_timer = lv_indev_get_read_timer(indev);
    y2_side_keys_reset(&side_keys);
    side_keys_timer = lv_timer_create(poll_side_keys, 40, NULL);
#else
    esp_lcd_panel_io_i2c_config_t touch_io = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(i2c, &touch_io, &io), TAG, "touch IO");
    const esp_lcd_touch_config_t touch_config = {
        .x_max = SCREEN_W, .y_max = SCREEN_H, .rst_gpio_num = 18,
        .int_gpio_num = GPIO_NUM_NC, .levels = {.reset = 0, .interrupt = 0},
    };
    esp_lcd_touch_handle_t touch;
    ESP_RETURN_ON_ERROR(esp_lcd_touch_new_i2c_ft5x06(io, &touch_config, &touch), TAG, "FT6336U");
    const lvgl_port_touch_cfg_t input = {.disp = disp, .handle = touch};
    lv_indev_t *indev = lvgl_port_add_touch(&input);
    if (!indev || !lvgl_port_lock(0)) return ESP_FAIL;
    touch_driver_read = lv_indev_get_read_cb(indev);
#endif
    lv_indev_set_read_cb(indev, screen_touch_read);
    lv_timer_set_period(lv_indev_get_read_timer(indev), 12);
    lvgl_port_unlock();
    return ESP_OK;
}

static const char *field(const cJSON *record, const char *name)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(record, name);
    return cJSON_IsString(value) ? value->valuestring : "";
}

static void clear_pending_view(void)
{
    cJSON_Delete(pending_items);
    pending_items = NULL;
    cJSON_Delete(pending_choice);
    pending_choice = NULL;
    pending_view = VIEW_NONE;
    pending_turn[0] = pending_phase[0] = pending_turn_id[0] = '\0';
    pending_reason[0] = '\0';
    pending_title[0] = '\0';
    pending_session_id[0] = '\0';
    pending_incomplete = false;
}

static const char *turn_label(const char *state)
{
    static const struct { const char *state; const char *label; } labels[] = {
        {"idle", "空闲"}, {"running", "执行中"}, {"completed", "已完成"},
        {"cancelled", "已取消"}, {"cancelling", "正在停止"}, {"failed", "失败"},
        {"waiting-on-workstation", "待审批"}, {"waiting-for-input", "待你选择"},
        {"confirming", "已提交"}, {"verifying", "核对中"}, {"external-running", "他端执行"},
        {"busy", "被占用"}, {"read-only", "只读"}, {"unknown", "状态未知"}
    };
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        if (!strcmp(state, labels[i].state)) return labels[i].label;
    }
    return "状态未知";
}

static lv_obj_t *home_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *obj = label(parent, text, &font_body, INK);
    label_width(obj, LV_LABEL_LONG_WRAP);
    return obj;
}

static uint32_t phase_color(const char *state)
{
    if (!strcmp(state, "completed")) return GOOD;
    if (!strcmp(state, "running") || session_confirming(state) || !strcmp(state, "external-running")) return ACCENT;
    if (!strcmp(state, "failed")) return BAD;
    if (session_turn_active(state) || !strcmp(state, "busy") || !strcmp(state, "unknown")) return WARN;
    return DIM;
}

static uint32_t phase_background(uint32_t color)
{
    if (color == GOOD) return GOOD_SOFT;
    if (color == ACCENT) return ACCENT_SOFT;
    if (color == BAD) return BAD_SOFT;
    if (color == WARN) return WARN_SOFT;
    return SOFT;
}

static bool needs_attention(const char *state)
{
    return !strcmp(state, "waiting-for-input") || !strcmp(state, "waiting-on-workstation") ||
        !strcmp(state, "failed");
}

static bool is_approval_choice(const cJSON *choice)
{
    return !strcmp(field(choice, "promptKind"), "approval");
}

static void choice_sheet_move(void *obj, int32_t y)
{
    lv_obj_set_y(obj, y);
}

static void sync_choice_sheet(void)
{
    if (!choice_overlay) return;
    const bool answering = answer_recording_choice[0] != '\0';
    if (choice_voice_button) {
        const bool transcribing = answering && transcription_pending;
        const char *caption = tr(transcribing ? "转写中" :
            answering && recording_active ? "松手转写" : "按住说话");
        if (strcmp(lv_label_get_text(choice_voice_label), caption)) {
            lv_label_set_text_static(choice_voice_label, caption);
        }
        disable_control(choice_voice_button, transcribing);
    }
    const bool waiting = shell_page == SHELL_AGENT && visible_view == VIEW_HISTORY && visible_choice &&
        !choice_pending && (answering || (!recording_active && !transcription_pending));
    lv_obj_set_flag(choice_expand, LV_OBJ_FLAG_HIDDEN, !waiting || !choice_collapsed);
    lv_obj_set_flag(chat_state, LV_OBJ_FLAG_CLICKABLE, waiting && choice_collapsed);
    if (!waiting || choice_collapsed) {
        close_approval_confirmation(NULL);
        lv_anim_delete(choice_sheet, choice_sheet_move);
        lv_obj_add_flag(choice_overlay, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (!lv_obj_has_flag(choice_overlay, LV_OBJ_FLAG_HIDDEN)) return;
    const int height = choice_entry ? SCREEN_H * 4 / 5 : SCREEN_H * 3 / 5;
    lv_obj_set_size(choice_sheet, SCREEN_W, height);
    lv_obj_set_y(choice_sheet, SCREEN_H);
    lv_obj_move_foreground(choice_overlay);
    lv_obj_remove_flag(choice_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, choice_sheet);
    lv_anim_set_exec_cb(&anim, choice_sheet_move);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_out);
    lv_anim_set_values(&anim, SCREEN_H, SCREEN_H - height);
    lv_anim_set_duration(&anim, 180);
    lv_anim_start(&anim);
}

static void close_choice_sheet(lv_event_t *event)
{
    (void)event;
    choice_collapsed = true;
    lv_obj_add_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
    sync_choice_sheet();
}

static void open_choice_sheet(lv_event_t *event)
{
    (void)event;
    choice_collapsed = false;
    sync_choice_sheet();
}

static void choice_keyboard_event(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL) {
        lv_obj_add_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
    }
}

static void edit_choice_answer(lv_event_t *event)
{
    (void)event;
    if (!choice_entry || choice_pending || recording_active || transcription_pending) return;
    lv_obj_remove_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_view(choice_entry, LV_ANIM_OFF);
}

static void toggle_choice_keyboard(lv_event_t *event)
{
    const bool show_text = lv_keyboard_get_mode(choice_keyboard) == LV_KEYBOARD_MODE_NUMBER;
    lv_keyboard_set_mode(choice_keyboard, show_text ? LV_KEYBOARD_MODE_TEXT_LOWER : LV_KEYBOARD_MODE_NUMBER);
    lv_label_set_text_static(lv_obj_get_child(lv_event_get_target(event), 0), show_text ? "123" : "ABC");
    edit_choice_answer(event);
}

static bool choice_ready(void)
{
    return wifi_online && screen_awake && shell_page == SHELL_AGENT && visible_view == VIEW_HISTORY &&
        turn_access == SESSION_WRITABLE && !choice_pending && !choice_collapsed &&
        !recording_active && !transcription_pending &&
        strlen(field(visible_choice, CHOICE_TICKET)) == CHOICE_TICKET_BYTES - 1;
}

static void submit_choice(const char *answer)
{
    if (!choice_ready()) return;
    char command[BOARD_ANSWER_MAX_BYTES + 34];
    snprintf(command, sizeof(command), "choice %s:%s", field(visible_choice, CHOICE_TICKET), answer);
    if (!post(command)) {
        show_toast("选择未提交", "请稍后重试。", WARN_SOFT);
        return;
    }
    // Lock before the next input event, not when the main task drains its queue.
    choice_pending = true;
    lv_obj_add_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
    sync_choice_sheet();
}

static void select_choice(lv_event_t *event)
{
    const char *answer = lv_event_get_user_data(event);
    if (approval_confirmation || (is_approval_choice(visible_choice) && answer[0] == '0')) return;
    submit_choice(answer);
}

static void send_choice_answer(lv_event_t *event)
{
    (void)event;
    if (!choice_entry || choice_pending || recording_active || transcription_pending) return;
    const char *text = lv_textarea_get_text(choice_entry);
    if (!text[0] || strlen(text) > BOARD_ANSWER_MAX_BYTES) {
        show_toast("请输入简短回答", NULL, WARN_SOFT);
        return;
    }
    char answer[BOARD_ANSWER_MAX_BYTES + 2];
    snprintf(answer, sizeof(answer), "t%s", text);
    submit_choice(answer);
}

static void record_choice_answer(lv_event_t *event)
{
    switch (lv_event_get_code(event)) {
        case LV_EVENT_PRESSED:
            if (!choice_pending && !recording_active && !transcription_pending && post("record-start-answer")) {
                strlcpy(answer_recording_choice, field(visible_choice, "id"), sizeof(answer_recording_choice));
                lv_obj_add_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
            }
            break;
        case LV_EVENT_RELEASED:
        case LV_EVENT_PRESS_LOST:
            if (answer_recording_choice[0]) post("record-stop");
            break;
        default: break;
    }
}

static void close_approval_confirmation(lv_event_t *event)
{
    (void)event;
    if (approval_confirmation) {
        lv_obj_delete(approval_confirmation);
        approval_confirmation = NULL;
        approval_ticket[0] = '\0';
    }
}

static void confirm_approval(lv_event_t *event)
{
    (void)event;
    if (!approval_confirmation) return;
    const int64_t age = esp_timer_get_time() - approval_opened_us;
    if (age < 450000) return; // A double tap on the option must not also confirm it.
    if (!choice_ready() || !is_approval_choice(visible_choice) ||
        strcmp(approval_ticket, field(visible_choice, CHOICE_TICKET)) || age >= 30000000) {
        close_approval_confirmation(NULL);
        show_toast("请重新核对请求", NULL, WARN_SOFT);
        return;
    }
    submit_choice("a");
}

static void review_approval(lv_event_t *event)
{
    (void)event;
    if (approval_confirmation || !choice_ready() || !is_approval_choice(visible_choice)) return;
    strlcpy(approval_ticket, field(visible_choice, CHOICE_TICKET), sizeof(approval_ticket));
    approval_opened_us = esp_timer_get_time();
    approval_confirmation = column(lv_screen_active(), 12);
    lv_obj_add_flag(approval_confirmation, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(approval_confirmation, SCREEN_W, SCREEN_H - 30);
    lv_obj_align(approval_confirmation, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_pad_all(approval_confirmation, 12, 0);
    fill(approval_confirmation, PAPER, 0);
    label(approval_confirmation, tr("确认批准"), &font_title, INK);
    home_label(approval_confirmation, tr("允许 Codex 执行刚才查看的请求一次"));
    lv_obj_t *details = column(approval_confirmation, 0);
    lv_obj_set_flex_grow(details, 1);
    lv_obj_add_flag(details, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(details, LV_DIR_VER);
    home_label(details, field(visible_choice, "question"));
    lv_obj_t *confirm = shell_button(approval_confirmation, tr("确认批准"), ACCENT);
    lv_obj_t *cancel = shell_button(approval_confirmation, tr("取消"), PANEL);
    lv_obj_add_event_cb(confirm, confirm_approval, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(cancel, close_approval_confirmation, LV_EVENT_CLICKED, NULL);
}

static void render_choice(const cJSON *choice)
{
    if ((!choice && !visible_choice) || (choice && visible_choice &&
        cJSON_Compare(choice, visible_choice, true))) return;
    close_approval_confirmation(NULL);
    lv_keyboard_set_textarea(choice_keyboard, NULL);
    lv_obj_add_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
    choice_entry = choice_voice_button = choice_voice_label = NULL;
    answer_recording_choice[0] = '\0';
    choice_collapsed = false;
    lv_obj_add_flag(choice_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clean(choice_panel);
    cJSON_Delete(visible_choice);
    visible_choice = cJSON_Duplicate(choice, true);
    if (!visible_choice) return;
    if (strlen(field(choice, CHOICE_TICKET)) != CHOICE_TICKET_BYTES - 1) {
        lv_label_set_text(choice_sheet_title, tr("待核对"));
        home_label(choice_panel, tr("请在工作站处理此请求。"));
        return;
    }
    const bool approval = is_approval_choice(choice);
    const bool allow_text = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(choice, "allowText"));
    const char *heading = tr(approval ? "待审批" : "待你回答");
    const cJSON *step = cJSON_GetObjectItemCaseSensitive(choice, "step");
    if (cJSON_IsObject(step)) {
        const cJSON *current = cJSON_GetObjectItemCaseSensitive(step, "current");
        const cJSON *total = cJSON_GetObjectItemCaseSensitive(step, "total");
        if (cJSON_IsNumber(current) && cJSON_IsNumber(total)) {
            lv_label_set_text_fmt(choice_sheet_title, "%s  %d/%d", heading, current->valueint, total->valueint);
        } else lv_label_set_text(choice_sheet_title, heading);
    } else lv_label_set_text(choice_sheet_title, heading);
    if (approval) home_label(choice_panel, tr("滑动查看详情并审批"));
    home_label(choice_panel, field(choice, "question"));
    const cJSON *options = cJSON_GetObjectItemCaseSensitive(choice, "options");
    for (int i = 0; i < cJSON_GetArraySize(options) && i < 3; ++i) {
        const cJSON *option = cJSON_GetArrayItem(options, i);
        static const char *const answers[] = {"0", "1", "2"};
        lv_obj_t *item = control(choice_panel, PAPER, true);
        lv_obj_set_width(item, lv_pct(100));
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t *words = column(item, 1);
        lv_obj_set_flex_grow(words, 1);
        const char *option_label = field(option, "label");
        label_width(label(words, approval ? tr(option_label) : option_label, &font_body, INK), LV_LABEL_LONG_WRAP);
        const char *description = field(option, "description");
        if (description[0]) {
            lv_obj_set_height(item, LV_SIZE_CONTENT);
            label_width(label(words, description, &font_small, DIM), LV_LABEL_LONG_WRAP);
        }
        label(item, "›", &font_title, DIM);
        lv_obj_add_event_cb(item, approval && i == 0 ? review_approval : select_choice,
            LV_EVENT_CLICKED, (void *)answers[i]);
    }
    if (allow_text && !approval) {
        const bool numeric = !strcmp(field(choice, "inputMode"), "numeric");
        lv_obj_t *entry_row = numeric ? row(choice_panel) : choice_panel;
        if (numeric) lv_obj_set_style_pad_column(entry_row, 4, 0);
        choice_entry = lv_textarea_create(entry_row);
        lv_obj_set_size(choice_entry, numeric ? 0 : lv_pct(100), 44);
        if (numeric) lv_obj_set_flex_grow(choice_entry, 1);
        lv_obj_set_style_text_font(choice_entry, &font_body, 0);
        lv_obj_set_style_pad_all(choice_entry, 8, 0);
        lv_textarea_set_one_line(choice_entry, true);
        lv_textarea_set_max_length(choice_entry, BOARD_ANSWER_MAX_BYTES);
        lv_textarea_set_placeholder_text(choice_entry, tr(numeric ? "数字" : "输入文字或语音回答"));
        lv_keyboard_set_mode(choice_keyboard, numeric ? LV_KEYBOARD_MODE_NUMBER : LV_KEYBOARD_MODE_TEXT_LOWER);
        lv_keyboard_set_textarea(choice_keyboard, choice_entry);
        lv_obj_add_event_cb(choice_entry, edit_choice_answer, LV_EVENT_CLICKED, NULL);
        lv_obj_t *submit;
        if (numeric) {
            lv_obj_t *mode = control(entry_row, PANEL, true);
            label(mode, "ABC", &font_small, INK);
            lv_obj_add_event_cb(mode, toggle_choice_keyboard, LV_EVENT_CLICKED, NULL);
            submit = control(entry_row, ACCENT, false);
            label(submit, tr("提交"), &font_small, PAPER);
            lv_obj_remove_flag(choice_keyboard, LV_OBJ_FLAG_HIDDEN);
        } else {
            choice_voice_button = shell_button(choice_panel, tr("按住说话"), PANEL);
            choice_voice_label = lv_obj_get_child(choice_voice_button, 0);
            lv_obj_add_event_cb(choice_voice_button, record_choice_answer, LV_EVENT_ALL, NULL);
            submit = shell_button(choice_panel, tr("提交回答"), ACCENT);
        }
        lv_obj_add_event_cb(submit, send_choice_answer, LV_EVENT_CLICKED, NULL);
    }
    lv_obj_scroll_to_y(choice_panel, 0, LV_ANIM_OFF);
}

static void add_agent_quota(lv_obj_t *parent, const cJSON *record, bool summary)
{
    lv_obj_t *card = column(parent, 6);
    if (summary) {
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        nav_action(card, SHELL_USAGE);
    }
    fill(card, PANEL, 9);
    outline(card, LV_BORDER_SIDE_FULL);
    lv_obj_set_style_pad_hor(card, 9, 0);
    lv_obj_set_style_pad_ver(card, 7, 0);
    const cJSON *quota = cJSON_GetObjectItemCaseSensitive(record, "quota");
    const cJSON *windows = cJSON_GetObjectItemCaseSensitive(quota, "windows");
    const char *updated = summary ? "" : field(quota, "updatedLabel");
    lv_obj_t *heading = row(card);
    lv_obj_t *agent = inline_row(heading, 5);
    lv_obj_t *bot = plain(agent);
    lv_obj_set_size(bot, 12, 9);
    lv_obj_set_style_radius(bot, 2, 0);
    lv_obj_set_style_border_width(bot, 1, 0);
    lv_obj_set_style_border_color(bot, lv_color_hex(ACCENT), 0);
    lv_obj_align(dot(bot, 2, ACCENT), LV_ALIGN_CENTER, -2, 0);
    lv_obj_align(dot(bot, 2, ACCENT), LV_ALIGN_CENTER, 2, 0);
    label(agent, field(record, "name"), &font_body, INK);
    if (summary) label(heading, LV_SYMBOL_RIGHT, &lv_font_montserrat_14, DIM);
    if (updated[0]) {
        const bool stale = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(quota, "stale"));
        lv_label_set_text_fmt(label(heading, "", &font_small, DIM),
            "%s %s", stale ? tr("上次更新") : tr("更新于"), updated);
    }
    if (!cJSON_GetArraySize(windows)) {
        label(card, tr("用量暂不可用"), &font_small, DIM);
        return;
    }
    lv_obj_t *columns = row(card);
    lv_obj_set_style_pad_column(columns, 10, 0);
    const cJSON *window;
    const cJSON *weekly = NULL;
    if (summary) {
        cJSON_ArrayForEach(window, windows) {
            const cJSON *minutes = cJSON_GetObjectItemCaseSensitive(window, "minutes");
            if (cJSON_IsNumber(minutes) && minutes->valueint == 10080) {
                weekly = window;
                break;
            }
        }
    }
    cJSON_ArrayForEach(window, windows) {
        if (weekly && window != weekly) continue;
        const cJSON *minutes = cJSON_GetObjectItemCaseSensitive(window, "minutes");
        const cJSON *remaining = cJSON_GetObjectItemCaseSensitive(window, "remaining");
        if (!cJSON_IsNumber(minutes) || !cJSON_IsNumber(remaining)) continue;
        lv_obj_t *window_column = column(columns, 3);
        lv_obj_set_width(window_column, 0);
        lv_obj_set_flex_grow(window_column, 1);
        lv_obj_t *figures = row(window_column);
        lv_obj_t *period = label(figures, "", &font_small, INK);
        if (minutes->valueint == 10080) lv_label_set_text(period, tr("本周"));
        else lv_label_set_text_fmt(period, tr("%d 小时"), minutes->valueint / 60);
        lv_label_set_text_fmt(label(figures, "", &font_small, ACCENT), tr("剩余 %d%%"), remaining->valueint);
        lv_obj_t *bar = lv_bar_create(window_column);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, lv_pct(100), 3);
        fill(bar, LINE, 2);
        lv_obj_set_style_bg_color(bar, lv_color_hex(ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_radius(bar, 2, LV_PART_INDICATOR);
        lv_bar_set_value(bar, remaining->valueint, LV_ANIM_OFF);
        const char *reset = field(window, "resetLabel");
        if (!summary && reset[0]) {
            lv_obj_t *note = label(window_column, "", &font_small, DIM);
            label_width(note, LV_LABEL_LONG_DOT);
            lv_label_set_text_fmt(note, tr("重置 %s"), reset);
        }
    }
}

static void add_session(lv_obj_t *parent, const cJSON *record)
{
    const bool compact = SCREEN_W == 240;
    lv_obj_t *item = control(parent, PANEL, true);
    lv_obj_set_width(item, lv_pct(100));
    lv_obj_set_height(item, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(item, 48, 0);
    lv_obj_set_style_pad_hor(item, 8, 0);
    lv_obj_t *copy = item;
    if (compact) {
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(item, 3, 0);
    } else {
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        copy = column(item, 1);
        lv_obj_set_width(copy, 0);
        lv_obj_set_flex_grow(copy, 1);
    }
    label_width(label(copy, field(record, "title"), &font_body, INK), LV_LABEL_LONG_WRAP);

    lv_obj_t *footer = compact ? row(item) : item;
    if (compact) lv_obj_set_style_pad_column(footer, 6, 0);
    const char *state = session_phase(field(record, "state"), field(record, "phase"));
    const char *reason = field(record, "reason");
    const char *agent = field(record, "agent");
    if (!strcmp(agent, "codex")) agent = "Codex";
    lv_obj_t *caption = label(compact ? footer : copy, "", &font_small, reason[0] ? WARN : DIM);
    lv_obj_set_size(caption, compact ? 0 : lv_pct(100), font_small.line_height);
    lv_label_set_long_mode(caption, LV_LABEL_LONG_DOT);
    if (compact) lv_obj_set_flex_grow(caption, 1);
    lv_label_set_text_fmt(caption, "%s · %s", agent, reason[0] ? tr(reason) : field(record, "project"));

    lv_obj_t *end = inline_row(footer, 6);
    uint32_t color = phase_color(state);
    lv_obj_t *pill = inline_row(end, 4);
    fill(pill, phase_background(color), LV_RADIUS_CIRCLE);
    lv_obj_set_style_pad_hor(pill, 6, 0);
    lv_obj_set_style_pad_ver(pill, 2, 0);
    dot(pill, 5, color);
    label(pill, tr(!state[0] || !strcmp(state, "unknown") ? "待查询" : turn_label(state)), &font_small, color);
    label(end, "›", &font_title, DIM);
    char *id = strdup(field(record, "id"));
    if (id) {
        lv_obj_add_event_cb(item, choose_session, LV_EVENT_CLICKED, id);
        lv_obj_add_event_cb(item, free_session, LV_EVENT_DELETE, id);
    }
}

static void render_home(const cJSON *records)
{
    lv_obj_t *home = column(items, 12);
    lv_obj_set_style_pad_top(home, 7, 0);

    unsigned agents = 0, sessions = 0, attention = 0;
    const cJSON *record;
    cJSON_ArrayForEach(record, records) {
        const char *kind = field(record, "kind");
        if (!strcmp(kind, "agent")) ++agents;
        if (!strcmp(kind, "session")) {
            ++sessions;
            if (needs_attention(session_phase(field(record, "state"), field(record, "phase")))) ++attention;
        }
    }

    lv_obj_t *quota = column(home, 5);
    lv_obj_t *quota_header = row(quota);
    label(quota_header, tr("Agent 用量"), &font_body, INK);
    lv_label_set_text_fmt(label(quota_header, "", &font_small, DIM), tr("%u 个已绑定"), agents);
    cJSON_ArrayForEach(record, records) {
        if (!strcmp(field(record, "kind"), "agent")) add_agent_quota(quota, record, true);
    }
    if (!agents) label(quota, tr("暂无绑定的 Agent"), &font_small, DIM);

    lv_obj_t *list = column(home, 5);
    // A retained draft must remain reachable even after its session disappears
    // from the authorized list. Opening it still requires a fresh history.
    if (draft_visible) button(list, tr("查看本地草稿"), "local-draft");
    lv_obj_t *list_header = row(list);
    label(list_header, tr("已同步会话"), &font_body, INK);
    lv_label_set_text_fmt(label(list_header, "", &font_small, attention ? WARN : DIM),
        attention ? tr("%u 条需处理") : tr("%u 个已授权"), attention ? attention : sessions);
    cJSON_ArrayForEach(record, records) {
        if (strcmp(field(record, "kind"), "session")) continue;
        if (!display_space_for_card()) {
            label_width(label(list, tr("内存不足，仅显示部分会话"), &font_small, WARN), LV_LABEL_LONG_WRAP);
            break;
        }
        add_session(list, record);
    }
    if (!sessions) label(list, tr("在工作站选择要同步的会话。"), &font_small, DIM);
}

static void render_usage(lv_obj_t *parent)
{
    const cJSON *records = visible_view == VIEW_SESSIONS ? visible_items : home_cache;
    const cJSON *record;
    cJSON_ArrayForEach(record, records) {
        if (!strcmp(field(record, "kind"), "agent")) add_agent_quota(parent, record, false);
    }
    if (!lv_obj_get_child_count(parent)) label(parent, tr("用量暂不可用"), &font_body, DIM);
}

static void read_more(lv_event_t *event)
{
    if (reading_id[0] || history_waiting || recording_active || transcription_pending || shell_page != SHELL_AGENT) return;
    const char *id = lv_event_get_user_data(event);
    const cJSON *record = message_by_id(visible_items, id);
    if (!record) return;
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(record, "truncated"))) {
        reading_text = strdup(field(record, "text"));
        if (!reading_text) {
            show_toast("无法展开消息", "请稍后重试或在工作站查看。", WARN_SOFT);
            return;
        }
        reading_author = !strcmp(field(record, "role"), "assistant") ? "Codex" : "你";
        reading_page = 0;
        reading_history = reading_truncated = false;
        show_shell(SHELL_MESSAGE);
        return;
    }
    char command[sizeof(visible_session_id) + sizeof(reading_id) + sizeof("read-more ")];
    snprintf(command, sizeof(command), "read-more %s %s", visible_session_id, id);
    if (!post(command)) {
        show_toast("请稍等", "请稍后重试。", WARN_SOFT);
        return;
    }
    strlcpy(reading_id, id, sizeof(reading_id));
    show_toast("正在加载原文", NULL, SOFT);
}

void board_screen_history_result(const char *session, const cJSON *page)
{
    if (!state_label || !lvgl_port_lock(0)) return;
    if (history_waiting && visible_view == VIEW_HISTORY && !strcmp(session, visible_session_id) &&
        (shell_page == SHELL_AGENT || (shell_page == SHELL_MESSAGE && reading_history))) {
        history_waiting = false;
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(page, "message");
        const char *text = cJSON_IsObject(message) ? field(message, "text") : tr("本页没有对话消息");
        char *copy = cJSON_IsObject(page) ? strdup(text) : NULL;
        if (copy && !recording_active && !transcription_pending) {
            free(reading_text);
            reading_text = copy;
            reading_page = 0;
            reading_history = true;
            reading_author = cJSON_IsObject(message) ? (!strcmp(field(message, "role"), "assistant") ? "Codex" : "你") : NULL;
            reading_truncated = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(message, "truncated"));
            strlcpy(history_next, field(page, "next"), sizeof(history_next));
            show_shell(SHELL_MESSAGE);
        } else {
            free(copy);
            show_toast("同步失败", "请稍后重试。", WARN_SOFT);
        }
    }
    lvgl_port_unlock();
}

void board_screen_message_result(const char *session, const cJSON *messages)
{
    if (!state_label || !lvgl_port_lock(0)) return;
    if (reading_id[0] && shell_page == SHELL_AGENT && visible_view == VIEW_HISTORY &&
        !strcmp(session, visible_session_id)) {
        const cJSON *message = message_by_id(messages, reading_id);
        const char *text = message_expanded(visible_items, messages, reading_id);
        reading_id[0] = 0;
        if (text && !recording_active && !transcription_pending && (reading_text = strdup(text))) {
            reading_page = 0;
            reading_history = false;
            reading_truncated = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(message, "truncated"));
            reading_author = !strcmp(field(message, "role"), "assistant") ? "Codex" : "你";
            show_shell(SHELL_MESSAGE);
        } else {
            show_toast("无法展开消息", "请稍后重试或在工作站查看。", WARN_SOFT);
        }
    }
    lvgl_port_unlock();
}

static lv_obj_t *add_message(const cJSON *record)
{
    const char *role = field(record, "role");
    const bool assistant = !strcmp(role, "assistant");
    const char *author_name = field(record, "agent");
    lv_obj_t *item = column(items, 0);
    lv_obj_set_style_border_side(item, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_border_width(item, 2, 0);
    lv_obj_set_style_border_color(item, lv_color_hex(assistant ? ACCENT : LINE), 0);
    lv_obj_set_style_pad_left(item, 7, 0);
    lv_obj_set_style_pad_right(item, 4, 0);

    lv_obj_t *message = chat_group(item);
    lv_span_t *author = lv_spangroup_add_span(message);
    lv_style_set_text_font(lv_span_get_style(author), &font_small);
    lv_style_set_text_color(lv_span_get_style(author), lv_color_hex(DIM));
    const char *text = field(record, "text");
    chat_markdown_t rich;
    unsigned pages;
    const chat_markdown_result_t mode = chat_markdown_page(text, 0, &rich, &pages);
    const bool formatted = mode == CHAT_MD_FORMATTED && chat_spans_fit(&rich);
    char attribution[48];
    snprintf(attribution, sizeof(attribution), "%s%s", assistant ?
        (author_name[0] ? author_name : "Codex") : tr("你"), formatted ? "\n" : "  ");
    lv_span_set_text(author, attribution);
    if (formatted) {
        render_chat_spans(message, &rich);
    } else {
        lv_span_set_text(lv_spangroup_add_span(message), text);
    }
    chat_markdown_free(&rich);
    const bool remote = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(record, "truncated"));
    if (remote || (mode == CHAT_MD_FORMATTED && (pages > 1 || !formatted))) {
        if (remote || formatted) lv_span_set_text_static(lv_spangroup_add_span(message), "…");
        const char *id = field(record, "id");
        if (id[0] && strlen(id) < sizeof(reading_id) && (!remote || board_wifi_full_history_available())) {
            lv_obj_t *more = control(item, PANEL, true);
            label(more, tr("展开消息"), &font_body, INK);
            lv_obj_add_event_cb(more, read_more, LV_EVENT_CLICKED, (void *)id);
        } else {
            label_width(label(item, tr("其余内容请在工作站查看"), &font_small, DIM), LV_LABEL_LONG_WRAP);
        }
    }
    lv_spangroup_refresh(message);
    return item;
}

static void set_turn_status(const char *text, uint32_t color)
{
    state_copy = text;
    text = tr(text);
    if (strcmp(lv_label_get_text(state_label), text)) lv_label_set_text(state_label, text);
    if (current_state_color != color) {
        current_state_color = color;
        lv_obj_set_style_text_color(state_label, lv_color_hex(color), 0);
        lv_obj_set_style_bg_color(state_dot, lv_color_hex(color), 0);
    }
}

static void show_voice_processing(void)
{
    recording_active = false;
    transcription_pending = true;
    set_turn_status("转写中", WARN);
    lv_label_set_text_static(record_text, tr("转写中"));
}

static void reset_voice_controls(void)
{
    redo_armed = false;
    recording_active = false;
    transcription_pending = false;
    answer_recording_choice[0] = '\0';
    lv_label_set_text_static(record_text, tr("按住说话"));
}

static bool show_unconfirmed_delivery(void)
{
    if (visible_view != VIEW_HISTORY || !unconfirmed_session_id[0] ||
        strcmp(visible_session_id, unconfirmed_session_id)) return false;
    set_turn_status("回执待查", WARN);
    return true;
}

static void display_turn(const char *state, const char *reason, bool approval_here)
{
    set_turn_status(turn_label(state), phase_color(state));
    if (!strcmp(displayed_turn, state) && !strcmp(displayed_reason, reason ? reason : "")) return;
    strlcpy(displayed_turn, state, sizeof(displayed_turn));
    strlcpy(displayed_reason, reason ? reason : "", sizeof(displayed_reason));
    if (!strcmp(state, "waiting-on-workstation")) {
        if (approval_here) dismiss_toast();
        else show_toast("请在工作站审批", reason, WARN_SOFT);
    } else if (session_occupied(state)) {
        show_toast(turn_label(state), "可先录草稿，等会话恢复后再发送。", WARN_SOFT);
    } else if (!strcmp(state, "read-only") || !strcmp(state, "failed")) {
        show_toast(turn_label(state), reason, WARN_SOFT);
    }
}

static void render_recent_messages(const cJSON *records)
{
    // Prefer the newest messages if the optional PSRAM pool is unavailable.
    const int first = lv_obj_get_child_count(items);
    for (int i = cJSON_GetArraySize(records) - 1; i >= 0; i--) {
        if (!display_space_for_card()) {
            lv_obj_t *hint = label(items, tr("内存不足，仅显示最近消息"), &font_small, WARN);
            label_width(hint, LV_LABEL_LONG_WRAP);
            lv_obj_move_to_index(hint, first);
            break;
        }
        lv_obj_t *message = add_message(cJSON_GetArrayItem(records, i));
        lv_obj_move_to_index(message, first);
    }
}

static void draw_items(const cJSON *records, bool chat, int32_t scroll, bool follow)
{
    lv_obj_clean(items);
    if (!chat) {
        render_home(records);
    } else if (records) {
        if (board_wifi_history_browse_available() && cJSON_GetArraySize(records) > 0) {
            lv_obj_t *browse = shell_button(items, tr("会话历史"), PANEL);
            lv_obj_add_event_cb(browse, browse_history, LV_EVENT_CLICKED, NULL);
        }
        render_recent_messages(records);
    }
    lv_obj_update_layout(items);
    lv_obj_t *last = lv_obj_get_child(items, -1);
    if (chat && follow && last) lv_obj_scroll_to_view(last, LV_ANIM_OFF);
    else lv_obj_scroll_to_y(items, scroll, LV_ANIM_OFF);
}

static void refresh_language(void)
{
    update_battery(NULL);
    update_network_labels();
    show_shell(shell_page);
    lv_label_set_text_static(discard_text, tr("放弃"));
    lv_label_set_text_static(redo_text, tr("重录"));
    lv_label_set_text_static(draft_heading, tr("转写草稿"));
    lv_label_set_text_static(choice_collapse_label, tr("收起"));
    lv_label_set_text_static(record_text, tr(recording_active ? "松手转写" :
        transcription_pending ? "转写中" : "按住说话"));
    if (state_copy) set_turn_status(state_copy, current_state_color);
    if (visible_view == VIEW_HISTORY && chat_title_is_placeholder) {
        lv_label_set_text(chat_title, tr("会话"));
    }
    if (visible_choice) {
        const bool collapsed = choice_collapsed;
        cJSON *choice = cJSON_Duplicate(visible_choice, true);
        if (choice) {
            render_choice(NULL);
            render_choice(choice);
            choice_collapsed = collapsed;
            cJSON_Delete(choice);
        }
    }
    const int32_t scroll = lv_obj_get_scroll_y(items);
    draw_items(visible_items, visible_view == VIEW_HISTORY, scroll, false);
    show_composer();
}

void board_screen_navigate(const char *session)
{
    if (!state_label || !lvgl_port_lock(0)) return;
    const bool chat = session && session[0];
    if ((!chat && visible_view == VIEW_SESSIONS) ||
        (chat && visible_view == VIEW_HISTORY && !strcmp(session, visible_session_id))) {
        lvgl_port_unlock();
        return;
    }

    reading_id[0] = 0;
    history_waiting = false;
    if (shell_page == SHELL_MESSAGE) show_shell(SHELL_AGENT);
    set_stop_turn("");
    if (visible_view == VIEW_SESSIONS) {
        cJSON_Delete(home_cache);
        home_cache = visible_items;
    } else if (visible_view == VIEW_HISTORY && visible_items) {
        cJSON_Delete(chat_cache);
        chat_cache = visible_items;
        strlcpy(cached_chat_id, visible_session_id, sizeof(cached_chat_id));
        strlcpy(cached_chat_title, lv_label_get_text(chat_title), sizeof(cached_chat_title));
        cached_chat_active = turn_active;
        cached_chat_title_is_placeholder = chat_title_is_placeholder;
        cached_chat_access = turn_access;
    }
    visible_items = NULL;
    invalidate_draft_action();
#if CONFIG_MAGEAI_YIXING_Y2
    reset_page_sync(false, false);
#endif
    visible_view = chat ? VIEW_HISTORY : VIEW_SESSIONS;
    strlcpy(visible_session_id, chat ? session : "", sizeof(visible_session_id));
    dismiss_toast();
    displayed_turn[0] = displayed_reason[0] = 0;
    sync_failed = false;
    render_choice(NULL);
    waiting_history = chat;
    turn_active = false;
    turn_access = chat ? SESSION_RECHECK : SESSION_WRITABLE;
    session_retry = (session_retry_t){0};

    if (chat) {
        if (!strcmp(session, cached_chat_id) && chat_cache) {
            visible_items = chat_cache;
            chat_cache = NULL;
            chat_title_is_placeholder = cached_chat_title_is_placeholder;
            lv_label_set_text(chat_title, chat_title_is_placeholder ? tr("会话") : cached_chat_title);
            turn_active = cached_chat_active;
            if (cached_chat_access == SESSION_READ_ONLY) turn_access = SESSION_READ_ONLY;
        } else {
            const cJSON *item = NULL;
            const cJSON *record;
            cJSON_ArrayForEach(record, home_cache) {
                if (!strcmp(field(record, "id"), session)) {
                    item = record;
                    break;
                }
            }
            const char *title = field(item, "title");
            chat_title_is_placeholder = !title[0];
            lv_label_set_text(chat_title, title[0] ? title : tr("会话"));
        }
        if (turn_access == SESSION_RECHECK) session_retry_schedule(&session_retry, esp_timer_get_time());
        if (!show_unconfirmed_delivery()) set_turn_status("同步中", WARN);
    } else {
        visible_items = home_cache;
        home_cache = NULL;
    }
    show_composer();
    draw_items(visible_items, chat, 0, true);
    lvgl_port_unlock();
}

static bool pending_matches_view(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    if (pending_view != VIEW_NONE) {
        if (!screen_awake || pending_generation != atomic_load(&page_generation)) return false;
        if (pending_view == VIEW_SESSIONS && (shell_page == SHELL_USAGE || shell_page == SHELL_WORKSTATION)) return true;
        if (shell_page != SHELL_AGENT) return false;
    }
#endif
    return pending_view == VIEW_NONE || (pending_view == visible_view &&
        (pending_view != VIEW_HISTORY || !strcmp(pending_session_id, visible_session_id)));
}

void board_screen_request(const char *action, bool wifi, bool quiet, const char *session)
{
    (void)wifi;
    clear_pending_view();
    pending_request_quiet = quiet;
    if (!strcmp(action, "list") || !strcmp(action, "history")) {
#if CONFIG_MAGEAI_YIXING_Y2
        pending_generation = dispatch_generation ? dispatch_generation : atomic_load(&page_generation);
        dispatch_generation = 0;
        pending_observation = (y2_page_observation_t){0};
#endif
        pending_view = !strcmp(action, "list") ? VIEW_SESSIONS : VIEW_HISTORY;
        pending_items = cJSON_CreateArray();
        pending_incomplete = pending_items == NULL;
        if (pending_view == VIEW_HISTORY) {
            strlcpy(pending_session_id, session, sizeof(pending_session_id));
        }
    }
    if ((!quiet || pending_view == VIEW_HISTORY) && state_label && lvgl_port_lock(0)) {
        if (pending_view == VIEW_HISTORY && pending_matches_view() && turn_access == SESSION_RECHECK) {
            session_retry.checking = true;
        }
        if (!strcmp(action, "transcribe")) {
            show_voice_processing();
        } else if (!strcmp(action, "send")) {
            send_pending = true;
            set_turn_status("发送中", WARN);
        } else if (!strcmp(action, "cancel")) {
            set_stop_turn("");
            stop_pending = true;
            set_turn_status("正在停止", WARN);
        } else if (!strcmp(action, "choice")) {
            choice_pending = true;
            set_turn_status(is_approval_choice(visible_choice) ? "提交审批" : "提交选择", WARN);
        }
        show_composer();
        lvgl_port_unlock();
    }
}

#if CONFIG_MAGEAI_YIXING_Y2
static void observe_page_snapshot(y2_page_observation_t *observation, const cJSON *item)
{
    const cJSON *pending = cJSON_GetObjectItemCaseSensitive(item, "refreshPending");
    const cJSON *quota = cJSON_GetObjectItemCaseSensitive(item, "quota");
    if (!cJSON_IsBool(pending)) {
        if (!strcmp(field(item, "state"), "unknown") ||
            (!strcmp(field(item, "kind"), "agent") && (!cJSON_IsObject(quota) ||
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(quota, "stale"))))) observation->legacy = true;
        return;
    }
    if (!cJSON_IsTrue(pending) && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "stale"))) return;
    observation->pending = true;
    const cJSON *delay = cJSON_GetObjectItemCaseSensitive(item, "retryAfterMs");
    if (cJSON_IsNumber(delay) && delay->valueint > 0 && (unsigned)delay->valueint > observation->retry_ms) {
        observation->retry_ms = (unsigned)delay->valueint;
    }
}

static bool finish_page_read(bool success, const char *detail)
{
    if (!success && detail && (session_denied(detail) || !strcmp(detail, WIFI_WORKSTATION_UNPAIRED) ||
        !strcmp(detail, "device-unauthorized") || !strcmp(detail, "unauthorized"))) {
        reset_page_sync(false, true);
        return false;
    }
    y2_page_observation_t result = {.pending = !success};
    unsigned period_s = 0;
    if (success && pending_view == VIEW_SESSIONS) {
        const cJSON *item;
        cJSON_ArrayForEach(item, pending_items) {
            if (shell_page == SHELL_USAGE && strcmp(field(item, "kind"), "agent")) continue;
            if (shell_page != SHELL_WORKSTATION) observe_page_snapshot(&result, item);
        }
        period_s = shell_page == SHELL_AGENT ? 30 : 60;
    } else if (success) {
        // Active turns and rechecks have independent, session-aware polling.
        if (session_access(pending_turn) == SESSION_WRITABLE && !session_turn_active(pending_turn)) {
            result = pending_observation;
            period_s = 60;
        }
    }
    finish_page_sync(result, period_s);
    return !result.pending && !result.legacy;
}
#endif

static bool should_report_sync_failure(void)
{
    return (shell_page == SHELL_AGENT || shell_page == SHELL_USAGE) && (!sync_failed || !pending_request_quiet);
}

static const char *agent_refresh_error(const char *detail)
{
    if (pending_incomplete) return "暂时无法加载，请重试。";
    if (!detail) return "工作站未响应，请稍后重试。";
    if (!strcmp(detail, "Wi-Fi offline")) return "请先连接 Wi-Fi";
    if (!strcmp(detail, "Relay clock unavailable")) return "设备时间尚未同步，请稍后重试。";
    if (!strcmp(detail, "Relay authentication failed")) return "中继认证失败，请检查工作站连接。";
    if (!strcmp(detail, "Out of memory") || !strcmp(detail, "Relay out of memory")) return "设备内存不足";
    if (!strcmp(detail, "Invalid workstation reply")) return "工作站返回的数据无效";
    if (!strncmp(detail, "Relay ", 6)) return "中继连接失败，请检查网络和工作站。";
    return "工作站暂不可达";
}

static void set_session_access(session_access_t access)
{
    if (waiting_history) session_retry = (session_retry_t){0};
    turn_access = access;
    waiting_history = false;
    if (access == SESSION_RECHECK) session_retry_schedule(&session_retry, esp_timer_get_time());
    else session_retry = (session_retry_t){0};
}

static cJSON *listed_session(cJSON *records, const char *id)
{
    cJSON *item;
    cJSON_ArrayForEach(item, records) {
        if (!strcmp(field(item, "kind"), "session") && !strcmp(field(item, "id"), id)) return item;
    }
    return NULL;
}

// Back navigation draws the cached list before the next workbench response.
static void cache_session_status(const char *id, const char *state, const char *phase, const char *reason)
{
    cJSON *item = listed_session(home_cache, id);
    if (!item || !state[0]) return;
    const char *keys[] = {"state", "phase", "reason"};
    const char *values[] = {state, phase, reason};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        cJSON_DeleteItemFromObjectCaseSensitive(item, keys[i]);
        cJSON_AddStringToObject(item, keys[i], values[i]);
    }
}

static void clear_chat_cache(void)
{
    cJSON_Delete(chat_cache);
    chat_cache = NULL;
    cached_chat_id[0] = cached_chat_title[0] = 0;
    cached_chat_active = cached_chat_title_is_placeholder = false;
    cached_chat_access = SESSION_WRITABLE;
}

// Only an explicit loss of access removes remote content. Keep this device's
// unsent draft and its receipt lock until discard or a definitive receipt.
static void session_unavailable(const char *id)
{
    if (!id || !*id) return;
    if (!strcmp(cached_chat_id, id)) clear_chat_cache();
    const bool listing = visible_view == VIEW_SESSIONS;
    cJSON *list = listing ? visible_items : home_cache;
    cJSON *item = listed_session(list, id);
    if (item) {
        cJSON_Delete(cJSON_DetachItemViaPointer(list, item));
        if (listing) draw_items(list, false, 0, false);
    }
    if (visible_view != VIEW_HISTORY || strcmp(visible_session_id, id)) return;
    invalidate_draft_action();
    reading_id[0] = 0;
    history_waiting = false;
    if (shell_page == SHELL_MESSAGE) show_shell(SHELL_AGENT);
    set_stop_turn("");
    turn_active = stop_pending = choice_pending = send_pending = false;
    set_session_access(SESSION_READ_ONLY);
    render_choice(NULL);
    dismiss_toast();
    chat_title_is_placeholder = true;
    lv_label_set_text(chat_title, tr("会话"));
    displayed_turn[0] = displayed_reason[0] = 0;
    draw_items(NULL, true, 0, false);
    cJSON_Delete(visible_items);
    visible_items = NULL;
    set_turn_status("会话不可用", WARN);
    if (show_unconfirmed_delivery()) show_toast("会话不可用", "请在工作站核对发送结果。", WARN_SOFT);
    show_composer();
}

static void finish_view(const char *detail)
{
    if (pending_view == VIEW_NONE) return;
#if CONFIG_MAGEAI_YIXING_Y2
    if (!pending_matches_view()) {
        clear_pending_view();
        return;
    }
#endif
    if (pending_view == VIEW_HISTORY && ((detail && !strcmp(detail, "session-unavailable")) ||
        !strcmp(pending_turn, "session-unavailable"))) {
        session_unavailable(pending_session_id);
        clear_pending_view();
        return;
    }
    if (!pending_matches_view()) {
        clear_pending_view();
        return;
    }
    const bool manual = pending_view == VIEW_SESSIONS && agent_refreshing;
    const bool success = detail && !strcmp(detail, "ok") && !pending_incomplete;
#if CONFIG_MAGEAI_YIXING_Y2
    const bool updated = finish_page_read(success, detail);
    if (success && pending_view == VIEW_SESSIONS && visible_view == VIEW_HISTORY) {
        // Usage and connection status share the list endpoint. Keep the
        // selected conversation, its draft, approvals and scroll position.
        cJSON_Delete(home_cache);
        home_cache = pending_items;
        pending_items = NULL;
        if (usage_content) {
            const int32_t position = lv_obj_get_scroll_y(usage_content);
            lv_obj_clean(usage_content);
            render_usage(usage_content);
            lv_obj_scroll_to_y(usage_content, position, LV_ANIM_OFF);
        }
        clear_pending_view();
        return;
    }
#else
    const bool updated = success;
#endif
    if (manual) stop_agent_refresh(updated);
    if (success) {
        const bool chat = pending_view == VIEW_HISTORY;
        if (!chat && cached_chat_id[0] && !listed_session(pending_items, cached_chat_id)) clear_chat_cache();
        const bool same_view = pending_view == visible_view &&
            (!chat || !strcmp(pending_session_id, visible_session_id));
        const int32_t scroll = same_view ? lv_obj_get_scroll_y(items) : 0;
        const bool follow = !same_view || lv_obj_get_scroll_bottom(items) < 20;
        sync_failed = false;
        const bool rechecking = chat && turn_access == SESSION_RECHECK && !waiting_history;
        set_session_access(chat ? session_access(pending_turn) : SESSION_WRITABLE);
        turn_active = chat && session_turn_active(pending_turn);
        set_stop_turn(chat ? session_stop_target(pending_turn, pending_turn_id) : "");
        if (!turn_active || !strcmp(pending_turn, "cancelling")) stop_pending = false;
        if (chat) {
            cache_session_status(pending_session_id, pending_turn, pending_phase, pending_reason);
            if (pending_title[0]) {
                chat_title_is_placeholder = false;
                lv_label_set_text(chat_title, pending_title);
            }
            if (!recording_active && !transcription_pending && !stop_pending && !choice_pending &&
                !show_unconfirmed_delivery()) {
                if (rechecking && turn_access == SESSION_WRITABLE && shell_page == SHELL_AGENT) {
                    show_toast("会话已恢复", NULL, GOOD_SOFT);
                }
                if (draft_visible && !turn_active && turn_access == SESSION_WRITABLE)
                    set_turn_status(redo_armed ? "按住说话" : "确认草稿", DIM);
                else display_turn(pending_phase, pending_reason, is_approval_choice(pending_choice));
            }
        }
        const bool changed = !same_view || !visible_items || !cJSON_Compare(pending_items, visible_items, true);
        visible_view = pending_view;
        strlcpy(visible_session_id, pending_session_id, sizeof(visible_session_id));
        render_choice(chat && turn_access == SESSION_WRITABLE && !session_confirming(pending_phase) ? pending_choice : NULL);
        show_composer();

        if (changed) {
            draw_items(pending_items, chat, scroll, follow);
            cJSON_Delete(visible_items);
            visible_items = pending_items;
            pending_items = NULL;
            if (!chat && usage_content) {
                const int32_t position = lv_obj_get_scroll_y(usage_content);
                lv_obj_clean(usage_content);
                render_usage(usage_content);
                lv_obj_scroll_to_y(usage_content, position, LV_ANIM_OFF);
            }
        }
        if (manual && updated) show_toast("已更新", NULL, GOOD_SOFT);
    } else if (pending_view == VIEW_HISTORY && session_denied(detail)) {
        set_session_access(session_access(detail));
        const char *state = turn_access == SESSION_READ_ONLY ? "read-only" : "busy";
        cache_session_status(pending_session_id, state, state, "");
        set_stop_turn("");
        turn_active = stop_pending = false;
        render_choice(NULL);
        if (!show_unconfirmed_delivery()) {
            display_turn(state, "", false);
        }
    } else {
        if (pending_view == VIEW_HISTORY) close_approval_confirmation(NULL);
        if (manual) {
            show_toast("刷新失败", agent_refresh_error(detail), WARN_SOFT);
        } else if (should_report_sync_failure()) {
            show_toast("同步失败", agent_refresh_error(detail), WARN_SOFT);
        }
        sync_failed = true;
        if (waiting_history && !recording_active && !transcription_pending) {
            set_turn_status("同步失败", WARN);
        }
        if (pending_view == VIEW_HISTORY && turn_access == SESSION_RECHECK) {
            set_session_access(SESSION_RECHECK);
        }
    }
    clear_pending_view();
#if CONFIG_MAGEAI_YIXING_Y2
    refresh_agent_chrome();
#endif
}

void board_screen_wifi_setup(const char *ssid, const char *password)
{
    if (!state_label || !lvgl_port_lock(0)) return;
    // Starting the temporary AP bypasses the normal wifi-offline event.
    wifi_online = workstation_reachable = false;
    update_network_labels();
    if (wifi_setup_panel) lv_obj_delete(wifi_setup_panel);
    wifi_setup_panel = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(wifi_setup_panel);
    lv_obj_set_size(wifi_setup_panel, SCREEN_W, SCREEN_H - 30);
    lv_obj_align(wifi_setup_panel, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(wifi_setup_panel, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_set_style_bg_color(wifi_setup_panel, lv_color_hex(PAPER), 0);
    lv_obj_set_style_bg_opa(wifi_setup_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(wifi_setup_panel, lv_color_hex(INK), 0);
    const bool compact = SCREEN_W == 240;
    lv_obj_set_style_pad_row(wifi_setup_panel, compact ? 4 : 12, 0);
    lv_obj_set_style_pad_hor(wifi_setup_panel, 12, 0);
    lv_obj_set_flex_flow(wifi_setup_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(wifi_setup_panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(wifi_setup_panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(wifi_setup_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *nav = inline_row(wifi_setup_panel, 5);
    lv_obj_set_size(nav, lv_pct(100), 44);
    outline(nav, LV_BORDER_SIDE_BOTTOM);
    lv_obj_t *back = control(nav, PAPER, false);
    label(back, LV_SYMBOL_LEFT, &lv_font_montserrat_14, INK);
    lv_obj_add_event_cb(back, on_action, LV_EVENT_CLICKED, "wifi-setup");
    label(back, tr("退出配网"), &font_body, INK);
    lv_obj_t *prompt = lv_label_create(wifi_setup_panel);
    lv_obj_set_style_text_font(prompt, compact ? &font_small : &font_body, 0);
    lv_label_set_text(prompt, tr("扫码连接设备热点（无互联网）\n再在手机网页选择 Wi-Fi"));
    label_width(prompt, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(prompt, LV_TEXT_ALIGN_CENTER, 0);
    char payload[84];
    snprintf(payload, sizeof(payload), "WIFI:T:WPA;S:%s;P:%s;;", ssid, password);
    draw_qr(wifi_setup_panel, payload, compact ? 116 : 174, compact ? 16 : 24);

    lv_obj_t *fallback = lv_label_create(wifi_setup_panel);
    lv_obj_set_style_text_font(fallback, compact ? &font_small : &font_body, 0);
    lv_obj_set_style_text_align(fallback, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_fmt(fallback, tr("%s\n密码：%s\n未弹出网页？打开 192.168.4.1"), ssid, password);
    lvgl_port_unlock();
}

void board_screen_pairing(const char *code)
{
    if (!state_label || !lvgl_port_lock(0)) return;
    if (pairing_panel) {
        lv_obj_delete(pairing_panel);
        pairing_panel = NULL;
    }
    if (code) {
        pairing_panel = column(lv_screen_active(), 14);
        lv_obj_add_flag(pairing_panel, LV_OBJ_FLAG_FLOATING | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(pairing_panel, SCREEN_W, SCREEN_H - 30);
        lv_obj_align(pairing_panel, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_pad_hor(pairing_panel, 12, 0);
        fill(pairing_panel, PAPER, 0);
        lv_obj_t *nav = inline_row(pairing_panel, 5);
        lv_obj_set_size(nav, lv_pct(100), 44);
        outline(nav, LV_BORDER_SIDE_BOTTOM);
        lv_obj_t *back = control(nav, PAPER, false);
        label(back, LV_SYMBOL_LEFT, &lv_font_montserrat_14, INK);
        lv_obj_add_event_cb(back, on_action, LV_EVENT_CLICKED, "pair-cancel");
        label(nav, tr("绑定工作站"), &font_title, INK);
        label_width(label(pairing_panel, tr(*code ? "在电脑客户端的「设备」页输入配对码。" : "正在获取配对码…"), &font_body, DIM),
            LV_LABEL_LONG_WRAP);
        if (*code) {
            lv_obj_t *pin = label(pairing_panel, code, &lv_font_montserrat_24, ACCENT);
            lv_obj_set_style_text_letter_space(pin, 5, 0);
            label(pairing_panel, tr("配对码 2 分钟后失效"), &font_small, DIM);
        }
        button(pairing_panel, tr("取消配对"), "pair-cancel");
    }
    lvgl_port_unlock();
}

// Called under the LVGL lock only for a revoked binding, never for a lost connection.
static void clear_workstation_view(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    reset_page_sync(false, false);
#endif
    invalidate_draft_action();
    reading_id[0] = 0;
    if (shell_page == SHELL_MESSAGE) show_shell(SHELL_AGENT);
    workstation_reachable = workstation_bound = false;
    clear_pending_view();
    close_approval_confirmation(NULL);
    render_choice(NULL);
    dismiss_toast();
    reset_voice_controls();
    set_stop_turn("");
    send_pending = stop_pending = choice_pending = false;
    set_session_access(SESSION_WRITABLE);
    sync_failed = turn_active = draft_visible = false;
    clear_chat_cache();
    chat_title_is_placeholder = false;
    visible_session_id[0] = unconfirmed_session_id[0] = '\0';
    displayed_turn[0] = displayed_reason[0] = '\0';
    lv_label_set_text(draft_label, "");
    set_turn_status("尚未绑定", WARN);
    visible_view = VIEW_SESSIONS;
    draw_items(NULL, false, 0, false);
    cJSON_Delete(visible_items);
    cJSON_Delete(home_cache);
    visible_items = home_cache = NULL;
    if (shell_page == SHELL_USAGE) show_shell(SHELL_WORKSTATION);
}

static const char *voice_error_message(const char *detail)
{
    if (!detail) detail = "";
    if (!strcmp(detail, "wifi-offline")) return "请先连接 Wi-Fi";
    if (!strcmp(detail, "note-buffer-full")) return "缓存已满，录音已提前停止。";
    if (!strcmp(detail, "note-awaiting-reply")) return "等待转写结果，重启后清除";
    if (!strcmp(detail, "note-upload-delayed")) return "音频已暂存，请稍后补传。";
    if (!strcmp(detail, "note-timeout")) return "音频已暂存，请联网补传。";
    if (!strcmp(detail, "note-discarded")) return "已放弃剩余音频。";
    if (!strcmp(detail, "note-empty-segment")) return "部分片段未识别，请核对。";
    if (!strcmp(detail, "note-space")) return "速记空间不足，请处理已有草稿。";
    if (!strcmp(detail, "out-of-memory")) return "设备内存不足";
    if (!strcmp(detail, "recording-error")) return "请重新录音。";
    if (!strcmp(detail, "voice-response-too-large")) return "转写内容过长，请分段录音。";
    if (!board_studio_voice_configured() || !strcmp(detail, "device-unauthorized")) return "请先绑定工作站";
    if (!strcmp(detail, "voice-busy") || !strcmp(detail, "voice-queue-full")) return "转写繁忙，请稍后重试。";
    if (!strcmp(detail, "voice-connect-failed")) return "请检查网络后重试。";
    if (!strcmp(detail, "cloud-audio-interrupted")) return "录音上传中断，请重新录音。";
    if (!strcmp(detail, "voice-response-interrupted")) return "未收到转写结果，请重试。";
    if (!strcmp(detail, "invalid-audio")) return "请重新录音。";
    return "服务器转写暂不可用";
}

void board_screen_status(const char *status, const char *detail)
{
    if (!state_label || !lvgl_port_lock(0)) return;
#ifdef MAGEAI_USB_NOTE_QA
    if (!strcmp(status, "qa-note-ready") || !strcmp(status, "qa-note-off")) {
        usb_note_ready = !strcmp(status, "qa-note-ready");
        refresh_studio_voice();
        lvgl_port_unlock();
        return;
    }
    if (!strcmp(status, "note-complete") || !strcmp(status, "note-interrupted")) usb_note_ready = false;
#endif
    if (detail && !strcmp(detail, "unsaved-text") &&
        (!strcmp(status, "busy") || !strcmp(status, "pair-busy") || !strcmp(status, "wifi-error") ||
         !strcmp(status, "studio-config-error") || !strcmp(status, "relay-config-error"))) {
        show_toast("请先处理草稿和速记。", NULL, WARN_SOFT);
        lvgl_port_unlock();
        return;
    }
    if ((!strcmp(status, "wifi-setup-closed") || !strcmp(status, "wifi-error")) && wifi_setup_panel) {
        lv_obj_delete(wifi_setup_panel);
        wifi_setup_panel = NULL;
    }
    if (!strcmp(status, "wifi-device-scanning")) {
        wifi_online = workstation_reachable = false;
        update_network_labels();
    } else if (!strcmp(status, "wifi-device-scan-failed")) {
        wifi_device_scanning = false;
        if (shell_page == SHELL_WIFI_DEVICE) {
            show_shell(SHELL_WIFI_DEVICE);
            show_toast("暂时无法扫描 Wi-Fi", tr("请稍后重试。"), WARN_SOFT);
        }
    } else if (!strcmp(status, "wifi-device-connecting") || !strcmp(status, "wifi-device-failed")) {
        wifi_device_connecting = !strcmp(status, "wifi-device-connecting");
        if (wifi_password) {
            lv_textarea_set_password_mode(wifi_password, true);
            lv_label_set_text_static(wifi_device_reveal_label, tr("显示密码"));
        }
        if (wifi_device_feedback) lv_label_set_text(wifi_device_feedback,
            tr(wifi_device_connecting ? "正在连接 Wi-Fi" : detail ? detail : "连接失败，请检查密码"));
        if (wifi_device_submit) disable_control(wifi_device_submit, wifi_device_connecting);
    } else if (!strcmp(status, "wifi-device-saved") || !strcmp(status, "wifi-device-closed")) {
        wifi_device_connecting = wifi_device_scanning = false;
        if (shell_page == SHELL_WIFI_DEVICE || shell_page == SHELL_WIFI_PASSWORD) show_shell(SHELL_WIFI);
        if (!strcmp(status, "wifi-device-saved")) show_toast(detail ? detail : "Wi-Fi 已保存", NULL, GOOD_SOFT);
    } else if (!strcmp(status, "wifi-online") || !strcmp(status, "wifi-offline")) {
        wifi_online = !strcmp(status, "wifi-online");
        update_network_labels();
        if (!wifi_online) {
            close_approval_confirmation(NULL);
            workstation_reachable = false;
            if (agent_refreshing && board_wifi_configured()) {
                stop_agent_refresh(false);
                sync_failed = true;
                show_toast("刷新失败", "请先连接 Wi-Fi", WARN_SOFT);
            } else {
                show_toast("连接断开", tr("正在重连。"), WARN_SOFT);
            }
        }
    } else if (!strcmp(status, "agent-refresh")) {
        if (shell_page != SHELL_AGENT || visible_view != VIEW_SESSIONS) {
            disable_control(agent_sync, false);
        } else if (detail) {
            disable_control(agent_sync, false);
            show_toast("刷新失败", detail, WARN_SOFT);
        } else {
            start_agent_refresh();
        }
    } else if (!strcmp(status, "session-retry-skipped")) {
        if (detail && !strcmp(detail, visible_session_id) && turn_access == SESSION_RECHECK) {
            session_retry.checking = false;
            session_retry.next_us = esp_timer_get_time() + 1000000;
        }
    } else if (!strcmp(status, "workstation-reply")) {
        if (detail && !strcmp(detail, WIFI_WORKSTATION_UNPAIRED)) {
            clear_workstation_view();
            if (agent_refreshing) {
                stop_agent_refresh(false);
                show_toast("刷新失败", "请先绑定工作站", WARN_SOFT);
            }
        } else {
            if (pending_view != VIEW_NONE && pending_matches_view()) {
                workstation_reachable = detail && !strcmp(detail, "ok");
                if (workstation_reachable) workstation_bound = true;
            }
            finish_view(detail);
        }
    } else if (!strcmp(status, "answer-draft-ready")) {
        if (choice_entry && answer_recording_choice[0] &&
            !strcmp(answer_recording_choice, field(visible_choice, "id"))) {
            lv_textarea_set_text(choice_entry, detail ? detail : "");
            lv_obj_scroll_to_view(choice_entry, LV_ANIM_OFF);
        }
        reset_voice_controls();
        voice_presented_us = 0;
        voice_refresh_pending = choice_entry && shell_page == SHELL_AGENT;
    } else if (!strcmp(status, "studio-draft-ready")) {
        reset_voice_controls();
        dismiss_toast();
        // The single-shot serial command has no preceding note-recording event.
        if (detail && *detail && note_available() && note_begin(&notes)) {
            const bool saved = note_append(&notes, detail, note_allocate);
            note_finish(&notes, !saved);
            reset_note_controls();
            if (!saved) show_toast("转写未完成", "请重新录音。", WARN_SOFT);
        } else {
            show_toast("请稍等", "请稍后重试。", WARN_SOFT);
        }
        voice_presented_us = 0;
        voice_refresh_pending = shell_page == SHELL_STUDIO_VOICE;
    } else if (!strcmp(status, "note-recording")) {
        note_buffering = note_buffer_full = false;
        note_progress = (note_progress_t){0};
        studio_note_recording = note_begin(&notes);
        reset_note_controls();
    } else if (!strcmp(status, "note-buffering") || !strcmp(status, "note-resumed")) {
        note_buffering = !strcmp(status, "note-buffering");
    } else if (!strcmp(status, "note-pending")) {
        if (studio_voice_button) show_toast(note_progress.waiting_reply ? "核对中" : "待补传",
            voice_error_message(detail), WARN_SOFT);
    } else if (!strcmp(status, "note-finalizing")) {
        note_buffer_full = detail && !strcmp(detail, "note-buffer-full");
        studio_note_recording = false;
        studio_note_finalizing = true;
    } else if (!strcmp(status, "note-complete") || !strcmp(status, "note-interrupted")) {
        studio_note_recording = studio_note_finalizing = false;
        note_buffering = note_buffer_full = false;
        note_progress = (note_progress_t){0};
        const bool empty = !note_current(&notes)->length;
        note_finish(&notes, !strcmp(status, "note-interrupted"));
        reset_note_controls();
        if (studio_voice_button && (empty || detail)) {
            show_toast("转写未完成", detail ? voice_error_message(detail) : "没有识别到语音。", WARN_SOFT);
        }
    } else if (!strcmp(status, "studio-voice-unavailable")) {
        if (recording_active || transcription_pending) set_turn_status("请重试", WARN);
        reset_voice_controls();
        show_toast("转写未完成", voice_error_message(detail), WARN_SOFT);
    } else if (!strcmp(status, "studio-unavailable")) {
        if (studio_catalog_state == FETCH_PENDING) studio_catalog_state = FETCH_ERROR;
        if (studio_app_state == FETCH_PENDING) studio_app_state = FETCH_ERROR;
        if (shell_page == SHELL_STORE || shell_page == SHELL_STUDIO_APP) show_shell(shell_page);
    } else if (!strcmp(status, "redo-draft")) {
        if (draft_visible && can_record_draft() && !send_pending && !recording_active && !transcription_pending) {
            redo_armed = !redo_armed;
            set_turn_status(redo_armed ? "按住说话" : "确认草稿", DIM);
        }
    } else if (!strcmp(status, "draft-ready")) {
        invalidate_draft_action();
        reset_voice_controls();
        draft_visible = true;
        lv_label_set_text(draft_label, detail ? detail : "");
        lv_obj_scroll_to_y(draft_view, 0, LV_ANIM_OFF);
        dismiss_toast();
        if (turn_access == SESSION_RECHECK && session_occupied(displayed_turn))
            set_turn_status(turn_label(displayed_turn), phase_color(displayed_turn));
        else set_turn_status("确认草稿", DIM);
        voice_presented_us = 0;
        voice_refresh_pending = shell_page == SHELL_AGENT;
    } else if (!strcmp(status, "send-unconfirmed")) {
        invalidate_draft_action();
        strlcpy(unconfirmed_session_id, detail, sizeof(unconfirmed_session_id));
        send_pending = turn_active = false;
        show_unconfirmed_delivery();
        show_toast("发送结果未知", board_wifi_configured() ? "正在核对原回执。" : "请在工作站核对发送结果。", WARN_SOFT);
    } else if (!strcmp(status, "link-reset")) {
        invalidate_draft_action();
        workstation_reachable = false;
        if (agent_refreshing) stop_agent_refresh(false);
        clear_pending_view();
        set_stop_turn("");
        send_pending = stop_pending = choice_pending = false;
        render_choice(NULL);
        reset_voice_controls();
        if (visible_view == VIEW_HISTORY) {
            set_session_access(SESSION_RECHECK);
            if (!show_unconfirmed_delivery()) set_turn_status("同步中", WARN);
        }
    } else if (!strcmp(status, "discarded") || !strcmp(status, "no-draft") || !strcmp(status, "submitted")) {
        invalidate_draft_action();
        send_pending = false;
        draft_visible = false;
        if (visible_view == VIEW_SESSIONS) draw_items(visible_items, false, 0, false);
        unconfirmed_session_id[0] = '\0';
        lv_label_set_text(draft_label, "");
        lv_obj_add_state(send_button, LV_STATE_DISABLED);
        if (!strcmp(status, "submitted")) {
            turn_active = true;
            set_turn_status("发送中", WARN);
        } else if (!turn_active) {
            set_turn_status("就绪", GOOD);
            dismiss_toast();
        }
    } else if (!strcmp(status, "send-pending")) {
        send_pending = true;
        set_turn_status("发送中", WARN);
    } else if (!strcmp(status, "session-unavailable")) {
        session_unavailable(detail);
    } else if (!strcmp(status, "session-refresh-required") && detail && !strcmp(detail, "session-unavailable")) {
        session_unavailable(visible_session_id);
    } else if (!strcmp(status, "session-refresh-required")) {
        set_stop_turn("");
        send_pending = stop_pending = choice_pending = turn_active = false;
        render_choice(NULL);
        set_session_access(session_access(detail));
        if (session_denied(detail)) {
            const char *state = turn_access == SESSION_READ_ONLY ? "read-only" : "busy";
            cache_session_status(visible_session_id, state, state, "");
            display_turn(state, "", false);
        } else {
            set_turn_status("同步中", WARN);
            show_toast("工作站已变化", draft_visible ? "草稿已保留，请刷新后确认发送。" : "正在刷新会话", WARN_SOFT);
        }
    } else if (!strcmp(status, "turn-ended")) {
        stop_pending = turn_active = false;
        set_turn_status("任务已结束", DIM);
        show_toast("任务已结束", NULL, SOFT);
    } else if (!strcmp(status, "draft-review-required")) {
        if (screen_awake && shell_page == SHELL_AGENT && draft_visible) {
            show_toast("请重新核对请求", NULL, WARN_SOFT);
        }
    } else if (!strcmp(status, "send-rejected")) {
        send_pending = false;
        set_turn_status("发送未成功", WARN);
        show_toast("发送未成功", tr("草稿已保留，可以重新发送。"), WARN_SOFT);
    } else if (!strcmp(status, "stop-pending")) {
        stop_pending = true;
        set_turn_status("正在停止", WARN);
    } else if (!strcmp(status, "stopped")) {
        stop_pending = false;
        turn_active = false;
        set_turn_status("已取消", DIM);
    } else if (!strcmp(status, "stop-skipped")) {
        stop_pending = false;
        set_turn_status("同步中", WARN);
        show_toast("未发送停止请求", "请核对当前任务。", WARN_SOFT);
    } else if (!strcmp(status, "stop-rejected")) {
        stop_pending = false;
        set_turn_status("待核对", WARN);
        show_toast("停止待核对", detail, WARN_SOFT);
    } else if (!strcmp(status, "choice-pending")) {
        choice_pending = true;
        set_turn_status(is_approval_choice(visible_choice) ? "提交审批" : "提交选择", WARN);
    } else if (!strcmp(status, "choice-unconfirmed")) {
        choice_pending = false;
        render_choice(NULL);
        set_turn_status("待核对", WARN);
        show_toast("回执待查", "请在工作站核对结果，勿重复提交。", WARN_SOFT);
    } else if (!strcmp(status, "choice-submitted") || !strcmp(status, "choice-rejected")) {
        choice_pending = false;
        if (!strcmp(status, "choice-submitted")) {
            render_choice(NULL);
            set_turn_status("已提交", GOOD);
        } else {
            if (is_approval_choice(visible_choice) || (detail && !strcmp(detail, "choice-expired")))
                render_choice(NULL);
            set_turn_status("选择未提交", WARN);
            show_toast("选择未提交", "请重新核对请求", WARN_SOFT);
        }
    } else if (!strcmp(status, "pair-needs-wifi")) {
        show_toast("请先连接 Wi-Fi", NULL, WARN_SOFT);
    } else if (!strcmp(status, "pair-busy")) {
        show_toast("请稍等", NULL, WARN_SOFT);
    } else if (!strcmp(status, "pair-expired")) {
        show_toast("配对码已失效", NULL, WARN_SOFT);
    } else if (!strcmp(status, "pair-service-unavailable")) {
        show_toast("配对服务暂不可用", tr("请稍后重试。"), WARN_SOFT);
    } else if (!strcmp(status, "pair-write-failed")) {
        show_toast("无法保存配对", tr("请稍后重试。"), WARN_SOFT);
    } else if (!strcmp(status, "pair-complete")) {
        workstation_bound = true;
        if (shell_page == SHELL_WORKSTATION) show_shell(SHELL_WORKSTATION);
        show_toast("已绑定工作站", NULL, GOOD_SOFT);
    } else if (!strcmp(status, "wifi-setup-pending")) {
        show_toast("正在打开配网", NULL, SOFT);
    } else if (!strcmp(status, "wifi-error")) {
        show_toast("配网未能打开", tr("请稍后重试。"), WARN_SOFT);
    } else if ((!strcmp(status, "receipt-accepted") || !strcmp(status, "receipt-rejected")) &&
               detail && !strcmp(detail, unconfirmed_session_id)) {
        invalidate_draft_action();
        unconfirmed_session_id[0] = '\0';
        if (!strcmp(status, "receipt-accepted")) {
            draft_visible = false;
            if (visible_view == VIEW_SESSIONS) draw_items(visible_items, false, 0, false);
            lv_label_set_text(draft_label, "");
        }
        if (visible_view == VIEW_HISTORY && !strcmp(visible_session_id, detail)) {
            if (!strcmp(status, "receipt-accepted")) {
                set_turn_status("已送达", GOOD);
                dismiss_toast();
            } else {
                set_turn_status("发送未成功", WARN);
                show_toast("发送未成功", tr("工作站未接收这条指令。"), WARN_SOFT);
            }
        }
    } else if (!strcmp(status, "recording")) {
        recording_active = true;
        set_turn_status("录音中", WARN);
        lv_label_set_text_static(record_text, tr("松手转写"));
    } else if (!strcmp(status, "transcribe-pending")) {
        show_voice_processing();
    } else if (!strcmp(status, "recording-done")) {
        reset_voice_controls();
        set_turn_status("就绪", GOOD);
    } else if (!strcmp(status, "link-timeout")) {
#if CONFIG_MAGEAI_YIXING_Y2
        if (pending_view != VIEW_NONE) {
            if (!pending_matches_view()) {
                clear_pending_view();
                lvgl_port_unlock();
                return;
            }
            finish_page_read(false, NULL);
        }
#endif
        close_approval_confirmation(NULL);
        reading_id[0] = 0;
        history_waiting = false;
        workstation_reachable = false;
        if (pending_view == VIEW_HISTORY && pending_matches_view() && turn_access == SESSION_RECHECK) {
            set_session_access(SESSION_RECHECK);
            if (!show_unconfirmed_delivery()) set_turn_status("同步失败", WARN);
        }
        if (agent_refreshing) {
            stop_agent_refresh(false);
            show_toast("刷新失败", workstation_bound ? "工作站响应超时，请稍后重试。" : "请先绑定工作站", WARN_SOFT);
        } else if (pending_view != VIEW_SESSIONS || should_report_sync_failure()) {
            show_toast("工作站未响应", tr("请稍后重试。"), WARN_SOFT);
        }
        clear_pending_view();
    } else if (!strcmp(status, "transcription-error") || !strcmp(status, "no-transcript")) {
        reset_voice_controls();
        set_turn_status("请重试", WARN);
        show_toast("转写未完成", !strcmp(status, "no-transcript") ? tr("没有识别到语音。") : detail,
            WARN_SOFT);
    } else if (!strcmp(status, "recording-too-short") ||
               !strcmp(status, "recording-error") || !strcmp(status, "recording-unavailable")) {
        reset_voice_controls();
        set_turn_status("请重试", WARN);
        show_toast("录音未完成", !strcmp(status, "recording-too-short") ? tr("请按住按钮多说一会。") :
            tr("请重新录音。"), WARN_SOFT);
    } else if (!strcmp(status, "busy")) {
        show_toast("请稍等", detail && detail[0] ? detail : tr("当前操作还在处理。"), WARN_SOFT);
        if (!recording_active && !transcription_pending) reset_voice_controls();
    } else if (!strcmp(status, "wifi-unavailable")) {
        reset_voice_controls();
        show_toast("工作站暂不可达", tr("请检查网络后重试。"), WARN_SOFT);
    }
    show_composer();
    refresh_studio_voice();
    lvgl_port_unlock();
}

void board_screen_record(const cJSON *record)
{
    const char *kind = field(record, "kind");
    if ((pending_view == VIEW_SESSIONS && (!strcmp(kind, "session") || !strcmp(kind, "agent"))) ||
        (pending_view == VIEW_HISTORY && !strcmp(kind, "message"))) {
        if (pending_incomplete) {
            return;
        }
        cJSON *copy = cJSON_Duplicate(record, true);
        if (!copy || !cJSON_AddItemToArray(pending_items, copy)) {
            cJSON_Delete(copy);
            pending_incomplete = true;
        }
    } else if (pending_view == VIEW_HISTORY && !strcmp(kind, "turn")) {
        strlcpy(pending_turn, field(record, "state"), sizeof(pending_turn));
        strlcpy(pending_phase, session_phase(pending_turn, field(record, "phase")), sizeof(pending_phase));
#if CONFIG_MAGEAI_YIXING_Y2
        observe_page_snapshot(&pending_observation, record);
#endif
        strlcpy(pending_turn_id, session_stop_target(pending_turn, field(record, "turnId")), sizeof(pending_turn_id));
        strlcpy(pending_reason, field(record, "reason"), sizeof(pending_reason));
    } else if (pending_view == VIEW_HISTORY && !strcmp(kind, "session-meta")) {
        strlcpy(pending_title, field(record, "title"), sizeof(pending_title));
        const char *id = field(record, "id");
        if (id[0] && strcmp(id, pending_session_id)) pending_incomplete = true;
    } else if (pending_view == VIEW_HISTORY && !strcmp(kind, "choice")) {
        cJSON_Delete(pending_choice);
        pending_choice = cJSON_Duplicate(record, true);
    } else if (!strcmp(kind, "receipt") && state_label && lvgl_port_lock(0)) {
        const char *state = field(record, "state");
        if (!show_unconfirmed_delivery()) {
            if (!strcmp(state, "accepted")) set_turn_status("执行中", ACCENT);
            else if (state[0] && !cJSON_HasObjectItem(record, "requestId")) {
                set_turn_status(turn_label(state), phase_color(state));
            }
        }
        lvgl_port_unlock();
    }
}

#if LV_USE_SNAPSHOT
static lv_point_t diagnostic_point;
static bool diagnostic_pressed;
static lv_indev_t *diagnostic_touch;

static void diagnostic_touch_read(lv_indev_t *input, lv_indev_data_t *data)
{
    (void)input;
    data->point = diagnostic_point;
    data->state = diagnostic_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    filter_screen_touch(data, &simulated_touch);
}
#endif

void board_screen_touch(int x, int y, bool pressed)
{
#if LV_USE_SNAPSHOT
    if (!display_handle || (pressed && (x < 0 || x >= SCREEN_W || y < 0 || y >= SCREEN_H)) ||
        !lvgl_port_lock(0)) return;
    if (!diagnostic_touch) {
        diagnostic_touch = lv_indev_create();
        if (diagnostic_touch) {
            lv_indev_set_display(diagnostic_touch, display_handle);
            lv_indev_set_type(diagnostic_touch, LV_INDEV_TYPE_POINTER);
            lv_indev_set_read_cb(diagnostic_touch, diagnostic_touch_read);
            lv_indev_set_mode(diagnostic_touch, LV_INDEV_MODE_EVENT);
        }
    }
    if (diagnostic_touch) {
        if (pressed) diagnostic_point = (lv_point_t){x, y};
        diagnostic_pressed = pressed;
        lv_indev_read(diagnostic_touch);
    }
    lvgl_port_unlock();
#else
    (void)x;
    (void)y;
    (void)pressed;
#endif
}

int64_t board_screen_benchmark(unsigned frames)
{
    if (!display_handle || !lvgl_port_lock(0)) {
        return 0;
    }
    lv_obj_t *screen = lv_display_get_screen_active(display_handle);
    lv_obj_invalidate(screen);
    lv_refr_now(display_handle);
    int64_t start = esp_timer_get_time();
    for (unsigned frame = 0; frame < frames; ++frame) {
        lv_obj_invalidate(screen);
        lv_refr_now(display_handle);
    }
    int64_t elapsed = esp_timer_get_time() - start;
    lvgl_port_unlock();
    return elapsed;
}

static void restore_panel(lv_timer_t *timer)
{
    if (!timer) lv_timer_delete(panel_test_timer);
    panel_test_timer = NULL;
    lv_display_enable_invalidation(display_handle, true);
    lv_obj_invalidate(lv_display_get_screen_active(display_handle));
    if (screen_awake) {
        screen_activity_us = esp_timer_get_time();
        lv_timer_resume(lv_display_get_refr_timer(display_handle));
    }
}

esp_err_t board_screen_test(const char *mode)
{
    if (!lcd_panel || !lvgl_port_lock(0)) return ESP_ERR_INVALID_STATE;
    if (!strcmp(mode, "normal")) {
        if (panel_test_timer) restore_panel(NULL);
        lvgl_port_unlock();
        return ESP_OK;
    }
    const bool replay = !strcmp(mode, "frame");
    uint32_t color = PAPER;
    if (!strcmp(mode, "gray")) color = 0x808080;
    else if (!strcmp(mode, "white")) color = 0xFFFFFF;
    else if (!strcmp(mode, "black")) color = 0;
    else if (!replay && strcmp(mode, "paper")) {
        lvgl_port_unlock();
        return ESP_ERR_INVALID_ARG;
    }
    set_screen_awake(true);
    size_t captured_size = 0;
    uint8_t *captured = replay ? board_screen_snapshot(&captured_size) : NULL;
    if (replay && (!captured || captured_size != SCREEN_W * SCREEN_H * sizeof(uint16_t))) {
        free(captured);
        lvgl_port_unlock();
        return ESP_FAIL;
    }
    enum { TEST_ROWS = 16 };
    uint16_t *stripe = heap_caps_malloc(SCREEN_W * TEST_ROWS * sizeof(*stripe), MALLOC_CAP_DMA);
    if (!stripe) {
        free(captured);
        lvgl_port_unlock();
        return ESP_ERR_NO_MEM;
    }
    if (!panel_test_timer) {
        panel_test_timer = lv_timer_create(restore_panel, 90000, NULL);
        if (!panel_test_timer) {
            free(captured);
            free(stripe);
            lvgl_port_unlock();
            return ESP_ERR_NO_MEM;
        }
        lv_timer_set_repeat_count(panel_test_timer, 1);
        lv_display_enable_invalidation(display_handle, false);
        lv_timer_pause(lv_display_get_refr_timer(display_handle));
    } else {
        lv_timer_reset(panel_test_timer);
    }
    const uint16_t pixel = __builtin_bswap16(lv_color_to_u16(lv_color_hex(color)));
    if (!replay) for (size_t i = 0; i < SCREEN_W * TEST_ROWS; ++i) stripe[i] = pixel;
    esp_err_t err = esp_lcd_panel_io_tx_param(lcd_panel_io, -1, NULL, 0);
    for (int y = 0; err == ESP_OK && y < SCREEN_H; y += TEST_ROWS) {
        const int end = y + TEST_ROWS < SCREEN_H ? y + TEST_ROWS : SCREEN_H;
        if (replay) {
            for (int row = y; row < end; ++row) {
                const uint16_t *source = (const uint16_t *)captured + SCREEN_W * row;
                for (int x = 0; x < SCREEN_W; ++x) stripe[SCREEN_W * (row - y) + x] = __builtin_bswap16(source[x]);
            }
        }
        err = esp_lcd_panel_draw_bitmap(lcd_panel, 0, y, SCREEN_W, end, stripe);
        if (replay && err == ESP_OK) err = esp_lcd_panel_io_tx_param(lcd_panel_io, -1, NULL, 0);
    }
    const esp_err_t drained = esp_lcd_panel_io_tx_param(lcd_panel_io, -1, NULL, 0);
    free(stripe);
    free(captured);
    if (err == ESP_OK) err = drained;
    if (err != ESP_OK) restore_panel(NULL);
    lvgl_port_unlock();
    return err;
}

uint8_t *board_screen_snapshot(size_t *size)
{
#if LV_USE_SNAPSHOT
    const size_t bytes = SCREEN_W * SCREEN_H * 2;
    uint8_t *pixels = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pixels) return NULL;
    if (display_handle && lvgl_port_lock(0)) {
        lv_draw_buf_t buffer;
        const lv_result_t initialized = lv_draw_buf_init(&buffer, SCREEN_W, SCREEN_H,
            LV_COLOR_FORMAT_RGB565, SCREEN_W * 2, pixels, bytes);
        const lv_result_t result = initialized == LV_RESULT_OK
            ? lv_snapshot_take_to_draw_buf(lv_display_get_screen_active(display_handle),
                LV_COLOR_FORMAT_RGB565, &buffer) : initialized;
        lvgl_port_unlock();
        if (result == LV_RESULT_OK) {
            *size = bytes;
            return pixels;
        }
    }
    free(pixels);
#else
    (void)size;
#endif
    return NULL;
}
