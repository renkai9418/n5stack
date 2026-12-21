#include "chat_markdown.h"
#include "third_party/md4c/md4c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MARKDOWN_TEXT_LIMIT 16384
#define MARKDOWN_RUN_LIMIT 192
#define MARKDOWN_LIST_DEPTH 8
#define MARKDOWN_SOURCE_LIMIT (32 * 1024)
#define MARKDOWN_EXPANDED_LIMIT (192 * 1024)
#define MARKDOWN_COLUMNS 48
#define MARKDOWN_HEADER_BYTES 256

typedef struct {
    chat_markdown_t message;
    size_t used, text_capacity, run_capacity;
} markdown_buffer_t;

typedef struct {
    markdown_buffer_t page;
    chat_markdown_t selected;
    unsigned index, pages;
    size_t total;
} markdown_pager_t;

typedef struct {
    markdown_buffer_t block;
    markdown_pager_t *pager;
    unsigned trailing_breaks, pending_breaks, leading_breaks;
    bool formatted, heading, code_block;
    unsigned quote_depth, strong_depth, code_depth;
    struct { bool ordered; unsigned next; } lists[MARKDOWN_LIST_DEPTH];
    unsigned list_depth;
    struct { char *text; size_t length; } *headers;
    unsigned columns, column, table_rows;
    bool table_head, header_cell, cell_value;
} markdown_state_t;

static bool append_raw(markdown_buffer_t *state, chat_markdown_style_t style, const char *text, size_t length)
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
    return true;
}

static void finish_page(markdown_pager_t *pager)
{
    markdown_buffer_t *page = &pager->page;
    if (!page->used) return;
    if (pager->pages++ == pager->index) {
        pager->selected = page->message;
        *page = (markdown_buffer_t){0};
    } else {
        page->used = page->message.count = 0;
    }
}

// Accumulate one paragraph, list entry or table row before deciding whether
// it fits. NUL separators between runs do not consume visible text bytes.
static bool commit_block(markdown_state_t *state)
{
    markdown_pager_t *pager = state->pager;
    markdown_buffer_t *block = &state->block;
    if (!pager || !block->used) return true;
    markdown_buffer_t *page = &pager->page;
    const size_t bytes = block->used - block->message.count;
    if (page->used - page->message.count + state->leading_breaks + bytes > CHAT_MARKDOWN_PAGE_BYTES ||
        page->message.count + (state->leading_breaks != 0) + block->message.count > CHAT_MARKDOWN_PAGE_RUNS)
        finish_page(pager);
    if (page->used && state->leading_breaks &&
        !append_raw(page, CHAT_MD_BODY, "\n\n", state->leading_breaks)) return false;
    state->leading_breaks = 0;
    for (size_t i = 0; i < block->message.count; ++i) {
        const chat_markdown_run_t run = block->message.runs[i];
        const char *text = block->message.text + run.offset;
        if (!append_raw(page, run.style, text, strlen(text))) return false;
    }
    block->used = block->message.count = 0;
    return true;
}

static bool continue_block(markdown_state_t *state)
{
    if (!commit_block(state)) return false;
    finish_page(state->pager);
    if (!state->cell_value || state->column >= state->columns) return true;
    const char *name = state->headers[state->column].text;
    if (!append_raw(&state->block, CHAT_MD_QUOTE, "… ", sizeof("… ") - 1)) return false;
    return !name || (append_raw(&state->block, CHAT_MD_STRONG, name, strlen(name)) &&
        append_raw(&state->block, CHAT_MD_BODY, "：", sizeof("：") - 1));
}

static bool append(markdown_state_t *state, chat_markdown_style_t style, const char *text, size_t length)
{
    if (!length) return true;
    markdown_buffer_t *block = &state->block;
    if (!state->pager) {
        if (!append_raw(block, style, text, length)) return false;
    } else {
        state->pager->total += length;
        if (state->pager->total > MARKDOWN_EXPANDED_LIMIT) return false;
        size_t offset = 0;
        while (offset < length) {
            const size_t count = block->message.count;
            const size_t room = CHAT_MARKDOWN_PAGE_BYTES - (block->used - count);
            size_t take = length - offset;
            if (count >= CHAT_MARKDOWN_PAGE_RUNS && block->message.runs[count - 1].style != style) take = 0;
            if (take > room) {
                take = room;
                while (take && ((unsigned char)text[offset + take] & 0xc0) == 0x80) --take;
                if (!take && room >= 4) return false; // Invalid UTF-8 must not stall pagination.
                // Prefer a nearby line boundary in long code fences.
                for (size_t i = take; i > take / 2 && i > 0; --i) {
                    if (text[offset + i - 1] == '\n') { take = i; break; }
                }
            }
            if (take && !append_raw(block, style, text + offset, take)) return false;
            offset += take;
            if (offset < length && !continue_block(state)) return false;
        }
    }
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
    if (state->trailing_breaks >= desired) return true;
    if (!state->block.used) {
        if (state->pager && state->pager->page.used)
            state->leading_breaks = desired - state->trailing_breaks;
        return true;
    }
    return append(state, CHAT_MD_BODY, "\n\n", desired - state->trailing_breaks);
}

