#include "chat_markdown.h"

#include <assert.h>
#include <string.h>

static const char *find_run(const chat_markdown_t *message, chat_markdown_style_t style, const char *text)
{
    for (size_t i = 0; i < message->count; ++i) {
        const char *run = message->text + message->runs[i].offset;
        if (message->runs[i].style == style && strstr(run, text)) return run;
    }
    return NULL;
}

int main(void)
{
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
