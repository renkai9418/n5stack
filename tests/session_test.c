// The real network worker runs against in-memory HTTP replies only.
#include <assert.h>
#include <stdio.h>
#include <stdatomic.h>
#include "agent_link_choice.h"
#include "agent_link_session.h"
#include "workstation_send.h"

typedef void board_voice_stream_t;
static int64_t now;
static bool relay;
static atomic_bool online = true, relay_message_expansion, workstation_history_browse;
static choice_guard_t choices;
static atomic_uint choice_seq;
static send_gate_t send_gate;
static char previous_session[33], previous_request[REQUEST_ID_CAPACITY];
#define board_wifi_unpaired() false
#define board_wifi_history_browse_available() atomic_load(&workstation_history_browse)
#define board_wifi_full_history_available() (!relay || atomic_load(&relay_message_expansion))
#define board_relay_configured() relay
#define board_relay_call(...) NULL
#define esp_timer_get_time() now
#define esp_random() 123
#define portENTER_CRITICAL(x)
#define portEXIT_CRITICAL(x)
#include "session.inc"

#define SID "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define SNAPSHOT(state, turn) "{\"session\":{\"id\":\"" SID "\"},\"turn\":{\"state\":\"" state \
    "\",\"turnId\":\"" turn "\"},\"fence\":7,\"serverTime\":1750000000000,\"historyBrowse\":true}"
static const char *reply;
static unsigned read_count, posts;
static char url[WORKSTATION_URL_CAPACITY];
static bool close_during_read, lose_reply;

static cJSON *call(const char *path, const void *body, size_t size, const char *type,
                   bool mutation, wifi_result_t *result)
{
    assert(workstation_url(url, path));
    if (!mutation) {
        ++read_count;
        if (close_during_read) send_close(&send_gate, 17, NULL);
        if (!reply) {
            strcpy(result->error, "session-unavailable");
            return NULL;
        }
        return cJSON_Parse(reply);
    }
    assert(!strcmp(path, "/sessions/" SID "/cancel"));
    cJSON *payload = cJSON_Parse(body);
    assert(!strcmp(field(payload, "turnId"), "original"));
    assert(cJSON_GetObjectItem(payload, "fence")->valueint == 7);
    assert(operation_id_valid(field(payload, "requestId")));
    cJSON_Delete(payload);
    ++posts;
    if (lose_reply) {
        result->delivery_unknown = true;
        return NULL;
    }
    return cJSON_Parse("{\"state\":\"cancelling\",\"cancelled\":false}");
}

static void stop_cases(void)
{
    wifi_job_t job = {.action="cancel", .session=SID, .text="original", .seq=17, .dispatch_deadline_us=100};
    wifi_result_t result = {0};
    const char *blocked[] = {
        SNAPSHOT("running", "replacement"), SNAPSHOT("completed", "original"),
        SNAPSHOT("idle", ""), SNAPSHOT("cancelling", "original"), SNAPSHOT("busy", "original"),
        SNAPSHOT("running", ""), SNAPSHOT("read-only", "original"), NULL,
        "{\"session\":{\"id\":\"B\"},\"turn\":{\"state\":\"running\",\"turnId\":\"original\"}}",
        "{\"turn\":{\"state\":\"running\",\"turnId\":\"original\"},\"fence\":7,\"serverTime\":1750000000000}"
    };
    for (size_t i = 0; i < sizeof(blocked) / sizeof(*blocked); ++i) {
        reply = SNAPSHOT("running", "original");
        cJSON_Delete(history(SID, &result));
        unsigned before = read_count;
        reply = blocked[i];
        send_gate = (send_gate_t){.seq = job.seq};
        assert(!process_job(&job, &result) && !posts && read_count == before + 1);
        if (i == 0) assert(!strcmp(result.error, "turn-changed"));
        if (i == 1) assert(!strcmp(result.error, "no-active-turn"));
    }
    reply = SNAPSHOT("waiting-for-input", "original");
    close_during_read = true;
    assert(!process_job(&job, &result) && !posts);
    close_during_read = false;
    send_gate = (send_gate_t){.seq = job.seq};
    now = 100;
    assert(!process_job(&job, &result) && !posts);
    now = 99;
    strcpy(previous_request, "previous");
    cJSON *response = process_job(&job, &result);
    assert(response && posts == 1 && !strcmp(previous_request, "previous"));
    cJSON_Delete(response);
    assert(!process_job(&job, &result) && posts == 1);
    lose_reply = true;
    relay = true;
    send_gate = (send_gate_t){.seq = job.seq};
    assert(!process_job(&job, &result) && posts == 2 && result.delivery_unknown);
    assert(!process_job(&job, &result) && posts == 2);
}

static void page_cases(void)
{
    relay = false;
    wifi_result_t result = {0};
    wifi_job_t job = {.session=SID, .action="browse-history"};
    memset(job.text, 'x', 170);
    reply = SNAPSHOT("running", "original");
    cJSON_Delete(history(SID, &result));
    reply = "{\"message\":{\"text\":\"QA\",\"role\":\"user\"},\"next\":\"abc_9-\",\"fence\":999}";
    cJSON *page = process_job(&job, &result);
    assert(page && strlen(url) == 260 && !strcmp(strstr(url, "browse=") + 7, job.text));
    assert(session_context.fence == 7 && !strcmp(session_context.turn, "original"));
    cJSON_Delete(page);
    const unsigned before = read_count;
    job.text[170] = 'x';
    assert(!process_job(&job, &result) && read_count == before);
    strcpy(job.text, "bad&cursor");
    assert(!process_job(&job, &result) && read_count == before);
    strcpy(job.text, "start");
    const char *invalid[] = {
        "{\"session\":{\"id\":\"B\"},\"message\":null}",
        "{\"sessionId\":\"B\",\"message\":{\"role\":\"user\",\"text\":\"wrong\"}}",
        "{\"message\":null,\"next\":\"start\"}", "{\"message\":null,\"next\":\"a&b\"}",
        "{\"message\":{\"role\":\"assistant\"}}", "{\"messages\":[]}"
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        reply = invalid[i];
        assert(!process_job(&job, &result));
    }
    reply = "{\"message\":null,\"next\":null}";
    page = process_job(&job, &result);
    assert(page);
    cJSON_Delete(page);
    reply = NULL;
    assert(!process_job(&job, &result) && !session_context_ready(SID));
    strcpy(job.action, "read-more");
    relay = relay_message_expansion = true;
    reply = "{\"session\":{\"id\":\"B\"}}";
    assert(!process_job(&job, &result));
    reply = "{\"messages\":[]}";
    page = process_job(&job, &result);
    assert(page && strstr(url, "?expand=start"));
    cJSON_Delete(page);
    strcpy(job.action, "list");
    assert(!process_job(&job, &result));
}

int main(void)
{
    strcpy(settings.address, "192.168.100.100");
    settings.port = 65535;
    stop_cases();
    page_cases();
    puts("PASS turn-bound stop, expiry, duplicate, lost reply, history cursor, isolation and access loss");
}
