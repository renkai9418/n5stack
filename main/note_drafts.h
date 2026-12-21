#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define NOTE_TEXT_LIMIT (64 * 1024)
#define NOTE_DRAFT_LIMIT 5

typedef struct {
    char *text;
    size_t length;
    unsigned page, characters;
    unsigned converted, empty, silent;
    bool interrupted;
} note_draft_t;

// Only accessed under the LVGL lock. The slot after the last draft is reserved
// for a recording until the first non-empty transcript arrives.
typedef struct {
    note_draft_t drafts[NOTE_DRAFT_LIMIT];
    unsigned count;
    unsigned selected;
} note_book_t;

static inline note_draft_t *note_current(note_book_t *book)
{
    return &book->drafts[book->selected];
}

static inline bool note_begin(note_book_t *book)
{
    if (book->count >= NOTE_DRAFT_LIMIT) return false;
    book->selected = book->count;
    return true;
}

static inline bool note_append(note_book_t *book, const char *text, void *(*allocate)(size_t))
{
    if (!text[0]) return true;
    note_draft_t *draft = note_current(book);
    const size_t length = strlen(text);
    if (length + (draft->length != 0) > NOTE_TEXT_LIMIT - draft->length) return false;
    if (!draft->text) {
        draft->text = allocate(NOTE_TEXT_LIMIT + 1);
        if (!draft->text) return false;
        ++book->count;
    }
    if (draft->length) draft->text[draft->length++] = '\n';
    memcpy(draft->text + draft->length, text, length + 1);
    draft->length += length;
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p)
        if ((*p & 0xc0) != 0x80 && *p != '\n' && *p != '\r') draft->characters++;
    return true;
}

static inline void note_finish(note_book_t *book, bool interrupted)
{
    note_draft_t *draft = note_current(book);
    if (draft->length) {
        draft->page = 0;
        draft->interrupted = interrupted;
    } else if (book->count) {
        book->selected = book->count - 1;
    }
}

static inline void note_remove(note_book_t *book)
{
    if (book->selected >= book->count) return;
    note_draft_t *draft = note_current(book);
    free(draft->text);
    --book->count;
    memmove(draft, draft + 1, (book->count - book->selected) * sizeof(*draft));
    book->drafts[book->count] = (note_draft_t){0};
    if (book->selected && book->selected == book->count) --book->selected;
}
