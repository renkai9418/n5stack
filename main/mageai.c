#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if CONFIG_MAGEAI_YIXING_Y2
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_sleep.h"
#include "yixing_y2_power.h"
#endif

#if CONFIG_MAGEAI_DISPLAY_BOARD
#include "agent_link_session.h"
#include "es3c40p.h"
#include "es3c40p_wifi.h"
#include "es3c40p_relay.h"
#include "mageai_app_import.h"
#include "mageai_pairing.h"
#include "note_buffer.h"
#if CONFIG_MAGEAI_OTA_UPDATES
#include "mageai_ota.h"
#endif
#include <sys/time.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/queue.h"
#include "mbedtls/base64.h"
#endif

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#else
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#endif

#define FRAME_PREFIX "@mageai "
#define INPUT_CAPACITY 2048
#define DRAFT_CAPACITY 1024
#define SESSION_ID_LENGTH 32
struct board_voice_stream;

static char input[INPUT_CAPACITY];
static char draft[DRAFT_CAPACITY];
static char session[SESSION_ID_LENGTH + 1];
static uint32_t next_request = 1;
static uint32_t waiting_for;

#if CONFIG_MAGEAI_DISPLAY_BOARD
typedef struct {
    int16_t *pcm;
    size_t bytes;
    esp_err_t error;
    bool diagnostic;
    bool streamed;
} recording_result_t;

typedef struct {
    char *line;
    int64_t at_us;
} screen_command_t;

static QueueHandle_t screen_commands;
static QueueHandle_t recording_results;
static bool screen_ready;
static bool microphone_ready;
static bool wifi_initialized;
static bool capture_active;
static bool studio_transcript_pending;
static bool studio_voice_only;
static bool discard_studio_transcript;
static bool note_active;
static char note_error[48];
static note_buffer_t note_buffer;
static unsigned next_note_job, next_note_draft;
#ifdef MAGEAI_USB_NOTE_QA
static int64_t local_note_until;
static bool local_note;
static void local_note_command(const char *line);
#endif
static void control_note(unsigned id, bool discard);
static struct {
    unsigned in_flight;
    unsigned failures;
    int64_t retry_us;
    int64_t drain_until_us;
    bool buffering;
    bool aborting;
    bool resume_on_connect;
    char pause_reason[48];
    unsigned bytes;
    note_progress_t progress, reported;
} note_upload;
static int64_t studio_record_released;
static cJSON *studio_metrics;
static int64_t studio_metrics_received;
static int64_t studio_metrics_release;
static bool waiting_transcript;
static uint8_t *audio_pcm;
static size_t audio_size;
static size_t audio_offset;
static unsigned char audio_base64[1025];
static TickType_t waiting_since;
static TickType_t waiting_limit;
static bool waiting_mutation;
static bool waiting_wifi;
static bool waiting_wifi_send;
static bool waiting_usb_send;
static bool waiting_usb_receipt;
static bool waiting_stop;
static bool waiting_choice;
static bool waiting_wifi_poll;
static const char *deferred_wifi_command;
static unsigned deferred_confirm_ticket;
static int64_t deferred_confirm_us;
static unsigned deferred_stop_ticket;
static int64_t deferred_stop_us;
static char deferred_wifi_session[SESSION_ID_LENGTH + 6];
#define CHOICE_COMMAND_CAPACITY (BOARD_ANSWER_MAX_BYTES + 34)
static char deferred_wifi_choice[CHOICE_COMMAND_CAPACITY];
static int64_t deferred_choice_us;
static bool answer_recording;
static bool last_wifi_online;
#if CONFIG_MAGEAI_YIXING_Y2
static bool usb_ready;
#endif
static bool showing_history;
static bool waiting_view;
static bool waiting_list;
static char waiting_session[SESSION_ID_LENGTH + 1];
static char receipt_session[SESSION_ID_LENGTH + 1];
static char receipt_request[REQUEST_ID_CAPACITY];
static uint32_t receipt_seq;
static bool workstation_cleared;
static TickType_t last_receipt_check;
static unsigned receipt_checks;
static bool monitor_history;
static TickType_t monitor_started;
static TickType_t last_poll;
static char pairing_id[25];
static char pairing_code[7];
static TickType_t pairing_started;
static unsigned pairing_attempts;
static bool online_pairing;

static void clear_workstation(void);
static bool pairing_active(void);
static void send_unconfirmed(uint32_t seq, const char *request_id);
static void monitor_session(const char *origin);
static void resolve_delivery(send_outcome_t outcome);

static void release_audio(void)
{
    free(audio_pcm);
    audio_pcm = NULL;
    audio_size = 0;
    audio_offset = 0;
}

static void clear_receipt(void)
{
    receipt_seq = 0;
    receipt_session[0] = receipt_request[0] = '\0';
    receipt_checks = 0;
}

static bool post_screen_command(const char *command)
{
    if (strlen(command) >= CHOICE_COMMAND_CAPACITY) return false;
    screen_command_t input = {.at_us = esp_timer_get_time(), .line = strdup(command)};
    if (!input.line) return false;
    if (xQueueSend(screen_commands, &input, 0) == pdTRUE) return true;
    free(input.line);
    return false;
}

static void post_recording(int16_t *pcm, size_t bytes, esp_err_t error, bool diagnostic, bool streamed)
{
    recording_result_t result = {
        .pcm = pcm, .bytes = bytes, .error = error, .diagnostic = diagnostic, .streamed = streamed,
    };
    if (xQueueSend(recording_results, &result, 0) != pdTRUE) {
        free(pcm);
    }
}

static bool submit_note_segment(board_voice_stream_t *stream)
{
    return note_enqueue(&note_buffer, stream);
}
#endif

static void write_frame(cJSON *frame)
{
#if CONFIG_MAGEAI_DISPLAY_BOARD && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    if (!usb_serial_jtag_is_connected()) {
        cJSON_Delete(frame);
        return;
    }
#endif
    char *line = cJSON_PrintUnformatted(frame);
    if (line) {
        printf(FRAME_PREFIX "%s\n", line);
        fflush(stdout);
        cJSON_free(line);
    }
    cJSON_Delete(frame);
}

static void status(const char *name, const char *detail)
{
    cJSON *frame = cJSON_CreateObject();
    cJSON_AddStringToObject(frame, "type", "status");
    cJSON_AddStringToObject(frame, "status", name);
    if (detail) {
        cJSON_AddStringToObject(frame, "detail", detail);
    }
    write_frame(frame);
#if CONFIG_MAGEAI_DISPLAY_BOARD
    board_screen_status(name, detail);
#endif
}

#if CONFIG_MAGEAI_YIXING_Y2
static uint32_t boot_id;
static y2_activity_t foreground;
static bool idle_pm_enabled;
static atomic_bool power_key_wakeup, power_latched;
static atomic_uint power_key_ms, power_key_at_ms;

#if CONFIG_PM_ENABLE && CONFIG_FREERTOS_USE_TICKLESS_IDLE && CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION
// On S3 the GPIO reset workaround selects PM_SLP_DISABLE_GPIO. Keep the
// latch, key pull-up, inactive display controls and the touch/P4 bus stable
// across automatic light sleep. Do not change the policy for unrelated pins.
static bool y2_prepare_sleep_pins(void)
{
    static const gpio_num_t pins[] = {
        GPIO_NUM_18, GPIO_NUM_21, BOARD_Y2_BACKLIGHT_PIN, BOARD_Y2_SHARED_RESET_PIN,
        BOARD_Y2_LCD_CS_PIN, BOARD_Y2_SDA_PIN, BOARD_Y2_SCL_PIN,
    };
    for (unsigned i = 0; i < sizeof(pins) / sizeof(*pins); ++i) {
        if (gpio_sleep_sel_dis(pins[i]) != ESP_OK) return false;
    }
    return true;
}

static void y2_start_power_management(void)
{
    y2_activity_init(&foreground, "y2-main");
    y2_activity_set(&foreground, true);
    if (!foreground.held || !y2_prepare_sleep_pins()) {
        ESP_LOGW("y2-power", "Keeping automatic sleep off: board pins or CPU lock unavailable");
        return;
    }
    const esp_pm_config_t config = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, .min_freq_mhz = 40, .light_sleep_enable = true,
    };
    idle_pm_enabled = esp_pm_configure(&config) == ESP_OK;
    if (!idle_pm_enabled) ESP_LOGW("y2-power", "Automatic idle sleep unavailable");
}
#else
// UART-only development builds have no USB connection sleep guard.
static void y2_start_power_management(void) {}
#endif

static void battery_fields(cJSON *frame, board_y2_battery_t battery)
{
    cJSON_AddNumberToObject(frame, "bootId", boot_id);
    cJSON_AddNumberToObject(frame, "resetReason", esp_reset_reason());
    cJSON_AddNumberToObject(frame, "batterySampleMs", battery.time_us / 1000);
    cJSON_AddBoolToObject(frame, "batteryLow", battery.low);
    cJSON_AddBoolToObject(frame, "batteryLowPower", battery.low_power);
    cJSON_AddBoolToObject(frame, "batteryCritical", battery.critical);
    cJSON_AddBoolToObject(frame, "usbHost", battery.usb_host);
    cJSON_AddBoolToObject(frame, "batteryCalibrated", battery.calibrated);
    cJSON_AddNumberToObject(frame, "p4Input", battery.signal.inputs < 0 ? -1 : (battery.signal.inputs >> 4) & 1);
    cJSON_AddNumberToObject(frame, "p4Polarity", battery.signal.polarity < 0 ? -1 : (battery.signal.polarity >> 4) & 1);
    cJSON_AddNumberToObject(frame, "p4Direction", battery.signal.direction < 0 ? -1 : (battery.signal.direction >> 4) & 1);
    cJSON_AddNumberToObject(frame, "p4Consecutive", battery.signal.consecutive);
    cJSON_AddNumberToObject(frame, "p4Errors", battery.signal.errors);
    if (battery.signal.confirmed_us >= 0)
        cJSON_AddNumberToObject(frame, "p4ConfirmedMs", battery.signal.confirmed_us / 1000);
    const int battery_percent = battery.estimate.percent;
    if (battery_percent >= 0) cJSON_AddNumberToObject(frame, "batteryPercent", battery_percent);
    if (battery.millivolts >= 0) cJSON_AddNumberToObject(frame, "batteryMillivolts", battery.millivolts);
    if (battery.estimate.held) cJSON_AddBoolToObject(frame, "batteryPercentHeld", true);
    if (battery.power != Y2_POWER_UNKNOWN && battery.power != Y2_POWER_UNCONFIRMED)
        cJSON_AddBoolToObject(frame, "charging", battery.power == Y2_CHARGING);
    cJSON_AddStringToObject(frame, "batteryPowerState", battery.power == Y2_CHARGING ? "charging" :
        battery.power == Y2_USB_IDLE ? "usb-idle" : battery.power == Y2_ON_BATTERY ? "battery" : "unknown");
    cJSON_AddStringToObject(frame, "batteryEstimateState", battery.estimate.held ? "held" :
        battery_percent < 0 ? "unavailable" : "valid");
    if (battery.estimate.reason) cJSON_AddStringToObject(frame, "batteryHoldReason", battery.estimate.reason);
    if (battery.raw >= 0) cJSON_AddNumberToObject(frame, "batteryAdcRaw", battery.raw);
    if (battery.filtered >= 0) cJSON_AddNumberToObject(frame, "batteryAdcFiltered", battery.filtered);
    if (battery.estimate.history_percent >= 0) {
        cJSON_AddNumberToObject(frame, "batteryHistoryPercent", battery.estimate.history_percent);
        cJSON_AddNumberToObject(frame, "batteryHistoryAgeSeconds", battery.estimate.history_age_s);
    }
}

// Drain incrementally to keep the command loop responsive even on slow serial links.
static unsigned trace_next, trace_end;
static void poll_battery_trace(void)
{
    if (!trace_next) return;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    if (!usb_serial_jtag_is_connected()) {
        trace_next = 0;
        return;
    }
#endif
    board_y2_battery_t sample;
    if (board_y2_battery_read(trace_next, &sample)) {
        cJSON *frame = cJSON_CreateObject();
        cJSON_AddStringToObject(frame, "type", "battery-sample");
        cJSON_AddNumberToObject(frame, "sequence", trace_next);
        battery_fields(frame, sample);
        write_frame(frame);
    }
    if (++trace_next > trace_end) trace_next = 0;
}
#endif

