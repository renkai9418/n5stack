// Exercise the firmware packet loop, including release and codec padding.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "note_boundary.h"

#define BOARD_AUDIO_RATE 16000
#define MIC_CHUNK_BYTES 640
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_SIZE, ESP_AUDIO_ERR_OK = 0,
       ESP_OPUS_ENC_FRAME_DURATION_60_MS, ESP_OPUS_ENC_APPLICATION_VOIP };
typedef struct {
    int sample_rate, channel, bits_per_sample, bitrate, frame_duration, application_mode, complexity;
} esp_opus_enc_config_t;
typedef struct { uint8_t *buffer; size_t len; } esp_audio_enc_in_frame_t;
typedef struct { uint8_t *buffer; size_t len, encoded_bytes; } esp_audio_enc_out_frame_t;
static atomic_bool released;
static unsigned captured, last_loud_frame, stop;
static int read_microphone(int16_t *pcm, size_t bytes)
{
    const unsigned frame = 1 + captured / BOARD_OPUS_FRAME_SAMPLES;
    int level = frame >= 98 && frame <= last_loud_frame ? 400 : (last_loud_frame ? 64 : 8);
    for (size_t i = 0; i < bytes / 2; ++i) pcm[i] = i % 2 ? level : -level;
    captured += bytes / 2;
    if (captured == stop) atomic_store(&released, true);
    return ESP_OK;
}
#define esp_opus_enc_open(c,n,e) ESP_AUDIO_ERR_OK
#define esp_opus_enc_close(e) ((void)0)
static int esp_opus_enc_process(void *encoder, esp_audio_enc_in_frame_t *in, esp_audio_enc_out_frame_t *out)
{
    assert(in->len == 2 * BOARD_OPUS_FRAME_SAMPLES);
    out->encoded_bytes = 1;
    return ESP_AUDIO_ERR_OK;
}
#include "note_capture.inc"

static void check(bool note, bool continuation, unsigned loud, unsigned release, unsigned expected, unsigned packets)
{
    board_voice_stream_t s = {0};
    captured = 0;
    last_loud_frame = loud;
    stop = release;
    atomic_store(&released, false);
    assert(record_opus(&s, 2 * 128000, note, continuation) == ESP_OK);
    assert(s.samples == expected && captured == expected && s.published == packets);
    assert(s.steady_noise == (note && !loud && expected >= BOARD_AUDIO_RATE));
    assert(s.encoded_samples == (note ? board_note_encoded_samples(expected) : expected));
    assert(s.encoded_samples <= 128000);
}

int main(void)
{
    check(true, false, 0, 0, 76800, 81);
    check(true, true, 0, 0, 96000, 101);
    check(true, false, 1, 0, 96000, 101);
    check(true, false, 104, 0, 110 * 960, 111);
    check(true, false, 150, 0, 132 * 960, 133);
    check(true, false, 150, 96000 + 320, 96320, 101);
    check(true, false, 0, 320, 320, 5);
    check(false, false, 0, 0, 128000, 134);
    puts("PASS note capture pause, hard limit, release guard and Agent Link");
}
