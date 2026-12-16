#include <assert.h>
#include <stdio.h>
#include "cJSON.h"
#include "workstation_send.h"
#include "agent_link_session.h"

#define REQUEST "1750000000000-0123456789abcdef0123456789abcdef"
#define OTHER "1750000000001-0123456789abcdef0123456789abcdef"
typedef uint32_t TickType_t;
static unsigned receipt_seq, receipt_checks, last_receipt_check, waiting_for, lookups;
static bool waiting_usb_send, waiting_usb_receipt, waiting_mutation, waiting_stop;
static bool capture_active, studio_transcript_pending, showing_history = true;
static char receipt_session[33], receipt_request[REQUEST_ID_CAPACITY], draft[1024];
static char session[33] = "a", waiting_session[33] = "a";
static const char *event;
#define xTaskGetTickCount() 100
#define pdMS_TO_TICKS(t) (t)
#define pairing_active() false
#define monitor_session(s) ((void)0)
#define status(name, detail) (event = (name))
#define board_screen_status status

static bool request_audio(const char *action, const char *text, void *pcm, size_t bytes, bool quiet, void *stream)
{
    assert(!strcmp(action, "receipt") && !strcmp(text, REQUEST) && quiet);
    ++lookups;
    return true;
}
#include "usb_receipt.inc"

static void receive(const char *id, bool recorded, const char *state)
{
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "requestId", id);
    cJSON_AddBoolToObject(data, "recorded", recorded);
    cJSON_AddStringToObject(data, "state", state);
    usb_receipt(data);
    cJSON_Delete(data);
}

int main(void)
{
    for (int accepted = 0; accepted < 2; ++accepted) {
        strcpy(draft, "local draft");
        waiting_usb_receipt = false;
        waiting_usb_send = true;
        waiting_for = 17;
        receive(REQUEST, false, "unknown");
        finish_usb_request("ok");
        assert(!waiting_usb_send && receipt_seq == 17 && !strcmp(receipt_request, REQUEST));
        assert(!strcmp(event, "send-unconfirmed"));
        waiting_for = lookups = 0;
        poll_receipt(5099);
        assert(!lookups);
        for (unsigned i = 1; i <= 6; ++i) poll_receipt(100 + i * 5000);
        assert(lookups == 4);
        waiting_usb_receipt = true;
        receive(OTHER, true, "accepted");
        receive(REQUEST, false, "accepted");
        receive(REQUEST, true, "unknown");
        strcpy(waiting_session, "b");
        receive(REQUEST, true, "accepted");
        assert(receipt_seq && !strcmp(draft, "local draft"));
        strcpy(waiting_session, "a");
        receive(REQUEST, true, accepted ? "accepted" : "failed");
        assert(!receipt_seq && !receipt_request[0] && (accepted ? !draft[0] : !!draft[0]));
        assert(!strcmp(event, accepted ? "receipt-accepted" : "receipt-rejected"));
    }
    waiting_usb_receipt = false;
    waiting_usb_send = true;
    waiting_for = 99;
    strcpy(draft, "ambiguous");
    finish_usb_request("disconnected");
    waiting_for = 0;
    poll_receipt(10000);
    assert(receipt_seq == 99 && !receipt_request[0] && lookups == 4 && draft[0]);
    puts("PASS USB original receipt ID, lookup limits, lost or mismatched acknowledgement, no replay");
}
