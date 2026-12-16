#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "agent_link_choice.h"
#include "agent_link_session.h"
#include "workstation_send.h"

#define BOARD_ANSWER_MAX_BYTES 768
#define ID "0123456789abcdef01234567"
#define APPROVAL "{\"id\":\"" ID "\",\"promptKind\":\"approval\",\"question\":\"QA\",\"options\":" \
    "[{\"label\":\"批准一次\"},{\"label\":\"拒绝\"},{\"label\":\"取消请求\"}]}"
#define ASK "{\"id\":\"" ID "\",\"question\":\"QA\",\"allowText\":true,\"options\":[{\"label\":\"A\"}]}"

typedef struct { unsigned seq; const char *session, *text; int64_t dispatch_deadline_us; } wifi_job_t;
typedef struct { char error[96]; bool delivery_unknown; } wifi_result_t;
static choice_guard_t choices;
static atomic_uint choice_seq;
static int posts, reads, expected_option;
static const char *reply, *snapshot, *turn, *state, *last;
static double fence;
static int64_t now;
static unsigned waiting_for;
static bool waiting_transcript, waiting_stop, waiting_choice, waiting_wifi, waiting_wifi_poll;
static bool waiting_usb_send, waiting_wifi_send, waiting_mutation;
static char deferred_wifi_choice[48];
static int64_t deferred_choice_us;
static bool showing_history = true, capture_active, studio_transcript_pending;
static const char *deferred_wifi_command;
static char deferred_wifi_session[33];
static bool connected = true;
#define board_screen_is_awake() true
#define board_screen_agent_visible() true
#define board_wifi_configured() true
#define board_wifi_online() connected
static int requests, stops;
static char session[] = "abc";
static unsigned ticket = 1, deferred_stop_ticket;
static int64_t deferred_stop_us;
static unsigned board_screen_stop_target(const char *id, char *out, size_t capacity)
{
    assert(!strcmp(id, session) && capacity >= 5);
    strcpy(out, "turn");
    return ticket;
}
static bool request(const char *action, const char *text)
{
    if (!strcmp(action, "cancel")) {
        assert(!strcmp(text, "turn"));
        ++stops;
        waiting_stop = true;
        waiting_for = 1;
        return true;
    }
    assert(!strcmp(action, "choice") && !strcmp(text, "00000001:a"));
    ++requests;
    waiting_choice = true;
    return true;
}
static void status(const char *name, const char *detail) { (void)detail; last = name; }
#define board_wifi_close_send(seq, id) false
#define release_audio() ((void)0)
#define send_unconfirmed(seq, id) abort()
#define monitor_session(session) ((void)0)
#define esp_timer_get_time() now

static cJSON *history(const char *session, wifi_result_t *result)
{
    (void)result;
    ++reads;
    cJSON *c = cJSON_Parse(snapshot);
    choice_observe(&choices, c, state, session, turn, fence, 1700000000000LL);
    return c;
}

static cJSON *call_mutation(const char *path, const char *body, wifi_result_t *result)
{
    ++posts;
    assert(!strcmp(path, "/sessions/abc/choice"));
    cJSON *request = cJSON_Parse(body);
    assert(!strcmp(choice_string(request, "choiceId"), ID));
    assert(cJSON_GetObjectItem(request, "fence")->valuedouble == 4);
    if (expected_option < 0) assert(!strcmp(choice_string(request, "text"), "QA"));
    else assert(cJSON_GetObjectItem(request, "option")->valueint == expected_option);
    cJSON_Delete(request);
    if (!reply) result->delivery_unknown = true;
    return reply ? cJSON_Parse(reply) : NULL;
}

#include "choice.inc"

static wifi_job_t start(bool ask)
{
    choice_forget(&choices);
    choices = (choice_guard_t){0};
    turn = "turn";
    state = ask ? "waiting-for-input" : "waiting-on-workstation";
    snapshot = ask ? ASK : APPROVAL;
    fence = 4;
    cJSON_Delete(history("abc", NULL));
    assert(!strcmp(choices.ticket, "00000001"));
    waiting_for = choice_seq = 42;
    waiting_choice = waiting_wifi = waiting_mutation = true;
    now = posts = reads = 0;
    reply = "{\"accepted\":true}";
    return (wifi_job_t){42, "abc", "00000001:a", 1000};
}

