#include <assert.h>
#include <stddef.h>
#include <string.h>

#include "../main/es3c40p_strings.c"

static void extract_format_specifiers(const char *text, char *out, size_t capacity)
{
    size_t length = 0;
    for (const char *p = text; *p; ++p) {
        if (*p != '%') continue;
        assert(p[1] != '\0');
        assert(length + 2 < capacity);
        out[length++] = '%';
        out[length++] = p[1];
        ++p;
    }
    out[length] = '\0';
}

static int has_cjk(const char *text)
{
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        if (p[0] >= 0xE3 && p[0] <= 0xE9 && p[1] >= 0x80 && p[2] >= 0x80) return 1;
    }
    return 0;
}

int main(void)
{
    const size_t count = sizeof(messages) / sizeof(messages[0]);
    assert(count > 0);

    assert(board_ui_language() == BOARD_UI_EN);
    board_ui_set_language((board_ui_language_t)99);
    assert(board_ui_language() == BOARD_UI_EN);
    assert(tr(NULL) == NULL);

    for (size_t i = 0; i < count; ++i) {
        assert(messages[i].zh && messages[i].zh[0] != '\0');
        assert(messages[i].en && messages[i].en[0] != '\0');
        assert(messages[i].ja && messages[i].ja[0] != '\0');
        assert(!has_cjk(messages[i].en));

        if (i > 0) {
            assert(strcmp(messages[i - 1].zh, messages[i].zh) < 0);
        }

        char zh_fmt[16], en_fmt[16], ja_fmt[16];
        extract_format_specifiers(messages[i].zh, zh_fmt, sizeof(zh_fmt));
        extract_format_specifiers(messages[i].en, en_fmt, sizeof(en_fmt));
        extract_format_specifiers(messages[i].ja, ja_fmt, sizeof(ja_fmt));
        assert(strcmp(zh_fmt, en_fmt) == 0);
        assert(strcmp(zh_fmt, ja_fmt) == 0);

        board_ui_set_language(BOARD_UI_ZH);
        assert(strcmp(tr(messages[i].zh), messages[i].zh) == 0);

        board_ui_set_language(BOARD_UI_EN);
        assert(strcmp(tr(messages[i].zh), messages[i].en) == 0);

        board_ui_set_language(BOARD_UI_JA);
        assert(strcmp(tr(messages[i].zh), messages[i].ja) == 0);
    }

    // Spot-check strings that previously failed binary search due to unsorted entries.
    board_ui_set_language(BOARD_UI_EN);
    assert(strcmp(tr("暂无绑定的 Agent"), "No agents linked") == 0);
    assert(strcmp(tr("在工作站选择要同步的会话。"), "Choose sessions to sync in the workstation app.") == 0);
    assert(strcmp(tr("重新配对"), "Pair again") == 0);
    assert(strcmp(tr("开始录音"), "Start recording") == 0);
    assert(strcmp(tr("自动息屏"), "Screen Timeout") == 0);
    assert(strcmp(tr("时区"), "Time Zone") == 0);
    assert(strcmp(tr("电量低"), "Low") == 0);
    assert(strcmp(tr("充电中"), "Charging") == 0);
    assert(strcmp(tr("已更新"), "Updated") == 0);
    assert(strcmp(tr("刷新失败"), "Refresh failed") == 0);
    assert(strcmp(tr("请先连接 Wi-Fi"), "Connect to Wi-Fi first") == 0);

    board_ui_set_language(BOARD_UI_JA);
    assert(strcmp(tr("暂无绑定的 Agent"), "連携済みエージェントなし") == 0);
    assert(strcmp(tr("在工作站选择要同步的会话。"), "ワークステーションで同期するセッションを選んでください。") == 0);
    assert(strcmp(tr("声递 Wi-Fi"), "Relay Wi-Fi") == 0);
    assert(strcmp(tr("充电中"), "充電中") == 0);
    assert(strcmp(tr("已更新"), "更新しました") == 0);
    assert(strcmp(tr("刷新失败"), "更新に失敗しました") == 0);
    assert(strcmp(tr("请先绑定工作站"), "先にワークステーションをペアリングしてください") == 0);

    board_ui_set_language(BOARD_UI_ZH);
    assert(strcmp(tr("暂无绑定的 Agent"), "暂无绑定的 Agent") == 0);
    return 0;
}
