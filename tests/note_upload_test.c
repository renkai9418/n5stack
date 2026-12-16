#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "note_buffer.h"
#include "note_drafts.h"

typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_NO_MEM };
typedef struct { int error; } recording_result_t;
typedef bool (*board_voice_segment_fn)(board_voice_stream_t *);
#define BOARD_AUDIO_RATE 16000
#define BOARD_AUDIO_MAX_BYTES (BOARD_AUDIO_RATE * 16)
static atomic_bool released;
static bool capture_active, online, busy, configured = true;
static unsigned allocated, count, stop_at, pending, uploads;
static int64_t now;
static size_t available;
static board_voice_stream_t *worker;
static note_book_t drafts;
static char last[64], reason[64];

static void status(const char *name, const char *detail)
{
    strcpy(last, name);
    strcpy(reason, detail ? detail : "");
}
static bool board_screen_note_append(const char *text) { return note_append(&drafts, text, malloc); }
static void board_mic_end(void) { released = true; }
static int open_microphone(void) { return 0; }
static void close_microphone(void) {}
static int record_opus(board_voice_stream_t *stream, size_t bytes);
static bool board_studio_transcribe_note(board_voice_stream_t *stream, unsigned id)
{
    if (busy) return false;
    assert(!worker && online);
    worker = stream;
    board_voice_stream_retain(worker);
    pending = id;
    ++uploads;
    return true;
}
static bool board_wifi_online(void) { return online; }
#define board_studio_voice_configured() configured
static int64_t esp_timer_get_time(void) { return now; }
#define heap_caps_get_free_size(flags) available
#define heap_caps_calloc(n, bytes, flags) (++allocated, calloc(n, bytes))
static void free_stream(void *p) { assert(allocated); --allocated; free(p); }
#define free(p) free_stream(p)
#include "note_upload.inc"
#undef free

static void start(void)
{
    assert(!note_active && !worker && !allocated && !note_count(&note_buffer));
    while (drafts.count) note_remove(&drafts);
    assert(note_begin(&drafts));
    online = capture_active = note_active = true;
    busy = released = false;
    available = 8U * 1024 * 1024;
    note_error[0] = 0;
    memset(&note_upload, 0, sizeof(note_upload));
    uploads = count = stop_at = 0;
}

static void respond(const char *error)
{
    assert(worker && pending);
    studio_result_t result = {.kind = STUDIO_NOTE, .note_job = pending};
    if (error) strcpy(result.error, error);
    else {
        char text[16];
        snprintf(text, sizeof(text), "%u", worker->packets[0].bytes);
        result.data = cJSON_CreateObject();
        cJSON_AddStringToObject(result.data, "transcript", text);
    }
    board_voice_stream_release(worker);
    worker = NULL;
    pending = 0;
    note_result(&result);
    note_result(&result); // delayed duplicate from the same attempt
    cJSON_Delete(result.data);
}

static void segment(unsigned number)
{
    board_voice_stream_t *s = board_note_stream_create();
    assert(s && submit_note_segment(s));
    s->packets[0].bytes = number;
    s->complete = true;
    s->samples = NOTE_SEGMENT_BYTES / 2;
    atomic_store(&s->finished, true);
    board_voice_stream_release(s);
    poll_note();
}

static int record_opus(board_voice_stream_t *s, size_t bytes)
{
    assert(bytes == 192000 && note_head(&note_buffer));
    s->samples = bytes / 2;
    s->packets[0].bytes = ++count;
    now += 6000000;
    poll_note();
    if (stop_at) {
        if (worker && worker != s) respond(NULL);
        poll_note();
        if (count == stop_at) board_mic_end();
    }
    return ESP_OK;
}

static void drain(unsigned first, unsigned end)
{
    for (unsigned i = first; i <= end; ++i) {
        poll_note();
        assert(worker && worker->packets[0].bytes == i);
        respond(NULL);
    }
    poll_note();
    assert(!note_active && !allocated && !note_count(&note_buffer));
}

