#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "note_buffer.h"
#include "note_boundary.h"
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
static note_progress_t progress;
static void board_screen_note_progress(note_progress_t p) { progress = p; }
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
static int record_opus(board_voice_stream_t *stream, size_t bytes, bool note, bool continuation);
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
static bool portal;
static bool board_wifi_setup_active(void) { return portal; }
static bool board_wifi_online(void) { return online; }
#define board_studio_voice_configured() configured
static int64_t esp_timer_get_time(void) { return now; }
#define heap_caps_get_free_size(flags) available
#define heap_caps_calloc(n, bytes, flags) (++allocated, calloc(n, bytes))
static void free_stream(void *p) { assert(allocated); --allocated; free(p); }
#define free(p) free_stream(p)
#define MAGEAI_USB_NOTE_QA 1
#include "note_upload.inc"
#undef free
static bool connected;
static unsigned packets;
static unsigned char audio_base64[1025];
#define usb_serial_jtag_is_connected() connected
#define mbedtls_base64_encode(out, limit, n, data, bytes) (*(n) = 0, 0)
#define speech_metrics(result, kind) ((void)0)
static void write_frame(cJSON *frame) { packets++; cJSON_Delete(frame); }
#include "usb_note_qa.inc"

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
    note_upload.progress.draft = ++next_note_draft;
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

static void transcript(const char *text)
{
    assert(worker && pending);
    studio_result_t result = {.kind = STUDIO_NOTE, .note_job = pending, .data = cJSON_CreateObject()};
    cJSON_AddStringToObject(result.data, "transcript", text);
    board_voice_stream_release(worker);
    worker = NULL;
    pending = 0;
    note_result(&result);
    note_result(&result);
    cJSON_Delete(result.data);
}

static void segment(unsigned number)
{
    board_voice_stream_t *s = board_note_stream_create();
    assert(s && submit_note_segment(s));
    s->packets[0].bytes = number;
    s->complete = true;
    s->samples = 96000;
    s->encoded_samples = board_note_encoded_samples(s->samples);
    atomic_store(&s->finished, true);
    board_voice_stream_release(s);
    poll_note();
}

