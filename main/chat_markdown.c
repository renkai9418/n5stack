#include "chat_markdown.h"
#include "third_party/md4c/md4c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MARKDOWN_TEXT_LIMIT 16384
#define MARKDOWN_RUN_LIMIT 192
#define MARKDOWN_LIST_DEPTH 8

typedef struct {
    chat_markdown_t message;
    size_t used, text_capacity, run_capacity;
    unsigned trailing_breaks, pending_breaks;
    bool formatted, heading, code_block;
    unsigned quote_depth, strong_depth, code_depth;
    struct { bool ordered; unsigned next; } lists[MARKDOWN_LIST_DEPTH];
    unsigned list_depth;
    struct { char *text; size_t length; } *headers;
    unsigned columns, column, table_rows;
    bool table_head, header_cell;
} markdown_state_t;

static bool append(markdown_state_t *state, chat_markdown_style_t style, const char *text, size_t length)
{
    if (!length) return true;
    chat_markdown_t *message = &state->message;
    const bool merge = message->count && message->runs[message->count - 1].style == style;
    const size_t start = merge ? state->used - 1 : state->used;
    if (length >= MARKDOWN_TEXT_LIMIT - start) return false;
    const size_t needed = start + length + 1;
    if (needed > state->text_capacity) {
        size_t capacity = state->text_capacity ? state->text_capacity : 128;
        while (capacity < needed) capacity *= 2;
        char *buffer = realloc(message->text, capacity);
        if (!buffer) return false;
        message->text = buffer;
        state->text_capacity = capacity;
    }
    if (!merge) {
        if (message->count == MARKDOWN_RUN_LIMIT) return false;
        if (message->count == state->run_capacity) {
            size_t capacity = state->run_capacity ? state->run_capacity * 2 : 8;
            if (capacity > MARKDOWN_RUN_LIMIT) capacity = MARKDOWN_RUN_LIMIT;
            chat_markdown_run_t *runs = realloc(message->runs, capacity * sizeof(*runs));
            if (!runs) return false;
            message->runs = runs;
            state->run_capacity = capacity;
        }
        message->runs[message->count++] = (chat_markdown_run_t){start, style};
    }
    memcpy(message->text + start, text, length);
    message->text[start + length] = '\0';
    state->used = needed;
    size_t trailing = 0;
    while (trailing < length && text[length - trailing - 1] == '\n') ++trailing;
    state->trailing_breaks = trailing == length ? state->trailing_breaks + trailing : trailing;
    return true;
}

static void separate(markdown_state_t *state, unsigned breaks)
{
    if (breaks > state->pending_breaks) state->pending_breaks = breaks;
}

static bool flush_separation(markdown_state_t *state)
{
    const unsigned desired = state->pending_breaks;
    state->pending_breaks = 0;
    return !state->used || state->trailing_breaks >= desired ||
        append(state, CHAT_MD_BODY, "\n\n", desired - state->trailing_breaks);
}

static bool write_text(markdown_state_t *state, chat_markdown_style_t style, const char *text, size_t length)
{
    if (!length) return true;
    if (!flush_separation(state)) return false;
    if (!state->quote_depth) return append(state, style, text, length);
    while (length) {
        if ((!state->used || state->trailing_breaks) && *text != '\n') {
            unsigned depth = state->quote_depth > 3 ? 3 : state->quote_depth;
            while (depth--) {
                if (!append(state, CHAT_MD_QUOTE, "│ ", sizeof("│ ") - 1)) return false;
            }
        }
        const char *newline = memchr(text, '\n', length);
        const size_t bytes = newline ? (size_t)(newline - text + 1) : length;
        if (!append(state, style, text, bytes)) return false;
        text += bytes;
        length -= bytes;
    }
    return true;
}

static chat_markdown_style_t text_style(const markdown_state_t *state)
{
    if (state->code_block || state->code_depth) return CHAT_MD_CODE;
    if (state->heading) return CHAT_MD_HEADING;
    if (state->strong_depth) return CHAT_MD_STRONG;
    return state->quote_depth ? CHAT_MD_QUOTE : CHAT_MD_BODY;
}

static void free_headers(markdown_state_t *state)
{
    for (unsigned i = 0; i < state->columns; ++i) {
        free(state->headers[i].text);
    }
    free(state->headers);
    state->headers = NULL;
    state->columns = 0;
}

static bool header_text(markdown_state_t *state, const char *text, size_t size)
{
    if (state->column >= state->columns) return false;
    const unsigned index = state->column;
    const size_t previous = state->headers[index].length;
    char *header = realloc(state->headers[index].text, previous + size + 1);
    if (!header) return false;
    memcpy(header + previous, text, size);
    header[previous + size] = '\0';
    state->headers[index].text = header;
    state->headers[index].length += size;
    return true;
}

static bool table_label(markdown_state_t *state, unsigned column, bool separator)
{
    const size_t length = state->headers[column].length;
    if (!length) return true;
    return write_text(state, CHAT_MD_STRONG, state->headers[column].text, length) &&
        (!separator || write_text(state, CHAT_MD_BODY, "：", sizeof("：") - 1));
}

