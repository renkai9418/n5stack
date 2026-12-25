// Render the two screens with the production fonts. Pixels are optional host evidence.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "es3c40p_strings.h"
#include "message_reader.h"
#include "chat_markdown.h"
#include "note_drafts.h"
#include "es3c40p_voice.h"

#define CONFIG_MAGEAI_ES3C40P (!CONFIG_MAGEAI_YIXING_Y2)
#define SCREEN_W (CONFIG_MAGEAI_YIXING_Y2 ? 240 : 320)
#define SCREEN_H (CONFIG_MAGEAI_YIXING_Y2 ? 320 : 480)
#define PAGE_INSET 12
#define lvgl_port_lock(x) true
#define lvgl_port_unlock() ((void)0)
#define nav_action(a, b) ((void)0)
#define show_toast(...) ((void)0)
#define show_shell(pg) (shell_page = pg)
#define board_studio_voice_configured() true
#define board_wifi_full_history_available() true
#define ESP_LOGW(...) ((void)0)
#define heap_caps_malloc(n, flags) (low_memory ? NULL : (test_allocations[pools++] = malloc(n)))
static lv_font_t font_small, font_body, font_title, font_chat_bold, font_chat_code;
static lv_obj_t *shell, *items, *state_label;
static cJSON *visible_items;
enum { VIEW_HISTORY };
static int shell_page, visible_view = VIEW_HISTORY;
static bool recording_active, transcription_pending, low_memory;
static void note_record_toggle(lv_event_t *event) {}
static void switch_note(lv_event_t *event) {}
static void note_control_post(bool discard) { assert(0); }
static void note_save(lv_event_t *event) {}
static void note_open_history(lv_event_t *event) {}
static void browse_history(lv_event_t *event) {}
static void change_message_page(lv_event_t *event) {}
static void read_more(lv_event_t *event) {}
static void *test_allocations[3];
static size_t pools;
#include "reader_ui.inc"

_Alignas(LV_DRAW_BUF_ALIGN) static uint16_t pixels[SCREEN_W * SCREEN_H];
static lv_point_t pointer_pos;
static lv_indev_state_t pointer_state = LV_INDEV_STATE_RELEASED;

static void pointer_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = pointer_pos;
    data->state = pointer_state;
}

static void drag_vertical(lv_indev_t *indev, int32_t x, int32_t y_start, int32_t y_end)
{
    pointer_pos = (lv_point_t){x, y_start};
    pointer_state = LV_INDEV_STATE_PRESSED;
    lv_indev_read(indev);
    const int steps = 8;
    for (int i = 1; i <= steps; ++i) {
        pointer_pos.y = y_start + (y_end - y_start) * i / steps;
        lv_indev_read(indev);
    }
    pointer_state = LV_INDEV_STATE_RELEASED;
    lv_indev_read(indev);
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *bytes)
{
    lv_display_flush_ready(display);
}

static void frame(const char *name)
{
    const char *dir = getenv("Y2_FRAMES");
    if (!dir || SCREEN_W != 240 || low_memory || board_ui_language() != BOARD_UI_ZH) return;
    lv_obj_update_layout(lv_screen_active());
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
    char dest[4096];
    snprintf(dest, sizeof(dest), "%s/%s.rgb565", dir, name);
    FILE *fp = fopen(dest, "wb");
    assert(fp && fwrite(pixels, 1, sizeof(pixels), fp) == sizeof(pixels));
    fclose(fp);
}

