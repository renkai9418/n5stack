#include "yixing_y2_power.h"
#include "es3c40p_wifi.h"
#if CONFIG_MAGEAI_YIXING_Y2
#include "es3c40p.h"
#endif
#include "agent_link_session.h"
#include "agent_link_choice.h"
#include "es3c40p_portal.h"
#include "es3c40p_relay.h"
#if CONFIG_MAGEAI_OTA_UPDATES
#include "mageai_ota.h"
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "nvs.h"
#include "nvs_flash.h"

#define SETTINGS_NAMESPACE "mageai"
#define SETTINGS_KEY "wifi_v1"
#define KNOWN_KEY "wifi_known_v1"
#define HTTP_RESPONSE_LIMIT (48 * 1024)
#define DRAFT_LIMIT 1024
#define SESSION_CONTEXT_MAX_AGE_US (300LL * 1000000)

typedef struct {
    char ssid[33];
    char password[64];
    char address[16];
    uint16_t port;
    char token[65];
    char certificate[1024];
} wifi_settings_t;

typedef struct {
    uint32_t seq;
    char action[16];
    char session[33];
    char text[DRAFT_LIMIT];
    int64_t dispatch_deadline_us;
    uint8_t *pcm;
    size_t bytes;
    board_voice_stream_t *stream;
} wifi_job_t;

static wifi_settings_t settings;
static bool configured;
static esp_netif_t *ap_netif;
static atomic_bool portal_active;
static atomic_bool have_network;
static atomic_bool portal_trial;
static atomic_bool device_scan_done;
static bool device_setup;
static bool device_scanning;
static portal_network_t candidate;
static portal_network_t known_networks[BOARD_KNOWN_NETWORKS];
static size_t known_count;
static TickType_t setup_started;
static TickType_t trial_started;
static TickType_t saved_at;
static bool saved;
static atomic_bool online;
static atomic_bool reconnect;
static QueueHandle_t jobs;
static QueueHandle_t results;
static char previous_session[33];
static char previous_request[REQUEST_ID_CAPACITY];
static portMUX_TYPE send_lock = portMUX_INITIALIZER_UNLOCKED;
static send_gate_t send_gate;
static atomic_bool workstation_unpaired;
static atomic_bool relay_message_expansion;
static atomic_bool workstation_history_browse;
static choice_guard_t choices;
static atomic_uint choice_seq;
static atomic_uint studio_voice_pause;
static atomic_uint studio_voice_ack;
static unsigned studio_voice_generation;

static struct {
    char session[33];
    char turn[SESSION_TURN_CAPACITY];
    double fence;
    int64_t server_ms;
    int64_t received_us;
} session_context;

static const char *field(const cJSON *json, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

static bool copy_field(char *dest, size_t limit, const cJSON *json, const char *key)
{
    const char *value = field(json, key);
    if (!value || strlen(value) >= limit) {
        return false;
    }
    strcpy(dest, value);
    return true;
}

static bool private_address(const char *address)
{
    struct in_addr addr;
    if (inet_pton(AF_INET, address, &addr) != 1) {
        return false;
    }
    uint32_t ip = ntohl(addr.s_addr);
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
}

static esp_err_t save_settings(const wifi_settings_t *value)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, SETTINGS_KEY, value, sizeof(*value));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    return err;
}

static void load_known(nvs_handle_t nvs)
{
    size_t length = sizeof(known_networks);
    if (nvs_get_blob(nvs, KNOWN_KEY, known_networks, &length) != ESP_OK ||
        length != sizeof(known_networks)) return;
    for (size_t i = 0; i < BOARD_KNOWN_NETWORKS; ++i) {
        portal_network_t *network = &known_networks[i];
        if (!network->ssid[0] || !memchr(network->ssid, 0, sizeof(network->ssid)) ||
            !memchr(network->password, 0, sizeof(network->password))) break;
        ++known_count;
    }
}

static void remember_settings(void)
{
    if (!settings.ssid[0] ||
        (known_count && !strcmp(known_networks[0].ssid, settings.ssid) &&
        !strcmp(known_networks[0].password, settings.password))) return;

    portal_network_t next[BOARD_KNOWN_NETWORKS] = {0};
    strcpy(next[0].ssid, settings.ssid);
    strcpy(next[0].password, settings.password);
    size_t count = 1;
    for (size_t i = 0; i < known_count && count < BOARD_KNOWN_NETWORKS; ++i) {
        if (strcmp(known_networks[i].ssid, settings.ssid)) next[count++] = known_networks[i];
    }
    memcpy(known_networks, next, sizeof(known_networks));
    known_count = count;
    nvs_handle_t nvs;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        if (nvs_set_blob(nvs, KNOWN_KEY, known_networks, sizeof(known_networks)) == ESP_OK) {
            nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
}

void board_wifi_remember_connected(void)
{
    if (board_wifi_online()) remember_settings();
}

size_t board_wifi_known_count(void)
{
    return known_count;
}

size_t board_wifi_saved_networks(board_wifi_network_t *networks, size_t capacity)
{
    const size_t count = known_count < capacity ? known_count : capacity;
    for (size_t i = 0; i < count; ++i) {
        strlcpy(networks[i].ssid, known_networks[i].ssid, sizeof(networks[i].ssid));
        networks[i].secured = known_networks[i].password[0] != 0;
    }
    return count;
}

static esp_err_t store_binding(wifi_settings_t *next, const cJSON *frame)
{
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(frame, "port");
    if (!copy_field(next->address, sizeof(next->address), frame, "address") || !private_address(next->address) ||
        !copy_field(next->token, sizeof(next->token), frame, "token") || strlen(next->token) != 64 ||
        strspn(next->token, "0123456789abcdef") != 64 ||
        !copy_field(next->certificate, sizeof(next->certificate), frame, "certificate") ||
        strncmp(next->certificate, "-----BEGIN CERTIFICATE-----\n", 28) ||
        !strstr(next->certificate, "\n-----END CERTIFICATE-----") ||
        !cJSON_IsNumber(port) || port->valuedouble < 1024 || port->valuedouble > 65535 ||
        port->valuedouble != port->valueint) {
        return ESP_ERR_INVALID_ARG;
    }
    next->port = port->valueint;
    return save_settings(next);
}

esp_err_t board_wifi_store(const cJSON *frame)
{
    wifi_settings_t next = {0};
    if (!copy_field(next.ssid, sizeof(next.ssid), frame, "ssid") || !next.ssid[0] ||
        !copy_field(next.password, sizeof(next.password), frame, "password") ||
        (next.password[0] && strlen(next.password) < 8)) return ESP_ERR_INVALID_ARG;
    return store_binding(&next, frame);
}

esp_err_t board_wifi_bind(const cJSON *frame)
{
    wifi_settings_t next = settings;
    return next.ssid[0] ? store_binding(&next, frame) : ESP_ERR_INVALID_STATE;
}

esp_err_t board_wifi_clear(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(nvs, SETTINGS_KEY);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_erase_key(nvs, KNOWN_KEY);
    }
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err == ESP_OK ? board_relay_clear() : err;
}

