#pragma once

#include <stddef.h>
#include "es3c40p_voice.h"

// One microphone producer, one main-loop consumer. Each occupied slot retains
// its stream through all upload attempts, including the head while in flight.
#define NOTE_BUFFER_SLOTS 16U
#define NOTE_RESERVE_BYTES (512U * 1024U)
#define NOTE_DRAIN_US 30000000LL

typedef struct {
    board_voice_stream_t *slots[NOTE_BUFFER_SLOTS];
    atomic_uint written, read;
} note_buffer_t;

static inline unsigned note_count(const note_buffer_t *buffer)
{
    return atomic_load(&buffer->written) - atomic_load(&buffer->read);
}

static inline bool note_enqueue(note_buffer_t *buffer, board_voice_stream_t *stream)
{
    const unsigned index = atomic_load(&buffer->written);
    if (index - atomic_load(&buffer->read) >= NOTE_BUFFER_SLOTS) return false;
    board_voice_stream_retain(stream);
    buffer->slots[index % NOTE_BUFFER_SLOTS] = stream;
    atomic_store(&buffer->written, index + 1);
    return true;
}

static inline board_voice_stream_t *note_head(const note_buffer_t *buffer)
{
    const unsigned index = atomic_load(&buffer->read);
    return index == atomic_load(&buffer->written) ? NULL : buffer->slots[index % NOTE_BUFFER_SLOTS];
}

static inline void note_pop(note_buffer_t *buffer)
{
    const unsigned index = atomic_load(&buffer->read);
    board_voice_stream_release(buffer->slots[index % NOTE_BUFFER_SLOTS]);
    buffer->slots[index % NOTE_BUFFER_SLOTS] = NULL;
    atomic_store(&buffer->read, index + 1);
}