static bool write_text(markdown_state_t *state, chat_markdown_style_t style, const char *text, size_t length)
{
    if (!length) return true;
    if (!flush_separation(state)) return false;
    if (!state->quote_depth) return append(state, style, text, length);
    while (length) {
        if ((!state->block.used || state->trailing_breaks) && *text != '\n') {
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
    if (previous + size > MARKDOWN_HEADER_BYTES) return false;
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
    char fallback[16];
    if (!length) snprintf(fallback, sizeof(fallback), "#%u", column + 1);
    const char *name = length ? state->headers[column].text : fallback;
    return write_text(state, CHAT_MD_STRONG, name, strlen(name)) &&
        (!separator || write_text(state, CHAT_MD_BODY, "：", sizeof("：") - 1));
}

static int enter_block(MD_BLOCKTYPE type, void *detail, void *userdata)
{
    markdown_state_t *state = userdata;
    if ((type == MD_BLOCK_H || type == MD_BLOCK_CODE || type == MD_BLOCK_LI ||
         type == MD_BLOCK_TABLE || type == MD_BLOCK_TR || type == MD_BLOCK_HR ||
         (type == MD_BLOCK_P && !state->list_depth)) && !commit_block(state)) return 1;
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
        if (!table->col_count || table->col_count > MARKDOWN_COLUMNS) return 1;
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
        if (state->column >= state->columns) return 1;
        if (state->pager && (state->block.message.count + 4 > CHAT_MARKDOWN_PAGE_RUNS ||
            state->block.used - state->block.message.count + state->headers[state->column].length + 16 >
                CHAT_MARKDOWN_PAGE_BYTES) && !continue_block(state)) return 1;
        if (!table_label(state, state->column, true)) return 1;
        state->cell_value = true;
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
        state->cell_value = false;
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

static chat_markdown_result_t parse(const char *text, markdown_pager_t *pager, chat_markdown_t *message)
{
    *message = (chat_markdown_t){0};
    const size_t length = strlen(text);
    if (!length) return CHAT_MD_PLAIN;
    if (length > (pager ? MARKDOWN_SOURCE_LIMIT : MARKDOWN_TEXT_LIMIT - 1)) return CHAT_MD_FALLBACK;
    markdown_state_t state = {.pager = pager};
    const MD_PARSER parser = {
        .flags = MD_FLAG_TABLES | MD_FLAG_NOHTML,
        .enter_block = enter_block, .leave_block = leave_block,
        .enter_span = enter_span, .leave_span = leave_span, .text = write_markdown_text,
    };
    const int result = md_parse(text, (MD_SIZE)length, &parser, &state);
    free_headers(&state);
    bool ok = result == 0;
    if (pager) {
        if (ok && commit_block(&state)) finish_page(pager);
        else ok = false;
        chat_markdown_free(&state.block.message);
        chat_markdown_free(&pager->page.message);
        *message = pager->selected;
    } else *message = state.block.message;
    if (ok && state.formatted && message->count) return CHAT_MD_FORMATTED;
    chat_markdown_free(message);
    return ok && !state.formatted ? CHAT_MD_PLAIN : CHAT_MD_FALLBACK;
}

bool chat_markdown_parse(const char *text, chat_markdown_t *message)
{
    return parse(text, NULL, message) == CHAT_MD_FORMATTED;
}

chat_markdown_result_t chat_markdown_page(const char *text, unsigned index, chat_markdown_t *page, unsigned *pages)
{
    markdown_pager_t pager = {.index = index};
    const chat_markdown_result_t result = parse(text, &pager, page);
    *pages = result == CHAT_MD_FORMATTED ? pager.pages : 0;
    return result;
}

void chat_markdown_free(chat_markdown_t *message)
{
    free(message->text);
    free(message->runs);
    *message = (chat_markdown_t){0};
}
