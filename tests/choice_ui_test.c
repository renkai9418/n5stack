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
enum { SHELL_AGENT, SHELL_HOME, SHELL_MESSAGE, VIEW_HISTORY, VIEW_SESSIONS };
static char stop_turn[SESSION_TURN_CAPACITY], visible_session_id[33], cached_chat_id[33], cached_chat_title[64];
static unsigned stop_ticket, pressed_stop_ticket;
static bool stop_pending, turn_active, waiting_history, send_pending, history_waiting, sync_failed;
static bool cached_chat_active, cached_chat_title_is_placeholder, chat_title_is_placeholder;
static session_access_t cached_chat_access;
static cJSON *chat_cache, *home_cache, *visible_items;
static char displayed_turn[48], displayed_reason[160], reading_id[128];
static lv_obj_t *state_label, *chat_title, *draft_label;
static bool draft_visible, redo_armed;
static char unconfirmed_session_id[33];
#define lvgl_port_lock(x) true
#define lvgl_port_unlock() ((void)0)
#define show_composer() ((void)0)
#define draw_items(...) ((void)0)
#define dismiss_toast() ((void)0)
#define show_shell(page) (shell_page = (page))
#define set_session_access(access) (turn_access = (access))
#define set_turn_status(text, color) lv_label_set_text(state_label, (text))
#define show_unconfirmed_delivery() false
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
#include "note_drafts.h"
static note_book_t notes;
static cJSON *studio_installed, *app_import_package;
static char app_import_url[48];
static bool app_import_link_ready;
static unsigned confirmed_session;
#define draw_qr(...) ((void)0)
#define board_screen_app_import_session() 42u
static void confirm_app_import(lv_event_t *event)
{
    confirmed_session = (unsigned)(uintptr_t)lv_event_get_user_data(event);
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

static void test_stop_and_revoke(void)
{
    chat_title = lv_label_create(chat_state);
    state_label = lv_label_create(chat_state);
    lv_obj_t *button = lv_button_create(chat_state);
    lv_obj_add_event_cb(button, on_stop, LV_EVENT_ALL, NULL);
    strcpy(visible_session_id, "a");
    turn_active = true;
    set_stop_turn("old");
    char turn[SESSION_TURN_CAPACITY];
    assert(!board_screen_stop_target("b", turn, sizeof(turn)));
    assert(board_screen_stop_target("a", turn, sizeof(turn)) == 1 && !strcmp(turn, "old"));
    lv_obj_send_event(button, LV_EVENT_PRESSED, NULL);
    set_stop_turn("new");
    lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
    assert(!posts);
    lv_obj_send_event(button, LV_EVENT_PRESSED, NULL);
    lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
    lv_obj_send_event(button, LV_EVENT_PRESSED, NULL);
    lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
    assert(posts == 1 && !strcmp(posted, "stop 2"));
    posts = 0;
    home_cache = cJSON_Parse("[{\"kind\":\"session\",\"id\":\"a\"},{\"kind\":\"session\",\"id\":\"b\"}]");
    visible_items = cJSON_CreateArray();
    shell_page = SHELL_MESSAGE;
    history_waiting = true;
    cache_session_status("a", "busy", "external-running", "occupied");
    assert(!strcmp(field(listed_session(home_cache, "a"), "phase"), "external-running"));
    cache_session_status("a", "idle", "idle", "");
    assert(!strcmp(field(listed_session(home_cache, "a"), "state"), "idle"));
    assert(!field(listed_session(home_cache, "a"), "reason")[0]);
    assert(!field(listed_session(home_cache, "b"), "state")[0]);
    session_unavailable("b");
    assert(visible_items && shell_page == SHELL_MESSAGE && listed_session(home_cache, "a"));
    assert(!listed_session(home_cache, "b"));
    session_unavailable("a");
    assert(!visible_items && !history_waiting && shell_page == SHELL_AGENT && !stop_pending && !turn_active);
    assert(!board_screen_stop_target("a", turn, sizeof(turn)) && turn_access == SESSION_READ_ONLY);
    assert(!cJSON_GetArraySize(home_cache));
    cJSON_Delete(home_cache);
    home_cache = NULL;
    visible_view = VIEW_SESSIONS;
    strcpy(cached_chat_id, "a");
    chat_cache = cJSON_CreateArray();
    session_unavailable("a");
    assert(!chat_cache && !cached_chat_id[0]);
    visible_view = VIEW_HISTORY;
    turn_access = SESSION_WRITABLE;
    lv_obj_delete(button);
    lv_obj_delete(chat_title);
    lv_obj_delete(state_label);
}

static void test_draft_gestures(void)
{
    lv_obj_t *send = lv_button_create(chat_state);
    lv_obj_t *discard = lv_button_create(chat_state);
    lv_obj_add_event_cb(send, on_draft_action, LV_EVENT_ALL, (void *)1);
    lv_obj_add_event_cb(discard, on_draft_action, LV_EVENT_ALL, NULL);
    draft_label = lv_label_create(chat_state);
    lv_label_set_text(draft_label, "draft");
    draft_visible = true;
    visible_view = VIEW_HISTORY;
    shell_page = SHELL_AGENT;
    strcpy(visible_session_id, "a");
    turn_access = SESSION_WRITABLE;
    turn_active = waiting_history = false;
    posts = 0;
    lv_obj_send_event(send, LV_EVENT_PRESSED, NULL);
    invalidate_draft_action(); // replacement, even with identical text
    click(send);
    lv_obj_send_event(send, LV_EVENT_PRESSED, NULL);
    lv_obj_send_event(send, LV_EVENT_PRESS_LOST, NULL);
    click(send);
    assert(!posts);
    lv_obj_send_event(send, LV_EVENT_PRESSED, NULL);
    click(send);
    lv_obj_send_event(discard, LV_EVENT_PRESSED, NULL);
    click(discard);
    assert(posts == 1 && !strncmp(posted, "confirm ", 8));
    unsigned ticket = atoi(posted + 8);
    assert(!board_screen_draft_action(ticket, "a", "replacement", true, false));
    lv_obj_send_event(send, LV_EVENT_PRESSED, NULL);
    click(send);
    assert(posts == 2 && board_screen_draft_action(ticket, "a", "draft", true, false));
    assert(!board_screen_draft_action(ticket, "a", "draft", true, false));
    send_pending = true;
    assert(board_screen_draft_action(ticket, "a", "draft", true, true));
    assert(!board_screen_draft_action(ticket, "b", "draft", true, true));
    screen_awake = false;
    assert(!board_screen_draft_action(ticket, "a", "draft", true, true));
    invalidate_draft_action();
    screen_awake = true;
    assert(!board_screen_draft_action(ticket, "a", "draft", true, true));
    send_pending = false;
    turn_access = SESSION_RECHECK;
    strcpy(displayed_turn, "busy");
    assert(can_record_draft() && !draft_action_ready(true));
    lv_obj_send_event(send, LV_EVENT_PRESSED, NULL);
    click(send);
    assert(posts == 2);
    strcpy(displayed_turn, "unknown");
    assert(!can_record_draft());
    displayed_turn[0] = 0;
    turn_access = SESSION_READ_ONLY;
    assert(!can_record_draft());
    lv_obj_send_event(send, LV_EVENT_PRESSED, NULL);
    click(send);
    lv_obj_send_event(discard, LV_EVENT_PRESSED, NULL);
    click(discard);
    assert(posts == 3 && !strncmp(posted, "discard ", 8));
    assert(board_screen_draft_action(atoi(posted + 8), "a", "draft", false, false));
    turn_access = SESSION_WRITABLE;
    draft_visible = false;
    posts = 0;
}

static void test_app_preview(void)
{
    lv_obj_t *content = column(lv_screen_active(), 4);
    app_import_package = cJSON_Parse("{\"slug\":\"local-app\",\"title\":\"Test\",\"version\":2}");
    studio_installed = cJSON_CreateArray();
    const char *actions[] = {"安装", "更新", "重新安装", "已安装更高版本"};
    for (int version = 0; version <= 3; ++version) {
        if (version == 1) cJSON_AddItemToArray(studio_installed, cJSON_Duplicate(app_import_package, true));
        if (version) cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(studio_installed, 0),
                                                                            "version"), version);
        lv_obj_clean(content);
        render_app_import(content);
        lv_obj_update_layout(lv_screen_active());
        assert(lv_obj_get_child_count(content) == 4);
        assert(!strcmp(lv_label_get_text(lv_obj_get_child(lv_obj_get_child(content, 2), 1)), "local-app"));
        lv_obj_t *action = lv_obj_get_child(content, 3);
        lv_obj_t *caption = version == 3 ? action : lv_obj_get_child(action, 0);
        assert(!strcmp(lv_label_get_text(caption), tr(actions[version])));
        confirmed_session = 0;
        click(action);
        assert(confirmed_session == (version == 3 ? 0 : 42));
    }
    lv_obj_delete(content);
    cJSON_Delete(studio_installed);
    cJSON_Delete(app_import_package);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    board_ui_set_language(atoi(argv[1]));
    lv_init();
    lv_display_t *display = lv_display_create(SCREEN_W, SCREEN_H);
    _Alignas(LV_DRAW_BUF_ALIGN) static uint16_t pixels[SCREEN_W * SCREEN_H];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(display, flush);
    chat_state = lv_obj_create(lv_screen_active());
    choice_expand = lv_label_create(chat_state);
    setup();
    test_stop_and_revoke();
    test_draft_gestures();
    test_app_preview();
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
    assert(!board_screen_has_unsaved_text());
    lv_textarea_set_text(choice_entry, "QA");
    assert(board_screen_has_unsaved_text());
    assert(!choice_pending && posts == 2);
    send_choice_answer(NULL);
    send_choice_answer(NULL);
    assert(posts == 3 && !strcmp(choice_answer(&guard, "abc", posted + 7, 768), "tQA"));
    finish();
    choice_forget(&guard);
    lv_deinit();
    printf("PASS LVGL %dx%d language %s, app preview, draft, approval, answers, stop and revocation\n", SCREEN_W, SCREEN_H, argv[1]);
}
