#include "mageai_ota.h"
#include "mageai_ota_key.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "es3c40p_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sodium.h"

#define UPDATE_ORIGIN "https://aistudio.gadgetlabs.cn"
#define MANIFEST_LIMIT 4096
#define APP_SLOT_BYTES (7 * 1024 * 1024)
#define DOWNLOAD_CHUNK (64 * 1024)
#if CONFIG_MAGEAI_YIXING_Y2
#define UPDATE_BOARD "yixing-y2"
#else
#define UPDATE_BOARD "es3c40p"
#endif

// IDF places the custom descriptor directly after esp_app_desc_t in segment 0.
// Keep this fixed-width field in sync with tools/package_firmware.py.
const char mageai_image_board[32] __attribute__((section(".rodata_custom_desc"), used)) =
    "MAGEAI-BOARD:v1:" UPDATE_BOARD;
#define BOARD_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))
_Static_assert(BOARD_OFFSET == 288, "Update the board descriptor offset in the packaging tool");

typedef struct {
    char version[32];
    char url[160];
    size_t bytes;
    unsigned char sha[crypto_hash_sha256_BYTES];
} ota_release_t;

static const char *TAG = "mageai-ota";
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static mageai_ota_status_t current;
static ota_release_t available;

mageai_ota_status_t mageai_ota_status(void)
{
    portENTER_CRITICAL(&state_lock);
    const mageai_ota_status_t status = current;
    portEXIT_CRITICAL(&state_lock);
    return status;
}

static void publish(mageai_ota_state_t state, const char *version, unsigned percent)
{
    portENTER_CRITICAL(&state_lock);
    current.state = state;
    strlcpy(current.version, version, sizeof(current.version));
    current.percent = percent;
    current.error = 0;
    ++current.revision;
    portEXIT_CRITICAL(&state_lock);
}

static const char *string_field(const cJSON *object, const char *key)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(value) ? value->valuestring : "";
}

static bool hex_field(const char *value, unsigned char *bytes, size_t size)
{
    size_t decoded = 0;
    return strlen(value) == size * 2 && sodium_hex2bin(bytes, size, value, size * 2, NULL, &decoded, NULL) == 0 &&
        decoded == size;
}

static int version_number(const char *str)
{
    unsigned major, minor, patch;
    int consumed = 0;
    char canonical[32];
    if (sscanf(str, "%u.%u.%u%n", &major, &minor, &patch, &consumed) != 3 || str[consumed] ||
        major > 999 || minor > 999 || patch > 999) return -1;
    snprintf(canonical, sizeof(canonical), "%u.%u.%u", major, minor, patch);
    if (strcmp(canonical, str)) return -1;
    return (int)(major * 1000000 + minor * 1000 + patch);
}

typedef struct {
    unsigned char *bytes;
    size_t capacity;
    size_t length;
    const char *range;
    bool range_ok;
} ota_download_t;

static esp_err_t receive_update(esp_http_client_event_t *event)
{
    ota_download_t *data = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER && data->range &&
        !strcasecmp(event->header_key, "Content-Range")) {
        data->range_ok = !strcmp(data->range, event->header_value);
    } else if (event->event_id == HTTP_EVENT_ON_DATA) {
        if ((size_t)event->data_len > data->capacity - data->length) return ESP_ERR_INVALID_SIZE;
        memcpy(data->bytes + data->length, event->data, event->data_len);
        data->length += event->data_len;
    }
    return ESP_OK;
}

static esp_http_client_handle_t update_client(const char *url, ota_download_t *data)
{
    const esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
        .event_handler = receive_update, .user_data = data, .timeout_ms = 12000, .buffer_size = 4096,
    };
    return esp_http_client_init(&config);
}

static esp_err_t fetch_manifest(esp_http_client_handle_t http, ota_download_t *data)
{
    esp_err_t err = ESP_FAIL;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        data->length = 0;
        err = esp_http_client_perform(http);
        if (err == ESP_OK) {
            const int status = esp_http_client_get_status_code(http);
            if (status == 200 && data->length > 0) return ESP_OK;
            if (status == 404) return ESP_ERR_NOT_FOUND;
            err = ESP_ERR_INVALID_RESPONSE;
        }
        esp_http_client_close(http);
        if (attempt < 2) vTaskDelay(pdMS_TO_TICKS(500));
    }
    return err;
}