static void info(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    cJSON *frame = cJSON_CreateObject();
    cJSON_AddStringToObject(frame, "type", "info");
    cJSON_AddStringToObject(frame, "firmware", "mageai-devboard");
    cJSON_AddNumberToObject(frame, "protocol", 1);
    cJSON_AddStringToObject(frame, "target", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(frame, "idf", esp_get_idf_version());
    cJSON_AddNumberToObject(frame, "cores", chip.cores);
    cJSON_AddNumberToObject(frame, "revision", chip.revision);
#if CONFIG_MAGEAI_DISPLAY_BOARD
    cJSON_AddStringToObject(frame, "board", BOARD_NAME);
    cJSON_AddStringToObject(frame, "version", esp_app_get_description()->version);
#if CONFIG_MAGEAI_OTA_UPDATES
    cJSON_AddBoolToObject(frame, "ota", true);
    const mageai_ota_status_t ota = mageai_ota_status();
    cJSON_AddNumberToObject(frame, "otaState", ota.state);
    cJSON_AddNumberToObject(frame, "otaPercent", ota.percent);
#endif
#if CONFIG_MAGEAI_YIXING_Y2
    const board_y2_battery_t battery = board_y2_battery_snapshot();
    battery_fields(frame, battery);
    board_y2_touch_stats(frame);
    cJSON_AddBoolToObject(frame, "idlePowerManagement", idle_pm_enabled);
    cJSON_AddBoolToObject(frame, "foregroundLock", foreground.held);
    cJSON_AddBoolToObject(frame, "powerKeyWake", atomic_load(&power_key_wakeup));
    cJSON_AddBoolToObject(frame, "powerLatchRequested", atomic_load(&power_latched));
    cJSON_AddNumberToObject(frame, "lastKeyPressMs", atomic_load(&power_key_ms));
    cJSON_AddNumberToObject(frame, "lastKeyAtMs", atomic_load(&power_key_at_ms));
#else
    const int battery_percent = board_battery_percent();
    const int battery_mv = board_battery_millivolts();
    if (battery_percent >= 0) cJSON_AddNumberToObject(frame, "batteryPercent", battery_percent);
    if (battery_mv >= 0) cJSON_AddNumberToObject(frame, "batteryMillivolts", battery_mv);
#endif
    cJSON_AddBoolToObject(frame, "screenTouch", screen_ready);
    if (screen_ready) {
        bool awake = false;
        uint16_t seconds = 0;
        board_screen_idle_status(&awake, &seconds);
        cJSON_AddBoolToObject(frame, "screenAwake", awake);
        cJSON_AddNumberToObject(frame, "screenIdleSeconds", seconds);
    }
    cJSON_AddBoolToObject(frame, "microphone", microphone_ready);
    cJSON_AddBoolToObject(frame, "wifiConfigured", board_wifi_configured());
    cJSON_AddBoolToObject(frame, "wifiOnline", board_wifi_online());
    cJSON_AddBoolToObject(frame, "relayConfigured", board_relay_configured());
    cJSON_AddBoolToObject(frame, "relayConnected", board_relay_connected());
    cJSON_AddBoolToObject(frame, "studioVoiceConfigured", board_studio_voice_configured());
    char ip[16];
    if (board_wifi_ip(ip, sizeof(ip))) cJSON_AddStringToObject(frame, "wifiIp", ip);
    cJSON_AddNumberToObject(frame, "knownNetworks", board_wifi_known_count());
    cJSON_AddNumberToObject(frame, "internalFree", heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(frame, "dmaLargest", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    cJSON_AddNumberToObject(frame, "notePending", note_count(&note_buffer));
    cJSON_AddBoolToObject(frame, "notePaused", note_upload.progress.paused);
    cJSON_AddBoolToObject(frame, "unsaved", capture_active || note_active || studio_transcript_pending ||
        draft[0] || receipt_seq || (screen_ready && board_screen_has_unsaved_text()));
#endif
    write_frame(frame);
}

static bool session_id_valid(const char *id)
{
    return strlen(id) == SESSION_ID_LENGTH &&
           strspn(id, "0123456789abcdef") == SESSION_ID_LENGTH;
}

static bool request_audio(const char *action, const char *text, uint8_t *pcm, size_t bytes,
    bool quiet, struct board_voice_stream *stream)
{
#if CONFIG_MAGEAI_DISPLAY_BOARD
    if (pairing_active() && (!strcmp(action, "send") || !strcmp(action, "choice") || !strcmp(action, "cancel"))) {
        if (!quiet) status("pair-busy", NULL);
        return false;
    }
    if (board_wifi_setup_active()) {
        if (!quiet) status("busy", "请先退出配网。");
        return false;
    }
    if (capture_active && !stream) {
        status("busy", "请先松开录音按钮。");
        return false;
    }
#endif
    if (waiting_for) {
        status("busy", "请等待工作站响应。");
        return false;
    }
    if (!session[0] && strcmp(action, "list") != 0 && strcmp(action, "transcribe") != 0) {
        status("select-session", NULL);
        return false;
    }
    uint32_t id = next_request++;
    if (next_request == 0) {
        next_request = 1;
    }
#if CONFIG_MAGEAI_DISPLAY_BOARD
    waiting_wifi = board_wifi_configured();
    // A revoked Wi-Fi binding must never fall back to the USB bridge.
    if (board_wifi_unpaired()) return false;
    waiting_wifi_send = waiting_wifi && !strcmp(action, "send");
    waiting_usb_send = !waiting_wifi && !strcmp(action, "send");
    waiting_usb_receipt = !waiting_wifi && !strcmp(action, "receipt") && receipt_seq && receipt_request[0] &&
        !strcmp(session, receipt_session) && (!text || !strcmp(text, receipt_request));
    if (waiting_usb_receipt) text = receipt_request;
    if (waiting_wifi && !board_wifi_submit(id, action, session, text, pcm, bytes, stream)) {
        if (!quiet) {
            status("wifi-unavailable", board_wifi_online() ? "Wi-Fi request busy" : "Wi-Fi offline");
        }
        return false;
    }
    waiting_wifi_poll = waiting_wifi && quiet;
    waiting_list = !strcmp(action, "list");
    waiting_view = waiting_list || !strcmp(action, "history") || !strcmp(action, "read-more") ||
        !strcmp(action, "browse-history") || !strcmp(action, "ping") || !strcmp(action, "receipt");
    strlcpy(waiting_session, session, sizeof(waiting_session));
    waiting_transcript = strcmp(action, "transcribe") == 0;
    waiting_stop = strcmp(action, "cancel") == 0;
    waiting_choice = strcmp(action, "choice") == 0;
    waiting_mutation = strcmp(action, "send") == 0 || strcmp(action, "cancel") == 0 ||
        strcmp(action, "choice") == 0;
    waiting_since = xTaskGetTickCount();
    waiting_limit = pdMS_TO_TICKS(waiting_wifi ?
        (board_relay_configured() ? (waiting_transcript ? 130000 : 80000) : 60000) :
        strcmp(action, "list") == 0 ? 6000 : 40000);
    if (!stream) board_screen_request(action, waiting_wifi, quiet, session);
    if (waiting_wifi) {
        waiting_for = id;
        return true;
    }
    audio_pcm = pcm;
    audio_size = bytes;
#else
    (void)pcm;
    (void)bytes;
    (void)quiet;
    (void)stream;
#endif
    cJSON *frame = cJSON_CreateObject();
    cJSON_AddStringToObject(frame, "type", "request");
    cJSON_AddNumberToObject(frame, "seq", id);
#if CONFIG_MAGEAI_DISPLAY_BOARD
    // Legacy bridges infer the target from the newest history. Use a separate
    // action so an older bridge cannot silently cancel a replacement turn.
    if (waiting_stop) action = "cancel-turn";
#endif
    cJSON_AddStringToObject(frame, "action", action);
    if (session[0]) {
        cJSON_AddStringToObject(frame, "session", session);
    }
    if (text) {
        cJSON_AddStringToObject(frame, "text", text);
    }
    waiting_for = id;
    write_frame(frame);
    return true;
}

static bool request(const char *action, const char *text)
{
    return request_audio(action, text, NULL, 0, false, NULL);
}

#if CONFIG_MAGEAI_DISPLAY_BOARD
// Only the Agent Link button asks for feedback. A list already in flight can
// serve the tap, but a history, receipt or mutation must never complete it.
static const char *refresh_agent_list(void)
{
#if CONFIG_MAGEAI_OTA_UPDATES
    if (mageai_ota_installing()) return "正在安装更新";
#endif
    if (board_wifi_unpaired()) return "请先绑定工作站";
    if (board_wifi_setup_active()) return "请先退出配网。";
    if (board_wifi_configured()) {
        if (!board_wifi_online()) return "请先连接 Wi-Fi";
    }
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    else if (!usb_serial_jtag_is_connected()) {
        // Without a Wi-Fi binding the legacy USB bridge is the only transport.
        return board_wifi_online() ? "请先绑定工作站" : "请先连接 Wi-Fi";
    }
#endif
    if (showing_history || capture_active || studio_transcript_pending ||
        deferred_wifi_command || deferred_wifi_choice[0]) return "请等当前操作结束。";
    if (waiting_for) return waiting_list ? NULL : "请等待工作站响应。";
    if (!request_audio("list", NULL, NULL, 0, true, NULL)) {
        if (board_wifi_unpaired()) return "请先绑定工作站";
        return board_wifi_online() ? "暂时无法加载，请重试。" : "请先连接 Wi-Fi";
    }
    last_poll = xTaskGetTickCount();
    return NULL;
}

static void navigate(const char *id)
{
    if (board_wifi_unpaired()) return;
    if (capture_active || studio_transcript_pending ||
        deferred_wifi_command || deferred_wifi_choice[0] || (waiting_for && !waiting_view)) {
        status("busy", "请等当前操作结束。");
        return;
    }
    const bool history = id && id[0];
    if (history && session[0] && strcmp(session, id) && draft[0]) {
        status("busy", "请先回到原会话处理草稿。");
        return;
    }
    if (history && strcmp(session, id)) {
        strlcpy(session, id, sizeof(session));
        monitor_history = false;
    }
    if (!history && !draft[0]) session[0] = '\0';
    showing_history = history;
    if (history && !strcmp(session, receipt_session)) receipt_checks = 0;
    board_screen_navigate(history ? session : NULL);
    if (history) board_studio_warm_voice();
    const char *action = history ? "history" : "list";
    if (waiting_for) {
        strlcpy(deferred_wifi_session, action, sizeof(deferred_wifi_session));
    } else {
        last_poll = xTaskGetTickCount();
        if (!request_audio(action, NULL, NULL, 0, true, NULL)) {
#if CONFIG_MAGEAI_YIXING_Y2
            board_screen_schedule_page_sync();
#endif
        }
    }
}

static void screen_stop(unsigned ticket, int64_t tapped_us)
{
    if ((waiting_for && waiting_stop) || (deferred_wifi_command && !strcmp(deferred_wifi_command, "cancel"))) return;
    char turn[SESSION_TURN_CAPACITY];
    unsigned current = board_screen_stop_target(session, turn, sizeof(turn));
    if (showing_history && current && (!ticket || (ticket == current &&
        board_screen_is_awake() && board_screen_agent_visible())) &&
        !capture_active && !studio_transcript_pending && !deferred_wifi_command &&
        !deferred_wifi_session[0] && !deferred_wifi_choice[0] && esp_timer_get_time() - tapped_us < 10000000) {
        if (waiting_for && waiting_wifi_poll) {
            deferred_wifi_command = "cancel";
            deferred_stop_ticket = current;
            deferred_stop_us = tapped_us;
            status("stop-pending", NULL);
            return;
        }
        if (!waiting_for && request("cancel", turn)) return;
    }
    status("stop-skipped", NULL);
    monitor_session(session);
}

// The touch path uses a local ticket. Legacy serial replies can only supply
// a full question ID. Never carry a decision over a long poll.
static void screen_choice(const char *answer, int64_t tapped_us)
{
    if (waiting_choice || deferred_wifi_choice[0]) return;
    if (showing_history && board_screen_is_awake() && board_screen_agent_visible() &&
        board_wifi_configured() && board_wifi_online() && !capture_active && !studio_transcript_pending &&
        !deferred_wifi_command && !deferred_wifi_session[0] &&
        esp_timer_get_time() - tapped_us < 10000000) {
        if (waiting_for && waiting_wifi_poll) {
            strcpy(deferred_wifi_choice, answer);
            deferred_choice_us = tapped_us;
            status("choice-pending", NULL);
            return;
        }
        if (!waiting_for && request("choice", answer)) return;
    }
    status("choice-rejected", NULL);
    monitor_session(session);
}

static void end_pairing(void)
{
    if (!pairing_id[0] && !online_pairing) return;
    if (online_pairing) mageai_pairing_cancel();
    online_pairing = false;
    pairing_id[0] = '\0';
    memset(pairing_code, 0, sizeof(pairing_code));
    board_screen_pairing(NULL);
}

static bool pairing_active(void)
{
    return online_pairing || pairing_id[0];
}

static void retry_session(const char *id)
{
    if (!showing_history || strcmp(session, id)) return;
    if (board_screen_is_awake() && board_screen_agent_visible() &&
        !waiting_for && !capture_active && !studio_transcript_pending && !pairing_active() &&
        !deferred_wifi_session[0] && !deferred_wifi_command && !deferred_wifi_choice[0] &&
        request_audio("history", NULL, NULL, 0, true, NULL)) {
        last_poll = xTaskGetTickCount();
    } else {
        board_screen_status("session-retry-skipped", id);
    }
}

static bool wifi_setup_busy(void)
{
    // A paused note needs Wi-Fi setup to recover. Restart and OTA guards stay stricter.
    return capture_active || (note_active && !note_upload.progress.paused) ||
        studio_transcript_pending || pairing_active();
}

// Check before issuing a pairing code and again before writing a returned profile.
// Pairing may overlap a background read, never a queued decision or a pending send.
static bool restart_blocked(const char *failure)
{
    if (capture_active || note_active || studio_transcript_pending || deferred_wifi_command ||
        deferred_wifi_choice[0] || (waiting_for && (!waiting_wifi_poll || waiting_mutation || waiting_transcript))) {
        status(failure, NULL);
        return true;
    }
    if (draft[0] || receipt_seq || (screen_ready && board_screen_has_unsaved_text())) {
        status(failure, "unsaved-text");
        return true;
    }
    return false;
}

static void apply_configuration(cJSON *frame, esp_err_t (*store)(const cJSON *),
    const char *success, const char *failure)
{
    if (restart_blocked(failure)) {
        cJSON_Delete(frame);
        return;
    }
    // Changing the active transport also requires any background read to finish.
    const bool busy = pairing_active() || (waiting_for && store != board_studio_configure);
    const esp_err_t err = busy ? ESP_ERR_INVALID_STATE : store(frame);
    cJSON_Delete(frame);
    status(err == ESP_OK ? success : failure, esp_err_to_name(err));
    if (err == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(150));
        esp_restart();
    }
}

static void begin_online_pairing(void)
{
    if (!board_wifi_online() || board_wifi_setup_active()) {
        status("pair-needs-wifi", NULL);
        return;
    }
    if (restart_blocked("pair-busy")) return;
    if (pairing_active() || !mageai_pairing_start()) {
        status("pair-busy", NULL);
        return;
    }
    online_pairing = true;
    board_screen_pairing("");
}

static void poll_online_pairing(void)
{
    mageai_pairing_result_t result;
    if (!mageai_pairing_take(&result)) return;
    if (online_pairing) {
        if (result.event == MAGEAI_PAIRING_CODE) {
            board_screen_pairing(result.code);
        } else {
            end_pairing();
            if (result.event == MAGEAI_PAIRING_PROFILE) {
                if (restart_blocked("pair-busy")) {
                    cJSON_Delete(result.profile);
                    return;
                }
                const esp_err_t err = board_relay_store(result.profile);
                status(err == ESP_OK ? "pair-complete" : "pair-write-failed", NULL);
                if (err == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(150));
                    esp_restart();
                }
            } else {
                status(result.event == MAGEAI_PAIRING_EXPIRED ? "pair-expired" : "pair-service-unavailable", NULL);
            }
        }
    }
    cJSON_Delete(result.profile);
}

static void begin_pairing(void)
{
    if (!board_wifi_has_network()) {
        status("pair-needs-wifi", NULL);
        return;
    }
    if (restart_blocked("pair-busy")) return;
    if (online_pairing || board_wifi_setup_active()) {
        status("pair-busy", NULL);
        return;
    }
    if (!pairing_id[0]) {
        uint8_t random[12];
        esp_fill_random(random, sizeof(random));
        for (size_t i = 0; i < sizeof(random); ++i) {
            snprintf(pairing_id + i * 2, 3, "%02x", (unsigned)random[i]);
        }
        snprintf(pairing_code, sizeof(pairing_code), "%06lu", (unsigned long)(esp_random() % 1000000));
        pairing_started = xTaskGetTickCount();
        pairing_attempts = 0;
        board_screen_pairing(pairing_code);
    }
    cJSON *reply = cJSON_CreateObject();
    if (!reply) return;
    cJSON_AddStringToObject(reply, "type", "pair-challenge");
    cJSON_AddStringToObject(reply, "id", pairing_id);
    cJSON_AddStringToObject(reply, "board", BOARD_NAME);
    write_frame(reply);
}

static void commit_pairing(const cJSON *frame)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(frame, "id");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(frame, "code");
    if (!pairing_id[0] || xTaskGetTickCount() - pairing_started >= pdMS_TO_TICKS(120000) ||
        !cJSON_IsString(id) || strcmp(id->valuestring, pairing_id)) {
        status("pair-expired", NULL);
        return;
    }
    if (!cJSON_IsString(code) || strcmp(code->valuestring, pairing_code)) {
        if (++pairing_attempts >= 3) end_pairing();
        status(pairing_id[0] ? "pair-code-mismatch" : "pair-expired", NULL);
        return;
    }
    if (restart_blocked("pair-busy")) {
        end_pairing();
        return;
    }
    esp_err_t err = board_wifi_bind(frame);
    if (err != ESP_OK) {
        status("pair-write-failed", NULL);
        return;
    }
    end_pairing();
    status("pair-complete", NULL);
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
}