static atomic_bool low_power_requested;
static int8_t applied_tx_power = -1;

static void apply_wifi_tx_power(bool force)
{
    const int8_t target = atomic_load(&low_power_requested) ? 52 : 78;
    if (!force && applied_tx_power == target) return;
    if (esp_wifi_set_max_tx_power(target) == ESP_OK) applied_tx_power = target;
}

void board_wifi_set_low_power(bool low_power)
{
    atomic_store(&low_power_requested, low_power);
    apply_wifi_tx_power(false);
}

static void link_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *data)
{
    (void)arg;
    (void)data;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        atomic_store(&device_scan_done, true);
    } else if (event_base == IP_EVENT) {
        atomic_store(&online, event_id == IP_EVENT_STA_GOT_IP);
    } else {
        if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) apply_wifi_tx_power(true);
        atomic_store(&online, false);
        atomic_store(&reconnect, true);
    }
}

esp_err_t board_http_exchange(esp_http_client_handle_t client, const void *body, size_t body_size,
    char *response, size_t capacity, size_t *response_length, int *status_code)
{
    if (response_length) *response_length = 0;
    if (status_code) *status_code = 0;
    if (!client || !response || !capacity || (body_size && !body)) return ESP_ERR_INVALID_ARG;
    response[0] = '\0';

    esp_err_t err = esp_http_client_open(client, (int)body_size);
    if (err != ESP_OK) return err;

    size_t written = 0;
    while (written < body_size) {
        const int sent = esp_http_client_write(client, (const char *)body + written, (int)(body_size - written));
        if (sent <= 0) {
            esp_http_client_close(client);
            return ESP_FAIL;
        }
        written += (size_t)sent;
    }

    return board_http_read_response(client, response, capacity, response_length, status_code);
}

