// Real Y2 page selection and polling code with a fake screen, clock and read-only transports.
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#define CONFIG_MAGEAI_YIXING_Y2 1
#define BOARD_WIFI_SCAN_MAX 1
#define display_handle true
#define lvgl_port_lock(t) true
#define lvgl_port_unlock() ((void)0)
#define pdMS_TO_TICKS(t) (t)
#define xTaskGetTickCount() ticks
#define esp_timer_get_time() ((int64_t)ticks * 1000)
typedef unsigned TickType_t, wifi_result_t, board_wifi_network_t;
enum {SHELL_AGENT, SHELL_USAGE, SHELL_WORKSTATION, SHELL_STORE, SHELL_STUDIO_APP, SHELL_HOME,
      VIEW_HISTORY, VIEW_SESSIONS, FETCH_PENDING};
static unsigned ticks = 5000, last_poll, monitor_started, waiting_for, pairing_started, receipt_checks;
static bool screen_awake, showing_history, installed_tab, last_wifi_online, monitor_history;
static bool configured = true, connected = true, usb_ready, unavailable, workstation_cleared;
static bool capture_active, studio_transcript_pending, paired, busy_queue;
static int shell_page, visible_view, studio_app_state;
static atomic_bool page_sync_pending;
static char studio_slug[33], session[33] = "test", pairing_id[25], deferred_wifi_session[40], deferred_wifi_choice[128];
static const char *deferred_wifi_command;
static unsigned reads, receipts, catalog, apps, skipped, results;
static char read_action[24];
static bool has_result;
#define board_wifi_configured() configured
#define board_wifi_has_network() configured
#define board_wifi_online() connected
#define board_wifi_unpaired() unavailable
#define board_screen_is_awake() screen_awake
#define board_screen_agent_visible() (shell_page == SHELL_AGENT)
#define pairing_active() paired
#define board_wifi_setup_active() false
#define board_wifi_setup_poll(...) NULL
#define board_wifi_device_scan_result(...) false
#define board_screen_wifi_scan_result(...) ((void)0)
#define board_screen_wifi_network(...) ((void)0)
#define board_clock_start() ((void)0)
#define board_wifi_remember_connected() ((void)0)
#define board_wifi_take_result(r) has_result
#define handle_wifi_result(r) (has_result = false, ++results, waiting_for = 0)
#define clear_workstation() (workstation_cleared = true)
#define poll_online_pairing() ((void)0)
#define end_pairing() ((void)0)
#define status(...) ((void)0)
#define poll_receipt(t) (++receipts)
#define board_screen_status(...) (++skipped)
#define request_catalog(x) (++catalog)
#define request_studio_app() (++apps)
#define screen_stop(...) assert(0)
#define resume_deferred_confirm() assert(0)
#define command(...) assert(0)
#define screen_choice(...) assert(0)
static bool request_audio(const char *action, const char *text, void *pcm, size_t n, bool quiet, void *stream)
{
    assert(!strcmp(action, "list") || !strcmp(action, "history"));
    ++reads;
    strcpy(read_action, action);
    if (!busy_queue) waiting_for = 1;
    return !busy_queue;
}
#include "page_sync.inc"

static void wake(void)
{
    screen_awake = true;
    board_screen_schedule_page_sync();
}
int main(void)
{
    shell_page = SHELL_AGENT;
    visible_view = VIEW_HISTORY;
    showing_history = true;
    has_result = true;
    waiting_for = 1;
    poll_wifi();
    assert(results == 1 && !reads && !receipts);
    retry_session("test");
    unsigned asleep_retry = reads;
    waiting_for = 0;
    strcpy(deferred_wifi_session, "history");
    poll_wifi();
    unsigned asleep_nav = reads - asleep_retry;
    reads = waiting_for = 0;
    wake();
    busy_queue = true;
    poll_wifi();
    busy_queue = false;
    ticks += 1200;
    poll_wifi();
    unsigned wake_attempts = reads;
    reads = waiting_for = 0;
    configured = connected = false;
    usb_ready = true;
    wake();
    poll_wifi();
    printf("Y2 asleep retry=%u navigation=%u, wake attempts=%u, USB reads=%u\n",
           asleep_retry, asleep_nav, wake_attempts, reads);
    assert(!asleep_retry && !asleep_nav && wake_attempts == 2 && reads == 1);
    assert(!strcmp(read_action, "history"));
    // A power cable alone, or a revoked binding, cannot turn into a USB read.
    waiting_for = 0;
    usb_ready = false;
    wake();
    poll_wifi();
    assert(reads == 1);
    usb_ready = unavailable = true;
    poll_wifi();
    assert(reads == 1);
    unavailable = false;
    usb_ready = false;
    configured = connected = true;
    reads = 0;
    for (int page = SHELL_AGENT; page <= SHELL_HOME; ++page) {
        shell_page = page;
        visible_view = VIEW_SESSIONS;
        showing_history = false;
        wake();
        capture_active = true;
        poll_wifi();
        assert(page_sync_pending);
        capture_active = false;
        poll_wifi();
        assert(!page_sync_pending);
        if (page <= SHELL_WORKSTATION) {
            assert(waiting_for && !strcmp(read_action, "list"));
            waiting_for = 0;
        }
        poll_wifi();
    }
    assert(reads == 3 && catalog == 1 && !apps);
    shell_page = SHELL_STUDIO_APP;
    strcpy(studio_slug, "timer");
    wake();
    poll_wifi();
    assert(apps == 1);
    installed_tab = true;
    wake();
    poll_wifi();
    assert(apps == 1);
    shell_page = SHELL_AGENT;
    visible_view = VIEW_HISTORY;
    showing_history = true;
    busy_queue = true;
    wake();
    poll_wifi();
    assert(reads == 4);
    for (unsigned i = 0; i < 50; ++i) poll_wifi();
    assert(reads == 4);
    shell_page = SHELL_USAGE;
    ticks += 1001;
    poll_wifi();
    assert(reads == 5 && !strcmp(read_action, "list"));
    ticks += 5000;
    poll_wifi();
    assert(reads == 5);
    shell_page = SHELL_AGENT;
    screen_awake = false;
    monitor_history = true;
    unsigned old_receipts = receipts;
    poll_wifi();
    assert(reads == 5 && old_receipts == receipts);
    puts("PASS Y2 sleep, queued retry, bounded wake refresh, USB and current page selection");
}
