#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

#define CONFIG_MAGEAI_DISPLAY_BOARD 1
#define BOARD_ANSWER_MAX_BYTES 768
#define write_frame(frame) cJSON_Delete(frame)
#define board_screen_voice_presented() 0
#define board_wifi_unpaired() false
#define esp_timer_get_time() 1000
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
#include "agent_voice.inc"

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
    capture_active = true;
    confirm();
    assert(!sends);
    capture_active = false;
    confirm();
    assert(sends == 1 && !strcmp(submitted, "replacement") && !strcmp(draft, submitted));
    waiting_for = waiting_usb_send = true;
    reset_link();
    assert(!waiting_for && !waiting_usb_send && receipt_seq && !strcmp(draft, submitted));
    reset_link();
    assert(receipt_seq && !strcmp(draft, submitted));
    cJSON_Delete(studio_metrics);
    puts("PASS Agent Link failed/cancelled re-record, answer isolation, explicit send and USB reset");
}
