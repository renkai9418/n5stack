#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    CHAT_MD_BODY,
    CHAT_MD_STRONG,
    CHAT_MD_HEADING,
    CHAT_MD_CODE,
    CHAT_MD_QUOTE,
} chat_markdown_style_t;

typedef struct {
    size_t offset;
    chat_markdown_style_t style;
} chat_markdown_run_t;

typedef struct {
    char *text;
    chat_markdown_run_t *runs;
    size_t count;
} chat_markdown_t;

#define CHAT_MARKDOWN_PAGE_BYTES 1200
#define CHAT_MARKDOWN_PAGE_RUNS 48
typedef enum { CHAT_MD_PLAIN, CHAT_MD_FORMATTED, CHAT_MD_FALLBACK } chat_markdown_result_t;

// Parse the entire source to preserve block context. Only materialize one page.
chat_markdown_result_t chat_markdown_page(const char *text, unsigned index, chat_markdown_t *page, unsigned *pages);
bool chat_markdown_parse(const char *text, chat_markdown_t *message);
void chat_markdown_free(chat_markdown_t *message);