static esp_err_t fetch_segment(esp_http_client_handle_t http, ota_download_t *data,
    size_t offset, size_t wanted, size_t total)
{
    unsigned char *const buffer = data->bytes;
    const size_t end = offset + wanted - 1;
    size_t received = 0;
    unsigned stalled = 0;
    esp_err_t err = ESP_FAIL;
    while (received < wanted && stalled < 3) {
        char range[32], expected[56];
        snprintf(range, sizeof(range), "bytes=%zu-%zu", offset + received, end);
        snprintf(expected, sizeof(expected), "bytes %zu-%zu/%zu", offset + received, end, total);
        data->bytes = buffer + received;
        data->capacity = wanted - received;
        data->length = 0;
        data->range = expected;
        data->range_ok = false;
        err = esp_http_client_set_header(http, "Range", range);
        if (err != ESP_OK) break;
        err = esp_http_client_perform(http);
        const int status = esp_http_client_get_status_code(http);
        if (status == 206 && data->range_ok && data->length > 0) {
            received += data->length;
            stalled = 0;
        } else {
            ++stalled;
        }
        if (err == ESP_OK && received == wanted) break;
        esp_http_client_close(http);
        if (status == 404) {
            err = ESP_ERR_NOT_FOUND;
            break;
        }
        if (err == ESP_OK) err = ESP_ERR_INVALID_RESPONSE;
        if (stalled > 0 && stalled < 3) vTaskDelay(pdMS_TO_TICKS(500));
    }
    data->bytes = buffer;
    data->range = NULL;
    return received == wanted ? ESP_OK : err;
}

static esp_err_t read_manifest(ota_release_t *release)
{
    ota_download_t response = {.capacity = MANIFEST_LIMIT};
    response.bytes = heap_caps_malloc(response.capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!response.bytes) return ESP_ERR_NO_MEM;
    esp_http_client_handle_t http = update_client(UPDATE_ORIGIN "/v1/firmware/" UPDATE_BOARD "/latest", &response);
    if (!http) {
        free(response.bytes);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = fetch_manifest(http, &response);
    esp_http_client_cleanup(http);
    cJSON *wrapper = err == ESP_OK ? cJSON_ParseWithLength((const char *)response.bytes, response.length) : NULL;
    free(response.bytes);
    if (err != ESP_OK) return err;
    const char *payload = string_field(wrapper, "manifest");
    unsigned char key[crypto_sign_PUBLICKEYBYTES], signature[crypto_sign_BYTES];
    if (sodium_init() < 0 || !hex_field(MAGEAI_OTA_PUBLIC_KEY, key, sizeof(key)) ||
        !hex_field(string_field(wrapper, "signature"), signature, sizeof(signature)) ||
        crypto_sign_verify_detached(signature, (const unsigned char *)payload, strlen(payload), key) != 0) {
        cJSON_Delete(wrapper);
        return ESP_ERR_INVALID_RESPONSE;
    }
    cJSON *manifest = cJSON_Parse(payload);
    cJSON_Delete(wrapper);
    const char *version = string_field(manifest, "version");
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(manifest, "schema");
    const cJSON *image = cJSON_GetObjectItemCaseSensitive(manifest, "app");
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(image, "bytes");
    const char *path = string_field(image, "path");
    char expected[96];
    snprintf(expected, sizeof(expected), "/v1/firmware/%s/%s/app.bin", UPDATE_BOARD, version);
    const int number = version_number(version);
    if (!cJSON_IsNumber(schema) || schema->valuedouble != 1 || number < 0 ||
        strcmp(string_field(manifest, "board"), UPDATE_BOARD) || strcmp(path, expected) ||
        !cJSON_IsNumber(size) || size->valuedouble != size->valueint || size->valueint <= 0 ||
        size->valueint > APP_SLOT_BYTES || !hex_field(string_field(image, "sha256"), release->sha, sizeof(release->sha))) {
        cJSON_Delete(manifest);
        return ESP_ERR_INVALID_RESPONSE;
    }
    release->bytes = (size_t)size->valueint;
    strlcpy(release->version, version, sizeof(release->version));
    snprintf(release->url, sizeof(release->url), "%s%s", UPDATE_ORIGIN, path);
    cJSON_Delete(manifest);
    return ESP_OK;
}

static esp_err_t verify_partition(const esp_partition_t *partition, const ota_release_t *release)
{
    char board[sizeof(mageai_image_board)];
    if (release->bytes < BOARD_OFFSET + sizeof(board)) return ESP_ERR_INVALID_SIZE;
    esp_err_t err = esp_partition_read(partition, BOARD_OFFSET, board, sizeof(board));
    if (err != ESP_OK) return err;
    if (memcmp(board, mageai_image_board, sizeof(board)) != 0) return ESP_ERR_INVALID_RESPONSE;

    unsigned char *buffer = malloc(4096);
    if (!buffer) return ESP_ERR_NO_MEM;
    crypto_hash_sha256_state sha;
    crypto_hash_sha256_init(&sha);
    for (size_t offset = 0; offset < release->bytes; offset += 4096) {
        const size_t bytes = release->bytes - offset < 4096 ? release->bytes - offset : 4096;
        err = esp_partition_read(partition, offset, buffer, bytes);
        if (err != ESP_OK) break;
        crypto_hash_sha256_update(&sha, buffer, bytes);
    }
    free(buffer);
    unsigned char digest[crypto_hash_sha256_BYTES];
    crypto_hash_sha256_final(&sha, digest);
    return err == ESP_OK && sodium_memcmp(digest, release->sha, sizeof(digest)) != 0 ? ESP_ERR_INVALID_CRC : err;
}

static esp_err_t install_release(const ota_release_t *release)
{
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || target->size != APP_SLOT_BYTES || release->bytes > target->size) return ESP_ERR_INVALID_SIZE;

    ota_download_t response = {.capacity = DOWNLOAD_CHUNK};
    response.bytes = heap_caps_malloc(response.capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!response.bytes) return ESP_ERR_NO_MEM;
    esp_http_client_handle_t http = update_client(release->url, &response);
    if (!http) {
        free(response.bytes);
        return ESP_ERR_NO_MEM;
    }
    wifi_ps_type_t previous;
    const bool restore = esp_wifi_get_ps(&previous) == ESP_OK && previous != WIFI_PS_NONE &&
        esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;
    esp_ota_handle_t writer;
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &writer);
    const bool opened = err == ESP_OK;
    size_t offset = 0;
    unsigned shown = 0;
    const int64_t started = esp_timer_get_time();
    while (err == ESP_OK && offset < release->bytes) {
        const size_t left = release->bytes - offset;
        const size_t wanted = left < DOWNLOAD_CHUNK ? left : DOWNLOAD_CHUNK;
        err = fetch_segment(http, &response, offset, wanted, release->bytes);
        if (err == ESP_OK) err = esp_ota_write(writer, response.bytes, wanted);
        if (err != ESP_OK) break;
        offset += wanted;
        const unsigned percent = (unsigned)(offset * 100 / release->bytes);
        if (percent >= shown + 5) {
            shown = percent;
            ESP_LOGI(TAG, "Firmware downloaded %u%% in %lld s", shown,
                (long long)((esp_timer_get_time() - started) / 1000000));
            publish(OTA_DOWNLOADING, release->version, shown);
        }
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "Firmware download stopped at %zu bytes", offset);
    esp_http_client_cleanup(http);
    free(response.bytes);
    if (restore) esp_wifi_set_ps(previous);

    if (err == ESP_OK) err = verify_partition(target, release);
    if (opened) {
        if (err == ESP_OK) err = esp_ota_end(writer);
        else esp_ota_abort(writer);
    }
    if (err == ESP_OK) {
        esp_app_desc_t app;
        err = esp_ota_get_partition_description(target, &app);
        if (err == ESP_OK && strncmp(app.version, release->version, sizeof(app.version))) {
            err = ESP_ERR_INVALID_VERSION;
        }
    }
    if (err == ESP_OK) err = esp_ota_set_boot_partition(target);
    return err;
}

