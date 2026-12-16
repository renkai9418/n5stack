#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

#define BOARD_OPUS_FRAME_MS 60
#define BOARD_OPUS_MAX_PACKETS ((8000 + BOARD_OPUS_FRAME_MS - 1) / BOARD_OPUS_FRAME_MS)
#define BOARD_OPUS_MAX_PACKET 512

typedef struct {
    uint16_t bytes;
    uint8_t data[BOARD_OPUS_MAX_PACKET];
} board_opus_packet_t;

typedef struct board_voice_stream {
    atomic_uint owners;
    atomic_uint published;
    atomic_bool finished;
    atomic_bool cancelled;
    bool complete;
    unsigned samples;
    board_opus_packet_t packets[BOARD_OPUS_MAX_PACKETS];
} board_voice_stream_t;

board_voice_stream_t *board_voice_stream_create(void);
board_voice_stream_t *board_note_stream_create(void);
void board_voice_stream_retain(board_voice_stream_t *stream);
void board_voice_stream_release(board_voice_stream_t *stream);
