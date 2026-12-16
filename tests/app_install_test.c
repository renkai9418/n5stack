// Exercise screen handlers with an in-memory NVS partition. No device or network.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mageai_app_import.h"
#include "es3c40p_strings.h"

typedef int nvs_handle_t, esp_err_t, studio_timer_t, lv_event_t;
enum { ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM, ESP_ERR_NVS_NOT_FOUND,
       ESP_ERR_NVS_NOT_ENOUGH_SPACE, ESP_FAIL, NVS_READONLY, NVS_READWRITE };
enum { SHELL_STUDIO_APP, SHELL_STORE, SHELL_APP_IMPORT, STUDIO_CATALOG, STUDIO_APP,
       FETCH_PENDING, FETCH_READY, FETCH_ERROR, WARN_SOFT, GOOD_SOFT };
typedef struct { int kind; const char *slug; cJSON *data; } studio_result_t;
static int shell = 1, shell_page, studio_next, studio_app_state, studio_catalog_state;
static bool studio_game_started, installed_tab;
static bool screen_powered, app_import_link_ready;
static char app_import_url[APP_IMPORT_URL_BYTES];
#define set_screen_awake(x) ((void)0)
#define APP_IMPORT_TIMEOUT_US 100
static cJSON *studio_installed, *studio_app, *studio_catalog, *app_import_package;
static char studio_slug[33] = "alpha";
static unsigned session;
static int64_t now, app_import_deadline;
static char blob[10002], pending[10002];
static int writes, erases, failure;
enum { OPEN = 1, SIZE, READ, WRITE, COMMIT };
#define ESP_LOGW(...) ((void)0)
#define STUDIO_APP_LIMIT 6
#define lvgl_port_lock(t) true
#define lvgl_port_unlock() ((void)0)
#define lv_event_get_user_data(e) (e)
static unsigned board_screen_app_import_session(void) { return session; }
#define esp_timer_get_time() now
#define studio_timer_for(s) NULL
#define nvs_open(ns,m,p) (*(p)=1, failure == OPEN ? ESP_FAIL : ESP_OK)
#define nvs_close(n) ((void)0)
#define nvs_erase_key(n,k) (++erases, ESP_OK)
static int nvs_get_blob(int n, const char *key, char *data, size_t *len)
{
    assert(!strcmp(key, "studio_apps"));
    if (failure == (data ? READ : SIZE)) return ESP_FAIL;
    if (!blob[0]) return ESP_ERR_NVS_NOT_FOUND;
    if (data) { assert(*len >= strlen(blob)); memcpy(data, blob, strlen(blob)); }
    *len = strlen(blob);
    return ESP_OK;
}
static int nvs_set_blob(int n, const char *key, const char *data, size_t len)
{
    ++writes;
    if (failure == WRITE) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    assert(len <= 10000);
    memcpy(pending, data, len);
    pending[len] = 0;
    return ESP_OK;
}
static int nvs_commit(int n)
{
    if (failure == COMMIT) return ESP_FAIL;
    strcpy(blob, pending);
    return ESP_OK;
}
static void show_shell(int page)
{
    if (page != SHELL_APP_IMPORT) {
        cJSON_Delete(app_import_package);
        app_import_package = NULL;
        session = 0;
    }
    shell_page = page;
}
static void show_toast(const char *title, const char *detail, int kind)
{
    if (board_ui_language() != BOARD_UI_ZH) assert(strcmp(tr(title), title));
}
#include "app_install.inc"