#define SCREEN_CHUNK_BYTES 576
#define SCREEN_BATCH_CHUNKS 20

static uint8_t *screen_pixels;
static size_t screen_bytes;
static size_t screen_raw_bytes;
static unsigned screen_id;

static void release_screen_snapshot(void)
{
    free(screen_pixels);
    screen_pixels = NULL;
    screen_bytes = 0;
    screen_raw_bytes = 0;
    screen_id = 0;
}

static size_t repeated_pixels(const uint8_t *pixels, size_t index, size_t count)
{
    size_t run = 1;
    while (run < 128 && index + run < count &&
           pixels[index * 2] == pixels[(index + run) * 2] &&
           pixels[index * 2 + 1] == pixels[(index + run) * 2 + 1]) ++run;
    return run;
}

static uint8_t *pack_screen(const uint8_t *pixels, size_t bytes, size_t *packed)
{
    uint8_t *output = heap_caps_malloc(bytes + bytes / 256 + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!output) return NULL;
    const size_t count = bytes / 2;
    size_t index = 0, used = 0;
    while (index < count) {
        const size_t run = repeated_pixels(pixels, index, count);
        if (run >= 2) {
            output[used++] = 0x80 | (uint8_t)(run - 1);
            output[used++] = pixels[index * 2];
            output[used++] = pixels[index * 2 + 1];
            index += run;
        } else {
            const size_t start = index++;
            while (index - start < 128 && index < count &&
                   repeated_pixels(pixels, index, count) == 1) ++index;
            const size_t literal = index - start;
            output[used++] = (uint8_t)(literal - 1);
            memcpy(output + used, pixels + start * 2, literal * 2);
            used += literal * 2;
        }
    }
    *packed = used;
    return output;
}

static void prepare_screen_snapshot(unsigned id)
{
    if (capture_active) {
        status("snapshot-busy", NULL);
        return;
    }
    if (!screen_pixels || id != screen_id) {
        release_screen_snapshot();
        uint8_t *pixels = board_screen_snapshot(&screen_raw_bytes);
        if (!pixels) {
            status("snapshot-failed", NULL);
            return;
        }
        screen_pixels = pack_screen(pixels, screen_raw_bytes, &screen_bytes);
        free(pixels);
        if (!screen_pixels) {
            status("snapshot-failed", NULL);
            return;
        }
        screen_id = id;
    }
    cJSON *frame = cJSON_CreateObject();
    if (!frame) return;
    cJSON_AddStringToObject(frame, "type", "screen-snapshot");
    cJSON_AddNumberToObject(frame, "snapshot", screen_id);
    cJSON_AddNumberToObject(frame, "width", BOARD_SCREEN_WIDTH);
    cJSON_AddNumberToObject(frame, "height", BOARD_SCREEN_HEIGHT);
    cJSON_AddNumberToObject(frame, "bytes", screen_raw_bytes);
    cJSON_AddNumberToObject(frame, "packed", screen_bytes);
    cJSON_AddNumberToObject(frame, "chunk", SCREEN_CHUNK_BYTES);
    write_frame(frame);
}

static void send_screen_chunks(unsigned id, unsigned start)
{
    if (!screen_pixels || id != screen_id || start >= screen_bytes || start % SCREEN_CHUNK_BYTES) return;
    const size_t limit = (size_t)start + SCREEN_CHUNK_BYTES * SCREEN_BATCH_CHUNKS;
    for (size_t offset = start; offset < screen_bytes && offset < limit; offset += SCREEN_CHUNK_BYTES) {
        const size_t remaining = screen_bytes - offset;
        size_t encoded = 0;
        if (mbedtls_base64_encode(audio_base64, sizeof(audio_base64), &encoded,
                screen_pixels + offset, remaining < SCREEN_CHUNK_BYTES ? remaining : SCREEN_CHUNK_BYTES) != 0) break;
        audio_base64[encoded] = '\0';
        cJSON *frame = cJSON_CreateObject();
        if (!frame) break;
        cJSON_AddStringToObject(frame, "type", "screen-pixels");
        cJSON_AddNumberToObject(frame, "snapshot", screen_id);
        cJSON_AddNumberToObject(frame, "offset", offset);
        cJSON_AddStringToObject(frame, "data", (const char *)audio_base64);
        write_frame(frame);
        vTaskDelay(1);
    }
    cJSON *done = cJSON_CreateObject();
    if (!done) return;
    cJSON_AddStringToObject(done, "type", "screen-batch");
    cJSON_AddNumberToObject(done, "snapshot", screen_id);
    cJSON_AddNumberToObject(done, "start", start);
    write_frame(done);
}
#endif

#if CONFIG_MAGEAI_DISPLAY_BOARD
// A closed USB console can miss the end of a recording. Retain only numeric
// diagnostics, never a transcript, token, server response or audio buffer.
#define NOTE_TRACE_SIZE 16
typedef struct {
    unsigned draft, segment, job, samples, encoded, decoded, bytes;
    int status;
    unsigned attempts;
    bool steady_noise;
} note_trace_t;
static note_trace_t note_trace[NOTE_TRACE_SIZE];
static unsigned trace_written, trace_left;

static void poll_note_trace(void)
{
    if (!trace_left) return;
    const note_trace_t *entry = &note_trace[(trace_written - trace_left) % NOTE_TRACE_SIZE];
    cJSON *frame = cJSON_CreateObject();
    if (!frame) return;
    cJSON_AddStringToObject(frame, "type", "note-sample");
    cJSON_AddNumberToObject(frame, "draft", entry->draft);
    cJSON_AddNumberToObject(frame, "segment", entry->segment);
    cJSON_AddNumberToObject(frame, "job", entry->job);
    cJSON_AddNumberToObject(frame, "samples", entry->samples);
    cJSON_AddNumberToObject(frame, "encodedSamples", entry->encoded);
    cJSON_AddNumberToObject(frame, "decodedSamples", entry->decoded);
    cJSON_AddNumberToObject(frame, "segmentBytes", entry->bytes);
    cJSON_AddNumberToObject(frame, "httpStatus", entry->status);
    cJSON_AddNumberToObject(frame, "attempts", entry->attempts);
    cJSON_AddBoolToObject(frame, "steadyNoise", entry->steady_noise);
    cJSON_AddNumberToObject(frame, "remaining", --trace_left);
    write_frame(frame);
}
#endif

