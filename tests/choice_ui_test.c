#include <assert.h>
#include <stdlib.h>
#include "lvgl.h"
#include "es3c40p_strings.h"
#include "agent_link_choice.h"
#include "agent_link_session.h"

#define SCREEN_W (CONFIG_MAGEAI_YIXING_Y2 ? 240 : 320)
#define SCREEN_H (CONFIG_MAGEAI_YIXING_Y2 ? 320 : 480)
#define BOARD_ANSWER_MAX_BYTES 768
LV_FONT_DECLARE(mageai_cjk_11);
LV_FONT_DECLARE(mageai_cjk_14);
LV_FONT_DECLARE(mageai_cjk_17);
LV_FONT_DECLARE(relay_symbols);
static lv_font_t font_small, font_body, font_title;
static lv_obj_t *chat_state;
static cJSON *visible_choice;
static bool choice_pending, recording_active, transcription_pending;
static bool wifi_online = true, screen_awake = true;
static session_access_t turn_access = SESSION_WRITABLE;
enum { SHELL_AGENT, SHELL_HOME, VIEW_HISTORY };
static int shell_page = SHELL_AGENT, visible_view = VIEW_HISTORY;
static int64_t now;
static int posts;
static char posted[820];
static int64_t esp_timer_get_time(void) { return now; }
static void close_approval_confirmation(lv_event_t *event);
static void show_toast(const char *title, const char *detail, uint32_t color) {}
static bool post(const char *cmd)
{
    ++posts;
    strcpy(posted, cmd);
    return true;
}
#include "choice_ui.inc"

static choice_guard_t guard;
static void show(const char *first, const char *kind)
{
    char json[1024];
    snprintf(json, sizeof(json), "{\"id\":\"0123456789abcdef01234567\",%s"
        "\"question\":\"QA\\n1\\n2\\n3\\n4\\n5\\n6\\n7\\n8\\n9\\n10\","
        "\"options\":[{\"label\":\"%s\"},{\"label\":\"拒绝\"},{\"label\":\"取消请求\"}]}",
        kind ? "\"promptKind\":\"approval\"," : "\"allowText\":true,", first);
    cJSON *c = cJSON_Parse(json);
    assert(c);
    choice_observe(&guard, c, kind ? "waiting-on-workstation" : "waiting-for-input", "abc", "turn", 1, 0);
    render_choice(c);
    sync_choice_sheet();
    cJSON_Delete(c);
    lv_obj_update_layout(lv_screen_active());
}

static void click(lv_obj_t *button)
{
    assert(button);
    lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
}

static void finish(void)
{
    choice_pending = false;
    render_choice(NULL);
    posts = 0;
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *bytes)
{
    lv_display_flush_ready(display);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    board_ui_set_language(atoi(argv[1]));
    lv_init();
    lv_display_t *display = lv_display_create(SCREEN_W, SCREEN_H);
    static uint16_t pixels[SCREEN_W * SCREEN_H];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(display, flush);
    chat_state = lv_obj_create(lv_screen_active());
    choice_expand = lv_label_create(chat_state);
    setup();
    show("Allow forever", "approval");
    assert(!choice_entry && lv_obj_get_child_count(choice_panel) == 1);
    assert(!strcmp(lv_label_get_text(lv_obj_get_child(choice_panel, 0)), tr("请在工作站处理此请求。")));
    const char *labels[] = {"批准一次", "Approve once", "一度だけ承認"};
    for (int i = 0; i < 3; ++i) {
        show(labels[i], "approval");
        lv_obj_t *grant = lv_obj_get_child(choice_panel, 2);
        click(grant);
        assert(approval_confirmation && !posts);
        lv_obj_update_layout(lv_screen_active());
        lv_obj_t *confirm = lv_obj_get_child(approval_confirmation, -2);
        lv_obj_t *cancel = lv_obj_get_child(approval_confirmation, -1);
        lv_area_t bounds;
        lv_obj_get_coords(cancel, &bounds);
        assert(bounds.y2 < SCREEN_H && bounds.y1 >= 0 && bounds.x1 >= 0 && bounds.x2 < SCREEN_W);
        assert(lv_obj_get_height(lv_obj_get_child(approval_confirmation, 2)) > 0);
        assert(!strcmp(lv_label_get_text(lv_obj_get_child(confirm, 0)), tr("确认批准")));
        click(confirm);
        assert(approval_confirmation && !posts);
        click(cancel);
        assert(!posts && !approval_confirmation);
        click(grant);
        now += 31000000;
        confirm_approval(NULL);
        assert(!posts && !approval_confirmation);
        click(grant);
        shell_page = SHELL_HOME;
        sync_choice_sheet();
        assert(!approval_confirmation && !posts);
        shell_page = SHELL_AGENT;
        sync_choice_sheet();
        click(grant);
        show("Unknown", "approval");
        assert(!approval_confirmation && !posts);
        show(labels[i], "approval");
        click(lv_obj_get_child(choice_panel, 2));
        now += 500000;
        click(lv_obj_get_child(approval_confirmation, -2));
        confirm_approval(NULL);
        assert(posts == 1 && choice_pending && !approval_confirmation);
        assert(!strcmp(choice_answer(&guard, "abc", posted + 7, 768), "a"));
        finish();
    }
    for (int i = 1; i <= 2; ++i) {
        show("批准一次", "approval");
        lv_obj_t *reject = lv_obj_get_child(choice_panel, 2 + i);
        click(reject);
        click(reject);
        assert(!approval_confirmation && posts == 1 && posted[strlen(posted) - 1] == '0' + i);
        finish();
    }
    show("批准一次", NULL);
    click(lv_obj_get_child(choice_panel, 1));
    assert(posts == 1 && !approval_confirmation && !strcmp(choice_answer(&guard, "abc", posted + 7, 768), "0"));
    finish();
    show("A", NULL);
    lv_obj_send_event(choice_voice_button, LV_EVENT_PRESSED, NULL);
    assert(posts == 1 && !strcmp(posted, "record-start-answer"));
    lv_obj_send_event(choice_voice_button, LV_EVENT_RELEASED, NULL);
    assert(posts == 2 && !strcmp(posted, "record-stop"));
    lv_textarea_set_text(choice_entry, "QA");
    assert(!choice_pending && posts == 2);
    send_choice_answer(NULL);
    send_choice_answer(NULL);
    assert(posts == 3 && !strcmp(choice_answer(&guard, "abc", posted + 7, 768), "tQA"));
    finish();
    choice_forget(&guard);
    lv_deinit();
    printf("PASS LVGL %dx%d language %s, approval and answer controls\n", SCREEN_W, SCREEN_H, argv[1]);
}
