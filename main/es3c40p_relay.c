#include "es3c40p_relay.h"
#include "es3c40p.h"
#include "relay_e2ee.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_transport_ssl.h"
#include "esp_transport_ws.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "sodium.h"

#define RELAY_KEY "relay_v1"
#define RELAY_RX_LIMIT (72 * 1024)
#define RELAY_MAX_PCM (16000 * 2 * 8)
#define RELAY_AUDIO_CHUNK 1000
#define RELAY_AUDIO_WINDOW 12000
#define RELAY_MIN_TIME 1735689600

typedef struct {
    char director[160], host[17], resume[44], token[49];
    uint8_t desktop_key[32];
    char voice_token[65];
} relay_profile_t;

static relay_profile_t profile;
static bool configured;
static atomic_bool connected;
static esp_transport_handle_t websocket, tls_transport;
static uint8_t *ws_message;
static relay_e2ee_t channel;
static char recent_cell[160];
static int64_t cell_expires_us;
static int64_t last_rx_us;
static bool interruptible_read;

static const char *field(const cJSON *object, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static bool exact(const cJSON *object, const char *name, const char *value)
{
    return !strcmp(field(object, name), value);
}

static bool number_is(const cJSON *object, const char *name, int value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsNumber(item) && item->valuedouble == value;
}

static bool valid_origin(const char *origin)
{
    if (strncmp(origin, "https://", 8) || strlen(origin) >= sizeof(profile.director)) return false;
    const char *domain = origin + 8;
    size_t domain_length = strspn(domain, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
    if (!domain_length || !memchr(domain, '.', domain_length)) return false;
    const char *port = domain + domain_length;
    if (!*port) return true;
    if (*port != ':' || strlen(port + 1) < 1 || strlen(port + 1) > 5 ||
        strspn(port + 1, "0123456789") != strlen(port + 1)) return false;
    unsigned long number = strtoul(port + 1, NULL, 10);
    return number > 0 && number <= 65535;
}

static bool valid_word(const char *value, size_t length, const char *allowed)
{
    return strlen(value) == length && strspn(value, allowed) == length;
}

static bool decode_key(const char *value, uint8_t *output)
{
    size_t length = 0;
    return strlen(value) == 44 &&
        sodium_base642bin(output, 32, value, 44, NULL, &length, NULL, sodium_base64_VARIANT_ORIGINAL) == 0 &&
        length == 32;
}

void board_relay_load(void)
{
    nvs_handle_t nvs;
    if (sodium_init() < 0 || nvs_open("mageai", NVS_READONLY, &nvs) != ESP_OK) return;
    size_t length = sizeof(profile);
    esp_err_t err = nvs_get_blob(nvs, RELAY_KEY, &profile, &length);
    nvs_close(nvs);
    configured = err == ESP_OK && (length == sizeof(profile) || length == offsetof(relay_profile_t, voice_token)) &&
        memchr(profile.director, 0, sizeof(profile.director)) &&
        valid_origin(profile.director) && profile.host[16] == 0 &&
        profile.resume[43] == 0 && profile.token[48] == 0;
}

bool board_relay_configured(void)
{
    return configured;
}

const char *board_relay_voice_token(void)
{
    return configured && profile.voice_token[64] == 0 &&
        valid_word(profile.voice_token, 64, "0123456789abcdef") ? profile.voice_token : NULL;
}

bool board_relay_connected(void)
{
    return atomic_load(&connected);
}

esp_err_t board_relay_store(const cJSON *value)
{
    static const char urlchars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    relay_profile_t next = {0};
    const char *director = field(value, "directorUrl");
    const char *host = field(value, "relayHostId");
    const char *resume = field(value, "resumeToken");
    const char *token = field(value, "deviceToken");
    const char *voice = field(value, "voiceToken");
    if (!valid_origin(director) || !valid_word(host, 16, urlchars) ||
        !valid_word(resume, 43, urlchars) || !valid_word(token, 48, "0123456789abcdef") ||
        (*voice && !valid_word(voice, 64, "0123456789abcdef")) ||
        !decode_key(field(value, "desktopPublicKeyB64"), next.desktop_key)) return ESP_ERR_INVALID_ARG;
    strcpy(next.director, director);
    strcpy(next.host, host);
    strcpy(next.resume, resume);
    strcpy(next.token, token);
    strcpy(next.voice_token, voice);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mageai", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, RELAY_KEY, &next, sizeof(next));
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    sodium_memzero(&next, sizeof(next));
    return err;
}

esp_err_t board_relay_clear(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mageai", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(nvs, RELAY_KEY);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

void board_relay_disconnect(void)
{
    atomic_store(&connected, false);
    if (websocket) {
        esp_transport_destroy(websocket);
        websocket = NULL;
    }
    if (tls_transport) {
        esp_transport_close(tls_transport);
        esp_transport_destroy(tls_transport);
        tls_transport = NULL;
    }
    free(ws_message);
    ws_message = NULL;
    sodium_memzero(&channel, sizeof(channel));
}

static const char *resolve_cell(char *cell, size_t capacity)
{
    const char *unavailable = "Relay could not resolve workstation";
    const size_t body_capacity = 1536;
    char url[180], payload[160];
    snprintf(url, sizeof(url), "%s/v1/resolve", profile.director);
    snprintf(payload, sizeof(payload),
        "{\"v\":1,\"relayHostId\":\"%s\",\"resumeToken\":\"%s\"}", profile.host, profile.resume);
    char *body = heap_caps_malloc(body_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        sodium_memzero(payload, sizeof(payload));
        return unavailable;
    }
    esp_http_client_config_t config = {
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 8000,
        .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        free(body);
        sodium_memzero(payload, sizeof(payload));
        return unavailable;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    size_t length = 0;
    int status = 0;
    esp_err_t err = board_http_exchange(client, payload, strlen(payload), body, body_capacity, &length, &status);
    esp_http_client_cleanup(client);
    sodium_memzero(payload, sizeof(payload));
    cJSON *reply = err == ESP_OK ? cJSON_ParseWithLength(body, length + 1) : NULL;
    free(body);
    if (err != ESP_OK) return unavailable;
    const char *value = field(reply, "cellUrl");
    const bool unpaired = status == 401 && exact(reply, "error", "invalid_credential");
    const bool ok = status == 200 && number_is(reply, "v", 1) && valid_origin(value) && strlen(value) < capacity;
    if (ok) strcpy(cell, value);
    cJSON_Delete(reply);
    return ok ? NULL : unpaired ? WIFI_WORKSTATION_UNPAIRED : unavailable;
}

// The Wi-Fi worker owns both sides of TLS I/O for this connection.
static bool send_frame(ws_transport_opcodes_t opcode, char *data, size_t length)
{
    return esp_transport_ws_send_raw(websocket, opcode | WS_TRANSPORT_OPCODES_FIN,
        data, length, 12000) == (int)length;
}

static bool send_text(char *text)
{
    return send_frame(WS_TRANSPORT_OPCODES_TEXT, text, strlen(text));
}

static int remaining_ms(int64_t deadline)
{
    int64_t remaining = deadline - esp_timer_get_time();
    return remaining > 0 ? (int)((remaining + 999) / 1000) : 0;
}

static int read_relay_bytes(char *out, int capacity, int64_t deadline)
{
    int left = remaining_ms(deadline);
    if (interruptible_read) {
        while (left > 0) {
            if (board_wifi_voice_pause_requested()) return -1;
            const int ready = esp_transport_poll_read(websocket, left < 200 ? left : 200);
            if (ready < 0) return -1;
            if (ready > 0) break;
            left = remaining_ms(deadline);
        }
    }
    return left > 0 ? esp_transport_read(websocket, out, capacity, left) : -1;
}

static bool read_message(unsigned timeout, size_t *length)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout * 1000;
    size_t total = 0;
    bool started = false;
    int left;
    while ((left = remaining_ms(deadline)) > 0) {
        char *out = (char *)ws_message + total;
        int capacity = RELAY_RX_LIMIT - total - 1;
        if (!capacity) return false;
        int count = read_relay_bytes(out, capacity, deadline);
        if (count < 0) return false;
        if (count == 0 && remaining_ms(deadline) == 0) return false;
        ws_transport_opcodes_t opcode = esp_transport_ws_get_read_opcode(websocket);
        int payload = esp_transport_ws_get_read_payload_len(websocket);
        bool final = esp_transport_ws_get_fin_flag(websocket);
        if (count == 0 && (payload != 0 || opcode < WS_TRANSPORT_OPCODES_CLOSE)) return false;
        if (count > payload || payload > capacity || payload < 0) return false;
        while (count < payload) {
            left = remaining_ms(deadline);
            if (!left) return false;
            int next = read_relay_bytes(out + count, payload - count, deadline);
            if (next <= 0) return false;
            count += next;
        }
        if (opcode == WS_TRANSPORT_OPCODES_CLOSE) return false;
        if (opcode == WS_TRANSPORT_OPCODES_PING) {
            if (!final || payload > 125 || !send_frame(WS_TRANSPORT_OPCODES_PONG, out, payload)) {
                return false;
            }
            continue;
        }
        if (opcode == WS_TRANSPORT_OPCODES_PONG) continue;
        if ((!started && opcode != WS_TRANSPORT_OPCODES_TEXT) ||
            (started && opcode != WS_TRANSPORT_OPCODES_CONT)) return false;
        started = true;
        total += count;
        if (final) {
            *length = total;
            return true;
        }
    }
    return false;
}

static cJSON *receive_json(bool encrypted, unsigned timeout)
{
    size_t length = 0;
    if (!read_message(timeout, &length)) return NULL;
    uint8_t *text = ws_message;
    if (encrypted) {
        size_t raw_length = 0;
        if (sodium_base642bin(ws_message, RELAY_RX_LIMIT, (const char *)ws_message, length, NULL,
            &raw_length, NULL, sodium_base64_VARIANT_ORIGINAL) != 0) return NULL;
        text = relay_e2ee_open(&channel, false, ws_message, raw_length, &length);
        if (!text) return NULL;
    }
    text[length] = 0;
    return cJSON_ParseWithLengthOpts((const char *)text, length + 1, NULL, true);
}

static bool send_encrypted(const void *data, size_t length, bool binary)
{
    size_t frame_size = length + RELAY_FRAME_OVERHEAD;
    uint8_t *frame = heap_caps_malloc(frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frame) return false;
    bool sent = false;
    if (relay_e2ee_seal(&channel, binary, data, length, frame)) {
        if (binary) {
            sent = send_frame(WS_TRANSPORT_OPCODES_BINARY, (char *)frame, frame_size);
        } else {
            size_t capacity = sodium_base64_ENCODED_LEN(frame_size, sodium_base64_VARIANT_ORIGINAL);
            char *encoded = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (encoded) {
                sodium_bin2base64(encoded, capacity, frame, frame_size, sodium_base64_VARIANT_ORIGINAL);
                sent = send_text(encoded);
                free(encoded);
            }
        }
    }
    free(frame);
    return sent;
}

static bool confirm_audio_window(const char *id, size_t offset)
{
    cJSON *reply = receive_json(true, 12000);
    bool ok = exact(reply, "id", id) && number_is(reply, "status", 100) &&
        number_is(cJSON_GetObjectItemCaseSensitive(reply, "body"), "received", offset);
    cJSON_Delete(reply);
    return ok;
}

static bool send_opus_stream(board_voice_stream_t *stream, const char *id, wifi_result_t *result)
{
    const int64_t deadline = esp_timer_get_time() + 30000000;
    unsigned sent = 0;
    while (esp_timer_get_time() < deadline && board_wifi_online()) {
        const bool finished = atomic_load(&stream->finished);
        const unsigned available = atomic_load(&stream->published);
        if (sent < available) {
            const board_opus_packet_t *packet = &stream->packets[sent++];
            if (!send_encrypted(packet->data, packet->bytes, true)) break;
        } else if (finished) {
            if (!stream->complete) break;
            if (stream->samples < BOARD_AUDIO_RATE / 4) {
                strlcpy(result->error, "recording-too-short", sizeof(result->error));
                return false;
            }
            char end[112];
            snprintf(end, sizeof(end), "{\"type\":\"audio-end\",\"id\":\"%s\",\"samples\":%u}",
                id, stream->samples);
            if (send_encrypted(end, strlen(end), false)) return true;
            break;
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }
    strlcpy(result->error, "Relay audio stream interrupted", sizeof(result->error));
    return false;
}

static bool accept_ready(const cJSON *ready, const char *nonce64, const uint8_t *client_key,
    const uint8_t *secret, const uint8_t *nonce)
{
    uint8_t desktop_nonce[32], desktop_key[32];
    const cJSON *context = cJSON_GetObjectItemCaseSensitive(ready, "context");
    const cJSON *selection = cJSON_GetObjectItemCaseSensitive(ready, "selection");
    const cJSON *kinds = cJSON_GetObjectItemCaseSensitive(selection, "payloadKinds");
    const cJSON *text = cJSON_GetArrayItem(kinds, 0);
    const cJSON *binary = cJSON_GetArrayItem(kinds, 1);
    return exact(ready, "type", "e2ee_ready") && number_is(ready, "v", 2) &&
        exact(ready, "clientNonceB64", nonce64) && exact(context, "protocol", "orca-mobile-e2ee") &&
        exact(context, "initiator", "mobile") && exact(context, "responder", "desktop") &&
        exact(context, "transport", "relay") && exact(context, "relayHostId", profile.host) &&
        number_is(selection, "framing", 2) && cJSON_IsArray(kinds) && cJSON_GetArraySize(kinds) == 2 &&
        cJSON_IsString(text) && !strcmp(text->valuestring, "text") &&
        cJSON_IsString(binary) && !strcmp(binary->valuestring, "binary") &&
        decode_key(field(ready, "desktopPublicKeyB64"), desktop_key) &&
        sodium_memcmp(desktop_key, profile.desktop_key, sizeof(desktop_key)) == 0 &&
        decode_key(field(ready, "desktopNonceB64"), desktop_nonce) &&
        relay_e2ee_derive(&channel, profile.host, client_key, secret, desktop_key, nonce, desktop_nonce);
}

static bool authenticate(void)
{
    char message[540];
    snprintf(message, sizeof(message),
        "{\"type\":\"relay-auth\",\"v\":1,\"mode\":\"connect\",\"credential\":\"%s\"}", profile.resume);
    bool sent = send_text(message);
    sodium_memzero(message, sizeof(message));
    if (!sent) return false;
    cJSON *outer = receive_json(false, 8000);
    const bool admitted = exact(outer, "type", "relay-hello") && exact(outer, "credentialKind", "resume") &&
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(outer, "ok"));
    cJSON_Delete(outer);
    if (!admitted) return false;

    uint8_t secret[32], client_key[32], nonce[32];
    esp_fill_random(secret, sizeof(secret));
    esp_fill_random(nonce, sizeof(nonce));
    crypto_scalarmult_base(client_key, secret);
    char nonce64[45], client64[45];
    sodium_bin2base64(nonce64, sizeof(nonce64), nonce, sizeof(nonce), sodium_base64_VARIANT_ORIGINAL);
    sodium_bin2base64(client64, sizeof(client64), client_key, sizeof(client_key), sodium_base64_VARIANT_ORIGINAL);
    snprintf(message, sizeof(message),
        "{\"type\":\"e2ee_hello\",\"v\":2,\"clientPublicKeyB64\":\"%s\",\"clientNonceB64\":\"%s\","
        "\"capabilities\":{\"framing\":[2],\"payloadKinds\":[\"text\",\"binary\"]},"
        "\"context\":{\"protocol\":\"orca-mobile-e2ee\",\"initiator\":\"mobile\","
        "\"responder\":\"desktop\",\"transport\":\"relay\",\"relayHostId\":\"%s\"}}",
        client64, nonce64, profile.host);
    cJSON *ready = send_text(message) ? receive_json(false, 8000) : NULL;
    bool valid = accept_ready(ready, nonce64, client_key, secret, nonce);
    sodium_memzero(secret, sizeof(secret));
    cJSON_Delete(ready);
    if (!valid) return false;
    char transcript[45];
    sodium_bin2base64(transcript, sizeof(transcript), channel.transcript_hash, 32, sodium_base64_VARIANT_ORIGINAL);
    snprintf(message, sizeof(message),
        "{\"type\":\"e2ee_auth\",\"v\":2,\"transcriptHashB64\":\"%s\",\"deviceToken\":\"%s\"}",
        transcript, profile.token);
    sent = send_encrypted(message, strlen(message), false);
    sodium_memzero(message, sizeof(message));
    cJSON *auth = sent ? receive_json(true, 8000) : NULL;
    valid = exact(auth, "type", "e2ee_authenticated") && number_is(auth, "v", 2) &&
        exact(auth, "transcriptHashB64", transcript);
    cJSON_Delete(auth);
    return valid;
}

void board_clock_start(void)
{
    if (!esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "time.cloudflare.com");
        esp_sntp_init();
    }
}

static bool sync_time(void)
{
    for (int i = 0; i < 30 && time(NULL) < RELAY_MIN_TIME; ++i) vTaskDelay(pdMS_TO_TICKS(250));
    return time(NULL) >= RELAY_MIN_TIME;
}

static const char *ensure_connection(void)
{
    if (board_relay_connected()) return NULL;
    board_relay_disconnect();
    if (!sync_time()) return "Relay clock unavailable";
    char cell[160], path[64];
    if (recent_cell[0] && esp_timer_get_time() < cell_expires_us) {
        strlcpy(cell, recent_cell, sizeof(cell));
    } else {
        const char *error = resolve_cell(cell, sizeof(cell));
        if (error) return error;
    }
    char *hostname = cell + 8;
    char *separator = strchr(hostname, ':');
    int port = 443;
    if (separator) {
        port = atoi(separator + 1);
        *separator = 0;
    }
    snprintf(path, sizeof(path), "/v1/connect/%s", profile.host);
    tls_transport = esp_transport_ssl_init();
    ws_message = heap_caps_malloc(RELAY_RX_LIMIT, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tls_transport || !ws_message) return "Relay out of memory";
    esp_transport_ssl_crt_bundle_attach(tls_transport, esp_crt_bundle_attach);
    websocket = esp_transport_ws_init(tls_transport);
    esp_transport_ws_config_t config = {.ws_path = path, .propagate_control_frames = true};
    if (!websocket || esp_transport_ws_set_config(websocket, &config) != ESP_OK ||
        esp_transport_connect(websocket, hostname, port, 12000) != 0) {
        recent_cell[0] = 0;
        return "Relay TLS connection failed";
    }
    if (!authenticate()) {
        recent_cell[0] = 0;
        return "Relay authentication failed";
    }
    if (separator) *separator = ':';
    strlcpy(recent_cell, cell, sizeof(recent_cell));
    cell_expires_us = esp_timer_get_time() + 120000000;
    last_rx_us = esp_timer_get_time();
    atomic_store(&connected, true);
    return NULL;
}

static cJSON *relay_request_once(const char *path, const void *body, size_t size, const char *content_type,
    bool mutation, wifi_result_t *result, board_voice_stream_t *stream, int read_timeout_ms, bool *transport_failed)
{
    *transport_failed = false;
    const char *error = ensure_connection();
    if (error) {
        strlcpy(result->error, error, sizeof(result->error));
        board_relay_disconnect();
        return NULL;
    }
    const bool audio = body && content_type && !strcmp(content_type, "application/octet-stream");
    if (audio && (!size || size > RELAY_MAX_PCM || size % 2)) {
        strlcpy(result->error, "Invalid audio", sizeof(result->error));
        return NULL;
    }
    uint8_t random[16];
    char id[33], endpoint[241];
    esp_fill_random(random, sizeof(random));
    sodium_bin2hex(id, sizeof(id), random, sizeof(random));
    if (snprintf(endpoint, sizeof(endpoint), "/v1%s", path) >= (int)sizeof(endpoint)) {
        strlcpy(result->error, "Invalid relay path", sizeof(result->error));
        return NULL;
    }
    cJSON *request = cJSON_CreateObject();
    cJSON_AddStringToObject(request, "id", id);
    cJSON_AddStringToObject(request, "path", endpoint);
    cJSON_AddStringToObject(request, "method", body || stream ? "POST" : "GET");
    if (stream) {
        cJSON *meta = cJSON_AddObjectToObject(request, "body");
        cJSON_AddStringToObject(meta, "codec", "opus");
        cJSON_AddNumberToObject(meta, "frameMs", BOARD_OPUS_FRAME_MS);
    } else if (audio) {
        cJSON *meta = cJSON_AddObjectToObject(request, "body");
        cJSON_AddNumberToObject(meta, "bytes", size);
    } else if (body) {
        cJSON *json = cJSON_ParseWithLength(body, size + 1);
        if (!json) {
            cJSON_Delete(request);
            strlcpy(result->error, "Invalid request", sizeof(result->error));
            return NULL;
        }
        cJSON_AddItemToObject(request, "body", json);
    }
    char *encoded = cJSON_PrintUnformatted(request);
    cJSON_Delete(request);
    if (!encoded) {
        strlcpy(result->error, "Relay out of memory", sizeof(result->error));
        return NULL;
    }
    bool sent = send_encrypted(encoded, strlen(encoded), false);
    cJSON_free(encoded);
    if (!sent) {
        strlcpy(result->error, "Relay request write failed", sizeof(result->error));
    }
    if (sent && stream) {
        sent = send_opus_stream(stream, id, result);
    } else if (sent && audio) {
        TickType_t upload_started = xTaskGetTickCount();
        const uint8_t *pcm = body;
        for (size_t offset = 0; sent && offset < size; offset += RELAY_AUDIO_CHUNK) {
            size_t remaining = size - offset;
            size_t chunk = remaining < RELAY_AUDIO_CHUNK ? remaining : RELAY_AUDIO_CHUNK;
            sent = xTaskGetTickCount() - upload_started < pdMS_TO_TICKS(65000) &&
                send_encrypted(pcm + offset, chunk, true);
            if (!sent) {
                snprintf(result->error, sizeof(result->error), "Relay audio write interrupted at %u bytes",
                    (unsigned)offset);
            } else if (offset + chunk < size && (offset + chunk) % RELAY_AUDIO_WINDOW == 0) {
                sent = confirm_audio_window(id, offset + chunk);
                if (!sent) {
                    snprintf(result->error, sizeof(result->error),
                        "Relay audio confirmation missing at %u bytes", (unsigned)(offset + chunk));
                }
            }
            vTaskDelay(1);
        }
    }
    cJSON *reply = sent ? receive_json(true, read_timeout_ms) : NULL;
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(reply, "status");
    const bool valid = exact(reply, "id", id) && cJSON_IsNumber(status);
    cJSON *data = valid ? cJSON_DetachItemFromObjectCaseSensitive(reply, "body") : NULL;
    int code = valid ? status->valueint : 0;
    cJSON_Delete(reply);
    if (code >= 200 && code < 300 && cJSON_IsObject(data)) {
        last_rx_us = esp_timer_get_time();
        return data;
    }
    if (!valid || !data) {
        *transport_failed = true;
        board_relay_disconnect();
    }
    result->delivery_unknown = mutation && (!valid || code >= 500 || (code >= 200 && code < 300));
    error = field(data, "error");
    if (error[0] || !result->error[0]) {
        strlcpy(result->error, error[0] ? error : "Relay response unavailable", sizeof(result->error));
    }
    cJSON_Delete(data);
    return NULL;
}

static cJSON *relay_request(const char *path, const void *body, size_t size, const char *content_type,
    bool mutation, wifi_result_t *result, board_voice_stream_t *stream)
{
    const bool reused = board_relay_connected();
    const bool idempotent_get = !mutation && !body && !stream;
    // After sleep or an idle pause, a persistent WebSocket may be half-open.
    // Fail fast on a stale read-only GET and reconnect once transparently.
    const bool stale = reused && idempotent_get && esp_timer_get_time() - last_rx_us >= 25000000LL;
    bool transport_failed = false;
    cJSON *reply = relay_request_once(path, body, size, content_type, mutation, result, stream,
        stale ? 12000 : 46000, &transport_failed);
    if (!reply && reused && idempotent_get && transport_failed &&
        !(interruptible_read && board_wifi_voice_pause_requested())) {
        result->error[0] = 0;
        reply = relay_request_once(path, body, size, content_type, mutation, result, stream,
            46000, &transport_failed);
    }
    return reply;
}

cJSON *board_relay_call(const char *path, const void *body, size_t size, const char *content_type,
    bool mutation, wifi_result_t *result, board_voice_stream_t *stream)
{
#if CONFIG_MAGEAI_ES3C40P
    // Yield the socket to audio without interrupting a mutation.
    const bool read_only = !mutation && !body && !stream;
#else
    const bool read_only = false;
#endif
    if (read_only && board_wifi_voice_pause_requested()) {
        strlcpy(result->error, "Relay paused for voice", sizeof(result->error));
        return NULL;
    }
    wifi_ps_type_t power_save;
    const bool restore = esp_wifi_get_ps(&power_save) == ESP_OK && power_save != WIFI_PS_NONE &&
        esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;
    interruptible_read = read_only;
    cJSON *reply = relay_request(path, body, size, content_type, mutation, result, stream);
    interruptible_read = false;
    if (restore) esp_wifi_set_ps(power_save);
    return reply;
}