static void command(const char *line)
{
#if CONFIG_MAGEAI_DISPLAY_BOARD
#if CONFIG_MAGEAI_OTA_UPDATES
    if (mageai_ota_installing() && strcmp(line, "info") && strcmp(line, "ping")) {
        status("busy", "正在安装更新");
        return;
    }
#endif
    if (!strcmp(line, "note-log")) {
        if (note_active) status("busy", NULL);
        else if (!trace_written) status("note-log-empty", NULL);
        else trace_left = trace_written < NOTE_TRACE_SIZE ? trace_written : NOTE_TRACE_SIZE;
        return;
    }
    // The original draft stays visible but locked until a definitive answer or explicit discard.
    if (receipt_seq && (!strcmp(line, "confirm") || !strncmp(line, "draft ", 6) ||
                        !strcmp(line, "record-start") || !strcmp(line, "redo"))) {
        receipt_checks = 0;
        status("busy", "回执待查");
        return;
    }
    if (board_wifi_unpaired() && (!strcmp(line, "record-start") || !strcmp(line, "record-start-answer"))) {
        return;
    }
    if (!strcmp(line, "local-draft")) {
        if (!showing_history && session[0] && draft[0]) navigate(session);
        return;
    }
    if (!strncmp(line, "ui-", 3) && board_screen_command(line)) return;
    const char *import_status = board_app_import_serial(line);
    if (import_status) {
        status(import_status, NULL);
        return;
    }
    if (!strncmp(line, "studio-catalog ", 15)) {
        unsigned before = 0;
        if (sscanf(line + 15, "%u", &before) != 1 || !board_studio_catalog(before, 0)) status("studio-unavailable", NULL);
        return;
    }
    if (!strncmp(line, "studio-app ", 11)) {
        if (!board_studio_app(line + 11, 0)) status("studio-unavailable", NULL);
        return;
    }
    if (!strcmp(line, "pair-begin")) {
        begin_pairing();
        return;
    }
    if (!strcmp(line, "pair-online")) {
        begin_online_pairing();
        return;
    }
    if (!strcmp(line, "pair-cancel")) {
        end_pairing();
        status("pair-cancelled", NULL);
        return;
    }
#endif
#if CONFIG_MAGEAI_YIXING_Y2
    if (!strcmp(line, "battery-log")) {
        trace_end = board_y2_battery_sequence();
        if (trace_end) trace_next = trace_end > Y2_BATTERY_TRACE_SIZE ? trace_end - Y2_BATTERY_TRACE_SIZE + 1 : 1;
        else status("battery-log-empty", NULL);
        return;
    }
#endif
    if (strcmp(line, "info") == 0) {
        info();
    } else if (strcmp(line, "ping") == 0) {
        status("pong", NULL);
    } else if (strcmp(line, "list") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        navigate(NULL);
#else
        request("list", NULL);
#endif
    } else if (strcmp(line, "refresh") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        receipt_checks = 0;
        request(showing_history ? "history" : "list", NULL);
#else
        request("history", NULL);
#endif
    } else if (strncmp(line, "open ", 5) == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        if (session_id_valid(line + 5)) navigate(line + 5);
        else status("invalid-session", NULL);
#else
        if (waiting_for) {
            status("busy", NULL);
        } else if (session_id_valid(line + 5)) {
            if (session[0] && strcmp(session, line + 5) != 0) {
                memset(draft, 0, sizeof(draft));
            }
            strcpy(session, line + 5);
            request("history", NULL);
        } else {
            status("invalid-session", NULL);
        }
#endif
    } else if (strcmp(line, "history") == 0) {
        request("history", NULL);
#if CONFIG_MAGEAI_DISPLAY_BOARD
    } else if (!strncmp(line, "choice ", 7) && strlen(line) < CHOICE_COMMAND_CAPACITY &&
               strspn(line + 7, "0123456789abcdef") == 24 && line[31] == ':' && line[32]) {
        screen_choice(line + 7, esp_timer_get_time());
#endif
    } else if (strncmp(line, "draft ", 6) == 0) {
        if (waiting_for) {
            status("busy", NULL);
        } else if (!session[0]) {
            status("select-session", NULL);
        } else if (!line[6] || strlen(line + 6) >= sizeof(draft)) {
            status("invalid-draft", NULL);
        } else {
            strcpy(draft, line + 6);
            status("draft-ready", draft);
        }
    } else if (strcmp(line, "confirm") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        if (capture_active || studio_transcript_pending) {
            status("busy", NULL);
            return;
        }
        if (!showing_history) {
            status("select-session", NULL);
            return;
        }
        if (draft[0] && waiting_for && waiting_wifi_poll) {
            if (!deferred_wifi_command && !capture_active && !studio_transcript_pending) {
                deferred_wifi_command = "confirm";
                deferred_confirm_ticket = 0; // Plain serial confirmation has no touch ticket.
                deferred_confirm_us = esp_timer_get_time();
                status("send-pending", NULL);
            }
            return;
        }
#endif
        if (!draft[0]) {
            status("no-draft", NULL);
        } else if (request("send", draft)) {
#if !CONFIG_MAGEAI_DISPLAY_BOARD
            memset(draft, 0, sizeof(draft));
#endif
        }
#if CONFIG_MAGEAI_DISPLAY_BOARD
#if CONFIG_MAGEAI_OTA_UPDATES
    } else if (!strcmp(line, "ota-check") || !strcmp(line, "ota-install")) {
        const bool install = !strcmp(line, "ota-install");
        if (note_active || wifi_setup_busy() || (install && !screen_ready) || board_wifi_setup_active() ||
            (waiting_for && (waiting_mutation || waiting_transcript)) ||
            deferred_wifi_command || deferred_wifi_choice[0]) {
            status("busy", NULL);
        } else if (!install || !restart_blocked("busy")) {
            mageai_ota_request(install);
        }
#endif
    } else if (!strcmp(line, "wifi-device-scan")) {
        if (waiting_for && waiting_wifi_poll && !wifi_setup_busy()) {
            if (!deferred_wifi_command && !deferred_wifi_choice[0]) {
                deferred_wifi_command = "wifi-device-scan";
                return;
            }
            status("wifi-device-scan-failed", NULL);
        } else if (waiting_for || wifi_setup_busy()) {
            status("wifi-device-scan-failed", NULL);
        } else {
            const esp_err_t err = board_wifi_device_scan();
            if (board_wifi_setup_active()) {
                last_wifi_online = false;
                board_screen_wifi_network(NULL);
                status("wifi-device-scanning", NULL);
            }
            if (err != ESP_OK) status("wifi-device-scan-failed", NULL);
        }
    } else if (!strcmp(line, "wifi-device-submit")) {
        char ssid[33];
        char password[64];
        bool use_saved = false;
        if (board_screen_wifi_credentials(ssid, password, &use_saved)) {
            const esp_err_t err = board_wifi_device_connect(ssid, use_saved ? NULL : password);
            memset(password, 0, sizeof(password));
            status(err == ESP_OK ? "wifi-device-connecting" : "wifi-device-failed",
                err == ESP_OK ? NULL : "连接失败，请检查密码");
        }
    } else if (!strcmp(line, "wifi-device-cancel")) {
        if (deferred_wifi_command && !strcmp(deferred_wifi_command, "wifi-device-scan")) deferred_wifi_command = NULL;
        board_wifi_setup_stop();
        status("wifi-device-closed", NULL);
    } else if (strcmp(line, "wifi-setup") == 0) {
        if (waiting_for && waiting_wifi_poll && !wifi_setup_busy()) {
            if (!deferred_wifi_command && !deferred_wifi_choice[0]) {
                deferred_wifi_command = "wifi-setup";
                status("wifi-setup-pending", NULL);
            }
        } else if (waiting_for || wifi_setup_busy()) {
            status("busy", "请等当前操作结束。");
        } else if (board_wifi_setup_active()) {
            esp_err_t err = board_wifi_setup_stop();
            status("wifi-setup-closed", err == ESP_OK ? "Wi-Fi setup closed" : esp_err_to_name(err));
        } else {
            wifi_setup_info_t setup;
            esp_err_t err = board_wifi_setup_start(&setup);
            if (err == ESP_OK) {
                // The temporary AP password is visible only on the device.
                last_wifi_online = false;
                board_screen_wifi_network(NULL);
                board_screen_wifi_setup(setup.ssid, setup.password);
            } else {
                status("wifi-error", esp_err_to_name(err));
            }
        }
    } else if (strcmp(line, "relay-clear") == 0) {
        if (restart_blocked("busy")) return;
        if (waiting_for || pairing_active()) {
            status("busy", NULL);
            return;
        }
        esp_err_t err = board_relay_clear();
        status(err == ESP_OK ? "relay-cleared" : "relay-config-error", esp_err_to_name(err));
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(150));
            esp_restart();
        }
    } else if (strcmp(line, "wifi-reset") == 0) {
        if (restart_blocked("busy")) return;
        if (waiting_for || pairing_active()) {
            status("busy", NULL);
            return;
        }
        esp_err_t err = board_wifi_clear();
        status(err == ESP_OK ? "wifi-cleared" : "wifi-error", esp_err_to_name(err));
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(150));
            esp_restart();
        }
    } else if (strcmp(line, "screen-settings") == 0) {
        board_screen_settings(true);
    } else if (strcmp(line, "screen-settings-back") == 0) {
        board_screen_settings(false);
    } else if (strncmp(line, "screen-press ", 13) == 0) {
        int x, y;
        if (sscanf(line + 13, "%d %d", &x, &y) == 2) board_screen_touch(x, y, true);
    } else if (strcmp(line, "screen-unpress") == 0) {
        board_screen_touch(0, 0, false);
    } else if (strcmp(line, "studio-clock") == 0) {
        if (!board_studio_clock()) status("studio-clock-unavailable", NULL);
    } else if (strncmp(line, "screen-snapshot ", 16) == 0) {
        unsigned id;
        if (sscanf(line + 16, "%u", &id) == 1 && id) prepare_screen_snapshot(id);
    } else if (strncmp(line, "screen-pixels ", 14) == 0) {
        unsigned id, start;
        if (sscanf(line + 14, "%u %u", &id, &start) == 2) send_screen_chunks(id, start);
    } else if (strncmp(line, "screen-release ", 15) == 0) {
        unsigned id;
        if (sscanf(line + 15, "%u", &id) == 1 && id == screen_id) release_screen_snapshot();
    } else if (strncmp(line, "screen-test ", 12) == 0) {
        const char *mode = line + 12;
        const esp_err_t err = board_screen_test(mode);
        status(err == ESP_OK ? "screen-test-ready" : "screen-test-error", err == ESP_OK ? mode : esp_err_to_name(err));
    } else if (strcmp(line, "screen-bench") == 0) {
        if (waiting_for || capture_active) {
            status("busy", NULL);
            return;
        }
        const unsigned frames = 8;
        int64_t elapsed = board_screen_benchmark(frames);
        cJSON *frame = cJSON_CreateObject();
        cJSON_AddStringToObject(frame, "type", "screen-bench");
        cJSON_AddNumberToObject(frame, "frames", frames);
        cJSON_AddNumberToObject(frame, "elapsedUs", (double)elapsed);
        write_frame(frame);
    } else if (!strcmp(line, "note-start")) {
        if (capture_active || studio_transcript_pending || note_active || pairing_active() || board_wifi_setup_active()) {
            status("busy", NULL);
        } else if (!board_studio_voice_configured() || !board_wifi_online()) {
            status("studio-voice-unavailable", board_wifi_online() ? "device-unauthorized" : "wifi-offline");
        } else if (board_screen_note_can_start()) {
            board_voice_stream_t *stream = board_note_stream_create();
            const esp_err_t err = stream ? board_mic_begin_note(stream, submit_note_segment, post_recording) : ESP_ERR_NO_MEM;
            board_voice_stream_release(stream);
            if (err == ESP_OK) {
                capture_active = note_active = true;
                note_error[0] = 0;
                memset(&note_upload, 0, sizeof(note_upload));
                if (++next_note_draft == 0) ++next_note_draft;
                note_upload.progress.draft = next_note_draft;
#ifdef MAGEAI_USB_NOTE_QA
                local_note = local_note_until > esp_timer_get_time();
                local_note_until = 0;
#endif
                status("note-recording", NULL);
            } else {
                status("recording-unavailable", esp_err_to_name(err));
            }
        }
    } else if (!strncmp(line, "note-retry ", 11) || !strncmp(line, "note-discard-confirm ", 21)) {
        const bool discard = line[5] == 'd';
        const unsigned id = strtoul(line + (discard ? 21 : 11), NULL, 10);
        control_note(id, discard);
    } else if (!strcmp(line, "note-stop")) {
        if (note_active && capture_active) {
            board_mic_end();
            status("note-finalizing", NULL);
        }
    } else if (!strcmp(line, "mic-test") || !strcmp(line, "record-start") ||
               !strcmp(line, "record-start-studio") || !strcmp(line, "record-start-answer")) {
        bool diagnostic = strcmp(line, "mic-test") == 0;
        bool standalone = !strcmp(line, "record-start-studio");
        bool answering = !strcmp(line, "record-start-answer");
        if (!diagnostic && !standalone && !showing_history && draft[0]) {
            status("busy", "请先回到原会话处理草稿。");
            return;
        }
        if (!diagnostic && (!board_studio_voice_configured() || !board_wifi_online())) {
            status("studio-voice-unavailable", board_wifi_online() ? "device-unauthorized" : "wifi-offline");
            return;
        }
        if (capture_active || note_active || pairing_active() || (standalone && !board_screen_note_can_start()) ||
            (!diagnostic && (studio_transcript_pending ||
            (waiting_for && !waiting_wifi_poll && !standalone) ||
            deferred_wifi_command || deferred_wifi_choice[0] ||
            board_wifi_setup_active()))) {
            status("busy", NULL);
        } else {
            board_voice_stream_t *stream = diagnostic ? NULL : board_voice_stream_create();
            esp_err_t err = !diagnostic && !stream ? ESP_ERR_NO_MEM :
                board_mic_begin(diagnostic, stream, post_recording);
            bool started = err == ESP_OK;
            if (started && !diagnostic && !showing_history && !standalone) session[0] = '\0';
            if (started && stream) {
                started = board_studio_transcribe(stream, standalone);
                if (started) {
                    studio_transcript_pending = true;
                    studio_voice_only = standalone;
                    discard_studio_transcript = false;
                    studio_record_released = 0;
                } else {
                    atomic_store(&stream->cancelled, true);
                    board_mic_end();
                    status("studio-voice-unavailable", board_wifi_online() ? "voice-queue-full" : "wifi-offline");
                }
            }
            board_voice_stream_release(stream);
            if (err == ESP_OK) {
                capture_active = true;
                if (!diagnostic) answer_recording = answering;
            }
            if (started) status("recording", NULL);
            else if (err != ESP_OK) status("recording-unavailable", esp_err_to_name(err));
        }
    } else if (strcmp(line, "record-stop") == 0) {
        if (studio_transcript_pending && !studio_record_released) studio_record_released = esp_timer_get_time();
        board_mic_end();
#endif
    } else if (strcmp(line, "discard") == 0 || strcmp(line, "redo") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        if (capture_active || studio_transcript_pending || (waiting_for && (waiting_wifi_send || waiting_usb_send)) ||
            (deferred_wifi_command && !strcmp(deferred_wifi_command, "confirm"))) {
            return;
        }
        if (!strcmp(line, "redo")) {
            // The previous draft belongs to this session until a replacement arrives.
            if (draft[0] && showing_history) status("redo-draft", NULL);
            return;
        }
        clear_receipt();
#endif
        memset(draft, 0, sizeof(draft));
        status("discarded", NULL);
    } else if (strcmp(line, "cancel") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        screen_stop(0, esp_timer_get_time());
#else
        request("cancel", NULL);
#endif
    } else if (strcmp(line, "receipt") == 0) {
        request("receipt", NULL);
    } else if (strncmp(line, "receipt ", 8) == 0) {
        request("receipt", line + 8);
    } else if (strcmp(line, "link-reset") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        if (waiting_for && waiting_wifi) {
            status("busy", "当前操作还在处理。");
            return;
        }
        if (capture_active) {
            status("busy", "请先松开录音按钮。");
            return;
        }
#if CONFIG_MAGEAI_YIXING_Y2
        usb_ready = false;
#endif
        release_audio();
        waiting_transcript = false;
        if (waiting_usb_send) {
            waiting_usb_send = false;
            send_unconfirmed(waiting_for, "");
        }
        waiting_stop = false;
#else
        memset(draft, 0, sizeof(draft));
#endif
        waiting_for = 0;
        status("link-reset", "Use receipt or history to check any unconfirmed send.");
    } else {
        status("unknown-command", NULL);
    }
}

#if CONFIG_MAGEAI_DISPLAY_BOARD
static void screen_draft_action(bool send, unsigned ticket, int64_t tapped_us)
{
    // Consume the queued gesture even when expired so the controls unlock.
    if (!board_screen_draft_action(ticket, session, draft, send, false) ||
        esp_timer_get_time() - tapped_us >= 10000000) {
        board_screen_status("draft-review-required", NULL);
        return;
    }
    if (deferred_wifi_command) {
        status("busy", NULL);
        return;
    }
    command(send ? "confirm" : "discard");
    if (send && deferred_wifi_command && !strcmp(deferred_wifi_command, "confirm")) {
        deferred_confirm_ticket = ticket;
        deferred_confirm_us = tapped_us;
    }
}

static void resume_deferred_confirm(void)
{
    const unsigned ticket = deferred_confirm_ticket;
    deferred_confirm_ticket = 0;
    if (esp_timer_get_time() - deferred_confirm_us < 10000000 &&
        (!ticket || board_screen_draft_action(ticket, session, draft, true, true))) {
        command("confirm");
    }
    if (!waiting_for && draft[0]) status("send-rejected", NULL);
}

static void send_audio_chunk(const cJSON *offset)
{
    if (!audio_pcm || !cJSON_IsNumber(offset) || offset->valuedouble != audio_offset) {
        return;
    }
    cJSON *frame = cJSON_CreateObject();
    cJSON_AddNumberToObject(frame, "seq", waiting_for);
    cJSON_AddNumberToObject(frame, "offset", audio_offset);
    if (audio_offset == audio_size) {
        cJSON_AddStringToObject(frame, "type", "audio-end");
        release_audio();
    } else {
        const size_t size = audio_size - audio_offset < 768 ? audio_size - audio_offset : 768;
        size_t written = 0;
        if (mbedtls_base64_encode(audio_base64, sizeof(audio_base64), &written, audio_pcm + audio_offset, size) != 0) {
            cJSON_Delete(frame);
            release_audio();
            waiting_for = 0;
            waiting_transcript = false;
            status("audio-encoding-error", NULL);
            return;
        }
        cJSON_AddStringToObject(frame, "type", "audio");
        cJSON_AddStringToObject(frame, "base64", (const char *)audio_base64);
        audio_offset += size;
    }
    write_frame(frame);
}
#endif