esp_err_t board_http_read_response(esp_http_client_handle_t client, char *response, size_t capacity,
    size_t *response_length, int *status_code)
{
    if (response_length) *response_length = 0;
    if (status_code) *status_code = 0;
    if (!client || !response || !capacity) return ESP_ERR_INVALID_ARG;
    response[0] = '\0';
    const int64_t content_length = esp_http_client_fetch_headers(client);
    if (content_length < 0) {
        esp_http_client_close(client);
        return ESP_ERR_HTTP_FETCH_HEADER;
    }
    if (status_code) *status_code = esp_http_client_get_status_code(client);
    if (content_length >= (int64_t)capacity) {
        esp_http_client_close(client);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t total = 0;
    for (;;) {
        if (total == capacity - 1) {
            char extra;
            const int more = esp_http_client_read(client, &extra, 1);
            if (more > 0) {
                esp_http_client_close(client);
                return ESP_ERR_INVALID_SIZE;
            }
            if (more < 0) {
                esp_http_client_close(client);
                return ESP_FAIL;
            }
            break;
        }
        const int chunk = esp_http_client_read(client, response + total, (int)(capacity - 1 - total));
        if (chunk < 0) {
            esp_http_client_close(client);
            return ESP_FAIL;
        }
        if (chunk == 0) break;
        total += (size_t)chunk;
    }
    if ((content_length > 0 && (size_t)content_length != total) ||
        !esp_http_client_is_complete_data_received(client)) {
        esp_http_client_close(client);
        return ESP_ERR_HTTP_INCOMPLETE_DATA;
    }
    response[total] = '\0';
    if (response_length) *response_length = total;
    return ESP_OK;
}

// /history?browse= accepts a 170-byte cursor in addition to the session path.
#define WORKSTATION_URL_CAPACITY 288

static bool workstation_url(char url[WORKSTATION_URL_CAPACITY], const char *path)
{
    const int n = snprintf(url, WORKSTATION_URL_CAPACITY, "https://%s:%u/v1%s", settings.address, settings.port, path);
    return n > 0 && n < WORKSTATION_URL_CAPACITY;
}

static cJSON *call(const char *path, const void *body, size_t size, const char *content_type,
    bool mutation, wifi_result_t *result)
{
    if (board_relay_configured()) {
        return board_relay_call(path, body, size, content_type, mutation, result, NULL);
    }
    char url[WORKSTATION_URL_CAPACITY];
    if (!workstation_url(url, path)) {
        strlcpy(result->error, "Invalid workstation path", sizeof(result->error));
        return NULL;
    }
    char *incoming = heap_caps_malloc(HTTP_RESPONSE_LIMIT, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!incoming) {
        snprintf(result->error, sizeof(result->error), "Out of memory");
        return NULL;
    }

    esp_http_client_config_t config = {
        .url = url, .timeout_ms = 25000, .cert_pem = settings.certificate,
        .common_name = "mageai-workstation", .disable_auto_redirect = true,
        .buffer_size = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(incoming);
        snprintf(result->error, sizeof(result->error), "HTTPS unavailable");
        return NULL;
    }
    char authorization[72];
    snprintf(authorization, sizeof(authorization), "Bearer %s", settings.token);
    esp_http_client_set_header(client, "Authorization", authorization);
    if (body) {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        esp_http_client_set_header(client, "Content-Type", content_type);
    }
    size_t length = 0;
    int status = 0;
    esp_err_t err = board_http_exchange(client, body, body ? size : 0, incoming, HTTP_RESPONSE_LIMIT,
        &length, &status);
    esp_http_client_cleanup(client);
    cJSON *response = err == ESP_OK ? cJSON_ParseWithLength(incoming, length + 1) : NULL;
    free(incoming);

    if (status >= 200 && status < 300 && cJSON_IsObject(response)) {
        return response;
    }
    result->delivery_unknown = mutation && (err != ESP_OK || status >= 500 || (status >= 200 && status < 300));
    const char *error = field(response, "error");
    if (status == 401 && error && !strcmp(error, "unauthorized")) error = WIFI_WORKSTATION_UNPAIRED;
    snprintf(result->error, sizeof(result->error), "%s",
        result->delivery_unknown ? "Delivery unknown. Refresh history." :
        error ? error : err != ESP_OK ? "Workstation unreachable over HTTPS" : "Invalid workstation reply");
    cJSON_Delete(response);
    return NULL;
}

static bool remember_session_context(const char *session, const cJSON *snapshot)
{
    session_context.session[0] = 0;
    const char *id = field(cJSON_GetObjectItemCaseSensitive(snapshot, "session"), "id");
    if (id && strcmp(id, session)) return false;
    const cJSON *turn = cJSON_GetObjectItemCaseSensitive(snapshot, "turn");
    if (session_access(field(turn, "state")) != SESSION_WRITABLE) return true;

    // Never announce recovery on an idle snapshot without a valid write fence.
    const cJSON *fence = cJSON_GetObjectItemCaseSensitive(snapshot, "fence");
    const cJSON *time = cJSON_GetObjectItemCaseSensitive(snapshot, "serverTime");
    if (!cJSON_IsNumber(fence) || fence->valuedouble < 0 || fence->valuedouble > 9007199254740991.0 ||
        fence->valuedouble != (int64_t)fence->valuedouble ||
        !cJSON_IsNumber(time) || time->valuedouble < 1e12 || time->valuedouble >= 1e13) {
        return false;
    }
    const char *turn_id = session_stop_target(field(turn, "state"), field(turn, "turnId"));
    strlcpy(session_context.session, session, sizeof(session_context.session));
    strlcpy(session_context.turn, turn_id, sizeof(session_context.turn));
    session_context.fence = fence->valuedouble;
    session_context.server_ms = (int64_t)time->valuedouble;
    session_context.received_us = esp_timer_get_time();
    return true;
}

static cJSON *history(const char *session, wifi_result_t *result)
{
    char path[70];
    snprintf(path, sizeof(path), "/sessions/%s/history?compact=1", session);
    cJSON *snapshot = call(path, NULL, 0, NULL, false, result);
    if (snapshot && !remember_session_context(session, snapshot)) {
        cJSON_Delete(snapshot);
        strlcpy(result->error, "Invalid workstation reply", sizeof(result->error));
        return NULL;
    }
    if (!snapshot && session_denied(result->error)) session_context.session[0] = 0;
    if (snapshot) {
        atomic_store(&relay_message_expansion, cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot, "messageExpansion")));
        atomic_store(&workstation_history_browse, cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot, "historyBrowse")));
    }
    const char *state = field(cJSON_GetObjectItemCaseSensitive(snapshot, "turn"), "state");
    const char *id = field(cJSON_GetObjectItemCaseSensitive(snapshot, "session"), "id");
    choice_observe(&choices, cJSON_GetObjectItemCaseSensitive(snapshot, "choice"), state,
        id && !strcmp(id, session_context.session) ? session_context.session : "",
        session_context.turn, session_context.fence, session_context.server_ms);
    return snapshot;
}

static bool session_context_ready(const char *session)
{
    return session_context.session[0] && !strcmp(session, session_context.session) &&
        esp_timer_get_time() - session_context.received_us < SESSION_CONTEXT_MAX_AGE_US;
}

static bool ensure_session_context(const char *session, const char *stop_turn, wifi_result_t *result)
{
    // A cached write grant cannot establish that the session is still idle.
    // A fresh read may invalidate a gesture but must not retarget it to a new workstation.
    const bool same_session = !strcmp(session_context.session, session);
    const double previous_fence = session_context.fence;
    cJSON *snapshot = history(session, result);
    if (!snapshot) return false;
    const char *state = field(cJSON_GetObjectItemCaseSensitive(snapshot, "turn"), "state");
    const char *id = field(cJSON_GetObjectItemCaseSensitive(snapshot, "session"), "id");
    const char *error = NULL;
    if (!session_context_ready(session)) error = session_denied(state) ? state : "Session unavailable";
    else if (!stop_turn && (!id || strcmp(id, session) ||
             (same_session && previous_fence != session_context.fence))) {
        session_context.session[0] = 0;
        error = "stale-workstation";
    } else if (!stop_turn && session_turn_active(state)) error = "busy";
    else if (stop_turn && !session_turn_active(state)) error = "no-active-turn";
    else if (stop_turn && (!id || strcmp(id, session) || !stop_turn[0] ||
                           strcmp(stop_turn, session_context.turn))) error = "turn-changed";
    if (error) strlcpy(result->error, error, sizeof(result->error));
    cJSON_Delete(snapshot);
    return !error;
}

