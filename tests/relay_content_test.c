#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../main/note_drafts.h"
#include "../main/message_reader.h"
#include "../main/mageai_app_import.h"

static void check_package(const char *body, size_t length, const char *expected)
{
    char copy[APP_PACKAGE_BYTES + 2];
    assert(length < sizeof(copy));
    memcpy(copy, body, length);
    cJSON *app = NULL;
    const char *error = board_app_package_parse(copy, length, &app);
    if (expected) assert(!app && error && !strcmp(expected, error));
    else assert(!error && board_app_package_valid(app));
    cJSON_Delete(app);
}

static void packages(void)
{
#define CHECK_JSON(json, reason) check_package(json, sizeof(json) - 1, reason)
#define FIELDS "\"slug\":\"ok\",\"title\":\"示例\",\"version\":1,"
#define TILE "{" FIELDS "\"kind\":\"tile-stack\"}"
    CHECK_JSON(TILE, NULL);
    CHECK_JSON("{\"slug\":\"ok\\u0000fake\",\"title\":\"T\",\"version\":1,\"kind\":\"tile-stack\"}", "json");
    CHECK_JSON("{" FIELDS "\"kind\":\"tile-stack\",\"slug\":\"other\"}", "kind");
    CHECK_JSON("{" FIELDS "\"kind\":\"page\",\"content\":\"literal \\\\u0000\"}", NULL);
    CHECK_JSON("\xef\xbb\xbf" TILE "\r\n", NULL);
    CHECK_JSON("{" FIELDS "\"kind\":\"reader\",\"pages\":[\"A\",\"B\"]}", NULL);
    CHECK_JSON("{" FIELDS "\"kind\":\"page\",\"content\":\"\\\"[[[[[[[[[[\"}", NULL);
    CHECK_JSON("{" FIELDS "\"kind\":\"timer\",\"seconds\":5}", NULL);
    CHECK_JSON("", "size");
    CHECK_JSON(TILE "\0", "json");
    CHECK_JSON(TILE "{}", "json");
    CHECK_JSON("[[[[[[[[[" TILE "]]]]]]]]]", "json");
    CHECK_JSON("{\"slug\":\"UP\"}", "slug");
    CHECK_JSON("{\"slug\":\"ok\"}", "title");
    CHECK_JSON("{\"slug\":\"ok\",\"title\":\"T\",\"version\":\"1.0.0\"}", "version");
    CHECK_JSON("{\"slug\":\"ok\",\"title\":\"T\",\"version\":1.5}", "version");
    CHECK_JSON("{" FIELDS "\"kind\":\"other\"}", "kind");
    CHECK_JSON("{" FIELDS "\"kind\":\"reader\",\"pages\":[\"only\"]}", "content");
    CHECK_JSON("{" FIELDS "\"kind\":\"timer\",\"seconds\":7201}", "content");
    CHECK_JSON("{" FIELDS "\"kind\":\"page\"}", "content");
#if CONFIG_MAGEAI_ES3C40P
    const char *sd_error = NULL;
#else
    const char *sd_error = "kind";
#endif
    CHECK_JSON("{\"slug\":\"mageai-sd-text\",\"title\":\"SD\",\"version\":1,\"kind\":\"sd-text\"}", sd_error);
    char padded[APP_PACKAGE_BYTES + 1];
    memset(padded, ' ', sizeof(padded));
    memcpy(padded, TILE, sizeof(TILE) - 1);
    check_package(padded, APP_PACKAGE_BYTES, NULL);
    check_package(padded, APP_PACKAGE_BYTES + 1, "size");
#undef TILE
#undef FIELDS
#undef CHECK_JSON
}

static void *no_memory(size_t size)
{
    (void)size;
    return NULL;
}

static void drafts(void)
{
    note_book_t book = {0};
    assert(note_begin(&book));
    assert(note_append(&book, "第一段", malloc));
    assert(note_append(&book, "第二段", malloc));
    note_finish(&book, true);
    assert(book.count == 1 && note_current(&book)->interrupted);
    assert(!strcmp(note_current(&book)->text, "第一段\n第二段"));

    // Silence or an allocation failure must not overwrite an earlier draft.
    assert(note_begin(&book) && note_append(&book, "", malloc));
    assert(!note_append(&book, "二", no_memory));
    note_finish(&book, true);
    assert(book.selected == 0 && book.count == 1 && note_current(&book)->interrupted);
    for (unsigned i = 1; i < NOTE_DRAFT_LIMIT; ++i) {
        char text[] = {(char)('A' + i), 0};
        assert(note_begin(&book) && note_append(&book, text, malloc));
        note_finish(&book, false);
        assert(book.selected == i && book.count == i + 1);
    }
    assert(!note_begin(&book));
    book.selected = 1;
    note_remove(&book);
    assert(!strcmp(note_current(&book)->text, "C"));
    assert(note_begin(&book));
    char *chunk = malloc(NOTE_TEXT_LIMIT);
    assert(chunk);
    memset(chunk, 'a', NOTE_TEXT_LIMIT - 2);
    chunk[NOTE_TEXT_LIMIT - 2] = 0;
    assert(note_append(&book, "x", malloc) && note_append(&book, chunk, malloc));
    assert(note_current(&book)->length == NOTE_TEXT_LIMIT && !note_append(&book, "x", malloc));
    note_finish(&book, true);
    free(chunk);
    while (book.count > 1) note_remove(&book);
    assert(!strcmp(note_current(&book)->text, "第一段\n第二段"));
    note_remove(&book);
    assert(!book.count && !book.selected && !note_current(&book)->text);
}

static void messages(void)
{
    cJSON *compact = cJSON_Parse("[{\"id\":\"a\",\"role\":\"assistant\",\"text\":\"开头\"}]");
    cJSON *full = cJSON_Parse("[{\"id\":\"b\",\"role\":\"assistant\",\"text\":\"开头一\"},"
        "{\"id\":\"a\",\"role\":\"assistant\",\"text\":\"开头二\"}]");
    assert(!strcmp(message_expanded(compact, full, "a"), "开头二"));
    assert(!message_expanded(compact, full, "b"));
    assert(!message_expanded(compact, NULL, "a"));
    assert(!message_expanded(compact, compact, "a"));
    cJSON *original = cJSON_GetArrayItem(compact, 0);
    cJSON_SetValuestring(cJSON_GetObjectItem(original, "role"), "user");
    assert(!message_expanded(compact, full, "a"));
    cJSON_SetValuestring(cJSON_GetObjectItem(original, "role"), "assistant");
    cJSON_SetValuestring(cJSON_GetObjectItem(original, "text"), "不同");
    assert(!message_expanded(compact, full, "a"));
    cJSON_Delete(full);
    cJSON_Delete(compact);
    const char *text = "a🌧多云";
    assert(message_boundary(text, strlen(text), 0) == 0);
    for (size_t i = 1; i <= 4; ++i) assert(message_boundary(text, strlen(text), i) == 1);
    assert(message_boundary(text, strlen(text), 7) == 5);
    assert(message_boundary(text, strlen(text), 1200) == strlen(text));
}

int main(void)
{
    packages();
    drafts();
    messages();
    return 0;
}