#if CONFIG_MAGEAI_DISPLAY_BOARD
// The USB bridge generates its own request ID. A matching sequence and an
// explicit receipt are required before clearing a draft on a display board.
static void usb_receipt(const cJSON *data)
{
    const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(data, "state"));
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(data, "requestId"));
    if (!state || !operation_id_valid(id)) return;
    if (waiting_usb_receipt) {
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "recorded")) &&
            !strcmp(waiting_session, receipt_session)) {
            resolve_delivery(send_outcome(receipt_request, id, state));
        }
        return;
    }
    const cJSON *recorded = cJSON_GetObjectItemCaseSensitive(data, "recorded");
    if (!strcmp(state, "unknown") || (recorded && !cJSON_IsTrue(recorded))) {
        send_unconfirmed(waiting_for, id);
    } else if (!strcmp(state, "accepted")) {
        memset(draft, 0, sizeof(draft));
        board_screen_status("submitted", NULL);
    } else if (!strcmp(state, "failed")) {
        status("send-rejected", NULL);
    } else {
        return;
    }
    waiting_usb_send = false;
}

static void finish_usb_request(const char *detail)
{
    if (waiting_usb_send) {
        waiting_usb_send = false;
        if (session_refresh_required(detail)) status("session-refresh-required", detail);
        else if (detail && !strcmp(detail, "send-rejected")) status("send-rejected", NULL);
        else send_unconfirmed(waiting_for, "");
    }
    if (waiting_stop) {
        if (session_refresh_required(detail)) status("session-refresh-required", detail);
        else if (detail && !strcmp(detail, "no-active-turn")) status("turn-ended", NULL);
        else if (detail && !strcmp(detail, "turn-changed")) status("stop-skipped", NULL);
        else if (!detail || strcmp(detail, "ok")) status("stop-rejected", "停止回执待核对。");
        waiting_stop = false;
    }
    if (waiting_mutation) monitor_session(waiting_session);
}
#endif

static void process_line(const char *line)
{
#ifdef MAGEAI_USB_NOTE_QA
    if (!strncmp(line, "qa-note-", 8)) {
        local_note_command(line);
        return;
    }
#endif
    if (strncmp(line, FRAME_PREFIX, sizeof(FRAME_PREFIX) - 1) != 0) {
        command(line);
        return;
    }
#if CONFIG_MAGEAI_OTA_UPDATES
    if (mageai_ota_installing()) {
        status("busy", "正在安装更新");
        return;
    }
#endif
    cJSON *frame = cJSON_Parse(line + sizeof(FRAME_PREFIX) - 1);
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(frame, "type");
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(frame, "seq");
    const cJSON *detail = cJSON_GetObjectItemCaseSensitive(frame, "detail");
#if CONFIG_MAGEAI_DISPLAY_BOARD
    if (cJSON_IsString(type) && !strcmp(type->valuestring, "studio-config")) {
        apply_configuration(frame, board_studio_configure, "studio-configured", "studio-config-error");
        return;
    }
    if (cJSON_IsString(type) && !strcmp(type->valuestring, "relay-config")) {
        apply_configuration(frame, board_relay_store, "relay-configured", "relay-config-error");
        return;
    }
    if (cJSON_IsString(type) && !strcmp(type->valuestring, "relay-clock")) {
        const cJSON *time = cJSON_GetObjectItemCaseSensitive(frame, "unix");
        if (cJSON_IsNumber(time) && time->valuedouble >= 1735689600 && time->valuedouble <= 4102444800) {
            struct timeval now = {.tv_sec = (time_t)time->valuedouble};
            settimeofday(&now, NULL);
        }
        cJSON_Delete(frame);
        return;
    }
    if (cJSON_IsString(type) && !strcmp(type->valuestring, "pair-commit")) {
        commit_pairing(frame);
        cJSON_Delete(frame);
        return;
    }
    if (cJSON_IsString(type) && strcmp(type->valuestring, "wifi-config") == 0) {
        apply_configuration(frame, board_wifi_store, "wifi-configured", "wifi-error");
        return;
    }
    if (waiting_wifi) {
        cJSON_Delete(frame);
        return;
    }
#endif
    if (!waiting_for || !cJSON_IsString(type) || !cJSON_IsNumber(id) ||
        id->valuedouble != waiting_for) {
        cJSON_Delete(frame);
        return;
    }
#if CONFIG_MAGEAI_DISPLAY_BOARD
    waiting_since = xTaskGetTickCount();
#endif
    if (strcmp(type->valuestring, "reply") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        release_audio();
        waiting_transcript = false;
        if (cJSON_IsString(detail) && !strcmp(detail->valuestring, WIFI_WORKSTATION_UNPAIRED)) {
            clear_workstation();
            cJSON_Delete(frame);
            return;
        }
#if CONFIG_MAGEAI_YIXING_Y2
        // Never start USB polling just because a power cable is attached.
        if (waiting_view && cJSON_IsString(detail) && !strcmp(detail->valuestring, "ok")) usb_ready = true;
#endif
        finish_usb_request(cJSON_GetStringValue(detail));
#endif
        waiting_for = 0;
        status("workstation-reply", cJSON_IsString(detail) ? detail->valuestring : NULL);
    } else if (strcmp(type->valuestring, "data") == 0) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
        const cJSON *data = cJSON_GetObjectItemCaseSensitive(frame, "data");
        const cJSON *kind = cJSON_GetObjectItemCaseSensitive(data, "kind");
        if (waiting_transcript && cJSON_IsString(kind) && !strcmp(kind->valuestring, "transcript")) {
            const cJSON *text = cJSON_GetObjectItemCaseSensitive(data, "text");
            if (cJSON_IsString(text) && text->valuestring[0] && strlen(text->valuestring) < sizeof(draft)) {
                if (answer_recording) status("answer-draft-ready", text->valuestring);
                else {
                    strcpy(draft, text->valuestring);
                    status("draft-ready", draft);
                }
            } else {
                status("no-transcript", "No speech recognized");
            }
        } else {
            if ((waiting_usb_send || waiting_usb_receipt) && cJSON_IsString(kind) && !strcmp(kind->valuestring, "receipt")) {
                usb_receipt(data);
            }
            if (cJSON_IsString(kind) && !strcmp(kind->valuestring, "turn") && showing_history &&
                !strcmp(waiting_session, session)) {
                const cJSON *state = cJSON_GetObjectItemCaseSensitive(data, "state");
                monitor_history = session_turn_active(cJSON_GetStringValue(state));
                if (monitor_history) monitor_started = xTaskGetTickCount();
            }
            board_screen_record(data);
        }
#endif
        cJSON_ReplaceItemInObjectCaseSensitive(frame, "type", cJSON_CreateString("device-data"));
        write_frame(frame);
        return;
#if CONFIG_MAGEAI_DISPLAY_BOARD
    } else if (waiting_transcript && strcmp(type->valuestring, "audio-ack") == 0) {
        send_audio_chunk(cJSON_GetObjectItemCaseSensitive(frame, "offset"));
#endif
    }
    cJSON_Delete(frame);
}

static void setup_console(void)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    usb_serial_jtag_driver_config_t config = { .tx_buffer_size = INPUT_CAPACITY, .rx_buffer_size = INPUT_CAPACITY };
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&config));
    usb_serial_jtag_vfs_use_driver();
#else
    const uart_config_t config = {
        .baud_rate = CONFIG_ESP_CONSOLE_UART_BAUDRATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, INPUT_CAPACITY, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(CONFIG_ESP_CONSOLE_UART_NUM, &config));
    uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
#endif
    fcntl(fileno(stdout), F_SETFL, 0);
#if CONFIG_MAGEAI_DISPLAY_BOARD
    fcntl(fileno(stdin), F_SETFL, O_NONBLOCK);
#else
    fcntl(fileno(stdin), F_SETFL, 0);
#endif
    setvbuf(stdin, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
}

#if CONFIG_MAGEAI_DISPLAY_BOARD
static void setup_board(void)
{
    screen_commands = xQueueCreate(8, sizeof(screen_command_t));
    recording_results = xQueueCreate(1, sizeof(recording_result_t));
    if (!screen_commands || !recording_results) {
        status("board-init-error", "command queues");
        return;
    }
    i2c_master_bus_handle_t i2c;
    const i2c_master_bus_config_t config = {
#if CONFIG_MAGEAI_YIXING_Y2
        .i2c_port = I2C_NUM_0, .sda_io_num = BOARD_Y2_SDA_PIN, .scl_io_num = BOARD_Y2_SCL_PIN,
        .flags.enable_internal_pullup = 1,
#else
        .i2c_port = I2C_NUM_0, .sda_io_num = 16, .scl_io_num = 15,
#endif
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
    };
    esp_err_t err = i2c_new_master_bus(&config, &i2c);
    if (err != ESP_OK) {
        status("board-init-error", esp_err_to_name(err));
        return;
    }
#if CONFIG_MAGEAI_YIXING_Y2
    board_y2_charging_init(i2c);
#endif
    err = board_screen_start(i2c, post_screen_command);
    screen_ready = err == ESP_OK;
    status(err == ESP_OK ? "display-touch-ready" : "display-touch-error", esp_err_to_name(err));
    err = board_mic_init(i2c);
    microphone_ready = err == ESP_OK;
    status(err == ESP_OK ? "mic-ready" : "mic-error",
        err == ESP_OK ? "USB link | Tap Sessions" : esp_err_to_name(err));
    err = board_wifi_init();
    wifi_initialized = err == ESP_OK;
    if (err != ESP_OK) {
        status("wifi-error", esp_err_to_name(err));
    } else {
        if (board_studio_init() != ESP_OK) status("studio-unavailable", NULL);
        board_screen_wifi_network(NULL);
        board_screen_load_preferences();
        if (board_wifi_has_network()) status("wifi-connecting", "Connecting to Wi-Fi...");
    }
}

static void wifi_record(cJSON *item, const char *kind)
{
    if (!cJSON_IsObject(item)) {
        return;
    }
    cJSON_AddStringToObject(item, "kind", kind);
    board_screen_record(item);
    cJSON *frame = cJSON_CreateObject();
    cJSON_AddStringToObject(frame, "type", "device-data");
    cJSON_AddNumberToObject(frame, "seq", waiting_for);
    cJSON_AddItemReferenceToObject(frame, "data", item);
    write_frame(frame);
}

static void wifi_array(cJSON *items, const char *kind)
{
    cJSON *item;
    cJSON_ArrayForEach(item, items) {
        wifi_record(item, kind);
    }
}

static void send_unconfirmed(uint32_t seq, const char *request_id)
{
    receipt_seq = seq;
    strlcpy(receipt_session, waiting_session, sizeof(receipt_session));
    strlcpy(receipt_request, request_id, sizeof(receipt_request));
    receipt_checks = 0;
    last_receipt_check = xTaskGetTickCount();
    status("send-unconfirmed", receipt_session);
}

static void monitor_session(const char *origin)
{
    if (showing_history && !strcmp(origin, session)) {
        monitor_history = true;
        monitor_started = xTaskGetTickCount();
        last_poll = monitor_started - pdMS_TO_TICKS(1500);
    }
}

static void clear_workstation(void)
{
    workstation_cleared = board_wifi_unpaired();
    if (waiting_wifi_send || waiting_stop) board_wifi_close_send(waiting_for, NULL);
    if (waiting_choice) board_wifi_cancel_choice(waiting_for);
    waiting_for = 0;
    clear_receipt();
    waiting_wifi = waiting_wifi_poll = waiting_wifi_send = waiting_usb_send = waiting_usb_receipt = waiting_view = false;
    waiting_transcript = waiting_mutation = waiting_stop = waiting_choice = false;
    monitor_history = showing_history = false;
    deferred_wifi_command = NULL;
    deferred_wifi_session[0] = '\0';
    memset(deferred_wifi_choice, 0, sizeof(deferred_wifi_choice));
    waiting_session[0] = session[0] = '\0';
    memset(draft, 0, sizeof(draft));
    if (studio_transcript_pending && !studio_voice_only) {
        discard_studio_transcript = true;
        if (capture_active) board_mic_end();
    }
    answer_recording = false;
    status("workstation-reply", WIFI_WORKSTATION_UNPAIRED);
}

static send_outcome_t delivery_outcome(const wifi_result_t *result, const char *expected)
{
    const cJSON *request_id = cJSON_GetObjectItemCaseSensitive(result->data, "requestId");
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(result->data, "state");
    if (result->delivery_unknown) return SEND_UNKNOWN;
    if (!result->data) return SEND_FAILED;
    const cJSON *recorded = cJSON_GetObjectItemCaseSensitive(result->data, "recorded");
    if (recorded && !cJSON_IsTrue(recorded)) return SEND_UNKNOWN;
    return send_outcome(expected, cJSON_GetStringValue(request_id), cJSON_GetStringValue(state));
}

static void resolve_delivery(send_outcome_t outcome)
{
    if (outcome == SEND_UNKNOWN || !receipt_seq || strcmp(receipt_session, session)) return;
    if (outcome == SEND_ACCEPTED) memset(draft, 0, sizeof(draft));
    status(outcome == SEND_ACCEPTED ? "receipt-accepted" : "receipt-rejected", receipt_session);
    monitor_session(receipt_session);
    clear_receipt();
}