static int record_opus(board_voice_stream_t *s, size_t bytes, bool note, bool continuation)
{
    assert(continuation == (count != 0));
    assert(note && bytes >= 192000 && bytes <= 253440 && note_head(&note_buffer));
    bytes = 192000;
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
    connected = true;
    local_note_command("qa-note-arm");
    assert(local_note_until > now);
    start();
    local_note = true;
    segment(4);
    atomic_store(&note_head(&note_buffer)->published, 7);
    handle_recording((recording_result_t){0});
    connected = false;
    local_note_command("qa-note-get 0 0");
    assert(!worker && !packets && !note_upload.in_flight);
    connected = true;
    local_note_command("qa-note-get 0 0");
    assert(note_upload.in_flight == 1 && packets == 6);
    local_note_command("qa-note-get 2 6");
    assert(packets == 6);
    local_note_command("qa-note-get 1 6");
    assert(packets == 7);
    local_note_command("qa-note-reply {\"job\":1,\"audioSamples\":42,\"transcript\":\"wrong\"}");
    assert(note_upload.in_flight && !worker);
    now += NOTE_DRAIN_US;
    poll_note();
    assert(progress.paused && !note_upload.in_flight && !uploads);
    resume_note();
    local_note_command("qa-note-get 0 0");
    local_note_command("qa-note-reply {\"job\":1,\"audioSamples\":96320,\"transcript\":\"stale\"}");
    assert(note_upload.in_flight == 2);
    const char *reply = "qa-note-reply {\"job\":2,\"audioSamples\":96320,\"transcript\":\"local\"}";
    local_note_command(reply);
    local_note_command(reply);
    poll_note();
    assert(!note_active && !local_note && !uploads && !strcmp(note_current(&drafts)->text, "local"));
    puts("PASS USB note opt-in, disconnect, replay, sample count, timeout, no cloud fallback");
    note_boundary_t boundary = {0};
    int16_t speech[960], quiet[960] = {0};
    for (unsigned i = 0; i < 960; ++i) speech[i] = i % 2 ? 900 : -900;
    assert(!note_end_frame(&boundary, 1, quiet, 960));
    for (unsigned i = 0; i < 960; ++i) quiet[i] = i % 2 ? 36 : -36;
    for (unsigned i = 2; i < 80; ++i) assert(!note_end_frame(&boundary, i, quiet, 960));
    assert(note_end_frame(&boundary, 80, quiet, 960));
    assert(note_steady_noise(&boundary, 76800));
    note_boundary_t soft = boundary;
    for (unsigned i = 0; i < 960; ++i) quiet[i] = i % 2 ? 42 : -42;
    note_end_frame(&soft, 81, quiet, 960);
    assert(!note_steady_noise(&soft, 77760));
    boundary = (note_boundary_t){0};
    for (unsigned i = 0; i < 960; ++i) quiet[i] = i % 2 ? 65 : -65;
    for (unsigned i = 1; i < 100; ++i) assert(!note_end_frame(&boundary, i, quiet, 960));
    assert(note_end_frame(&boundary, 100, quiet, 960));
    for (unsigned i = 100; i <= 112; ++i) assert(!note_end_frame(&boundary, i, speech, 960));
    for (unsigned i = 113; i < 118; ++i) assert(!note_end_frame(&boundary, i, quiet, 960));
    assert(note_end_frame(&boundary, 118, quiet, 960));
    assert(!note_end_frame(&boundary, 131, speech, 960));
    assert(note_end_frame(&boundary, 132, speech, 960));
    assert(board_note_encoded_samples(132 * 960) == 127040);
    assert(!note_steady_noise(&boundary, 126720));
    note_boundary_t background = {0};
    for (unsigned i = 0; i < 960; ++i) quiet[i] = i % 2 ? 18 : -18;
    for (unsigned i = 1; i <= 49; ++i) note_end_frame(&background, i, quiet, 960);
    assert(note_steady_noise(&background, 47040));
    assert(!note_steady_noise(&background, 4800));
    note_end_frame(&background, 50, speech, 320);
    assert(!note_steady_noise(&background, 47360));
    start();
    segment(1); worker->steady_noise = true; transcript("我.");
    segment(2); transcript("我.");
    handle_recording((recording_result_t){0});
    assert(progress.silent == 1 && progress.converted == 1 && !strcmp(note_current(&drafts)->text, "我."));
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
    assert(allocated == 1 && note_active && !strcmp(reason, "note-timeout"));
    assert(!strcmp(note_current(&drafts)->text, "1"));
    assert(progress.paused && progress.can_retry && progress.pending == 1 && progress.converted == 1);
    control_note(progress.draft - 1, true);
    now += 600000000LL;
    poll_note();
    assert(allocated == 1 && !worker && note_active);
    online = true;
    drain(2, 2);
    assert(!strcmp(note_current(&drafts)->text, "1\n2"));

    start();
    segment(1);
    handle_recording((recording_result_t){0});
    now += NOTE_DRAIN_US;
    poll_note();
    assert(note_active && progress.paused && progress.waiting_reply && allocated == 1 && !atomic_load(&worker->cancelled));
    control_note(progress.draft, false);
    assert(progress.paused && worker && !atomic_load(&worker->cancelled));
    assert(!strcmp(reason, "note-awaiting-reply") && !progress.failed);
    respond(NULL);
    poll_note();
    assert(!note_active && !allocated && !strcmp(note_current(&drafts)->text, "1"));

    // Reproduce the Y2 queue with nine segments and a late first reply during setup.
    start();
    for (unsigned i = 1; i <= 9; ++i) segment(i);
    handle_recording((recording_result_t){0});
    now += NOTE_DRAIN_US;
    poll_note();
    assert(progress.waiting_reply && progress.pending == 9 && !progress.converted && uploads == 1);
    portal = true;
    respond(NULL);
    poll_note();
    assert(!worker && allocated == 8 && progress.paused && progress.converted == 1);
    assert(!progress.waiting_reply && progress.pending == 8 && uploads == 1);
    portal = false;
    online = false;
    poll_note();
    assert(!worker && allocated == 8);
    online = true;
    drain(2, 9);
    assert(uploads == 9 && !strcmp(note_current(&drafts)->text, "1\n2\n3\n4\n5\n6\n7\n8\n9"));

    start();
    busy = true;
    segment(1);
    handle_recording((recording_result_t){0});
    now += NOTE_DRAIN_US;
    poll_note();
    assert(note_active && progress.paused && allocated == 1 && !worker);
    assert(!strcmp(reason, "note-upload-delayed"));
    busy = false;
    portal = true;
    control_note(progress.draft, false);
    poll_note();
    assert(progress.paused && !worker && allocated == 1);
    portal = false;
    poll_note();
    assert(!progress.paused && worker);
    drain(1, 1);

    start();
    segment(1);
    handle_recording((recording_result_t){0});
    now += NOTE_DRAIN_US;
    poll_note();
    assert(note_active && allocated == 1 && progress.paused);
    control_note(progress.draft, true);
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
    assert(allocated == 2 && note_active && progress.paused && !progress.can_retry && uploads == 2);
    control_note(progress.draft, false);
    poll_note();
    assert(!worker && allocated == 2);
    control_note(progress.draft, true);
    poll_note();
    assert(!allocated && !note_active && !strcmp(reason, "note-discarded"));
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
    assert(allocated && note_active && progress.paused && !progress.can_retry);
    control_note(progress.draft, true);
    poll_note();
    assert(!allocated && !note_active);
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

    start();
    segment(1); respond(NULL);
    segment(2);
    studio_result_t blank = {.kind = STUDIO_NOTE, .note_job = pending, .data = cJSON_CreateObject()};
    cJSON_AddStringToObject(blank.data, "transcript", "");
    board_voice_stream_release(worker);
    worker = NULL;
    note_result(&blank);
    cJSON_Delete(blank.data);
    segment(3); respond(NULL);
    handle_recording((recording_result_t){0});
    assert(!note_active && !allocated && progress.empty == 1 && progress.converted == 2);
    assert(!strcmp(note_current(&drafts)->text, "1\n3") && !strcmp(reason, "note-empty-segment"));

    start();
    segment(1); transcript("。");
    assert(!drafts.count && !note_upload.bytes);
    segment(2); transcript("测测输音。");
    segment(3); transcript("中文测试录音。");
    segment(4); transcript(".");
    handle_recording((recording_result_t){0});
    assert(!note_active && !allocated && progress.punctuation == 2 && progress.converted == 2);
    assert(!progress.silent && !progress.empty && !strcmp(last, "note-complete"));
    assert(!strcmp(note_current(&drafts)->text, "测测输音。\n中文测试录音。"));
    assert(note_upload.bytes == 37);

    start();
    segment(1); transcript(" \t… …！？　。\n");
    segment(2); transcript("...");
    handle_recording((recording_result_t){0});
    assert(!note_active && !allocated && progress.punctuation == 2 && !drafts.count);
    assert(!note_punctuation_only("3.14"));
    assert(!note_punctuation_only("C++"));
    assert(!note_punctuation_only("…对。"));
    assert(!note_punctuation_only("OK?"));
    assert(!note_punctuation_only("👍"));

    // The proxy reports decoded samples on new installations. A short
    // response can never consume the head, even if it carries text.
    start();
    segment(1);
    handle_recording((recording_result_t){0});
    studio_result_t mismatch = {.kind = STUDIO_NOTE, .note_job = pending,
        .data = cJSON_Parse("{\"transcript\":\"incomplete\",\"audioSamples\":4800}")};
    board_voice_stream_release(worker);
    worker = NULL;
    note_result(&mismatch);
    assert(progress.paused && !progress.waiting_reply && progress.pending == 1 && !drafts.count);
    control_note(progress.draft, false);
    poll_note();
    note_result(&mismatch);
    cJSON_Delete(mismatch.data);
    assert(worker && !drafts.count && progress.pending == 1);
    studio_result_t full = {.kind = STUDIO_NOTE, .note_job = pending,
        .data = cJSON_Parse("{\"transcript\":\"full\",\"audioSamples\":96320}")};
    board_voice_stream_release(worker);
    worker = NULL;
    note_result(&full);
    note_result(&full);
    cJSON_Delete(full.data);
    poll_note();
    assert(!note_active && !allocated && !strcmp(note_current(&drafts)->text, "full"));

    start();
    segment(1);
    studio_result_t silent = {.kind = STUDIO_NOTE, .note_job = pending,
        .data = cJSON_Parse("{\"transcript\":\"\",\"audioSamples\":96320,\"speechResult\":\"silent\"}")};
    board_voice_stream_release(worker);
    worker = NULL;
    note_result(&silent);
    cJSON_Delete(silent.data);
    segment(2); respond(NULL);
    handle_recording((recording_result_t){0});
    assert(!note_active && !allocated && progress.empty == 0 && progress.silent == 1);
    assert(!strcmp(note_current(&drafts)->text, "2") && !strcmp(last, "note-complete"));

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
    printf("PASS note FIFO, retries, stop, capacity, timeout, auth, silence, sample mismatch, allocation, 4/15/600 segments (%zu bytes/slot)\n",
        sizeof(board_voice_stream_t));
}