static cJSON *call_mutation(const char *path, const char *body, wifi_result_t *result)
{
    cJSON *reply = call(path, body, strlen(body), "application/json", true, result);
    if (!reply && session_refresh_required(result->error)) {
        session_context.session[0] = 0;
    }
    if (!reply && !strcmp(result->error, "no-active-turn")) session_context.turn[0] = 0;
    return reply;
}

static cJSON *mutate(const wifi_job_t *job, wifi_result_t *result)
{
    const bool is_send = !strcmp(job->action, "send");
    if (!ensure_session_context(job->session, is_send ? NULL : job->text, result)) return NULL;
    const int64_t server_ms = session_context.server_ms +
        (esp_timer_get_time() - session_context.received_us) / 1000;
    if (server_ms < 1000000000000LL || server_ms >= 10000000000000LL) {
        strlcpy(result->error, "Session unavailable", sizeof(result->error));
        return NULL;
    }
    char id[REQUEST_ID_CAPACITY];
    snprintf(id, sizeof(id), "%lld-%08lx%08lx%08lx%08lx", (long long)server_ms,
        (unsigned long)esp_random(), (unsigned long)esp_random(),
        (unsigned long)esp_random(), (unsigned long)esp_random());
    cJSON *payload = cJSON_CreateObject();
    const bool complete = payload && cJSON_AddStringToObject(payload, "requestId", id) &&
        cJSON_AddNumberToObject(payload, "fence", session_context.fence) &&
        cJSON_AddStringToObject(payload, is_send ? "text" : "turnId", job->text);
    char *body = complete ? cJSON_PrintUnformatted(payload) : NULL;
    cJSON_Delete(payload);
    if (!body) {
        snprintf(result->error, sizeof(result->error), "Out of memory");
        return NULL;
    }
    const bool expired = esp_timer_get_time() >= job->dispatch_deadline_us;
    portENTER_CRITICAL(&send_lock);
    const bool dispatch = !expired && send_publish(&send_gate, job->seq, id);
    portEXIT_CRITICAL(&send_lock);
    if (!dispatch) {
        cJSON_free(body);
        strlcpy(result->error, is_send ? "Send expired" : "turn-changed", sizeof(result->error));
        return NULL;
    }
    if (is_send) {
        strcpy(previous_session, job->session);
        strcpy(previous_request, id);
        strcpy(result->request_id, id);
    }
    char path[70];
    snprintf(path, sizeof(path), "/sessions/%s/%s", job->session, job->action);
    cJSON *reply = call_mutation(path, body, result);
    if (reply || result->delivery_unknown) session_context.turn[0] = 0;
    cJSON_free(body);
    return reply;
}

static cJSON *submit_choice_job(const wifi_job_t *job, wifi_result_t *result)
{
    // A quiet history poll can finish between review and dispatch. Re-read
    // even with a fresh write fence and compare the complete reviewed choice.
    if (!choice_answer(&choices, job->session, job->text, BOARD_ANSWER_MAX_BYTES)) {
        strlcpy(result->error, "choice-expired", sizeof(result->error));
        return NULL;
    }
    cJSON *snapshot = history(job->session, result);
    if (!snapshot) return NULL;
    cJSON_Delete(snapshot);
    const char *answer = choice_answer(&choices, job->session, job->text, BOARD_ANSWER_MAX_BYTES);
    if (!answer) {
        strlcpy(result->error, "choice-expired", sizeof(result->error));
        return NULL;
    }
    cJSON *request = cJSON_CreateObject();
    const bool complete = request && cJSON_AddNumberToObject(request, "fence", choices.fence) &&
        cJSON_AddStringToObject(request, "choiceId", choice_string(choices.shown, "id")) &&
        (*answer == 't' ? cJSON_AddStringToObject(request, "text", answer + 1) :
            cJSON_AddNumberToObject(request, "option", *answer == 'a' ? 0 : *answer - '0'));
    char *payload = complete ? cJSON_PrintUnformatted(request) : NULL;
    cJSON_Delete(request);
    if (!payload) {
        strlcpy(result->error, "Out of memory", sizeof(result->error));
        return NULL;
    }
    char path[70];
    snprintf(path, sizeof(path), "/sessions/%s/choice", job->session);
    // A timeout that wins this exchange prevents a late POST. Once sent,
    // /choice has no requestId receipt API, so never replay it on refresh.
    unsigned seq = job->seq;
    if (esp_timer_get_time() >= job->dispatch_deadline_us ||
        !atomic_compare_exchange_strong(&choice_seq, &seq, 0)) {
        cJSON_free(payload);
        strlcpy(result->error, "choice-expired", sizeof(result->error));
        return NULL;
    }
    cJSON *reply = call_mutation(path, payload, result);
    cJSON_free(payload);
    if (reply) {
        const cJSON *accepted = cJSON_GetObjectItemCaseSensitive(reply, "accepted");
        if (cJSON_GetArraySize(reply) != 1 || !cJSON_IsTrue(accepted)) {
            result->delivery_unknown = cJSON_GetArraySize(reply) != 1 || !cJSON_IsFalse(accepted);
            strlcpy(result->error, "Invalid choice receipt", sizeof(result->error));
            cJSON_Delete(reply);
            reply = NULL;
        }
    }
    if (reply || result->delivery_unknown) choice_dispatched(&choices);
    else choice_forget(&choices); // Definitive rejection requires a fresh review.
    return reply;
}