static void handle_wifi_result(wifi_result_t result)
{
    if (board_wifi_unpaired()) {
        if (!workstation_cleared) clear_workstation();
        cJSON_Delete(result.data);
        return;
    }
    const bool sent = !strcmp(result.action, "send");
    const bool checking = !strcmp(result.action, "receipt");
    const bool original = receipt_seq && !strcmp(result.session, receipt_session) &&
        !strcmp(result.request_id, receipt_request);
    if (original && checking && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(result.data, "recorded"))) {
        resolve_delivery(delivery_outcome(&result, receipt_request));
    }
    if (!waiting_wifi || result.seq != waiting_for) {
        // A late POST can resolve only its original draft. Leave any in-flight poll alone.
        if (sent && original && result.seq == receipt_seq) {
            resolve_delivery(delivery_outcome(&result, receipt_request));
        }
        cJSON_Delete(result.data);
        return;
    }
    if (deferred_wifi_command && !strcmp(deferred_wifi_command, "confirm")) {
        const cJSON *turn = cJSON_GetObjectItemCaseSensitive(result.data, "turn");
        const char *state = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(turn, "state"));
        if (!result.data || (!strcmp(result.action, "history") &&
            (session_access(state) != SESSION_WRITABLE || session_turn_active(state)))) {
            deferred_wifi_command = NULL;
            status("send-rejected", NULL);
        }
    }
    if (!result.data && !strcmp(result.error, "session-unavailable") &&
        (!strcmp(result.action, "read-more") || !strcmp(result.action, "browse-history") || checking)) {
        board_screen_status("session-unavailable", waiting_session);
    }
    if (!strcmp(result.action, "read-more")) {
        board_screen_message_result(waiting_session, cJSON_GetObjectItemCaseSensitive(result.data, "messages"));
    }
    if (!strcmp(result.action, "browse-history")) {
        board_screen_history_result(waiting_session, result.data);
    }
    if (!strcmp(result.action, "ping") || !strcmp(result.action, "read-more") || !strcmp(result.action, "browse-history")) {
        waiting_for = 0;
        waiting_wifi = false;
        waiting_wifi_poll = false;
        cJSON_Delete(result.data);
        return;
    }
    const cJSON *delivery = cJSON_GetObjectItemCaseSensitive(result.data, "state");
    const char *delivery_state = cJSON_IsString(delivery) ? delivery->valuestring : "";
    const bool refresh = !result.data && !result.delivery_unknown && session_refresh_required(result.error);
    if (sent) {
        board_wifi_close_send(result.seq, NULL);
        const send_outcome_t outcome = delivery_outcome(&result, result.request_id);
        if (outcome == SEND_UNKNOWN && result.request_id[0]) {
            send_unconfirmed(result.seq, result.request_id);
        } else if (outcome == SEND_ACCEPTED) {
            memset(draft, 0, sizeof(draft));
            board_screen_status("submitted", NULL);
        } else if (!refresh) {
            status("send-rejected", NULL);
        }
        if (result.data || result.delivery_unknown || refresh) {
            monitor_session(waiting_session);
        }
    }
    if (refresh && waiting_mutation) {
        status("session-refresh-required", result.error);
    }
    if (!strcmp(result.action, "cancel")) {
        board_wifi_close_send(result.seq, NULL);
        if (!result.delivery_unknown && !strcmp(result.error, "turn-changed")) {
            status("stop-skipped", NULL);
        } else if (result.data && !strcmp(delivery_state, "cancelled")) {
            status("stopped", NULL);
        } else if (!result.delivery_unknown && !strcmp(result.error, "no-active-turn")) {
            status("turn-ended", NULL);
        } else if (!refresh && (!result.data || strcmp(delivery_state, "cancelling"))) {
            status("stop-rejected", result.delivery_unknown ? "停止回执待核对。" :
                "正在核对任务是否已结束。");
        }
        monitor_session(waiting_session);
    } else if (!strcmp(result.action, "choice")) {
        board_wifi_cancel_choice(result.seq);
        if (!refresh) status(result.delivery_unknown ? "choice-unconfirmed" :
            result.data ? "choice-submitted" : "choice-rejected", result.error);
        monitor_session(waiting_session);
    }
    if (!strcmp(result.action, "history") && showing_history && !strcmp(waiting_session, session) &&
        session_denied(result.error)) monitor_history = false;
    if (result.data) {
        if (!strcmp(result.action, "list")) {
            wifi_array(cJSON_GetObjectItemCaseSensitive(result.data, "agents"), "agent");
            wifi_array(cJSON_GetObjectItemCaseSensitive(result.data, "sessions"), "session");
        } else if (!strcmp(result.action, "history")) {
            cJSON *turn = cJSON_GetObjectItemCaseSensitive(result.data, "turn");
            const cJSON *state = cJSON_GetObjectItemCaseSensitive(turn, "state");
            if (showing_history && !strcmp(waiting_session, session)) {
                monitor_history = cJSON_IsString(state) && session_turn_active(state->valuestring);
                if (monitor_history) monitor_started = xTaskGetTickCount();
            }
            wifi_record(turn, "turn");
            wifi_record(cJSON_GetObjectItemCaseSensitive(result.data, "session"), "session-meta");
            wifi_record(cJSON_GetObjectItemCaseSensitive(result.data, "choice"), "choice");
            wifi_array(cJSON_GetObjectItemCaseSensitive(result.data, "messages"), "message");
        } else if (!strcmp(result.action, "transcribe")) {
            const cJSON *text = cJSON_GetObjectItemCaseSensitive(result.data, "transcript");
            if (cJSON_IsString(text) && text->valuestring[0] && strlen(text->valuestring) < sizeof(draft)) {
                if (answer_recording) status("answer-draft-ready", text->valuestring);
                else {
                    strcpy(draft, text->valuestring);
                    status("draft-ready", draft);
                }
            } else {
                status("no-transcript", "No speech recognized");
            }
            cJSON *record = cJSON_CreateObject();
            if (cJSON_IsString(text)) {
                cJSON_AddStringToObject(record, "text", text->valuestring);
            }
            wifi_record(record, "transcript");
            cJSON_Delete(record);
        } else {
            wifi_record(result.data, "receipt");
        }
    }
    if (!result.data && !strcmp(result.action, "transcribe")) {
        if (!strcmp(result.error, "recording-too-short")) {
            status("recording-too-short", "请按住按钮多说一会。");
        } else {
            status("transcription-error", !strncmp(result.error, "Relay audio", 11) ?
                "录音上传中断，请重新录音。" : "未收到转写结果，请重试。");
        }
    }
    waiting_for = 0;
    waiting_wifi = false;
    waiting_wifi_send = false;
    waiting_wifi_poll = false;
    waiting_transcript = false;
    waiting_stop = false;
    waiting_choice = false;
    status("workstation-reply", result.data ? "ok" : result.error);
    cJSON_Delete(result.data);
}

static void expire_request(void)
{
    const uint32_t expired = waiting_for;
#if CONFIG_MAGEAI_YIXING_Y2
    // A missed USB snapshot is retryable while the previously verified
    // host is still attached. Unplug and revocation clear readiness separately.
    if (!waiting_wifi && !waiting_view) usb_ready = false;
#endif
    char id[REQUEST_ID_CAPACITY];
    const bool sent = waiting_wifi_send && board_wifi_close_send(expired, id);
    const bool choice_cancelled = waiting_choice && board_wifi_cancel_choice(expired);
    waiting_for = 0;
    release_audio();
    status("link-timeout", choice_cancelled ? "Choice expired before dispatch" :
        waiting_wifi_send && !sent ? "Send expired before dispatch" :
        waiting_mutation ? "Delivery unknown. Refresh to check." :
        waiting_wifi ? "Wi-Fi host did not respond" : "USB host did not respond");
    if (waiting_usb_send) {
        waiting_usb_send = false;
        send_unconfirmed(expired, "");
    } else if (sent) {
        send_unconfirmed(expired, id);
        monitor_session(waiting_session);
    } else if (waiting_wifi_send) {
        status("send-rejected", NULL);
    }
    if (waiting_transcript) status("transcription-error", "转写超时，请重新录音。");
    if (waiting_stop) {
        if (waiting_wifi) board_wifi_close_send(expired, NULL);
        status("stop-rejected", "停止回执待核对。");
        monitor_session(waiting_session);
    }
    if (deferred_wifi_command && !strcmp(deferred_wifi_command, "cancel")) {
        deferred_wifi_command = NULL;
        status("stop-skipped", NULL);
    } else if (deferred_wifi_command && !strcmp(deferred_wifi_command, "confirm")) {
        deferred_wifi_command = NULL;
        status("send-rejected", NULL);
    }
    if (waiting_choice || deferred_wifi_choice[0]) {
        deferred_wifi_choice[0] = 0;
        status(waiting_choice && !choice_cancelled ? "choice-unconfirmed" : "choice-rejected", NULL);
        monitor_session(waiting_session);
    }
    waiting_wifi = waiting_wifi_poll = waiting_wifi_send = false;
    waiting_transcript = waiting_stop = waiting_choice = false;
}

static void poll_receipt(TickType_t now)
{
    if (showing_history && receipt_request[0] && !strcmp(session, receipt_session) &&
        !waiting_for && !capture_active && !studio_transcript_pending && !pairing_active() && receipt_checks < 4 &&
        now - last_receipt_check >= pdMS_TO_TICKS(5000)) {
        last_receipt_check = now;
        if (request_audio("receipt", receipt_request, NULL, 0, true, NULL)) ++receipt_checks;
    }
}

static void poll_wifi(void)
{
    poll_online_pairing();
    if (board_wifi_unpaired() && !workstation_cleared) clear_workstation();
#if CONFIG_MAGEAI_OTA_UPDATES
    if (mageai_ota_installing()) return;
#endif
    if (pairing_id[0] && xTaskGetTickCount() - pairing_started >= pdMS_TO_TICKS(120000)) {
        end_pairing();
    }
    if (board_wifi_setup_active()) {
        board_wifi_network_t networks[BOARD_WIFI_SCAN_MAX];
        size_t count;
        if (board_wifi_device_scan_result(networks, &count)) board_screen_wifi_scan_result(networks, count);
        char message[96];
        const char *event = board_wifi_setup_poll(message, sizeof(message));
        if (event) status(event, message);
        return;
    }
#if CONFIG_MAGEAI_YIXING_Y2
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    if (usb_ready && !usb_serial_jtag_is_connected()) usb_ready = false;
#endif
    if (!board_screen_is_awake()) {
        // Wake-up selects the current page again. Still drain any in-flight response below.
        deferred_wifi_session[0] = '\0';
    }
#endif
    // USB navigation can be deferred while a previous list/history request finishes too.
    if (!waiting_for && !capture_active && deferred_wifi_session[0]) {
        char next[sizeof(deferred_wifi_session)];
        strcpy(next, deferred_wifi_session);
        deferred_wifi_session[0] = '\0';
        last_poll = xTaskGetTickCount();
        if (!request_audio(next, NULL, NULL, 0, true, NULL)) {
#if CONFIG_MAGEAI_YIXING_Y2
            board_screen_schedule_page_sync();
#endif
        }
    }
    if (!board_wifi_configured() && !board_wifi_unpaired() &&
        board_screen_is_awake() && board_screen_agent_visible()) poll_receipt(xTaskGetTickCount());
    // A retry already has a deadline. Do not bypass it with a faster turn poll.
    // USB-only boards also need fresh turn state after sending and stopping.
    if (!board_screen_page_retrying() && monitor_history && !board_wifi_configured() && !board_wifi_unpaired() && showing_history &&
        !waiting_for && !capture_active && !studio_transcript_pending && !pairing_active() &&
        board_screen_is_awake() && board_screen_agent_visible() &&
        xTaskGetTickCount() - last_poll >= pdMS_TO_TICKS(1500)) {
        last_poll = xTaskGetTickCount();
        monitor_history = false;
        request_audio("history", NULL, NULL, 0, true, NULL);
    }
    const bool online = board_wifi_has_network() && board_wifi_online();
    if (online != last_wifi_online) {
        last_wifi_online = online;
        if (online) receipt_checks = 0;
        if (online) {
            board_clock_start();
            board_wifi_remember_connected();
        }
        char ssid[33];
        board_screen_wifi_network(online && board_wifi_ssid(ssid, sizeof(ssid)) ? ssid : NULL);
#if CONFIG_MAGEAI_YIXING_Y2
        if (online && board_screen_is_awake()) board_screen_schedule_page_sync();
#endif
        status(online ? "wifi-online" : "wifi-offline",
            online ? (board_wifi_configured() ? "Wi-Fi 已连接" : "Wi-Fi 已连接 · 等待绑定") : "Wi-Fi 断开 · 正在重连");
#if !CONFIG_MAGEAI_YIXING_Y2
        if (online && board_wifi_configured() && !waiting_for && !capture_active && !pairing_active()) {
            last_poll = xTaskGetTickCount();
            request_audio(showing_history ? "history" : "list", NULL, NULL, 0, true, NULL);
        }
#endif
    }
    wifi_result_t result;
    if (board_wifi_take_result(&result)) {
        handle_wifi_result(result);
    }
    if (!waiting_for && deferred_wifi_command) {
        const char *next = deferred_wifi_command;
        deferred_wifi_command = NULL;
        if (!strcmp(next, "cancel")) screen_stop(deferred_stop_ticket, deferred_stop_us);
        else if (!strcmp(next, "confirm")) resume_deferred_confirm();
        else command(next);
    }
    if (!waiting_for && deferred_wifi_choice[0]) {
        char next[sizeof(deferred_wifi_choice)];
        strcpy(next, deferred_wifi_choice);
        deferred_wifi_choice[0] = '\0';
        screen_choice(next, deferred_choice_us);
    }
    TickType_t now = xTaskGetTickCount();
#if CONFIG_MAGEAI_YIXING_Y2
    if (!board_screen_is_awake()) return;
    const bool usb = usb_ready && !board_wifi_configured() && !board_wifi_unpaired();
    if ((online || usb) && !waiting_for && !capture_active && !studio_transcript_pending && !pairing_active()) {
        const char *action = board_screen_take_page_sync(usb || (online && board_wifi_configured()));
        if (action) {
            if (request_audio(action, NULL, NULL, 0, true, NULL)) {
                last_poll = now;
                return;
            }
            board_screen_page_sync_missed();
        }
    }
    if (!board_screen_agent_visible()) return;
#endif
    if (online && board_wifi_configured()) poll_receipt(now);
    if (monitor_history && now - monitor_started >= pdMS_TO_TICKS(90000)) {
        monitor_history = false;
    }
    if (!board_screen_page_retrying() && online && board_wifi_configured() && showing_history && monitor_history &&
        !waiting_for && !capture_active && !pairing_active() &&
        now - last_poll >= pdMS_TO_TICKS(1500)) {
        last_poll = now;
        request_audio("history", NULL, NULL, 0, true, NULL);
    }
#if !CONFIG_MAGEAI_YIXING_Y2
    if (online && board_wifi_configured() && !showing_history && !waiting_for && !capture_active && !pairing_active() &&
        now - last_poll >= pdMS_TO_TICKS(5000)) {
        last_poll = now;
        request_audio("list", NULL, NULL, 0, true, NULL);
    }
    if (online && board_wifi_configured() && showing_history && !monitor_history &&
        !waiting_for && !capture_active && !pairing_active() && now - last_poll >= pdMS_TO_TICKS(15000)) {
        last_poll = now;
        request_audio("ping", NULL, NULL, 0, true, NULL);
    }
#endif
}

