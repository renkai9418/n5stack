#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "note_buffer.h"
static struct { unsigned in_flight, bytes; note_progress_t progress; } note_upload;
static note_buffer_t note_buffer;

#define CONFIG_MAGEAI_DISPLAY_BOARD 1
#define BOARD_ANSWER_MAX_BYTES 768
static unsigned expected_job;
static void write_frame(cJSON *frame)
{
    if (!strcmp(cJSON_GetObjectItem(frame, "type")->valuestring, "note-sample")) {
        assert(cJSON_GetObjectItem(frame, "job")->valueint == expected_job++);
        assert(cJSON_GetObjectItem(frame, "segmentBytes")->valueint == 6);
        assert(!cJSON_GetObjectItem(frame, "transcript"));
    }
    cJSON_Delete(frame);
}
#define board_screen_voice_presented() 0
#define board_wifi_unpaired() false
static int64_t now = 1000;
#define esp_timer_get_time() now
#define note_result(result) abort()
#define board_screen_studio_result(result) abort()

static char draft[1024], event[64], submitted[1024];
static bool answer_recording, studio_transcript_pending, discard_studio_transcript, studio_voice_only;
static bool showing_history = true, capture_active, waiting_wifi_poll, waiting_for;
static const char *deferred_wifi_command;
static bool waiting_stop, waiting_wifi, waiting_usb_send, waiting_transcript;
static unsigned receipt_seq;
#define release_audio() ((void)0)
#define send_unconfirmed(seq, id) (receipt_seq = (seq))
static int sends;
static void status(const char *name, const char *detail)
{
    strcpy(event, name);
}
static bool request(const char *action, const char *text)
{
    assert(!strcmp(action, "send"));
    ++sends;
    strcpy(submitted, text);
    return true;
}
static unsigned deferred_confirm_ticket;
static int64_t deferred_confirm_us;
static char session[33] = "A";
static bool review_valid;
static unsigned discards;
static bool board_screen_draft_action(unsigned ticket, const char *id, const char *text, bool send, bool deferred)
{
    return review_valid && ticket == 17 && !strcmp(id, "A") && !strcmp(text, "replacement");
}
#define board_screen_status status
static void command(const char *line);
#include "agent_voice.inc"

static void command(const char *line)
{
    if (!strcmp(line, "confirm")) confirm();
    else { assert(!strcmp(line, "discard")); ++discards; }
}

static void finish_poll(void)
{
    assert(deferred_wifi_command && !strcmp(deferred_wifi_command, "confirm"));
    waiting_for = waiting_wifi_poll = false;
    deferred_wifi_command = NULL;
    resume_deferred_confirm();
}

static void transcript(const char *text)
{
    slot = (studio_result_t){.kind = STUDIO_VOICE};
    if (text) {
        slot.data = cJSON_CreateObject();
        cJSON_AddStringToObject(slot.data, "transcript", text);
    } else strcpy(slot.error, "voice-connect-failed");
    studio_transcript_pending = true;
    poll_studio();
    assert(!studio_transcript_pending && sends == 0);
}

int main(void)
{
    studio_result_t r = {.kind = STUDIO_NOTE, .data = cJSON_CreateObject(), .http_status = 200};
    cJSON_AddStringToObject(r.data, "transcript", "示例");
    for (unsigned n = 1; n <= NOTE_TRACE_SIZE + 3; ++n) {
        r.note_job = note_upload.in_flight = n;
        speech_metrics(&r, "studio-note-metrics");
    }
    cJSON_Delete(r.data);
    expected_job = 4;
    trace_left = NOTE_TRACE_SIZE;
    while (trace_left) poll_note_trace();
    assert(expected_job == NOTE_TRACE_SIZE + 4);
    strcpy(draft, "original");
    char oversized[1025];
    memset(oversized, 'x', sizeof(oversized) - 1);
    oversized[1024] = 0;
    const char *invalid[] = {NULL, "", "  \r\n", oversized};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        transcript(invalid[i]);
        assert(!strcmp(draft, "original"));
    }
    discard_studio_transcript = true;
    transcript("cancelled");
    assert(!strcmp(draft, "original"));
    answer_recording = true;
    transcript("answer");
    assert(!strcmp(event, "answer-draft-ready") && !strcmp(draft, "original"));
    answer_recording = false;
    transcript("replacement");
    assert(!strcmp(event, "draft-ready") && !strcmp(draft, "replacement"));
    screen_draft_action(true, 17, now);
    screen_draft_action(false, 17, now);
    review_valid = true;
    screen_draft_action(true, 16, now);
    screen_draft_action(false, 17, now - 10000000);
    assert(!discards && !sends);
    screen_draft_action(false, 17, now);
    assert(discards == 1);
    waiting_wifi_poll = waiting_for = true;
    screen_draft_action(true, 17, now);
    review_valid = false;
    finish_poll();
    assert(!sends && !strcmp(event, "send-rejected"));
    review_valid = true;
    waiting_wifi_poll = waiting_for = true;
    screen_draft_action(true, 17, now);
    now += 10000000;
    finish_poll();
    assert(!sends && !strcmp(event, "send-rejected"));
    waiting_wifi_poll = waiting_for = true;
    confirm();
    now += 10000000;
    finish_poll();
    assert(!sends && !strcmp(event, "send-rejected"));
    capture_active = true;
    confirm();
    assert(!sends);
    capture_active = false;
    waiting_wifi_poll = waiting_for = true;
    screen_draft_action(true, 17, now);
    finish_poll();
    assert(sends == 1 && !strcmp(submitted, "replacement") && !strcmp(draft, submitted));
    waiting_for = waiting_usb_send = true;
    reset_link();
    assert(!waiting_for && !waiting_usb_send && receipt_seq && !strcmp(draft, submitted));
    reset_link();
    assert(receipt_seq && !strcmp(draft, submitted));
    cJSON_Delete(studio_metrics);
    puts("PASS Agent Link failed/cancelled re-record, answer isolation, review binding, deferred expiry, explicit send and USB reset");
}