static bool valid_history_key(const char *key, size_t limit)
{
    const size_t length = strlen(key);
    return length && length <= limit &&
        strspn(key, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == length;
}

// Older workstations omit session metadata on read-only pages. When supplied
// it must match the request. Never turn a truncated cursor into another GET.
static cJSON *read_history_page(const wifi_job_t *job, const char *path, bool browse, wifi_result_t *result)
{
    cJSON *page = call(path, NULL, 0, NULL, false, result);
    if (!page) {
        if (session_denied(result->error)) {
            session_context.session[0] = 0;
            choice_forget(&choices);
        }
        return NULL;
    }
    const cJSON *meta = cJSON_GetObjectItemCaseSensitive(page, "session");
    const char *id = field(meta, "id");
    const char *session_id = field(page, "sessionId");
    bool valid = (!meta || (id && !strcmp(id, job->session))) &&
        (!cJSON_HasObjectItem(page, "sessionId") || (session_id && !strcmp(session_id, job->session)));
    if (browse) {
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(page, "message");
        const cJSON *next = cJSON_GetObjectItemCaseSensitive(page, "next");
        const char *role = field(message, "role");
        const char *cursor = cJSON_GetStringValue(next);
        valid = valid && (cJSON_IsNull(message) || (field(message, "text") && role &&
            (!strcmp(role, "user") || !strcmp(role, "assistant")))) &&
            (!next || cJSON_IsNull(next) || (cursor && (!*cursor ||
                (valid_history_key(cursor, 170) && strcmp(cursor, job->text)))));
    }
    if (valid) return page;
    cJSON_Delete(page);
    strlcpy(result->error, "Invalid workstation reply", sizeof(result->error));
    return NULL;
}

static cJSON *process_job(const wifi_job_t *job, wifi_result_t *result)
{
    if (board_wifi_unpaired()) {
        strlcpy(result->error, WIFI_WORKSTATION_UNPAIRED, sizeof(result->error));
        return NULL;
    }
    if (!atomic_load(&online)) {
        snprintf(result->error, sizeof(result->error), "Wi-Fi offline");
        return NULL;
    }
    if (!strcmp(job->action, "list")) {
        cJSON *list = call("/sessions?view=workbench", NULL, 0, NULL, false, result);
        if (list && !cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(list, "sessions"))) {
            cJSON_Delete(list);
            strlcpy(result->error, "Invalid workstation reply", sizeof(result->error));
            return NULL;
        }
        return list;
    }
    if (!strcmp(job->action, "ping")) {
        return call("/device", NULL, 0, NULL, false, result);
    }
    if (!strcmp(job->action, "history")) {
        return history(job->session, result);
    }
    if (!strcmp(job->action, "send") || !strcmp(job->action, "cancel")) {
        return mutate(job, result);
    }
    char path[240];
    if (!strcmp(job->action, "browse-history")) {
        if (!board_wifi_history_browse_available() || !valid_history_key(job->text, 170)) {
            strlcpy(result->error, "Invalid history cursor", sizeof(result->error));
            return NULL;
        }
        snprintf(path, sizeof(path), "/sessions/%s/history?browse=%s", job->session, job->text);
        return read_history_page(job, path, true, result);
    }
    if (!strcmp(job->action, "read-more")) {
        if (!board_wifi_full_history_available()) {
            strlcpy(result->error, "Full history unavailable", sizeof(result->error));
            return NULL;
        }
        // The full history does not include serverTime. It must never replace
        // the compact snapshot used to authorize session operations.
        if (atomic_load(&relay_message_expansion)) {
            if (!valid_history_key(job->text, 127)) {
                strlcpy(result->error, "Invalid message ID", sizeof(result->error));
                return NULL;
            }
            snprintf(path, sizeof(path), "/sessions/%s/history?expand=%s", job->session, job->text);
        } else {
            snprintf(path, sizeof(path), "/sessions/%s/history", job->session);
        }
        return read_history_page(job, path, false, result);
    }
    if (!strcmp(job->action, "choice")) return submit_choice_job(job, result);
    if (!strcmp(job->action, "transcribe")) {
        if (job->stream) {
            return board_relay_call("/transcribe", NULL, 0, NULL, false, result, job->stream);
        }
        cJSON *reply = call("/transcribe", job->pcm, job->bytes, "application/octet-stream", false, result);
        if (!reply && job->session[0] && strcmp(result->error, "not-found") == 0) {
            snprintf(path, sizeof(path), "/sessions/%s/transcribe", job->session);
            return call(path, job->pcm, job->bytes, "application/octet-stream", false, result);
        }
        return reply;
    }
    if (!strcmp(job->action, "receipt")) {
        const char *id = job->text[0] ? job->text :
            strcmp(job->session, previous_session) == 0 ? previous_request : NULL;
        if (operation_id_valid(id)) {
            strcpy(result->request_id, id);
            snprintf(path, sizeof(path), "/sessions/%s/receipt?requestId=%s", job->session, id);
            return call(path, NULL, 0, NULL, false, result);
        }
    }
    snprintf(result->error, sizeof(result->error), "No matching request");
    return NULL;
}

