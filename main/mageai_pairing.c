#include "mageai_pairing.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "es3c40p.h"
#include "es3c40p_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sodium.h"

#define PAIRING_URL CONFIG_MAGEAI_PAIRING_ORIGIN "/v1/device-pairing/"

static atomic_bool running, cancelled;
static QueueHandle_t results;

typedef struct {
    char bytes[2048];
    size_t length;
    bool overflow;
} response_t;

static const char *field(const cJSON *object, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static esp_err_t receive(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    response_t *body = event->user_data;
    if (event->data_len < 0 || (size_t)event->data_len >= sizeof(body->bytes) - body->length) {
        body->overflow = true;
        return ESP_FAIL;
    }
    memcpy(body->bytes + body->length, event->data, event->data_len);
    body->length += event->data_len;
    return ESP_OK;
}

static cJSON *post(const char *url, const char *authorization, const char *payload, int *status)
{
    response_t body = {0};
    esp_http_client_config_t config = {
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 5000,
        .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
        .event_handler = receive, .user_data = &body
    };
    *status = 0;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return NULL;
    esp_http_client_set_header(client, "Authorization", authorization);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, payload, strlen(payload));
    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) *status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err == ESP_OK && !body.overflow ? cJSON_ParseWithLength(body.bytes, body.length + 1) : NULL;
}

static bool decode(uint8_t *out, size_t capacity, const char *value, size_t *length)
{
    return sodium_base642bin(out, capacity, value, strlen(value), NULL, length, NULL,
        sodium_base64_VARIANT_ORIGINAL) == 0;
}

static cJSON *open_profile(const cJSON *envelope, const uint8_t *secret)
{
    const char *host = field(envelope, "hostPublicKeyB64");
    uint8_t public_key[crypto_box_PUBLICKEYBYTES], nonce[crypto_box_NONCEBYTES];
    uint8_t ciphertext[768], plaintext[sizeof(ciphertext)] = {0};
    size_t key_size, nonce_size, box_size;
    if (!decode(public_key, sizeof(public_key), host, &key_size) || key_size != sizeof(public_key) ||
        !decode(nonce, sizeof(nonce), field(envelope, "nonce"), &nonce_size) || nonce_size != sizeof(nonce) ||
        !decode(ciphertext, sizeof(ciphertext), field(envelope, "box"), &box_size) || box_size <= crypto_box_MACBYTES ||
        crypto_box_open_easy(plaintext, ciphertext, box_size, nonce, public_key, secret) != 0) return NULL;
    cJSON *profile = cJSON_ParseWithLength((char *)plaintext, box_size - crypto_box_MACBYTES + 1);
    sodium_memzero(plaintext, sizeof(plaintext));
    if (strcmp(host, field(profile, "desktopPublicKeyB64"))) {
        cJSON_Delete(profile);
        return NULL;
    }
    return profile;
}

static void report(mageai_pairing_result_t *result)
{
    if (atomic_load(&cancelled) || xQueueSend(results, result, 0) != pdPASS) cJSON_Delete(result->profile);
}

static void pairing_task(void *unused)
{
    uint8_t public_key[crypto_box_PUBLICKEYBYTES], secret_key[crypto_box_SECRETKEYBYTES], token[32];
    char authorization[72] = "Bearer ";
    char encoded_key[45], payload[112];
    int status;
    mageai_pairing_result_t result = {.event = MAGEAI_PAIRING_UNAVAILABLE};
    bool requested = false;
    if (crypto_box_keypair(public_key, secret_key) != 0) goto finish;
    randombytes_buf(token, sizeof(token));
    sodium_bin2hex(authorization + 7, sizeof(authorization) - 7, token, sizeof(token));
    sodium_memzero(token, sizeof(token));
    sodium_bin2base64(encoded_key, sizeof(encoded_key), public_key, sizeof(public_key), sodium_base64_VARIANT_ORIGINAL);
    snprintf(payload, sizeof(payload), "{\"board\":\"%s\",\"devicePublicKey\":\"%s\"}", BOARD_NAME, encoded_key);
    for (unsigned wait = 0; wait < 20 && time(NULL) < 1735689600 && !atomic_load(&cancelled); ++wait) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (atomic_load(&cancelled) || !board_wifi_online()) goto finish;
    const int64_t deadline = esp_timer_get_time() + 120000000;
    requested = true;
    cJSON *reply = post(PAIRING_URL "start", authorization, payload, &status);
    const char *code = field(reply, "code");
    const bool valid = (status == 200 || status == 201) && strlen(code) == 8 &&
        strspn(code, "23456789ABCDEFGHJKLMNPQRSTUVWXYZ") == 8;
    if (valid) memcpy(result.code, code, sizeof(result.code));
    cJSON_Delete(reply);
    if (!valid) goto finish;
    result.event = MAGEAI_PAIRING_CODE;
    report(&result);
    result.event = MAGEAI_PAIRING_EXPIRED;
    while (esp_timer_get_time() < deadline && !atomic_load(&cancelled)) {
        vTaskDelay(pdMS_TO_TICKS(1500));
        if (atomic_load(&cancelled)) break;
        if (!board_wifi_online()) continue;
        reply = post(PAIRING_URL "poll", authorization, "{}", &status);
        const cJSON *envelope = cJSON_GetObjectItemCaseSensitive(reply, "envelope");
        if (status == 200 && envelope) {
            const char *voice = field(reply, "voiceToken");
            if (strlen(voice) == 64 && strspn(voice, "0123456789abcdef") == 64) {
                result.profile = open_profile(envelope, secret_key);
                if (result.profile && !cJSON_AddStringToObject(result.profile, "voiceToken", voice)) {
                    cJSON_Delete(result.profile);
                    result.profile = NULL;
                }
            }
            result.event = result.profile ? MAGEAI_PAIRING_PROFILE : MAGEAI_PAIRING_UNAVAILABLE;
            cJSON_Delete(reply);
            break;
        }
        cJSON_Delete(reply);
        if (status == 404 || status == 401) break;
    }

finish:
    if (requested && atomic_load(&cancelled) && board_wifi_online()) {
        cJSON_Delete(post(PAIRING_URL "cancel", authorization, "{}", &status));
    }
    sodium_memzero(secret_key, sizeof(secret_key));
    sodium_memzero(authorization, sizeof(authorization));
    report(&result);
    atomic_store(&running, false);
    vTaskDeleteWithCaps(NULL);
}

bool mageai_pairing_start(void)
{
    if (atomic_load(&running)) return false;
    if (!results) results = xQueueCreate(2, sizeof(mageai_pairing_result_t));
    if (!results) return false;
    mageai_pairing_result_t stale;
    while (mageai_pairing_take(&stale)) cJSON_Delete(stale.profile);
    atomic_store(&cancelled, false);
    atomic_store(&running, true);
    if (xTaskCreateWithCaps(pairing_task, "mageai-pairing", 8192, NULL, 4, NULL,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) return true;
    atomic_store(&running, false);
    return false;
}

void mageai_pairing_cancel(void)
{
    atomic_store(&cancelled, true);
}

bool mageai_pairing_take(mageai_pairing_result_t *result)
{
    return results && xQueueReceive(results, result, 0) == pdPASS;
}
