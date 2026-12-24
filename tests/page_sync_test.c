// Real Y2 page selection and polling code with a fake screen, clock and read-only transports.
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <limits.h>
#include "cJSON.h"
#include "yixing_y2_page_sync.h"
#include "agent_link_session.h"
#define WIFI_WORKSTATION_UNPAIRED "workstation-unpaired"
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
      VIEW_HISTORY, VIEW_SESSIONS, VIEW_NONE, FETCH_NONE, FETCH_READY, FETCH_PENDING, WARN_SOFT};
static unsigned ticks = 5000, last_poll, monitor_started, waiting_for, pairing_started, receipt_checks;
static bool workstation_reachable, workstation_bound, wifi_online, agent_refreshing;
static bool screen_awake, showing_history, installed_tab, last_wifi_online, monitor_history;
static bool configured = true, connected = true, usb_ready, unavailable, workstation_cleared;
static bool capture_active, studio_transcript_pending, paired, busy_queue;
static int shell_page, visible_view, studio_app_state;
static atomic_bool page_sync_pending, page_retrying;
static atomic_uint page_generation = 1, page_due_ms;
static y2_page_sync_t page_sync;
static y2_page_observation_t pending_observation;
static session_retry_t session_retry;
static int pending_view, studio_catalog_state;
static unsigned pending_generation, dispatch_generation, warnings, studio_read_id;
static unsigned studio_requested_before, studio_before, cursor;
static cJSON *pending_items, *studio_catalog, *studio_app;
static char pending_session_id[33], visible_session_id[33], pending_turn[48];
#define show_toast(...) (++warnings)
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
#define request_catalog(x) (cursor = (x), ++catalog)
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
    if (!busy_queue) {
        waiting_for = 1;
        pending_generation = dispatch_generation ? dispatch_generation : atomic_load(&page_generation);
        dispatch_generation = 0;
        pending_view = !strcmp(action, "history") ? VIEW_HISTORY : VIEW_SESSIONS;
    }
    return !busy_queue;
}
static bool shown_checking;
#define refresh_agent_chrome() (shown_checking = checking_workstation())
#include "page_sync.inc"

