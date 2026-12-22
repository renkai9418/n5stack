// All provisioning, pairing and restart calls are counters. No board or credentials.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mageai_pairing.h"
#include "note_drafts.h"
#include "es3c40p_voice.h"
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_INVALID_STATE };
static bool screen_ready = true, capture_active, note_active, studio_transcript_pending, waiting_wifi_poll, online_pairing;
static bool waiting_transcript, waiting_mutation, locked = true, last_wifi_online;
static char pairing_id[25], pairing_code[7], draft[64], deferred_wifi_choice[32];
static const char *deferred_wifi_command, *choice_entry;
static int pairing_started, pairing_attempts, waiting_for, receipt_seq, state_label = 1;
static note_book_t notes;
static struct { note_progress_t progress; } note_upload;
static int restarts, stores, starts, store_error, checks, installs;
static const char *last, *reason;
static void status(const char *state, const char *detail) {last = state; reason = detail;}
static int store(void) { ++stores; return store_error; }
#define esp_restart() (++restarts)
static int board_relay_store(const cJSON *frame) { return store(); }
#define board_wifi_bind(x) store()
static int board_wifi_store(const cJSON *frame) { return store(); }
static int board_studio_configure(const cJSON *frame) { return store(); }
#define board_relay_clear() store()
#define board_wifi_clear() store()
#define esp_err_to_name(n) "error"
#define lvgl_port_lock(n) locked
#define lvgl_port_unlock() ((void)0)
#define lv_textarea_get_text(o) (o)
#define board_wifi_online() true
#define board_wifi_has_network() true
#define board_wifi_setup_active() false
typedef struct {char ssid[33], password[64];} wifi_setup_info_t;
static int scans, setups;
#define board_wifi_device_scan() (++scans, ESP_OK)
#define board_wifi_setup_start(x) (++setups, ESP_OK)
#define board_wifi_setup_stop() ESP_OK
#define board_screen_wifi_network(x) ((void)0)
#define board_screen_wifi_setup(a,b) ((void)0)
#define board_screen_pairing(c) ((void)0)
#define esp_fill_random(p,n) memset(p,1,n)
#define esp_random() 654321u
#define xTaskGetTickCount() 1
#define pdMS_TO_TICKS(n) (n)
#define vTaskDelay(n) ((void)0)
#define BOARD_NAME "host"
#define write_frame(x) cJSON_Delete(x)
#define mageai_ota_request(install) ((install) ? ++installs : ++checks)
bool mageai_pairing_start(void) { ++starts; return true; }
void mageai_pairing_cancel(void) {}
bool mageai_pairing_take(mageai_pairing_result_t *result)
{
    *result = (mageai_pairing_result_t){.event=MAGEAI_PAIRING_PROFILE, .profile=cJSON_CreateObject()};
    return true;
}
#include "restart_guard.inc"

static void commit_code(void)
{
    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "id", pairing_id);
    cJSON_AddStringToObject(request, "code", pairing_code);
    commit_pairing(request);
    cJSON_Delete(request);
}
static void blocked(void)
{
    int initial = stores;
    begin_online_pairing();
    if (online_pairing) poll_online_pairing();
    begin_pairing();
    if (pairing_id[0]) commit_code();
    command("relay-clear");
    command("wifi-reset");
    configure("wifi-config");
    configure("relay-config");
    configure("studio-config");
    command("ota-install");
    assert(last);
    assert(initial == stores && !restarts && !starts && !installs && !pairing_active());
}
int main(void)
{
    strcpy(draft, "unsent");
    blocked();
    assert(!strcmp(draft, "unsent") && !strcmp(reason, "unsaved-text"));
    configure("wifi-config");
    assert(!strcmp(last, "wifi-error") && !strcmp(reason, "unsaved-text"));
    configure("studio-config");
    assert(!strcmp(last, "studio-config-error") && !strcmp(reason, "unsaved-text"));
    configure("relay-config");
    assert(!strcmp(last, "relay-config-error") && !strcmp(reason, "unsaved-text"));
    command("ota-check");
    assert(checks == 1);
    draft[0] = 0;
    notes.count = 5;
    blocked();
    notes.count = 0;
    choice_entry = "pending";
    blocked();
    choice_entry = "";
    receipt_seq = 33;
    blocked();
    receipt_seq = 0;
    locked = false;
    blocked();
    locked = true;
    studio_transcript_pending = true;
    blocked();
    studio_transcript_pending = false;
    capture_active = true;
    blocked();
    capture_active = false;
    note_active = true;
    blocked();
    command("wifi-device-scan");
    command("wifi-setup");
    waiting_for = waiting_wifi_poll = 1;
    command("wifi-device-scan");
    command("wifi-setup");
    assert(!scans && !setups && !deferred_wifi_command);
    waiting_for = waiting_wifi_poll = 0;
    note_upload.progress.paused = true;
    blocked();
    command("wifi-device-scan");
    command("wifi-setup");
    assert(scans == 1 && setups == 1);
    scans = setups = 0;
    note_active = false;
    command("wifi-device-scan");
    command("wifi-setup");
    assert(scans == 1 && setups == 1);
    deferred_wifi_command = "confirm";
    blocked();
    deferred_wifi_command = NULL;
    deferred_wifi_choice[0] = 'a';
    blocked();
    deferred_wifi_choice[0] = 0;
    waiting_for = waiting_mutation = 1;
    blocked();
    waiting_for = waiting_mutation = 0;
    begin_online_pairing();
    assert(online_pairing);
    configure("relay-config");
    assert(!stores);
    notes.count = 1;
    poll_online_pairing();
    assert(!online_pairing && !stores && !restarts && notes.count == 1);
    notes.count = 0;
    begin_pairing();
    assert(pairing_id[0]);
    strcpy(draft, "late");
    commit_code();
    assert(!stores && !restarts && !pairing_active() && !strcmp(draft, "late"));
    draft[0] = 0;
    store_error = ESP_ERR_INVALID_STATE;
    configure("wifi-config");
    assert(stores == 1 && restarts == 0 && !strcmp(last, "wifi-error"));
    store_error = 0;
    command("relay-clear");
    command("wifi-reset");
    configure("wifi-config");
    configure("studio-config");
    configure("relay-config");
    assert(stores == 6 && restarts == 5);
    waiting_for = waiting_wifi_poll = 1;
    begin_pairing();
    commit_code();
    begin_online_pairing();
    poll_online_pairing();
    assert(restarts == 7 && !pairing_active());
    command("ota-install");
    assert(installs == 1);
    waiting_for = waiting_wifi_poll = 0;
    screen_ready = false;
    command("ota-install");
    assert(installs == 1);
    configure("wifi-config");
    assert(restarts == 8);
    puts("PASS restart guard, pairing recheck, configuration, reset, OTA and quiet polling");
}
