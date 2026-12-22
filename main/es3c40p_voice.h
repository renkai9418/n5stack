#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

#define BOARD_OPUS_FRAME_MS 60
#define BOARD_OPUS_MAX_PACKETS ((8000 + BOARD_OPUS_FRAME_MS - 1) / BOARD_OPUS_FRAME_MS)
#define BOARD_OPUS_MAX_PACKET 512
#define BOARD_SPEECH_MIN_SAMPLES 4000U
#define BOARD_OPUS_FRAME_SAMPLES 960U

// Keep the real count for diagnostics and the 60 minute limit. The encoded
// stream includes a short release guard for the encoder tail. A zero-length
// segment stays empty and never creates a synthetic transcription.
static inline unsigned board_note_encoded_samples(unsigned samples)
{
    if (!samples) return 0;
    const unsigned guarded = samples + 320U;
    const unsigned minimum = ((BOARD_SPEECH_MIN_SAMPLES + BOARD_OPUS_FRAME_SAMPLES - 1) /
        BOARD_OPUS_FRAME_SAMPLES) * BOARD_OPUS_FRAME_SAMPLES;
    return guarded < minimum ? minimum : guarded;
}

typedef struct {
    unsigned draft, converted, empty, silent, punctuation, pending, failed;
    bool paused, can_retry, waiting_reply;
} note_progress_t;

typedef struct {
    uint16_t bytes;
    uint8_t data[BOARD_OPUS_MAX_PACKET];
} board_opus_packet_t;

typedef struct board_voice_stream {
    atomic_uint owners;
    atomic_uint published;
    atomic_bool finished;
    atomic_bool cancelled;
    bool complete, steady_noise;
    unsigned samples;
    unsigned encoded_samples;
    board_opus_packet_t packets[BOARD_OPUS_MAX_PACKETS];
} board_voice_stream_t;

board_voice_stream_t *board_voice_stream_create(void);
board_voice_stream_t *board_note_stream_create(void);
void board_voice_stream_retain(board_voice_stream_t *stream);
void board_voice_stream_release(board_voice_stream_t *stream);