static void wake(void)
{
    screen_awake = true;
    reset_page_sync(true, true);
}
static void snapshots(void)
{
    ticks = 100000;
    screen_awake = true;
    shell_page = SHELL_AGENT;
    visible_view = VIEW_SESSIONS;
    waiting_for = 0;
    reads = 0;
    busy_queue = false;
    monitor_history = false;
    wake();
    assert(!checking_workstation());
    wifi_online = true;
    assert(!checking_workstation());
    workstation_bound = true;
    assert(checking_workstation());
    poll_wifi();
    assert(reads == 1 && pending_matches_view() && checking_workstation());
    workstation_reachable = true;
    assert(!checking_workstation());
    workstation_reachable = false;
    pending_items = cJSON_Parse("[{\"kind\":\"session\",\"state\":\"idle\",\"refreshPending\":true,\"retryAfterMs\":4200}]");
    assert(!finish_page_read(true, "ok"));
    cJSON_Delete(pending_items);
    pending_items = NULL;
    waiting_for = 0;
    ticks += 4199;
    poll_wifi();
    assert(reads == 1);
    ticks++;
    poll_wifi();
    assert(reads == 2);
    assert(finish_page_read(true, "ok"));
    assert(!checking_workstation());
    int64_t ok = page_sync.last_ok_us;
    waiting_for = 0;
    ticks += 29999;
    poll_wifi();
    assert(reads == 2);
    ticks++;
    poll_wifi();
    assert(reads == 3);
    // A timed-out GET is retried. An unbound host never is.
    const unsigned delays[] = {1000, 3000, 8000};
    for (int i = 0; i < 3; ++i) {
        assert(!finish_page_read(false, "timeout"));
        waiting_for = 0;
        assert(checking_workstation());
        ticks += delays[i] - 1;
        poll_wifi();
        assert(reads == 3 + i);
        ticks++;
        poll_wifi();
        assert(reads == 4 + i);
    }
    unsigned before = warnings;
    assert(!finish_page_read(false, "timeout"));
    assert(!checking_workstation());
    assert(!page_sync.due_us && warnings == before + 1 && page_sync.last_ok_us == ok);
    waiting_for = 0;
    ticks += 60000;
    poll_wifi();
    assert(reads == 6);
    // A reachable workstation can keep returning stale quota while its sessions change.
    wake();
    poll_wifi();
    pending_items = cJSON_Parse("[{\"kind\":\"agent\",\"stale\":true,\"refreshPending\":true,\"retryAfterMs\":5000},"
                                "{\"kind\":\"session\",\"state\":\"idle\",\"refreshPending\":false}]");
    for (int i = 0; i < 3; i++) {
        assert(waiting_for && !finish_page_read(true, "ok"));
        waiting_for = 0;
        ticks += i < 2 ? 5000 : 8000;
        poll_wifi();
    }
    for (int i = 0; i < 2; i++) {
        assert(waiting_for && !finish_page_read(true, "ok"));
        waiting_for = 0;
        assert(!board_screen_page_retrying() && page_sync.last_ok_us == ok);
        ticks += 29999;
        poll_wifi();
        assert(!waiting_for);
        ticks++;
        poll_wifi();
        assert(waiting_for && !strcmp(read_action, "list"));
    }
    assert(warnings == before + 2);
    cJSON_Delete(pending_items);
    pending_items = NULL;
    assert(finish_page_read(true, "ok") && page_sync.last_ok_us == esp_timer_get_time());
    waiting_for = 0;
    // A provider's longer backoff wins. Sleep and revocation still cancel reads.
    finish_page_sync((y2_page_observation_t){.pending = true, .retry_ms = 45000}, 30);
    assert(page_sync.due_us == esp_timer_get_time() + 45000000 && !board_screen_page_retrying());
    screen_awake = false;
    ticks += 45000;
    poll_wifi();
    assert(!waiting_for);
    unsigned recovered = reads;
    session_retry = (session_retry_t){.delay_s = 30, .next_us = esp_timer_get_time() - 1000, .checking = true};
    wake();
    assert(!session_retry.next_us && !session_retry.delay_s && !session_retry.checking);
    poll_wifi();
    assert(reads == recovered + 1 && shown_checking);
    assert(!finish_page_read(false, "workstation-unpaired"));
    assert(!pending_matches_view() && !page_sync.due_us);
    busy_queue = true;
    waiting_for = 0;
    wake();
    poll_wifi();
    assert(shown_checking);
    for (int i = 0; i < 3; ++i) {
        ticks += delays[i];
        poll_wifi();
    }
    assert(!shown_checking);
    busy_queue = false;
    // A legacy unknown snapshot gets only one conditional retry.
    wake();
    pending_items = cJSON_Parse("[{\"kind\":\"session\",\"state\":\"unknown\"}]");
    assert(!finish_page_read(true, "ok") && page_sync.retries == 1);
    ticks += 1000;
    finish_page_read(true, "ok");
    assert(!page_sync.retries && page_sync.due_us == esp_timer_get_time() + 30000000);
    cJSON_Delete(pending_items);
    // Page identity includes the wake generation, even after an A -> B -> A switch.
    strcpy(pending_session_id, "old");
    strcpy(visible_session_id, "old");
    pending_view = visible_view = VIEW_HISTORY;
    pending_generation = page_generation;
    assert(pending_matches_view());
    strcpy(visible_session_id, "other");
    assert(!pending_matches_view());
    strcpy(visible_session_id, "old");
    reset_page_sync(false, false);
    assert(!pending_matches_view() && !page_sync.due_us);
    pending_generation = page_generation;
    screen_awake = false;
    assert(!pending_matches_view());
    wake();
    assert(!pending_matches_view());
    shell_page = SHELL_USAGE;
    pending_view = VIEW_SESSIONS;
    pending_generation = page_generation;
    assert(pending_matches_view());
    pending_items = cJSON_Parse("[{\"kind\":\"session\",\"refreshPending\":true},{\"kind\":\"agent\",\"refreshPending\":false,\"stale\":false}]");
    assert(finish_page_read(true, "ok"));
    assert(page_sync.due_us == esp_timer_get_time() + 60000000);
    cJSON_Delete(pending_items);
    pending_items = cJSON_Parse("[{\"kind\":\"agent\",\"stale\":true,\"refreshPending\":false}]");
    assert(!finish_page_read(true, "ok") && page_sync.retries == 1);
    cJSON_Delete(pending_items);
    pending_items = NULL;
    finish_page_sync((y2_page_observation_t){.pending = true, .retry_ms = 30000}, 0);
    assert(!page_sync.due_us);
    shell_page = SHELL_AGENT;
    pending_view = VIEW_HISTORY;
    for (const char **s = (const char *[]){"busy", "unknown", "running", "read-only", NULL}; *s; ++s) {
        strcpy(pending_turn, *s);
        finish_page_read(true, "ok");
        assert(!page_sync.due_us);
    }
    shell_page = SHELL_STORE;
    studio_before = 42;
    studio_requested_before = 81;
    wake();
    waiting_for = 0;
    poll_wifi();
    assert(cursor == 42);
    finish_page_sync((y2_page_observation_t){.pending = true}, 0);
    ticks += 1000;
    poll_wifi();
    assert(cursor == 81);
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
    installed_tab = false;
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
    reset_page_sync(true, false);
    ticks += 1001;
    poll_wifi();
    assert(reads == 5 && !strcmp(read_action, "list"));
    ticks += 999;
    poll_wifi();
    assert(reads == 5);
    shell_page = SHELL_AGENT;
    screen_awake = false;
    monitor_history = true;
    unsigned old_receipts = receipts;
    poll_wifi();
    assert(reads == 5 && old_receipts == receipts);
    // A 1.5s active turn poll must not break a slow refresh's 3s backoff.
    busy_queue = false;
    waiting_for = 0;
    monitor_started = last_poll = ticks;
    wake();
    assert(board_screen_page_retrying());
    poll_wifi();
    assert(waiting_for && reads == 6);
    waiting_for = 0;
    finish_page_sync((y2_page_observation_t){.pending = true, .retry_ms = 3000}, 0);
    ticks += 1550;
    poll_wifi();
    assert(!waiting_for && reads == 6 && board_screen_page_retrying());
    ticks += 1450;
    poll_wifi();
    assert(waiting_for && reads == 7);
    finish_page_sync((y2_page_observation_t){0}, 60);
    assert(!board_screen_page_retrying());
    monitor_history = false;
    snapshots();
    puts("PASS Y2 sleep, wake generation, legacy, quota, bounded retries, USB, cursor and page selection");
}