static void network_task(void *arg)
{
    (void)arg;
    y2_activity_t network = {0};
    y2_activity_init(&network, "y2-relay");
    TickType_t retry_interval = pdMS_TO_TICKS(2000);
    TickType_t retry_at = xTaskGetTickCount() - retry_interval;
    for (;;) {
#if CONFIG_MAGEAI_OTA_UPDATES
        mageai_ota_process();
#endif
        if (!board_wifi_online()) {
            session_context.session[0] = 0;
            choice_forget(&choices);
            if (board_relay_connected()) board_relay_disconnect();
        }
        TickType_t now = xTaskGetTickCount();
        bool allow_connect = atomic_load(&portal_active) ? atomic_load(&portal_trial) : atomic_load(&have_network);
#if CONFIG_MAGEAI_YIXING_Y2
        const bool backoff = !board_screen_is_awake() && !atomic_load(&portal_active) && !board_wifi_online();
        if (!backoff || !allow_connect) retry_interval = pdMS_TO_TICKS(2000);
#endif
        if (allow_connect && now - retry_at >= retry_interval && atomic_exchange(&reconnect, false)) {
#if CONFIG_MAGEAI_YIXING_Y2
            if (backoff && retry_interval < pdMS_TO_TICKS(32000)) retry_interval *= 2;
#endif
            retry_at = now;
            if (esp_wifi_connect() != ESP_OK) {
                atomic_store(&reconnect, true);
            }
        }
        const unsigned pause = atomic_load(&studio_voice_pause);
        if (pause) {
            if (atomic_load(&studio_voice_ack) != pause) {
                board_relay_disconnect();
                atomic_store(&studio_voice_ack, pause);
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        wifi_job_t *job;
        if (xQueueReceive(jobs, &job, pdMS_TO_TICKS(250)) == pdTRUE) {
            wifi_result_t result = {.seq = job->seq};
            strcpy(result.action, job->action);
            strcpy(result.session, job->session);
            y2_activity_set(&network, true);
            result.data = process_job(job, &result);
            y2_activity_set(&network, false);
            if (!strcmp(result.error, WIFI_WORKSTATION_UNPAIRED)) {
                // A successful re-pair restarts the board. Keep Wi-Fi and Studio settings.
                memset(&session_context, 0, sizeof(session_context));
                previous_session[0] = previous_request[0] = '\0';
                atomic_store(&workstation_unpaired, true);
            }
            if (job->stream && !result.data) atomic_store(&job->stream->cancelled, true);
            board_voice_stream_release(job->stream);
            free(job->pcm);
            free(job);
            if (xQueueSend(results, &result, pdMS_TO_TICKS(500)) != pdTRUE) {
                cJSON_Delete(result.data);
            }
        }
    }
}

bool board_wifi_pause_relay_for_voice(void)
{
    if (++studio_voice_generation == 0) ++studio_voice_generation;
    const unsigned generation = studio_voice_generation;
    const TickType_t started = xTaskGetTickCount();
    atomic_store(&studio_voice_pause, generation);
    while (board_wifi_online() && xTaskGetTickCount() - started < pdMS_TO_TICKS(13000)) {
        if (atomic_load(&studio_voice_ack) == generation) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    board_wifi_resume_relay_after_voice();
    return false;
}

bool board_wifi_voice_pause_requested(void)
{
    return atomic_load(&studio_voice_pause) != 0;
}

void board_wifi_resume_relay_after_voice(void)
{
    atomic_store(&studio_voice_pause, 0);
}

static esp_err_t set_network(const char *ssid, const char *password)
{
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, strlen(ssid));
    memcpy(config.sta.password, password, strlen(password));
    config.sta.threshold.authmode = password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.pmf_cfg.capable = true;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    return esp_wifi_set_config(WIFI_IF_STA, &config);
}

esp_err_t board_wifi_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    nvs_handle_t nvs;
    err = nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        size_t length = sizeof(settings);
        err = nvs_get_blob(nvs, SETTINGS_KEY, &settings, &length);
        load_known(nvs);
        nvs_close(nvs);
        if (err == ESP_OK && length != sizeof(settings)) return ESP_ERR_INVALID_SIZE;
    }
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    // Migrate the single network saved by earlier firmware, even when it is currently unreachable.
    if (!known_count && settings.ssid[0]) remember_settings();
    configured = settings.token[0] != 0;
    board_relay_load();
    atomic_store(&have_network, settings.ssid[0] != 0);
    if ((err = esp_netif_init()) != ESP_OK || (err = esp_event_loop_create_default()) != ESP_OK) {
        return err;
    }
    if (!esp_netif_create_default_wifi_sta()) return ESP_ERR_NO_MEM;
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    if ((err = esp_wifi_init(&init)) != ESP_OK ||
        (err = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK ||
        (err = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) {
        return err;
    }
    if ((settings.ssid[0] && (err = set_network(settings.ssid, settings.password)) != ESP_OK) ||
        (err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, link_event, NULL)) != ESP_OK ||
        (err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, link_event, NULL)) != ESP_OK ||
        (err = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, link_event, NULL)) != ESP_OK ||
        (err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, link_event, NULL)) != ESP_OK ||
        (err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, link_event, NULL)) != ESP_OK) {
        return err;
    }
    jobs = xQueueCreate(1, sizeof(wifi_job_t *));
    results = xQueueCreate(2, sizeof(wifi_result_t));
    if (!jobs || !results || xTaskCreate(network_task, "mageai-wifi", 10240, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return esp_wifi_start();
}

bool board_wifi_has_network(void)
{
    return atomic_load(&have_network);
}

bool board_wifi_setup_active(void)
{
    return atomic_load(&portal_active);
}

esp_err_t board_wifi_setup_start(wifi_setup_info_t *info)
{
    if (!jobs || board_wifi_setup_active()) return ESP_ERR_INVALID_STATE;
    if (!ap_netif) ap_netif = esp_netif_create_default_wifi_ap();
    if (!ap_netif) return ESP_ERR_NO_MEM;

    uint8_t mac[6];
    esp_err_t err = esp_wifi_get_mac(WIFI_IF_AP, mac);
    if (err != ESP_OK) return err;
    snprintf(info->ssid, sizeof(info->ssid), "Relay-%02X%02X", mac[4], mac[5]);
    snprintf(info->password, sizeof(info->password), "%08lx%04lx", (unsigned long)esp_random(), (unsigned long)(esp_random() & 0xffff));
    wifi_config_t ap = {.ap = {.channel = 1, .max_connection = 2, .authmode = WIFI_AUTH_WPA2_PSK}};
    strcpy((char *)ap.ap.ssid, info->ssid);
    strcpy((char *)ap.ap.password, info->password);
    board_wifi_remember_connected();
    const char *names[BOARD_KNOWN_NETWORKS] = {0};
    for (size_t i = 0; i < known_count; ++i) names[i] = known_networks[i].ssid;
    device_setup = false;
    saved = false;
    atomic_store(&portal_active, true);
    atomic_store(&portal_trial, false);
    atomic_store(&online, false);
    esp_wifi_stop();
    esp_netif_dns_info_t dns = {.ip = {.type = ESP_IPADDR_TYPE_V4}};
    dns.ip.u_addr.ip4.addr = inet_addr("192.168.4.1");
    uint8_t offer_dns = 2;
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns));
    esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    if ((err = esp_wifi_set_mode(WIFI_MODE_APSTA)) != ESP_OK ||
        (err = esp_wifi_set_config(WIFI_IF_AP, &ap)) != ESP_OK ||
        (err = esp_wifi_start()) != ESP_OK ||
        (err = board_portal_start(names, known_count)) != ESP_OK) {
        board_wifi_setup_stop();
        return err;
    }
    setup_started = xTaskGetTickCount();
    return ESP_OK;
}

