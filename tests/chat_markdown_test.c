#include "chat_markdown.h"

#include <assert.h>
#include <string.h>
#include <stdio.h>

static const char *find_run(const chat_markdown_t *message, chat_markdown_style_t style, const char *text)
{
    for (size_t i = 0; i < message->count; ++i) {
        const char *run = message->text + message->runs[i].offset;
        if (message->runs[i].style == style && strstr(run, text)) return run;
    }
    return NULL;
}

static void collect_page(const chat_markdown_t *page, char *out)
{
    assert(page->count && page->count <= CHAT_MARKDOWN_PAGE_RUNS);
    size_t bytes = 0;
    for (size_t i = 0; i < page->count; ++i) {
        const char *run = page->text + page->runs[i].offset;
        assert(((unsigned char)*run & 0xc0) != 0x80);
        bytes += strlen(run);
        assert(bytes <= CHAT_MARKDOWN_PAGE_BYTES);
        strcat(out, run);
    }
}

static void paged_message(void)
{
    chat_markdown_t md;
    unsigned pages;
    assert(chat_markdown_page("no markup", 0, &md, &pages) == CHAT_MD_PLAIN && pages == 0);
    char text[33000] = "# ", rebuilt[33000] = "";
    for (int i = 0; i < 6000; ++i) memcpy(text + 2 + 3 * i, "文", 3);
    for (unsigned i = 0; i < 15; ++i) {
        assert(chat_markdown_page(text, i, &md, &pages) == CHAT_MD_FORMATTED);
        assert(pages == 15 && md.count == 1 && md.runs[0].style == CHAT_MD_HEADING);
        collect_page(&md, rebuilt);
        chat_markdown_free(&md);
    }
    assert(!strcmp(rebuilt, text + 2));
    strcpy(text, "~~~txt\n");
    for (int i = 0; i < 180; ++i) strcat(text, "|x| **literal** 世界\n");
    strcpy(rebuilt, "");
    strcat(text, "~~~\n");
    pages = 1;
    for (unsigned i = 0; i < pages; ++i) {
        assert(chat_markdown_page(text, i, &md, &pages) == CHAT_MD_FORMATTED);
        assert(pages >= 3 && md.count == 1 && md.runs[0].style == CHAT_MD_CODE);
        collect_page(&md, rebuilt);
        chat_markdown_free(&md);
    }
    text[strlen(text) - 4] = 0;
    assert(!strcmp(rebuilt, text + 7));
    strcpy(text, "|机型|结果|备注|\n|-|-|-|\n");
    for (int i = 1; i <= 60; ++i) {
        char row[128];
        snprintf(row, sizeof(row), "|Y%02d||完成 \\| %02d|\n", i, i);
        strcat(text, row);
    }
    pages = 1;
    int rows = 0;
    for (unsigned i = 0; i < pages; ++i) {
        assert(chat_markdown_page(text, i, &md, &pages) == CHAT_MD_FORMATTED);
        assert(pages > 1 && md.runs[0].style == CHAT_MD_STRONG);
        char view[CHAT_MARKDOWN_PAGE_BYTES + 1] = "";
        collect_page(&md, view);
        const char *p = view;
        while (*p) {
            char row[128];
            ++rows;
            snprintf(row, sizeof(row), "机型：Y%02d\n结果：\n备注：完成 | %02d", rows, rows);
            assert(!strncmp(row, p, strlen(row)));
            p += strlen(row);
            if (*p) { assert(!strncmp(p, "\n\n", 2)); p += 2; }
        }
        chat_markdown_free(&md);
    }
    assert(rows == 60);
    strcpy(text, "|机型|备注|\n|-|-|\n|Y2|");
    for (int i = 0; i < 1100; ++i) strcat(text, "长");
    strcat(text, "|\n");
    unsigned seen = 0;
    pages = 1;
    for (unsigned i = 0; i < pages; ++i) {
        assert(chat_markdown_page(text, i, &md, &pages) == CHAT_MD_FORMATTED);
        assert(find_run(&md, CHAT_MD_STRONG, "备注"));
        char view[CHAT_MARKDOWN_PAGE_BYTES + 1] = "";
        collect_page(&md, view);
        for (const char *at = view; (at = strstr(at, "长")); at += 3) ++seen;
        chat_markdown_free(&md);
    }
    assert(seen == 1100 && pages == 3);
    memset(text, 'a', sizeof(text) - 1);
    text[sizeof(text)-1] = 0;
    assert(chat_markdown_page(text, 0, &md, &pages) == CHAT_MD_FALLBACK && !md.text && !md.runs);
    puts("PASS paged Markdown, long UTF-8, code fences, 60 rows, empty columns and escaped pipes");
}

int main(void)
{
    paged_message();
    chat_markdown_t message;
    assert(!chat_markdown_parse("普通文本\n保留原来的换行和下划线 a_b。", &message));
    assert(!chat_markdown_parse("Unmatched ** remains visible", &message));
    assert(chat_markdown_parse("## 处理结果\n\n这里有 **重点** 和 `--dry-run`。\n\n"
        "3. First\n   - Nested\n4. Second\n\n> 注意\n> 第二行\n\n"
        "```c\nif (done) {\n    puts(\"**literal**\");\n}\n```", &message));
    assert(find_run(&message, CHAT_MD_HEADING, "处理结果"));
    assert(find_run(&message, CHAT_MD_STRONG, "重点"));
    assert(find_run(&message, CHAT_MD_CODE, "--dry-run"));
    assert(find_run(&message, CHAT_MD_BODY, "3. First\n  • Nested\n4. Second"));
    assert(find_run(&message, CHAT_MD_QUOTE, "│ 注意\n│ 第二行"));
    assert(find_run(&message, CHAT_MD_CODE, "if (done) {\n    puts(\"**literal**\");\n}\n"));
    chat_markdown_free(&message);

    assert(chat_markdown_parse("| 名称 | 状态 |\n| --- | --- |\n"
        "| Y2 | **就绪** |\n| ES3C40P | 待确认 \\| 备注 |", &message));
    assert(message.runs[0].style == CHAT_MD_STRONG);
    assert(!strcmp(message.text, "名称"));
    assert(find_run(&message, CHAT_MD_BODY, "：Y2\n"));
    assert(find_run(&message, CHAT_MD_STRONG, "状态"));
    assert(find_run(&message, CHAT_MD_STRONG, "就绪"));
    assert(find_run(&message, CHAT_MD_BODY, "待确认 | 备注"));
    chat_markdown_free(&message);

    assert(chat_markdown_parse(
        "| A | B | C | D | E | F | G | H | I | J | K | L | M | N | O | P | Q |\n"
        "| - | - | - | - | - | - | - | - | - | - | - | - | - | - | - | - | - |\n"
        "| 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 | 16 | 17 |", &message));
    assert(find_run(&message, CHAT_MD_STRONG, "Q"));
    assert(find_run(&message, CHAT_MD_BODY, "：17"));
    chat_markdown_free(&message);
}