static void note_check(unsigned n, bool extra)
{
    while (notes.count) note_remove(&notes);
    if (extra) {
        assert(note_begin(&notes));
        assert(note_append(&notes, "x", malloc));
        note_finish(&notes, false);
    }
    assert(note_begin(&notes));
    char text[4096] = {0};
    const char *sentence = "今天讨论了下周的测试计划。先让设备在桌面静置，再记录一晚的待机数据。"
        "第二天上午，对比两台设备的电量变化，核对每一段录音的开头和结尾。随后测试断网恢复和切换草稿。";
    size_t bytes = strlen(sentence);
    assert(bytes % 3 == 0 && n * 3 < sizeof(text));
    for (unsigned i = 0; i < n; i++) memcpy(text + 3 * i, sentence + (3 * i % bytes), 3);
    memcpy(text + 3 * (n - 4), "录音完毕", 12);
    assert(note_append(&notes, text, malloc));
    studio_note_recording = true;
    lv_obj_t *content = page(SHELL_STUDIO_VOICE);
    lv_obj_update_layout(lv_screen_active());
    const char *live = lv_label_get_text(studio_note_label);
    assert(strlen(live) >= 12 && !strcmp(live + strlen(live) - 12, "录音完毕"));
    studio_note_recording = false;
    note_finish(&notes, false);
    reset_note_controls();
    refresh_studio_voice();
    lv_obj_update_layout(lv_screen_active());
    lv_area_t view, outer;
    lv_obj_get_coords(studio_note_view, &view);
    lv_obj_get_coords(content, &outer);
    int visible = (view.y2 < outer.y2 ? view.y2 : outer.y2) - view.y1 + 1;
    assert(visible >= 120 && !lv_obj_get_scroll_bottom(content) && !lv_obj_get_scroll_right(studio_note_pages));
    assert(lv_obj_has_flag(studio_note_view, LV_OBJ_FLAG_CLICKABLE) &&
           lv_obj_has_flag(studio_note_view, LV_OBJ_FLAG_SCROLLABLE));
    if (lv_obj_get_scroll_bottom(studio_note_view) > 0) {
        lv_indev_t *indev = lv_indev_get_next(NULL);
        assert(indev);
        const int32_t cx = (view.x1 + view.x2) / 2;
        drag_vertical(indev, cx, view.y2 - 12, view.y1 + 12);
        assert(lv_obj_get_scroll_y(studio_note_view) > 0);
        lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
        // Side-key down scrolls through the current draft page, then turns to page 2.
        assert(side_key_scroll_reader(1) && lv_obj_get_scroll_y(studio_note_view) > 0);
        if (n >= 900) {
            unsigned steps = 0;
            while (note_current(&notes)->page == 0 && steps++ < 16) assert(side_key_scroll_reader(1));
            assert(note_current(&notes)->page == 1 && lv_obj_get_scroll_y(studio_note_view) == 0);
            assert(side_key_scroll_reader(-1) && note_current(&notes)->page == 0);
        } else {
            lv_obj_scroll_to_y(studio_note_view, 0, LV_ANIM_OFF);
        }
    }
    if (n == 900) frame(extra ? "note-two" : "note-one");
    char rebuilt[4096] = {0};
    unsigned pages = 0;
    do {
        const char *part = lv_label_get_text(studio_note_label);
        assert(strlen(rebuilt) + strlen(part) < sizeof(rebuilt));
        strcat(rebuilt, part);
        ++pages;
        if (lv_obj_has_state(studio_note_next, LV_STATE_DISABLED)) break;
        lv_obj_send_event(studio_note_next, LV_EVENT_CLICKED, NULL);
        assert(pages <= 10);
    } while (true);
    assert(!strcmp(rebuilt, text));
    printf("note drafts=%u bytes=%zu visible_px=%d pages=%u match=yes\n", notes.count, strlen(text), visible, pages);
    if (!extra) return;
    lv_obj_send_event(note_more, LV_EVENT_CLICKED, NULL);
    assert(note_menu_open);
    frame("note-menu");
    lv_obj_send_event(studio_note_discard, LV_EVENT_CLICKED, NULL);
    assert(note_discard_armed);
    close_note_confirmation();
    assert(!note_menu_open && !note_discard_armed && notes.count == 2);
    lv_obj_send_event(note_more, LV_EVENT_CLICKED, NULL);
    lv_obj_send_event(studio_note_discard, LV_EVENT_CLICKED, NULL);
    assert(note_discard_armed && notes.count == 2);
    close_note_confirmation();
    studio_note_finalizing = true;
    note_progress = (note_progress_t){.draft = 1, .converted = 2, .pending = 3, .failed = 1,
                                      .can_retry = true, .paused = true};
    refresh_studio_voice();
    frame("note-pending");
    assert(!lv_obj_has_state(studio_voice_button, LV_STATE_DISABLED));
    note_progress.waiting_reply = true;
    refresh_studio_voice();
    assert(lv_obj_has_state(studio_voice_button, LV_STATE_DISABLED));
    note_progress = (note_progress_t){0};
    studio_note_finalizing = false;
}