int main(void)
{
    wifi_result_t result = {0};
    waiting_for = 17;
    waiting_wifi_poll = true;
    screen_stop(ticket, now);
    assert(!stops && !strcmp(deferred_wifi_command, "cancel"));
    deferred_wifi_command = NULL;
    ++ticket;
    waiting_for = 0;
    screen_stop(deferred_stop_ticket, deferred_stop_us);
    assert(!stops && !strcmp(last, "stop-skipped"));
    now = 10000000;
    screen_stop(ticket, 0);
    assert(!stops);
    screen_stop(ticket, now);
    screen_stop(ticket, now);
    assert(stops == 1);
    expire_request();
    assert(!waiting_stop);
    waiting_for = 16;
    deferred_wifi_command = "confirm";
    expire_request();
    assert(!deferred_wifi_command && !strcmp(last, "send-rejected"));
    now = 0;
    waiting_for = 17;
    waiting_wifi_poll = true;
    screen_choice("00000001:a", 0);
    screen_choice("00000001:2", 0);
    assert(!requests && !strcmp(deferred_wifi_choice, "00000001:a"));
    expire_request();
    assert(!deferred_wifi_choice[0] && !strcmp(last, "choice-rejected"));
    connected = false;
    screen_choice("00000001:a", 0);
    assert(!requests && !strcmp(last, "choice-rejected"));
    connected = true;
    now = 10000000;
    screen_choice("00000001:a", 0);
    assert(!requests);
    screen_choice("00000001:a", now);
    screen_choice("00000001:a", now);
    assert(requests == 1);

    for (int i = 0; i < 10; ++i) {
        wifi_job_t job = start(false);
        switch (i) {
            case 0: job.session = "other"; break;
            case 1: job.text = "00000001:0"; break;
            case 2: job.text = "00000001:tQA"; break;
            case 3: job.text = ID ":a"; break;
            case 4: turn = "changed"; break;
            case 5: ++fence; break;
            case 6: snapshot = "{}"; break;
            case 7: snapshot = ASK; state = "waiting-for-input"; break;
            case 8: now = 1000; break;
            case 9: expire_request(); assert(!strcmp(last, "choice-rejected")); break;
        }
        assert(!submit_choice_job(&job, &result) && !posts);
    }
    for (int i = 0; i < 9; ++i) {
        wifi_job_t job = start(false);
        cJSON *c = cJSON_Parse(APPROVAL);
        if (i == 0) cJSON_SetValuestring(cJSON_GetObjectItem(c, "question"), "Changed");
        if (i == 1) cJSON_SetValuestring(cJSON_GetObjectItem(c, "id"), "aaaaaaaaaaaaaaaaaaaaaaaa");
        if (i == 2) cJSON_AddBoolToObject(c, "allowText", true);
        if (i == 3) cJSON_AddNumberToObject(c, "expiresAt", 1699999999999LL);
        if (i == 4) cJSON_AddStringToObject(c, CHOICE_TICKET, "00000001");
        if (i == 5) cJSON_SetValuestring(cJSON_GetObjectItem(c, "promptKind"), "unknown");
        if (i == 6) cJSON_DeleteItemFromObject(c, "promptKind");
        if (i == 7) cJSON_SetValuestring(cJSON_GetObjectItem(cJSON_GetArrayItem(
            cJSON_GetObjectItem(c, "options"), 1), "label"), "Approve once");
        if (i == 8) cJSON_AddStringToObject(c, "scope", "session");
        char *edited = cJSON_PrintUnformatted(c);
        snapshot = edited;
        assert(!submit_choice_job(&job, &result) && !posts);
        cJSON_free(edited);
        cJSON_Delete(c);
    }
    cJSON *modern = cJSON_Parse(APPROVAL);
    cJSON *options = cJSON_GetObjectItemCaseSensitive(modern, "options");
    cJSON *grant = cJSON_AddStringToObject(cJSON_GetArrayItem(options, 0), "action", "accept");
    cJSON_AddStringToObject(cJSON_GetArrayItem(options, 1), "action", "decline");
    cJSON_AddStringToObject(cJSON_GetArrayItem(options, 2), "action", "cancel");
    assert(choice_supported(modern, "waiting-on-workstation", 1700000000000LL));
    cJSON_SetValuestring(grant, "acceptForSession");
    assert(!choice_supported(modern, "waiting-on-workstation", 1700000000000LL));
    cJSON_Delete(modern);

    const char *forms[] = {"00000001:a", "00000001:1", "00000001:2", "00000001:0", "00000001:tQA", ID ":tQA"};
    for (int i = 0; i < 6; ++i) {
        wifi_job_t job = start(i >= 3);
        job.text = forms[i];
        expected_option = i < 3 ? i : i == 3 ? 0 : -1;
        cJSON *receipt = submit_choice_job(&job, &result);
        assert(receipt && posts == 1 && reads == 1);
        cJSON_Delete(receipt);
        cJSON_Delete(history("abc", NULL));
        assert(!submit_choice_job(&job, &result) && posts == 1);
    }
    const char *bad[] = {NULL, "{}", "{\"accepted\":1}", "{\"accepted\":false}", "{\"accepted\":true,\"error\":\"bad\"}",
        "{\"accepted\":true,\"accepted\":false}"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        wifi_job_t job = start(false);
        expected_option = 0;
        reply = bad[i];
        result = (wifi_result_t){0};
        assert(!submit_choice_job(&job, &result) && posts == 1 && result.delivery_unknown == (i != 3));
        expire_request();
        assert(!strcmp(last, "choice-unconfirmed"));
        cJSON_Delete(history("abc", NULL));
        assert(!!choices.shown == (i == 3) && posts == 1);
    }
    choice_forget(&choices);
    puts("PASS stop ticket, deferred confirm timeout, choice preflight, stale, expiry, duplicate, receipt and serial guards");
}
