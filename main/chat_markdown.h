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

bool chat_markdown_parse(const char *text, chat_markdown_t *message);
void chat_markdown_free(chat_markdown_t *message);