int main(void)
{
    start();
    segment(1); respond(NULL);
    segment(2); respond(NULL);
    segment(3); online = false; respond("wifi-offline");
    for (int i = 4; i <= 10; ++i) segment(i);
    assert(note_count(&note_buffer) == 8 && note_upload.buffering && !released);
    assert(!strcmp(note_current(&drafts)->text, "1\n2"));
    online = busy = true;
    now += 50000000;
    poll_note();
    assert(!worker && note_active);
    busy = false;
    now += 250000;
    poll_note();
    assert(worker && worker->packets[0].bytes == 3);
    unsigned stale = pending;
    respond("cloud-audio-interrupted");
    now += 2000000;
    poll_note();
    note_result(&(studio_result_t){.note_job = stale});
    assert(worker && worker->packets[0].bytes == 3 && note_upload.in_flight == pending);
    handle_recording((recording_result_t){0});
    drain(3, 10);
    assert(!strcmp(last, "note-complete") && uploads == 12);
    assert(!strcmp(note_current(&drafts)->text, "1\n2\n3\n4\n5\n6\n7\n8\n9\n10"));

    start();
    online = false;
    int err = record_streams(board_note_stream_create(), submit_note_segment);
    assert(err == ESP_ERR_TIMEOUT && count == NOTE_BUFFER_SLOTS);
    handle_recording((recording_result_t){err});
    assert(!strcmp(reason, "note-buffer-full"));
    online = true;
    drain(1, NOTE_BUFFER_SLOTS);
    assert(!strcmp(last, "note-interrupted") && !strcmp(reason, "note-buffer-full"));

    start();
    segment(1); respond(NULL);
    online = false;
    segment(2);
    handle_recording((recording_result_t){0});
    now += NOTE_DRAIN_US;
    poll_note();
    assert(!allocated && !note_active && !strcmp(reason, "note-timeout"));
    assert(!strcmp(note_current(&drafts)->text, "1"));

    start();
    segment(1);
    handle_recording((recording_result_t){0});
    now += NOTE_DRAIN_US;
    poll_note();
    assert(!note_active && allocated == 1 && atomic_load(&worker->cancelled));
    respond(NULL);
    assert(!allocated && !drafts.count);

    start();
    segment(1); respond(NULL);
    segment(2); segment(3);
    respond("device-unauthorized");
    assert(released);
    handle_recording((recording_result_t){0});
    assert(!allocated && !note_active && !strcmp(reason, "device-unauthorized") && uploads == 2);
    assert(!strcmp(note_current(&drafts)->text, "1"));

    start();
    available = NOTE_RESERVE_BYTES;
    assert(!board_note_stream_create());
    handle_recording((recording_result_t){ESP_ERR_NO_MEM});
    assert(!allocated && !note_active && !strcmp(reason, "out-of-memory"));

    start();
    segment(1);
    respond(NULL);
    segment(2);
    note_current(&drafts)->length = NOTE_TEXT_LIMIT;
    respond(NULL);
    handle_recording((recording_result_t){0});
    assert(!allocated && !note_active && !strcmp(reason, "note-space"));
    assert(!strcmp(note_current(&drafts)->text, "1"));

    start();
    online = false;
    board_voice_stream_t *empty = board_note_stream_create();
    empty->complete = true;
    atomic_store(&empty->finished, true);
    assert(submit_note_segment(empty));
    board_voice_stream_release(empty);
    handle_recording((recording_result_t){0});
    poll_note();
    assert(!allocated && !note_active && !uploads && !strcmp(last, "note-complete"));

    unsigned limits[] = {4, 15, 601};
    for (int i = 0; i < 3; ++i) {
        start();
        stop_at = limits[i];
        assert(record_streams(board_note_stream_create(), submit_note_segment) == ESP_OK);
        assert(count == (stop_at > 600 ? 600 : stop_at));
        handle_recording((recording_result_t){0});
        drain(count, count);
        assert(!strcmp(last, "note-complete") && uploads == count);
    }
    note_remove(&drafts);
    printf("PASS note FIFO, retries, stop, capacity, timeout, auth, allocation, 4/15/600 segments (%zu bytes/slot)\n",
        sizeof(board_voice_stream_t));
}