esp_err_t board_wifi_setup_stop(void)
{
    if (!board_wifi_setup_active()) return ESP_OK;
    if (device_setup) {
        if (device_scanning) esp_wifi_scan_stop();
        esp_wifi_clear_ap_list();
        device_scanning = false;
        device_setup = false;
    } else board_portal_stop();
    atomic_store(&portal_trial, false);
    atomic_store(&online, false);
    esp_err_t err = esp_wifi_stop();
    if (err == ESP_OK || err == ESP_ERR_WIFI_NOT_STARTED) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (err == ESP_OK && settings.ssid[0]) {
        err = set_network(settings.ssid, settings.password);
    }
    if (err == ESP_OK) err = esp_wifi_start();
    atomic_store(&portal_active, false);
    atomic_store(&reconnect, err == ESP_OK && settings.ssid[0]);
    memset(&candidate, 0, sizeof(candidate));
    return err;
}

esp_err_t board_wifi_device_scan(void)
{
    if (!jobs || (board_wifi_setup_active() && (!device_setup || device_scanning ||
        atomic_load(&portal_trial)))) return ESP_ERR_INVALID_STATE;
    if (!device_setup) {
        board_wifi_remember_connected();
        device_setup = true;
        saved = false;
        atomic_store(&portal_active, true);
        atomic_store(&portal_trial, false);
        atomic_store(&online, false);
        esp_err_t err = esp_wifi_stop();
        if (err == ESP_OK || err == ESP_ERR_WIFI_NOT_STARTED) err = esp_wifi_start();
        if (err != ESP_OK) {
            board_wifi_setup_stop();
            return err;
        }
    }
    setup_started = xTaskGetTickCount();
    atomic_store(&device_scan_done, false);
    const wifi_scan_config_t scan = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE, .scan_time.active = {.min = 30, .max = 75},
    };
    const esp_err_t err = esp_wifi_scan_start(&scan, false);
    device_scanning = err == ESP_OK;
    return err;
}

bool board_wifi_device_scan_result(board_wifi_network_t *networks, size_t *count)
{
    if (!device_setup || !device_scanning || !atomic_exchange(&device_scan_done, false)) return false;
    device_scanning = false;
    *count = 0;
    uint16_t available = BOARD_WIFI_SCAN_MAX * 3;
    wifi_ap_record_t *aps = calloc(available, sizeof(*aps));
    if (!aps || esp_wifi_scan_get_ap_records(&available, aps) != ESP_OK) {
        esp_wifi_clear_ap_list();
        free(aps);
        return true;
    }
    for (uint16_t i = 0; i < available && *count < BOARD_WIFI_SCAN_MAX; ++i) {
        const char *ssid = (const char *)aps[i].ssid;
        if (!ssid[0]) continue;
        bool duplicate = false;
        for (size_t j = 0; j < *count; ++j) {
            if (!strcmp(ssid, networks[j].ssid)) duplicate = true;
        }
        if (duplicate) continue;
        strlcpy(networks[*count].ssid, ssid, sizeof(networks[*count].ssid));
        networks[(*count)++].secured = aps[i].authmode != WIFI_AUTH_OPEN;
    }
    free(aps);
    return true;
}

static esp_err_t begin_trial(TickType_t now)
{
    atomic_store(&online, false);
    atomic_store(&reconnect, false);
    esp_wifi_disconnect();
    esp_err_t err = set_network(candidate.ssid, candidate.password);
    if (err != ESP_OK) return err;
    trial_started = now;
    atomic_store(&portal_trial, true);
    atomic_store(&reconnect, true);
    return ESP_OK;
}

esp_err_t board_wifi_device_connect(const char *ssid, const char *password)
{
    if (!device_setup || device_scanning || atomic_load(&portal_trial)) return ESP_ERR_INVALID_STATE;
    if (!password) {
        for (size_t i = 0; i < known_count; ++i) {
            if (!strcmp(known_networks[i].ssid, ssid)) password = known_networks[i].password;
        }
        if (!password || !password[0]) return ESP_ERR_INVALID_ARG;
    }
    const size_t password_bytes = strlen(password);
    if (!ssid[0] || strlen(ssid) >= sizeof(candidate.ssid) || password_bytes >= sizeof(candidate.password) ||
        (password_bytes && password_bytes < 8)) return ESP_ERR_INVALID_ARG;
    strlcpy(candidate.ssid, ssid, sizeof(candidate.ssid));
    strlcpy(candidate.password, password, sizeof(candidate.password));
    setup_started = xTaskGetTickCount();
    return begin_trial(setup_started);
}