static void report_note(void)
{
    note_progress_t *p = &note_upload.progress;
    p->pending = note_count(&note_buffer);
    p->waiting_reply = p->paused && note_upload.in_flight;
    p->failed = p->pending && !p->waiting_reply && (p->paused || note_upload.failures) ? 1 : 0;
    if (memcmp(p, &note_upload.reported, sizeof(*p))) {
        note_upload.reported = *p;
        board_screen_note_progress(*p);
    }
}

static void pause_note(const char *reason, bool recoverable)
{
    strlcpy(note_upload.pause_reason, reason, sizeof(note_upload.pause_reason));
    note_upload.progress.paused = true;
    note_upload.progress.can_retry = recoverable;
    note_upload.resume_on_connect = recoverable && !board_wifi_online();
    if (capture_active) {
        board_mic_end();
        status("note-finalizing", reason);
    }
    report_note();
    status("note-pending", reason);
}

static void resume_note(void)
{
    note_upload.progress.paused = note_upload.progress.can_retry = false;
    note_upload.pause_reason[0] = 0;
    note_upload.resume_on_connect = false;
    note_upload.failures = 0;
    note_upload.retry_us = 0;
    note_upload.drain_until_us = esp_timer_get_time() + NOTE_DRAIN_US;
    report_note();
    status("note-resumed", NULL);
}

// A delayed tap from an older draft must not discard a new recording.
// Explicit discard releases only untranscribed audio, never the existing text.
static void control_note(unsigned id, bool discard)
{
    if (!note_active || capture_active || !id || id != note_upload.progress.draft ||
        !note_upload.progress.paused || note_upload.aborting) return;
    if (!discard) {
        if (!note_upload.progress.can_retry || note_upload.in_flight || board_wifi_setup_active()) return;
        if (!board_studio_voice_configured()) pause_note("device-unauthorized", false);
        else if (!board_wifi_online()) pause_note("wifi-offline", true);
        else resume_note();
        return;
    }
    if (note_upload.in_flight) {
        atomic_store(&note_head(&note_buffer)->cancelled, true);
        note_upload.in_flight = 0;
    }
    note_upload.aborting = true;
    strlcpy(note_error, "note-discarded", sizeof(note_error));
}

static const char *note_skip_spaces(const char *text)
{
    text += strspn(text, " \t\r\n");
    while (!strncmp(text, "　", 3)) {
        text += 3;
        text += strspn(text, " \t\r\n");
    }
    return text;
}

// A recognizer can emit just a sentence stop for an otherwise blank segment.
static bool note_punctuation_only(const char *text)
{
    static const char *const marks[] = {"。", "，", "、", "！", "？", "；", "：", "…", NULL};
    text = note_skip_spaces(text);
    if (!*text) return false;
    while (*text) {
        if (strchr(".,!?;:", *text)) ++text;
        else {
            const char *const *mark = marks;
            while (*mark && strncmp(text, *mark, strlen(*mark))) ++mark;
            if (!*mark) return false;
            text += strlen(*mark);
        }
        text = note_skip_spaces(text);
    }
    return true;
}

// Only the FIFO head can update this draft. Retries get fresh job IDs; late
// callbacks (including successful replies after discard) cannot append twice.
static void note_result(const studio_result_t *result)
{
    if (!note_active || !note_upload.in_flight || result->note_job != note_upload.in_flight) return;
    note_upload.in_flight = 0;
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result->data, "transcript"));
    const char *error = result->error;
    board_voice_stream_t *head = note_head(&note_buffer);
    const cJSON *samples = cJSON_GetObjectItemCaseSensitive(result->data, "audioSamples");
    if (samples && (!cJSON_IsNumber(samples) || !atomic_load(&head->finished) ||
                    samples->valuedouble != head->encoded_samples)) {
        pause_note("voice-response-interrupted", true);
        return;
    }
    if (text && atomic_load(&head->finished) && head->complete && head->steady_noise) {
        note_upload.progress.silent++;
    } else if (text && note_punctuation_only(text)) {
        note_upload.progress.punctuation++;
    } else if (text && *note_skip_spaces(text)) {
        if (!board_screen_note_append(text)) {
            pause_note("note-space", false);
            return;
        }
        note_upload.progress.converted++;
        note_upload.bytes += strlen(text) + (note_upload.progress.converted > 1);
    } else if (text) {
        const char *kind = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result->data, "speechResult"));
        if (kind && !strcmp(kind, "silent")) note_upload.progress.silent++;
        else note_upload.progress.empty++;
    } else if (!strcmp(error, "recording-too-short") && atomic_load(&head->finished) &&
               head->complete && !head->samples) {
        // A stop exactly on the segment boundary can enqueue an empty tail.
    } else {
        const bool transient = !strcmp(error, "wifi-offline") || !strcmp(error, "voice-connect-failed") ||
            !strcmp(error, "cloud-audio-interrupted") || !strcmp(error, "voice-response-interrupted") ||
            !strcmp(error, "voice-busy") || !strcmp(error, "voice-service-unavailable") ||
            !strcmp(error, "transcription-unavailable") || !strcmp(error, "voice-unavailable") ||
            !strcmp(error, "studio-unavailable");
        if (!transient) {
            pause_note(error[0] ? error : "studio-unavailable", strcmp(error, "device-unauthorized") &&
                strcmp(error, "recording-error") && strcmp(error, "recording-too-short"));
            return;
        }
        if (note_upload.failures < 4) ++note_upload.failures;
        note_upload.retry_us = esp_timer_get_time() + (500000LL << note_upload.failures);
        report_note();
        return;
    }
    note_pop(&note_buffer);
    if (note_upload.progress.paused) resume_note();
    note_upload.failures = 0;
    note_upload.retry_us = 0;
    if (!capture_active) note_upload.drain_until_us = esp_timer_get_time() + NOTE_DRAIN_US;
    report_note();
}

static void poll_note(void)
{
    if (!note_active) return;
    const int64_t now = esp_timer_get_time();
    board_voice_stream_t *head = note_head(&note_buffer);
    if (note_upload.aborting) {
        if (capture_active) return;
        while (note_head(&note_buffer)) note_pop(&note_buffer);
        head = NULL;
    }
    if (!head && !capture_active) {
        note_active = false;
#ifdef MAGEAI_USB_NOTE_QA
        local_note = false;
#endif
        report_note();
        if (!note_error[0] && note_upload.progress.empty) strlcpy(note_error, "note-empty-segment", sizeof(note_error));
        status(note_error[0] ? "note-interrupted" : "note-complete", note_error[0] ? note_error : NULL);
        return;
    }
    if (head && !note_upload.in_flight && atomic_load(&head->finished) && head->complete && !head->samples) {
        note_pop(&note_buffer);
        return;
    }
    const bool online = board_wifi_online();
    report_note();
    // A late reply can advance the queue while the portal has only a trial IP.
    if (board_wifi_setup_active()) {
        if (!note_upload.progress.paused) pause_note("note-timeout", true);
        note_upload.resume_on_connect = note_upload.progress.can_retry;
        return;
    }
    if (note_upload.progress.paused) {
        if (!online && note_upload.progress.can_retry) note_upload.resume_on_connect = true;
        if (!capture_active && online && note_upload.resume_on_connect && !note_upload.in_flight &&
            board_studio_voice_configured()) resume_note();
        else return;
    }
    if (head && !capture_active && now >= note_upload.drain_until_us) {
#ifdef MAGEAI_USB_NOTE_QA
        if (local_note) note_upload.in_flight = 0;
#endif
        // Do not cancel a valid late reply. It can still complete this exact job.
        pause_note(!online ? "note-timeout" : note_upload.in_flight ?
            "note-awaiting-reply" : "note-upload-delayed", true);
        return;
    }
    if (head && online && !note_upload.in_flight && now >= note_upload.retry_us) {
        if (!board_studio_voice_configured()) {
            pause_note("device-unauthorized", false);
            return;
        }
#ifdef MAGEAI_USB_NOTE_QA
        // Never send a USB test recording to the configured cloud endpoint.
        if (local_note) return;
#endif
        if (++next_note_job == 0) ++next_note_job;
        if (board_studio_transcribe_note(head, next_note_job)) note_upload.in_flight = next_note_job;
        else note_upload.retry_us = now + 250000;
    }
    const bool buffering = !online || note_upload.failures || note_count(&note_buffer) > 1 ||
        (head && !note_upload.in_flight);
    if (note_upload.buffering != buffering) {
        note_upload.buffering = buffering;
        status(buffering ? "note-buffering" : "note-resumed", NULL);
    }
}

static void handle_recording(recording_result_t result)
{
    capture_active = false;
    if (note_active) {
        if (!note_error[0] && result.error != ESP_OK) {
            const char *reason = result.error == ESP_ERR_TIMEOUT ? "note-buffer-full" :
                result.error == ESP_ERR_NO_MEM ? "out-of-memory" : "recording-error";
            strlcpy(note_error, reason, sizeof(note_error));
        }
        note_upload.drain_until_us = esp_timer_get_time() + NOTE_DRAIN_US;
        status("note-finalizing", note_error);
        poll_note();
        return;
    }
    if (result.streamed) {
        if (result.error == ESP_OK && studio_transcript_pending && !discard_studio_transcript) {
            status("transcribe-pending", NULL);
        }
        return;
    }
    if (result.error != ESP_OK) {
        status("recording-error", esp_err_to_name(result.error));
    } else {
        uint32_t total = 0;
        uint32_t peak = 0;
        size_t count = result.bytes / sizeof(int16_t);
        for (size_t i = 0; i < count; ++i) {
            uint32_t amplitude = abs(result.pcm[i]);
            total += amplitude;
            if (amplitude > peak) {
                peak = amplitude;
            }
        }
        cJSON *frame = cJSON_CreateObject();
        cJSON_AddStringToObject(frame, "type", "microphone");
        cJSON_AddNumberToObject(frame, "samples", count);
        cJSON_AddNumberToObject(frame, "sampleRate", BOARD_AUDIO_RATE);
        cJSON_AddNumberToObject(frame, "peak", peak);
        cJSON_AddNumberToObject(frame, "meanAbsolute", count ? total / count : 0);
        write_frame(frame);
        status("recording-done", "Microphone capture complete");
    }
    free(result.pcm);
}

static void speech_timing(cJSON *frame, const studio_result_t *result)
{
    static const char *const fields[] = {"decodeMs", "inferenceMs"};
    cJSON_AddNumberToObject(frame, "queueMs", result->queue_us / 1000.0);
    for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        const cJSON *metric = cJSON_GetObjectItemCaseSensitive(result->data, fields[i]);
        if (cJSON_IsNumber(metric)) cJSON_AddNumberToObject(frame, fields[i], metric->valuedouble);
    }
}

static void speech_metrics(const studio_result_t *result, const char *type)
{
    cJSON *frame = cJSON_CreateObject();
    if (!frame) return;
    cJSON_AddStringToObject(frame, "type", type);
    if (result->kind == STUDIO_NOTE && result->note_job == note_upload.in_flight) {
        const note_progress_t *p = &note_upload.progress;
        cJSON_AddNumberToObject(frame, "draft", p->draft);
        cJSON_AddNumberToObject(frame, "segment", p->converted + p->empty + p->silent + p->punctuation + 1);
        cJSON_AddNumberToObject(frame, "job", result->note_job);
        cJSON_AddNumberToObject(frame, "samples", result->samples);
        cJSON_AddNumberToObject(frame, "encodedSamples", result->encoded_samples);
        cJSON_AddNumberToObject(frame, "queuedSegments", note_count(&note_buffer));
        cJSON_AddNumberToObject(frame, "emptyBefore", p->empty);
        cJSON_AddNumberToObject(frame, "silentBefore", p->silent);
        const board_voice_stream_t *head = note_head(&note_buffer);
        if (head && atomic_load(&head->finished)) cJSON_AddBoolToObject(frame, "steadyNoise", head->steady_noise);
        cJSON_AddNumberToObject(frame, "punctuationBefore", p->punctuation);
        const cJSON *decoded = cJSON_GetObjectItemCaseSensitive(result->data, "audioSamples");
        if (cJSON_IsNumber(decoded)) cJSON_AddNumberToObject(frame, "decodedSamples", decoded->valuedouble);
        cJSON_AddNumberToObject(frame, "bytesBefore", note_upload.bytes);
        const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(result->data, "transcript"));
        if (value) cJSON_AddNumberToObject(frame, "segmentBytes", strlen(value));
        trace_left = 0;
        note_trace[trace_written++ % NOTE_TRACE_SIZE] = (note_trace_t){
            .draft = p->draft, .segment = p->converted + p->empty + p->silent + p->punctuation + 1,
            .job = result->note_job, .samples = result->samples, .encoded = result->encoded_samples,
            .decoded = cJSON_IsNumber(decoded) && decoded->valueint > 0 ? decoded->valueint : 0,
            .bytes = value ? strlen(value) : 0, .status = result->http_status, .attempts = result->attempts,
            .steady_noise = head && atomic_load(&head->finished) && head->steady_noise,
        };
    }
    cJSON_AddNumberToObject(frame, "attempts", result->attempts);
    cJSON_AddNumberToObject(frame, "httpStatus", result->http_status);
    cJSON_AddNumberToObject(frame, "frames", result->frames);
    speech_timing(frame, result);
    if (!result->data && result->error[0]) cJSON_AddStringToObject(frame, "error", result->error);
    if (result->received_us && result->upload_end_us)
        cJSON_AddNumberToObject(frame, "responseMs", (result->received_us - result->upload_end_us) / 1000.0);
    write_frame(frame);
}

