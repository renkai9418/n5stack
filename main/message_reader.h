#pragma once

#include "cJSON.h"
#include "chat_markdown.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define MESSAGE_PAGE_BYTES CHAT_MARKDOWN_PAGE_BYTES

static inline const char *message_field(const cJSON *item, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(item, key);
    return cJSON_IsString(value) ? value->valuestring : "";
}

static inline const cJSON *message_by_id(const cJSON *messages, const char *id)
{
    if (!id || !id[0] || !cJSON_IsArray(messages)) return NULL;
    const cJSON *item;
    cJSON_ArrayForEach(item, messages) {
        if (!strcmp(message_field(item, "id"), id)) return item;
    }
    return NULL;
}

// A live reply can grow between requests. Only show the same author's message
// and only if its original visible prefix still matches.
static inline const char *message_expanded(const cJSON *visible, const cJSON *full, const char *id)
{
    const cJSON *preview = message_by_id(visible, id);
    const cJSON *message = message_by_id(full, id);
    if (!preview || !message || strcmp(message_field(preview, "role"), message_field(message, "role"))) return NULL;
    const char *prefix = message_field(preview, "text");
    const char *text = message_field(message, "text");
    const size_t length = strlen(prefix);
    return length && !strncmp(text, prefix, length) && text[length] ? text : NULL;
}

static inline size_t message_boundary(const char *text, size_t length, size_t offset)
{
    if (offset >= length) return length;
    while (offset && ((unsigned char)text[offset] & 0xc0) == 0x80) --offset;
    return offset;
}