const char *board_wifi_setup_poll(char *message, size_t capacity)
{
    if (!board_wifi_setup_active()) return NULL;
    TickType_t now = xTaskGetTickCount();
    if (saved && now - saved_at >= pdMS_TO_TICKS(3000)) {
        esp_err_t err = board_wifi_setup_stop();
        snprintf(message, capacity, "%s",
            err == ESP_OK ? "Wi-Fi saved | Reconnecting..." : "Wi-Fi saved | Restart failed");
        return "wifi-setup-closed";
    }
    if (!saved && now - setup_started >= pdMS_TO_TICKS(300000)) {
        const bool local = device_setup;
        esp_err_t err = board_wifi_setup_stop();
        snprintf(message, capacity, "%s",
            err == ESP_OK ? "Wi-Fi setup closed" : "Wi-Fi restart failed");
        return local ? "wifi-device-closed" : "wifi-setup-closed";
    }
    portal_submission_t submission;
    if (!device_setup && !saved && board_portal_take(&submission)) {
        if (submission.saved_index >= 0) {
            if ((size_t)submission.saved_index >= known_count) {
                board_portal_state("请选择已保存的网络。", false);
                return NULL;
            }
            candidate = known_networks[submission.saved_index];
        } else {
            candidate = submission.network;
        }
        const esp_err_t err = begin_trial(now);
        if (err != ESP_OK) {
            board_portal_state("无法使用此配置，请修改后重试。", false);
        }
        return NULL;
    }
    char connected[sizeof(candidate.ssid)];
    if (atomic_load(&portal_trial) && board_wifi_ssid(connected, sizeof(connected)) &&
        !strcmp(connected, candidate.ssid)) {
        wifi_settings_t next = settings;
        strcpy(next.ssid, candidate.ssid);
        strcpy(next.password, candidate.password);
        if (save_settings(&next) == ESP_OK) {
            settings = next;
            board_wifi_remember_connected();
            atomic_store(&have_network, true);
            atomic_store(&portal_trial, false);
            if (device_setup) {
                const esp_err_t err = board_wifi_setup_stop();
                snprintf(message, capacity, "%s", err == ESP_OK ? "Wi-Fi 已保存" : "Wi-Fi 已保存，重连失败");
                return "wifi-device-saved";
            }
            saved = true;
            saved_at = now;
            board_portal_state("连接成功，Wi-Fi 已保存。", true);
        } else {
            atomic_store(&portal_trial, false);
            esp_wifi_disconnect();
            if (device_setup) {
                snprintf(message, capacity, "%s", "无法保存 Wi-Fi");
                return "wifi-device-failed";
            }
            board_portal_state("无法保存配置，旧网络保留。", false);
        }
    } else if (atomic_load(&portal_trial) && now - trial_started >= pdMS_TO_TICKS(device_setup ? 25000 : 60000)) {
        atomic_store(&portal_trial, false);
        esp_wifi_disconnect();
        if (device_setup) {
            snprintf(message, capacity, "%s", "连接失败，请检查密码");
            return "wifi-device-failed";
        }
        board_portal_state("连接失败，旧网络未修改。请检查密码或确认热点已打开。", false);
    }
    return NULL;
}

bool board_wifi_configured(void)
{
    return !board_wifi_unpaired() && (configured || board_relay_configured());
}

bool board_wifi_full_history_available(void)
{
    return !board_wifi_unpaired() && (board_relay_configured() ? atomic_load(&relay_message_expansion) : configured);
}

bool board_wifi_history_browse_available(void)
{
    return board_wifi_configured() && !board_wifi_unpaired() && atomic_load(&workstation_history_browse);
}

bool board_wifi_unpaired(void)
{
    return atomic_load(&workstation_unpaired);
}

bool board_wifi_cancel_choice(unsigned seq)
{
    return atomic_compare_exchange_strong(&choice_seq, &seq, 0);
}

bool board_wifi_close_send(uint32_t seq, char request_id[REQUEST_ID_CAPACITY])
{
    portENTER_CRITICAL(&send_lock);
    const bool dispatched = send_close(&send_gate, seq, request_id);
    portEXIT_CRITICAL(&send_lock);
    return dispatched;
}

bool board_wifi_online(void)
{
    return atomic_load(&online);
}

bool board_wifi_ip(char *address, size_t capacity)
{
    esp_netif_t *station = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    return board_wifi_online() && station && esp_netif_get_ip_info(station, &ip) == ESP_OK &&
        inet_ntop(AF_INET, &ip.ip.addr, address, capacity) != NULL;
}

bool board_wifi_ssid(char *ssid, size_t capacity)
{
    wifi_ap_record_t ap;
    if (!capacity || !board_wifi_online() || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    size_t length = strnlen((const char *)ap.ssid, sizeof(ap.ssid));
    if (!length || length >= capacity) return false;
    memcpy(ssid, ap.ssid, length);
    ssid[length] = 0;
    return true;
}

bool board_wifi_submit(uint32_t seq, const char *action, const char *session, const char *text,
    uint8_t *pcm, size_t bytes, board_voice_stream_t *stream)
{
    if (board_wifi_unpaired() || board_wifi_setup_active() || !board_wifi_online() ||
        !jobs || (text && strlen(text) >= DRAFT_LIMIT)) {
        return false;
    }
    wifi_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return false;
    }
    job->seq = seq;
    snprintf(job->action, sizeof(job->action), "%s", action);
    snprintf(job->session, sizeof(job->session), "%s", session);
    if (text) {
        strcpy(job->text, text);
    }
    job->pcm = pcm;
    job->bytes = bytes;
    job->stream = stream;
    if (stream) board_voice_stream_retain(stream);
    const bool choosing = !strcmp(action, "choice");
    const bool stopping = !strcmp(action, "cancel");
    const bool sending = stopping || !strcmp(action, "send");
    if (choosing || sending) job->dispatch_deadline_us = esp_timer_get_time() + 15000000;
    if (choosing) atomic_store(&choice_seq, seq);
    if (sending) {
        portENTER_CRITICAL(&send_lock);
        send_gate = (send_gate_t){.seq = seq};
        portEXIT_CRITICAL(&send_lock);
    }
    if (xQueueSend(jobs, &job, 0) == pdTRUE) {
        return true;
    }
    if (choosing) board_wifi_cancel_choice(seq);
    if (sending) board_wifi_close_send(seq, NULL);
    board_voice_stream_release(stream);
    free(job);
    return false;
}

bool board_wifi_take_result(wifi_result_t *result)
{
    return results && xQueueReceive(results, result, 0) == pdTRUE;
}