static void reader_check(void)
{
    strcpy(visible_session_id, "s1");
    shell_page = SHELL_AGENT;
    state_label = lv_screen_active();
    items = column(lv_screen_active(), 0);
    lv_obj_add_flag(items, LV_OBJ_FLAG_HIDDEN);
    const char *prefix = "## 回归计划\n\n**重点** 检查充电显示\n\n|设备|状态|\n|---|---|\n|Y2|待测|\n\n";
    char full[2000];
    snprintf(full, sizeof(full), "%s%s", prefix, "> 先记录电压");
    cJSON *preview = cJSON_CreateObject();
    cJSON_AddStringToObject(preview, "id", "m1");
    cJSON_AddStringToObject(preview, "role", "assistant");
    cJSON_AddStringToObject(preview, "text", prefix);
    cJSON_AddTrueToObject(preview, "truncated");
    visible_items = cJSON_CreateArray();
    cJSON_AddItemToArray(visible_items, preview);
    lv_obj_t *card = add_message(preview);
    lv_obj_t *rich = lv_obj_get_child(card, 0);
    assert(lv_obj_check_type(rich, &lv_spangroup_class));
    assert(lv_spangroup_get_span_count(rich) > 2);
    cJSON *expanded = cJSON_Duplicate(visible_items, true);
    cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(expanded, 0), "text"), full);
    strcpy(reading_id, "m1");
    board_screen_message_result("s1", expanded);
    assert(reading_text && !strcmp(reading_text, full) && shell_page == SHELL_MESSAGE);
    lv_obj_t *content = page(SHELL_MESSAGE);
    lv_obj_t *body = lv_obj_get_child(content, 1);
    assert(lv_obj_check_type(body, &lv_spangroup_class));
    assert(lv_spangroup_get_span_count(body) >= 7 && reading_truncated);
    frame("message-rich");
    cJSON *hist = cJSON_CreateObject();
    cJSON_AddItemToObject(hist, "message", cJSON_Duplicate(cJSON_GetArrayItem(expanded, 0), true));
    history_waiting = true;
    shell_page = SHELL_AGENT;
    board_screen_history_result("s1", hist);
    content = page(SHELL_MESSAGE);
    body = lv_obj_get_child(content, 1);
    assert(lv_obj_check_type(body, &lv_spangroup_class) && reading_truncated);
    frame("history-rich");
    free(reading_text);
    reading_text = calloc(1, 8192);
    strcpy(reading_text, "|机型|结果|\n|-|-|\n");
    for (int i = 0; i < 60; i++) strcat(reading_text, "|Y2|**已完成**|\n");
    reading_truncated = false;
    reading_page = 0;
    do {
        content = page(SHELL_MESSAGE);
        assert(reading_pages > 1 && reading_pages <= 10);
        body = lv_obj_get_child(content, 2);
        assert(lv_obj_check_type(body, &lv_spangroup_class));
        if (reading_page == 0) {
            frame("message-table");
            if (lv_obj_get_scroll_bottom(content) > 0) {
                assert(side_key_scroll_reader(1) && lv_obj_get_scroll_y(content) > 0);
                unsigned steps = 0;
                while (reading_page == 0 && steps++ < 20) assert(side_key_scroll_reader(1));
                assert(reading_page == 1);
                reading_page = 0;
                lv_obj_scroll_to_y(content, 0, LV_ANIM_OFF);
            }
        }
    } while (++reading_page < reading_pages);
    printf("expanded/history Markdown, retained truncation, table rows=60 pages=%u\n", reading_pages);
    free(reading_text);
    reading_text = NULL;
    cJSON_Delete(hist);
    cJSON_Delete(expanded);
    cJSON_Delete(visible_items);
    visible_items = NULL;
    lv_obj_delete(items);
}

static void stress(void)
{
    items = column(lv_screen_active(), 0);
    lv_obj_add_flag(items, LV_OBJ_FLAG_HIDDEN);
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "id", "m2");
    cJSON_AddStringToObject(msg, "role", "assistant");
    cJSON_AddTrueToObject(msg, "truncated");
    char raw[3072] = {0};
    for (int i = 0; i < 48; i++) strcat(raw, "**强调** 正文 ");
    cJSON_AddStringToObject(msg, "text", raw);
    cJSON *array = cJSON_CreateArray();
    for (int i = 0; i < 12; i++) cJSON_AddItemToArray(array, cJSON_Duplicate(msg, true));
    unsigned shown = 0;
    size_t available = 0;
    for (int i = 0; i < 40; i++) {
        lv_obj_clean(items);
        render_recent_messages(array);
        shown = lv_obj_get_child_count(items);
        if (!low_memory) assert(shown == 12);
        assert(shown >= 2);
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_BUILTIN
        lv_mem_monitor_t memory = {0};
        lv_mem_monitor(&memory);
        available = memory.free_size;
        assert(available > 10000 && lv_mem_test() == LV_RESULT_OK);
#endif
    }
    printf("PASS 40 rebuilds x 12 dense previews, extra pools=%zu, cards_and_hint=%u, free=%zu\n",
           pools, shown, available);
    cJSON_Delete(array);
    lv_obj_delete(items);
    cJSON_Delete(msg);
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "zh";
    low_memory = !strcmp(mode, "low-memory");
    board_ui_set_language(!strcmp(mode, "en") ? BOARD_UI_EN : !strcmp(mode, "ja") ? BOARD_UI_JA : BOARD_UI_ZH);
    lv_init();
    lv_display_t *display = lv_display_create(SCREEN_W, SCREEN_H);
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(display, flush);
    lv_indev_t *pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(pointer, pointer_read);
    extend_display_pool();
    base();
    note_check(230, false);
    note_check(900, false);
    note_check(900, true);
    while (notes.count) note_remove(&notes);
    reader_check();
    stress();
    lv_deinit();
    while (pools) free(test_allocations[--pools]);
    printf("PASS LVGL reader %dx%d %s\n", SCREEN_W, SCREEN_H, mode);
}