void mageai_ota_process(void)
{
    const mageai_ota_state_t state = mageai_ota_status().state;
    const bool install = state == OTA_DOWNLOADING;
    if (!install && state != OTA_CHECKING) return;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (board_wifi_online() && !board_wifi_setup_active()) {
        if (install) {
            err = install_release(&available);
            if (err == ESP_OK) {
                publish(OTA_REBOOTING, available.version, 100);
                vTaskDelay(pdMS_TO_TICKS(1200));
                esp_restart();
            }
        } else {
            ota_release_t release;
            err = read_manifest(&release);
            if (err == ESP_OK) {
                const int installed = version_number(esp_app_get_description()->version);
                if (installed < 0) err = ESP_ERR_INVALID_VERSION;
                else if (version_number(release.version) <= installed) publish(OTA_CURRENT, release.version, 0);
                else {
                    available = release;
                    publish(OTA_AVAILABLE, available.version, 0);
                }
            }
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Firmware %s failed: %s", install ? "install" : "check", esp_err_to_name(err));
        portENTER_CRITICAL(&state_lock);
        current.state = OTA_ERROR;
        current.error = err;
        ++current.revision;
        portEXIT_CRITICAL(&state_lock);
    }
}

bool mageai_ota_request(bool install)
{
    const mageai_ota_status_t status = mageai_ota_status();
    if (status.state == OTA_CHECKING || status.state == OTA_DOWNLOADING || status.state == OTA_REBOOTING ||
        (install && status.state != OTA_AVAILABLE)) return false;
    publish(install ? OTA_DOWNLOADING : OTA_CHECKING, install ? available.version : "", 0);
    return true;
}

void mageai_ota_validate_boot(bool healthy)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) return;
    if (healthy && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "Firmware startup check passed");
        return;
    }
    if (esp_ota_mark_app_invalid_rollback_and_reboot() != ESP_OK) {
        ESP_LOGE(TAG, "Startup check failed and no rollback slot is usable");
    }
}
