// Simulate live publication and parse the actual chunked HTTP body on each write.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "es3c40p_voice.h"
#include "cJSON.h"

typedef int esp_http_client_handle_t;
typedef struct { int rssi; } wifi_ap_record_t;
#define ESP_OK 0
#define esp_wifi_sta_get_ap_info(ap) (-1)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static board_voice_stream_t stream;
static int64_t now;
static unsigned sent, writes, stop, fail_on, cancel_on;
static bool ended;
static bool board_wifi_online(void) { return true; }
static int64_t esp_timer_get_time(void) { return now; }
static void vTaskDelay(int ms)
{
    now += ms * 1000;
    if (now % 60000 || stream.finished) return;
    unsigned n = ++stream.published;
    if (n == cancel_on) stream.cancelled = true;
    if (n == stop) stream.finished = true;
}

static int esp_http_client_write(int client, const char *data, int bytes)
{
    assert(!ended);
    if (++writes == fail_on) return -1;
    char *prefix;
    unsigned length = strtoul(data, &prefix, 16);
    assert(length && length <= 1200 && !memcmp(prefix, "\r\n", 2));
    const unsigned char *p = (const unsigned char *)prefix + 2;
    const unsigned char *end = p + length;
    assert(end + 2 <= (const unsigned char *)data + bytes);
    while (p < end) {
        assert(p + 2 <= end);
        unsigned size = p[0] * 256 + p[1];
        p += 2;
        if (!size) {
            assert(p + 4 == end && sent == stop && stream.finished);
            unsigned samples = (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
            assert(samples == stream.encoded_samples);
            p += 4;
            ended = true;
        } else {
            assert(sent < stream.published && size == stream.packets[sent].bytes);
            assert(p + size <= end && !memcmp(stream.packets[sent].data, p, size));
            if (!fail_on && !stream.finished) assert(now - (sent + 1) * 60000LL <= 180000);
            ++sent;
            p += size;
        }
    }
    assert(end + (ended ? 7 : 2) == (const unsigned char *)data + bytes);
    assert(!memcmp(end, "\r\n0\r\n\r\n", ended ? 7 : 2));
    return bytes;
}
#include "note_transport.inc"

static void init(unsigned count, unsigned size)
{
    memset(&stream, 0, sizeof(stream));
    sent = writes = now = cancel_on = fail_on = 0;
    ended = false;
    stop = count;
    stream.complete = true;
    stream.encoded_samples = count * 960;
    for (unsigned i = 0; i < count; ++i) {
        stream.packets[i].bytes = size;
        memset(stream.packets[i].data, i, size);
    }
}

int main(void)
{
    studio_result_t note = {.kind = STUDIO_NOTE}, agent = {.kind = STUDIO_VOICE};
    init(133, 180);
    assert(stream_audio(0, &stream, &note) && ended && writes == 34 && sent == 133);
    init(133, 180);
    assert(stream_audio(0, &stream, &agent) && ended && writes == 133);
    init(7, 512);
    assert(stream_audio(0, &stream, &note) && ended && sent == 7 && now == 420000);
    init(133, 180);
    fail_on = 33;
    assert(!stream_audio(0, &stream, &note) && !ended && note.frames == 125);
    assert(!strcmp(note.error, "cloud-audio-interrupted"));
    // Replay the immutable stream on a fresh request, starting at frame zero.
    sent = writes = fail_on = 0;
    stream.published = stop;
    stream.finished = true;
    int64_t start = now;
    assert(stream_audio(0, &stream, &note) && ended && sent == 133 && now == start);
    init(12, 180);
    cancel_on = 3;
    assert(!stream_audio(0, &stream, &note) && sent == 1 && !ended);
    puts("PASS note stream batching 133 -> 34 writes, release, cancel and replay after 125 frames");
}