#define ALPHA "{\"slug\":\"alpha\",\"kind\":\"reader\",\"pages\":[\"text\",\"end\"],\"title\":\"A\",\"version\":2}"
#define BETA "{\"slug\":\"beta\",\"kind\":\"timer\",\"seconds\":60,\"title\":\"B\",\"version\":1}"
#define SAVED "[" ALPHA "," BETA "]"
static void reset(const char *stored, int fault)
{
    cJSON_Delete(studio_installed);
    studio_installed = NULL;
    strcpy(blob, stored);
    failure = fault;
    load_studio_installed();
    failure = writes = erases = 0;
    installed_tab = false;
    show_shell(SHELL_STUDIO_APP);
}
static void offer(const char *json)
{
    session = 1;
    shell_page = SHELL_APP_IMPORT;
    app_import_deadline = 100;
    cJSON *app;
    char body[APP_PACKAGE_BYTES + 1];
    strcpy(body, json);
    assert(!board_app_package_parse(body, strlen(body), &app));
    assert(!board_screen_app_import_preview(2, app));
    assert(board_screen_app_import_preview(1, app));
    assert(!board_screen_app_import_preview(1, app));
    board_screen_app_import_link(1, "http://192.0.2.1:8080/import");
    assert(!app_import_link_ready && app_import_package == app);
}
static int failed;
#define CHECK(cond) do { if (!(cond)) {printf("FAIL line %d: %s\n", __LINE__, #cond); ++failed;} } while (0)
int main(int argc, char **argv)
{
    board_ui_set_language(atoi(argv[1]));
    reset(SAVED, 0);
    studio_result_t result = {STUDIO_APP, "alpha", cJSON_Parse(BETA)};
    board_screen_studio_result(&result);
    CHECK(!studio_app && studio_app_state == FETCH_ERROR);
    // Even if an inconsistent detail screen survives, never delete another app.
    if (!studio_app) studio_app = cJSON_Duplicate(result.data, true);
    change_studio_install(NULL);
    CHECK(!writes && installed_package("beta"));
    cJSON_Delete(result.data);
    for (int fault = OPEN; fault <= READ; ++fault) {
        reset(SAVED, fault);
        offer(BETA);
        confirm_app_import((lv_event_t *)1);
        CHECK(!writes && !strcmp(blob, SAVED));
    }
    reset(SAVED, 0);
    offer(BETA);
    now = app_import_deadline;
    confirm_app_import((lv_event_t *)1);
    CHECK(!writes && !strcmp(blob, SAVED));
    now = 0;
    reset(SAVED, 0);
    offer(ALPHA);
    cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(app_import_package, "version"), 1);
    confirm_app_import((lv_event_t *)1);
    CHECK(!writes && !strcmp(blob, SAVED));
    reset(SAVED, 0);
    failure = COMMIT;
    result.data = cJSON_Parse(ALPHA);
    board_screen_studio_result(&result);
    change_studio_install(NULL);
    CHECK(!erases && installed_package("alpha") && !strcmp(blob, SAVED));
    cJSON_Delete(result.data);
    CHECK(!studio_storage_ready);
    // If the blob did make it through despite a commit error, read it back before any edit.
    strcpy(blob, pending);
    failure = 0;
    CHECK(save_studio_app(studio_app, true) != ESP_OK && writes == 1);
    load_studio_installed();
    CHECK(!installed_package("alpha") && installed_package("beta"));
    const char *invalid[] = {"[", "[]extra", "{}", "[null]", "[" ALPHA "," ALPHA "]"};
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); i++) {
        reset(invalid[i], 0);
        CHECK(!studio_storage_ready && save_studio_app(studio_app, true) != ESP_OK && !writes);
    }
    reset(SAVED, 0);
    failure = WRITE;
    offer(BETA);
    confirm_app_import((lv_event_t *)1);
    CHECK(!studio_storage_ready && !strcmp(blob, SAVED) && writes == 1);
    failure = 0;
    load_studio_installed();
    CHECK(studio_storage_ready && installed_package("alpha"));
    reset("", 0);
    offer(ALPHA);
    confirm_app_import((lv_event_t *)2);
    CHECK(!writes);
    confirm_app_import((lv_event_t *)1);
    confirm_app_import((lv_event_t *)1);
    CHECK(writes == 1 && installed_tab && app_version(installed_package("alpha")) == 2);
    offer(ALPHA);
    confirm_app_import((lv_event_t *)1);
    CHECK(writes == 2 && cJSON_GetArraySize(studio_installed) == 1);
    offer(BETA);
    confirm_app_import((lv_event_t *)1);
    CHECK(writes == 3 && cJSON_GetArraySize(studio_installed) == 2);
    installed_tab = false;
    show_shell(SHELL_STUDIO_APP);
    result.data = cJSON_Parse(ALPHA);
    cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(result.data, "version"), 3);
    board_screen_studio_result(&result);
    cJSON_Delete(result.data);
    change_studio_install((lv_event_t *)1);
    change_studio_install((lv_event_t *)1);
    CHECK(writes == 4 && !erases && app_version(installed_package("alpha")) == 3);
    load_studio_installed();
    CHECK(app_version(installed_package("alpha")) == 3 && installed_package("beta"));
    change_studio_install(NULL);
    change_studio_install(NULL);
    CHECK(writes == 5 && erases == 1 && !installed_package("alpha") && installed_package("beta"));
    // Fill all 6 slots. Only replacement of an existing app can succeed.
    for (int i = 0; i < STUDIO_APP_LIMIT; ++i) {
        char json[sizeof(BETA)];
        strcpy(json, BETA);
        strstr(json, "beta")[0] = (char)('c' + i);
        offer(json);
        confirm_app_import((lv_event_t *)1);
    }
    CHECK(writes == 10 && cJSON_GetArraySize(studio_installed) == STUDIO_APP_LIMIT);
    show_shell(SHELL_STORE);
    offer(BETA);
    confirm_app_import((lv_event_t *)1);
    CHECK(writes == 11 && cJSON_GetArraySize(studio_installed) == STUDIO_APP_LIMIT);
    cJSON_Delete(studio_installed);
    cJSON_Delete(studio_app);
    cJSON_Delete(app_import_package);
    if (!failed) printf("PASS app install, identity, deadline, recovery, versions, capacity, bookmarks sd=%d lang=%s\n",
                        CONFIG_MAGEAI_ES3C40P, argv[1]);
    return failed != 0;
}