static int enter_block(MD_BLOCKTYPE type, void *detail, void *userdata)
{
    markdown_state_t *state = userdata;
    switch (type) {
    case MD_BLOCK_H:
    case MD_BLOCK_CODE:
    case MD_BLOCK_QUOTE:
        separate(state, 2);
        state->formatted = true;
        if (type == MD_BLOCK_H) state->heading = true;
        if (type == MD_BLOCK_CODE) state->code_block = true;
        if (type == MD_BLOCK_QUOTE) ++state->quote_depth;
        break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL: {
        if (state->list_depth == MARKDOWN_LIST_DEPTH) return 1;
        if (state->list_depth) separate(state, 1);
        const unsigned level = state->list_depth++;
        state->formatted = true;
        state->lists[level].ordered = type == MD_BLOCK_OL;
        state->lists[level].next = type == MD_BLOCK_OL ? ((const MD_BLOCK_OL_DETAIL *)detail)->start : 1;
        break;
    }
    case MD_BLOCK_LI: {
        if (!state->list_depth) return 1;
        separate(state, 1);
        const unsigned level = state->list_depth - 1;
        const int indent = level < 3 ? (int)level * 2 : 6;
        char prefix[32];
        const int length = state->lists[level].ordered ?
            snprintf(prefix, sizeof(prefix), "%*s%u. ", indent, "", state->lists[level].next++) :
            snprintf(prefix, sizeof(prefix), "%*s• ", indent, "");
        if (!write_text(state, text_style(state), prefix, (size_t)length)) return 1;
        break;
    }
    case MD_BLOCK_TABLE: {
        const MD_BLOCK_TABLE_DETAIL *table = detail;
        if (!table->col_count) return 1;
        state->headers = calloc(table->col_count, sizeof(*state->headers));
        if (!state->headers) return 1;
        state->columns = table->col_count;
        state->table_rows = table->body_row_count;
        state->formatted = true;
        separate(state, 2);
        break;
    }
    case MD_BLOCK_THEAD:
        state->table_head = true;
        break;
    case MD_BLOCK_TR:
        state->column = 0;
        if (!state->table_head) separate(state, 2);
        break;
    case MD_BLOCK_TH:
        state->header_cell = true;
        break;
    case MD_BLOCK_TD:
        separate(state, 1);
        if (state->column >= state->columns || !table_label(state, state->column, true)) return 1;
        break;
    case MD_BLOCK_HR:
        separate(state, 2);
        if (!write_text(state, CHAT_MD_QUOTE, "─────", sizeof("─────") - 1)) return 1;
        separate(state, 2);
        break;
    default:
        break;
    }
    return 0;
}

static int leave_block(MD_BLOCKTYPE type, void *detail, void *userdata)
{
    (void)detail;
    markdown_state_t *state = userdata;
    switch (type) {
    case MD_BLOCK_H:
        state->heading = false;
        separate(state, 2);
        break;
    case MD_BLOCK_CODE:
        state->code_block = false;
        separate(state, 2);
        break;
    case MD_BLOCK_QUOTE:
        --state->quote_depth;
        separate(state, 2);
        break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
        --state->list_depth;
        separate(state, state->list_depth ? 1 : 2);
        break;
    case MD_BLOCK_P:
        separate(state, state->list_depth ? 1 : 2);
        break;
    case MD_BLOCK_THEAD:
        state->table_head = false;
        break;
    case MD_BLOCK_TH:
        state->header_cell = false;
        ++state->column;
        break;
    case MD_BLOCK_TD:
        ++state->column;
        break;
    case MD_BLOCK_TABLE:
        if (!state->table_rows) {
            for (unsigned i = 0; i < state->columns; ++i) {
                separate(state, 1);
                if (!table_label(state, i, false)) return 1;
            }
        }
        free_headers(state);
        separate(state, 2);
        break;
    default:
        break;
    }
    return 0;
}

static int enter_span(MD_SPANTYPE type, void *detail, void *userdata)
{
    (void)detail;
    markdown_state_t *state = userdata;
    if (type == MD_SPAN_STRONG) {
        ++state->strong_depth;
        state->formatted = true;
    } else if (type == MD_SPAN_CODE) {
        ++state->code_depth;
        state->formatted = true;
    }
    return 0;
}

static int leave_span(MD_SPANTYPE type, void *detail, void *userdata)
{
    markdown_state_t *state = userdata;
    if (type == MD_SPAN_STRONG) --state->strong_depth;
    if (type == MD_SPAN_CODE) --state->code_depth;
    if (type == MD_SPAN_A && !state->header_cell) {
        const MD_ATTRIBUTE *href = &((const MD_SPAN_A_DETAIL *)detail)->href;
        if (href->size && !((const MD_SPAN_A_DETAIL *)detail)->is_autolink &&
            (!write_text(state, text_style(state), " (", 2) ||
             !write_text(state, text_style(state), href->text, href->size) ||
             !write_text(state, text_style(state), ")", 1))) return 1;
    }
    return 0;
}

static int write_markdown_text(MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *userdata)
{
    markdown_state_t *state = userdata;
    if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) {
        text = state->header_cell ? " " : "\n";
        size = 1;
    }
    if (type == MD_TEXT_NULLCHAR) { text = "�"; size = sizeof("�") - 1; }
    if (state->header_cell) return !header_text(state, text, size);
    return !write_text(state, text_style(state), text, size);
}

bool chat_markdown_parse(const char *text, chat_markdown_t *message)
{
    *message = (chat_markdown_t){0};
    const size_t length = strlen(text);
    if (!length || length >= MARKDOWN_TEXT_LIMIT) return false;
    markdown_state_t state = {0};
    const MD_PARSER parser = {
        .flags = MD_FLAG_TABLES | MD_FLAG_NOHTML,
        .enter_block = enter_block, .leave_block = leave_block,
        .enter_span = enter_span, .leave_span = leave_span, .text = write_markdown_text,
    };
    const int result = md_parse(text, (MD_SIZE)length, &parser, &state);
    free_headers(&state);
    if (result || !state.formatted || !state.message.count) {
        chat_markdown_free(&state.message);
        return false;
    }
    *message = state.message;
    return true;
}

void chat_markdown_free(chat_markdown_t *message)
{
    free(message->text);
    free(message->runs);
    *message = (chat_markdown_t){0};
}