#ifdef MAGEAI_USB_NOTE_QA
#include "usb_note_qa.inc"
#endif

static void poll_studio(void)
{
    if (studio_metrics) {
        const int64_t presented = board_screen_voice_presented();
        if (presented >= studio_metrics_received || esp_timer_get_time() - studio_metrics_received > 500000) {
            if (presented >= studio_metrics_received) {
                cJSON_AddNumberToObject(studio_metrics, "screenMs", (presented - studio_metrics_received) / 1000.0);
                if (studio_metrics_release) {
                    cJSON_AddNumberToObject(studio_metrics, "releaseToDraftMs", (presented - studio_metrics_release) / 1000.0);
                }
            }
            write_frame(studio_metrics);
            studio_metrics = NULL;
        }
    }
    studio_result_t result;
    if (!board_studio_take_result(&result)) return;
    if (result.kind == STUDIO_CLOCK) {
        if (result.data) {
            cJSON_AddStringToObject(result.data, "type", "studio-clock");
            write_frame(result.data);
            result.data = NULL;
        } else status("studio-clock-unavailable", NULL);
    } else if (result.kind == STUDIO_NOTE) {
        speech_metrics(&result, "studio-note-metrics");
        note_result(&result);
    } else if (result.kind != STUDIO_VOICE) {
        board_screen_studio_result(&result);
    } else {
        studio_transcript_pending = false;
        if (discard_studio_transcript || (!studio_voice_only && board_wifi_unpaired())) {
            discard_studio_transcript = false;
            cJSON_Delete(result.data);
            return;
        }
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(result.data, "transcript");
        const char *value = cJSON_GetStringValue(text);
        const size_t limit = answer_recording ? BOARD_ANSWER_MAX_BYTES + 1 : sizeof(draft);
        if (value && value[strspn(value, " \t\r\n")] && strlen(value) < limit) {
            if (studio_voice_only) status("studio-draft-ready", text->valuestring);
            else if (answer_recording) status("answer-draft-ready", text->valuestring);
            else {
                strlcpy(draft, text->valuestring, sizeof(draft));
                status("draft-ready", draft);
            }
            const cJSON *server_end = cJSON_GetObjectItemCaseSensitive(result.data, "uploadEndedAt");
            const cJSON *server_sent = cJSON_GetObjectItemCaseSensitive(result.data, "sentAt");
            cJSON *frame = cJSON_CreateObject();
            cJSON_AddStringToObject(frame, "type", "studio-voice-metrics");
            cJSON_AddNumberToObject(frame, "attempts", result.attempts);
            cJSON_AddNumberToObject(frame, "httpStatus", result.http_status);
            cJSON_AddNumberToObject(frame, "releasedAt", studio_record_released / 1000.0);
            cJSON_AddNumberToObject(frame, "connectedAt", result.connected_us / 1000.0);
            cJSON_AddNumberToObject(frame, "uploadWrittenAt", result.upload_end_us / 1000.0);
            cJSON_AddNumberToObject(frame, "responseReadAt", result.received_us / 1000.0);
            cJSON_AddNumberToObject(frame, "frames", result.frames);
            if (cJSON_IsNumber(server_end)) cJSON_AddNumberToObject(frame, "serverUploadEndedAt", server_end->valuedouble);
            if (cJSON_IsNumber(server_sent)) cJSON_AddNumberToObject(frame, "serverSentAt", server_sent->valuedouble);
            speech_timing(frame, &result);
            cJSON_Delete(studio_metrics);
            studio_metrics = frame;
            studio_metrics_received = result.received_us;
            studio_metrics_release = studio_record_released;
        } else {
            speech_metrics(&result, "studio-voice-failure");
            if (value && strlen(value) >= limit) status("studio-voice-unavailable", "voice-response-too-large");
            else if (result.data) status("no-transcript", "No speech recognized");
            else if (!strcmp(result.error, "recording-too-short")) status("recording-too-short", NULL);
            else status("studio-voice-unavailable", result.error);
        }
    }
    cJSON_Delete(result.data);
}
#endif

#if CONFIG_MAGEAI_YIXING_Y2
static void y2_latch_power(bool enabled)
{
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_18, enabled));
    ESP_ERROR_CHECK(gpio_hold_dis(GPIO_NUM_18));
    ESP_ERROR_CHECK(gpio_hold_en(GPIO_NUM_18));
    atomic_store(&power_latched, enabled);
}

static void y2_key_interrupt(void *task)
{
    // A held key is a level, not a stream of new presses. The key task
    // re-arms the interrupt only after release.
    gpio_intr_disable(GPIO_NUM_21);
    BaseType_t wake = pdFALSE;
    vTaskNotifyGiveFromISR((TaskHandle_t)task, &wake);
    if (wake) portYIELD_FROM_ISR();
}

static bool y2_key_wakeup_init(void)
{
    const esp_err_t service = gpio_install_isr_service(0);
    if (service != ESP_OK && service != ESP_ERR_INVALID_STATE) return false;
    if (gpio_wakeup_enable(GPIO_NUM_21, GPIO_INTR_LOW_LEVEL) != ESP_OK) return false;
    if (esp_sleep_enable_gpio_wakeup() == ESP_OK &&
        gpio_isr_handler_add(GPIO_NUM_21, y2_key_interrupt, xTaskGetCurrentTaskHandle()) == ESP_OK) return true;
    gpio_wakeup_disable(GPIO_NUM_21);
    // Disabling wake-up restores the sleep selector in the IDF GPIO driver.
    gpio_sleep_sel_dis(GPIO_NUM_21);
    return false;
}

static void y2_power_key_task(void *arg)
{
    (void)arg;
    const TickType_t poll = pdMS_TO_TICKS(25);
    const TickType_t hold = pdMS_TO_TICKS(2000);
    const bool notify = y2_key_wakeup_init();
    atomic_store(&power_key_wakeup, notify);
    for (;;) {
        // A press already in progress at boot is the one that powered the board on.
        while (gpio_get_level(GPIO_NUM_21) == 0) vTaskDelay(poll);
        if (notify) {
            ulTaskNotifyTake(pdTRUE, 0);
            gpio_intr_enable(GPIO_NUM_21);
            if (gpio_get_level(GPIO_NUM_21) != 0) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            gpio_intr_disable(GPIO_NUM_21);
            if (gpio_get_level(GPIO_NUM_21) != 0) continue;
        } else {
            while (gpio_get_level(GPIO_NUM_21) != 0) vTaskDelay(poll);
        }
        const TickType_t start = xTaskGetTickCount();
        while (gpio_get_level(GPIO_NUM_21) == 0 && xTaskGetTickCount() - start < hold) {
            vTaskDelay(poll);
        }
        const TickType_t duration = xTaskGetTickCount() - start;
        if (duration < pdMS_TO_TICKS(50)) continue;
        atomic_store(&power_key_ms, pdTICKS_TO_MS(duration));
        atomic_store(&power_key_at_ms, (uint32_t)(esp_timer_get_time() / 1000));
        if (!atomic_load(&power_latched)) {
            y2_latch_power(true);
            board_screen_set_powered(true);
        } else if (duration >= hold) {
            y2_latch_power(false);
            board_screen_set_powered(false);
        } else {
            board_screen_toggle();
        }
    }
}
#endif

void app_main(void)
{
#if CONFIG_MAGEAI_YIXING_Y2
    // Keep the Y2's battery supply latched as soon as the app starts.
    const gpio_config_t power = {.pin_bit_mask = 1ULL << GPIO_NUM_18, .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_set_level(GPIO_NUM_18, 1));
    ESP_ERROR_CHECK(gpio_config(&power));
    y2_latch_power(true);
    boot_id = esp_random();
#endif
    setup_console();
#if CONFIG_MAGEAI_DISPLAY_BOARD
    board_battery_init();
    setup_board();
#endif
#if CONFIG_MAGEAI_YIXING_Y2
    const gpio_config_t power_key = {
        .pin_bit_mask = 1ULL << GPIO_NUM_21, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&power_key));
    y2_start_power_management();
    if (xTaskCreate(y2_power_key_task, "y2-power-key", 3072, NULL, 5, NULL) != pdPASS) {
        status("power-key-error", "Unable to start the Y2 power key task");
    }
#endif
#if CONFIG_MAGEAI_OTA_UPDATES
    mageai_ota_validate_boot(screen_ready && microphone_ready && wifi_initialized);
    unsigned last_ota_revision = 0;
#endif
    info();
    size_t length = 0;
    bool overflow = false;
    for (;;) {
#if CONFIG_MAGEAI_DISPLAY_BOARD
#if CONFIG_MAGEAI_YIXING_Y2
        poll_battery_trace();
        {
            const board_y2_battery_t battery = board_y2_battery_snapshot();
            if (wifi_initialized) board_wifi_set_low_power(battery.low_power);
            if (battery.critical && !usb_serial_jtag_is_connected() && atomic_load(&power_latched)) {
                status("battery-critical", "Battery critically low, shutting down");
                board_screen_set_powered(false);
                y2_latch_power(false);
            }
        }
#endif
        poll_wifi();
        poll_studio();
#ifdef MAGEAI_USB_NOTE_QA
        if (local_note_until && (esp_timer_get_time() >= local_note_until || !usb_serial_jtag_is_connected()))
            local_note_command("qa-note-off");
#endif
        poll_note_trace();
        poll_note();
        board_app_import_poll();
#if CONFIG_MAGEAI_OTA_UPDATES
        const mageai_ota_status_t ota = mageai_ota_status();
        if (ota.revision != last_ota_revision) {
            last_ota_revision = ota.revision;
            board_screen_ota_changed();
            cJSON *frame = cJSON_CreateObject();
            cJSON_AddStringToObject(frame, "type", "ota");
            cJSON_AddNumberToObject(frame, "state", ota.state);
            cJSON_AddStringToObject(frame, "version", ota.version);
            cJSON_AddNumberToObject(frame, "progress", ota.percent);
            if (ota.error) cJSON_AddStringToObject(frame, "error", esp_err_to_name(ota.error));
            write_frame(frame);
        }
#endif
        if (waiting_for && xTaskGetTickCount() - waiting_since >= waiting_limit) {
            expire_request();
        }
        screen_command_t screen_command;
        if (screen_commands && xQueueReceive(screen_commands, &screen_command, 0) == pdTRUE) {
            if (studio_transcript_pending && !studio_record_released && !strcmp(screen_command.line, "record-stop")) {
                studio_record_released = screen_command.at_us;
            }
            if (!strcmp(screen_command.line, "agent-refresh")) {
                board_screen_status("agent-refresh", refresh_agent_list());
            } else if (!strncmp(screen_command.line, "confirm ", 8) || !strncmp(screen_command.line, "discard ", 8)) {
                const unsigned ticket = strtoul(screen_command.line + 8, NULL, 10);
                if (ticket) screen_draft_action(screen_command.line[0] == 'c', ticket, screen_command.at_us);
            } else if (!strncmp(screen_command.line, "stop ", 5)) {
                const unsigned ticket = strtoul(screen_command.line + 5, NULL, 10);
                if (ticket) screen_stop(ticket, screen_command.at_us);
            } else if (!strncmp(screen_command.line, "choice ", 7)) {
                screen_choice(screen_command.line + 7, screen_command.at_us);
            } else if (!strncmp(screen_command.line, "retry-session ", 14)) {
                retry_session(screen_command.line + 14);
            } else if (!strncmp(screen_command.line, "read-more ", 10) ||
                       !strncmp(screen_command.line, "browse-history ", 15)) {
                const bool browse = screen_command.line[0] == 'b';
                char *id = screen_command.line + (browse ? 15 : 10);
                char *argument = strchr(id, ' ');
                if (argument) *argument++ = '\0';
                if (!showing_history || strcmp(id, session) || waiting_for || capture_active ||
                    studio_transcript_pending || pairing_active() || !argument ||
                    !(browse ? board_wifi_history_browse_available() : board_wifi_full_history_available()) ||
                    !request_audio(browse ? "browse-history" : "read-more", argument, NULL, 0, true, NULL)) {
                    if (browse) board_screen_history_result(id, NULL);
                    else board_screen_message_result(id, NULL);
                }
            } else {
                command(screen_command.line);
            }
            free(screen_command.line);
        }
        recording_result_t recording;
        if (recording_results && xQueueReceive(recording_results, &recording, 0) == pdTRUE) {
            handle_recording(recording);
        }
#endif
        int ch = getchar();
        if (ch == EOF) {
            clearerr(stdin);
#if CONFIG_MAGEAI_YIXING_Y2
            const bool usb = usb_serial_jtag_is_connected();
            const bool busy = capture_active || studio_transcript_pending || waiting_for || note_upload.in_flight ||
                pairing_active() || board_wifi_setup_active() || board_screen_app_import_session() ||
#if CONFIG_MAGEAI_OTA_UPDATES
                ota.state == OTA_CHECKING || ota.state == OTA_DOWNLOADING || ota.state == OTA_REBOOTING ||
#endif
                usb;
            const bool idle = !busy && !board_screen_is_awake();
            y2_activity_set(&foreground, !idle);
            // Peek rather than consume: UI actions wake us immediately. USB
            // line reads retain their original throughput when connected.
            const TickType_t wait = usb ? 1 : pdMS_TO_TICKS(idle ? 80 : 8);
            if (screen_commands) xQueuePeek(screen_commands, &screen_command, wait);
            else vTaskDelay(wait);
            if (idle && (board_screen_is_awake() || usb_serial_jtag_is_connected() ||
                         (screen_commands && uxQueueMessagesWaiting(screen_commands))))
                y2_activity_set(&foreground, true);
#else
            vTaskDelay(1);
#endif
            continue;
        }
        if (ch == '\n' || ch == '\r') {
            if (overflow) {
                status("line-too-long", NULL);
            } else if (length > 0) {
                input[length] = '\0';
                process_line(input);
            }
            length = 0;
            overflow = false;
        } else if (ch == 0 || length + 1 >= sizeof(input)) {
            overflow = true;
        } else if (!overflow) {
            input[length++] = (char)ch;
        }
    }
}
