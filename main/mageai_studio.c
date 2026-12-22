#include "yixing_y2_power.h"
#include "mageai_studio.h"
#include "mageai_app_import.h"
#include "studio_voice_retry.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "es3c40p_relay.h"
#include "es3c40p_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"

#define STUDIO_ORIGIN "https://aistudio.gadgetlabs.cn"
#define STUDIO_RESPONSE_BYTES 12288
#define STUDIO_VOICE_IDLE_MS 30000
#define STUDIO_AUDIO_CHUNK_BYTES 1200
#define STUDIO_CHUNK_PREFIX_BYTES 8
#define STUDIO_CHUNK_FINISH "\r\n0\r\n\r\n"

typedef struct {
    studio_job_kind_t kind;
    unsigned before, read_id;
    unsigned note_job;
    char slug[33];
    board_voice_stream_t *stream;
    int64_t queued_us;
    bool standalone;
} studio_job_t;

static char token[65];
static QueueHandle_t jobs;
static QueueHandle_t results;
// The Studio task owns the voice connection and releases it after an idle timeout.
static esp_http_client_handle_t voice_connection;
static _Thread_local bool studio_voice_connecting;

static bool studio_voice_needs_relay_pause(void)
{
#if CONFIG_MAGEAI_ES3C40P
    return board_relay_configured();
#else
    return false;
#endif
}

int __real_lwip_connect(int fd, const struct sockaddr *address, socklen_t length);

int __wrap_lwip_connect(int fd, const struct sockaddr *address, socklen_t length)
{
    if (studio_voice_connecting) {
        const int enabled = 1;
        if (lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0) {
            ESP_LOGW("mageai-studio", "Could not enable TCP_NODELAY on the voice socket");
        }
    }
    return __real_lwip_connect(fd, address, length);
}

// ESP HTTP Client in IDF 5.5 does not expose the socket or TCP_NODELAY.
static esp_err_t studio_open(esp_http_client_handle_t client, int length, bool voice)
{
    studio_voice_connecting = voice;
    const esp_err_t err = esp_http_client_open(client, length);
    studio_voice_connecting = false;
    return err;
}

static bool token_valid(const char *value)
{
    return value && strlen(value) == 64 && strspn(value, "0123456789abcdef") == 64;
}

esp_err_t board_studio_configure(const cJSON *frame)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(frame, "deviceToken");
    if (!cJSON_IsString(value) || !token_valid(value->valuestring)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("mageai_studio", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_str(nvs, "device_token", value->valuestring);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static bool write_audio_chunk(esp_http_client_handle_t client, char *chunk, size_t length, bool finished)
{
    char prefix[STUDIO_CHUNK_PREFIX_BYTES];
    const int n = snprintf(prefix, sizeof(prefix), "%x\r\n", (unsigned)length);
    char *start = chunk + STUDIO_CHUNK_PREFIX_BYTES - n;
    memcpy(start, prefix, n);
    const size_t suffix = finished ? sizeof(STUDIO_CHUNK_FINISH) - 1 : 2;
    memcpy(chunk + STUDIO_CHUNK_PREFIX_BYTES + length, STUDIO_CHUNK_FINISH, suffix);
    const int bytes = n + length + suffix;
    return esp_http_client_write(client, start, bytes) == bytes;
}

static bool stream_audio(esp_http_client_handle_t client, board_voice_stream_t *stream, studio_result_t *result)
{
    char chunk[STUDIO_CHUNK_PREFIX_BYTES + STUDIO_AUDIO_CHUNK_BYTES + sizeof(STUDIO_CHUNK_FINISH) - 1];
    uint8_t *payload = (uint8_t *)chunk + STUDIO_CHUNK_PREFIX_BYTES;
    unsigned sent = 0;
    int64_t flush_at = 0;
    const int64_t deadline = esp_timer_get_time() + 17000000;
    while (!atomic_load(&stream->cancelled) && board_wifi_online() && esp_timer_get_time() < deadline) {
        const bool finished = atomic_load(&stream->finished);
        const unsigned available = atomic_load(&stream->published);
        if (finished && (!stream->complete || stream->encoded_samples < BOARD_SPEECH_MIN_SAMPLES)) {
            strlcpy(result->error, !stream->complete && result->kind == STUDIO_NOTE ?
                "recording-error" : "recording-too-short", sizeof(result->error));
            return false;
        }
        // The voice socket uses TCP_NODELAY. Send the first frame immediately,
        // then coalesce up to four live note frames into one TLS write. Never
        // wait for an extra frame on release, during replay or in Agent Link.
        if (result->kind == STUDIO_NOTE && sent && !finished &&
            available > sent && available - sent < 4) {
            const int64_t now = esp_timer_get_time();
            if (!flush_at) flush_at = now + 3LL * BOARD_OPUS_FRAME_MS * 1000;
            if (now < flush_at) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
        }
        flush_at = 0;
        size_t length = 0;
        while (sent < available) {
            const board_opus_packet_t *packet = &stream->packets[sent];
            if (length + packet->bytes + 2 > STUDIO_AUDIO_CHUNK_BYTES) break;
            payload[length++] = packet->bytes >> 8;
            payload[length++] = packet->bytes & 0xff;
            memcpy(payload + length, packet->data, packet->bytes);
            length += packet->bytes;
            ++sent;
        }
        const bool last = finished && sent == available && length + 6 <= STUDIO_AUDIO_CHUNK_BYTES;
        if (last) {
            const unsigned count = stream->encoded_samples;
            const uint8_t end[] = {0, 0, count >> 24, count >> 16, count >> 8, count};
            memcpy(payload + length, end, sizeof(end));
            length += sizeof(end);
        }
        if (!length) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!write_audio_chunk(client, chunk, length, last)) {
            wifi_ap_record_t ap;
            const int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
            ESP_LOGW("mageai-studio", "Voice write stalled after %u frames, RSSI=%d, internal heap=%u, DMA largest=%u",
                result->frames, rssi, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
            break;
        }
        result->frames = sent;
        if (last) {
            return true;
        }
    }
    strlcpy(result->error, "cloud-audio-interrupted", sizeof(result->error));
    return false;
}

static cJSON *read_response(esp_http_client_handle_t client, studio_result_t *result)
{
    char *bytes = heap_caps_malloc(STUDIO_RESPONSE_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bytes) {
        strlcpy(result->error, "out-of-memory", sizeof(result->error));
        return NULL;
    }
    size_t length;
    int status;
    const esp_err_t err = board_http_read_response(client, bytes, STUDIO_RESPONSE_BYTES, &length, &status);
    result->http_status = status;
    cJSON *data = NULL;
    if (err == ESP_OK && length) {
        data = result->kind == STUDIO_APP || result->kind == STUDIO_CATALOG ?
            board_app_json_parse(bytes, length, false) : cJSON_ParseWithLength(bytes, length + 1);
    }
    free(bytes);
    const cJSON *error = cJSON_GetObjectItemCaseSensitive(data, "error");
    const char *code = cJSON_IsString(error) ? error->valuestring : NULL;
    const bool speech = result->kind == STUDIO_VOICE || result->kind == STUDIO_NOTE;
    // An empty transcript is a valid silence result. Missing or non-text
    // transcripts must not silently remove a segment from a voice note.
    const bool transcript = cJSON_IsString(cJSON_GetObjectItemCaseSensitive(data, "transcript"));
    if (status == 200 && cJSON_IsObject(data) && (!speech || (transcript && (!code || !code[0])))) {
        return data;
    }
    if (speech) {
        const bool interrupted = err != ESP_OK || (status == 200 && (!code || !code[0]) && !transcript);
        code = err == ESP_ERR_INVALID_SIZE && status == 200 ? "voice-response-too-large" :
            voice_response_error(status, code, interrupted && err != ESP_ERR_INVALID_SIZE);
    }
    if (code) strlcpy(result->error, code, sizeof(result->error));
    cJSON_Delete(data);
    return NULL;
}

static bool authorize_voice_connection(esp_http_client_handle_t client, const char *origin,
    const char *speech_url, studio_result_t *result)
{
    char clock_url[192];
    snprintf(clock_url, sizeof(clock_url), "%s/v1/device/clock", origin);
    if (esp_http_client_set_url(client, clock_url) != ESP_OK) return false;
    esp_http_client_set_method(client, HTTP_METHOD_GET);
    if (studio_open(client, 0, true) != ESP_OK) {
        strlcpy(result->error, "voice-connect-failed", sizeof(result->error));
        return false;
    }
    studio_result_t auth = {.kind = STUDIO_WARM};
    cJSON *reply = read_response(client, &auth);
    if (!reply) {
        result->http_status = auth.http_status;
        strlcpy(result->error, voice_response_error(auth.http_status, auth.error, !auth.http_status), sizeof(result->error));
        return false;
    }
    cJSON_Delete(reply);
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    return esp_http_client_set_url(client, speech_url) == ESP_OK;
}

static void perform(const studio_job_t *job, studio_result_t *result)
{
    strlcpy(result->error, "studio-unavailable", sizeof(result->error));
    if (!board_wifi_online()) {
        strlcpy(result->error, "wifi-offline", sizeof(result->error));
        return;
    }
    const bool voice = job->kind == STUDIO_VOICE || job->kind == STUDIO_NOTE;
    const bool warm = job->kind == STUDIO_WARM;
    if (warm && voice_connection) return;
    const bool speech = voice || warm || job->kind == STUDIO_CLOCK;
    const char *paired_token = speech ? board_relay_voice_token() : NULL;
    const char *credential = paired_token ? paired_token : token;
    const char *origin = paired_token ? CONFIG_MAGEAI_PAIRING_ORIGIN : STUDIO_ORIGIN;
    char url[192];
#if CONFIG_MAGEAI_ES3C40P
    const char *runtime = "runtime=4&storage=sd";
#else
    const char *runtime = "runtime=4&storage=none";
#endif
    if (speech) {
        if (!credential[0]) {
            strlcpy(result->error, "device-unauthorized", sizeof(result->error));
            return;
        }
        const int length = snprintf(url, sizeof(url), "%s/v1/device/%s", origin, voice ? "speech" : "clock");
        if (length < 0 || (size_t)length >= sizeof(url)) return;
    }
    else if (job->kind == STUDIO_APP) snprintf(url, sizeof(url), STUDIO_ORIGIN "/v1/catalog/%s?%s", job->slug, runtime);
    else if (job->before) snprintf(url, sizeof(url), STUDIO_ORIGIN "/v1/catalog?%s&before=%u", runtime, job->before);
    else snprintf(url, sizeof(url), STUDIO_ORIGIN "/v1/catalog?%s", runtime);
    const esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true,
        .timeout_ms = 6500, .buffer_size = 2048,
        .method = voice ? HTTP_METHOD_POST : HTTP_METHOD_GET,
    };
    esp_http_client_handle_t client = voice ? voice_connection : NULL;
    const bool reused = client != NULL;
    if (voice) voice_connection = NULL;
    if (reused) {
        if (esp_http_client_set_url(client, url) != ESP_OK) {
            esp_http_client_cleanup(client);
            return;
        }
        esp_http_client_set_method(client, HTTP_METHOD_POST);
    } else {
        client = esp_http_client_init(&config);
    }
    if (!client) return;
    wifi_ps_type_t before;
    const bool restore = esp_wifi_get_ps(&before) == ESP_OK && before != WIFI_PS_NONE && esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;
    if (speech) {
        char authorization[72];
        snprintf(authorization, sizeof(authorization), "Bearer %s", credential);
        esp_http_client_set_header(client, "Authorization", authorization);
    }
    if (voice) {
        ++result->attempts;
        // Read auth before writing audio: a rejected streaming POST may close during upload.
        if (reused || authorize_voice_connection(client, origin, url, result)) {
            esp_http_client_set_header(client, "Content-Type", "application/vnd.mageai.opus");
            esp_http_client_set_header(client, "X-MageAI-Speech-Mode",
                job->kind == STUDIO_NOTE ? "note" : job->standalone ? "standalone" : "agent-link");
            const esp_err_t opened = studio_open(client, -1, true);
            if (opened == ESP_OK) {
                result->connected_us = esp_timer_get_time();
                if (stream_audio(client, job->stream, result)) {
                    result->upload_end_us = esp_timer_get_time();
                    result->data = read_response(client, result);
                    result->received_us = esp_timer_get_time();
                }
            } else {
                strlcpy(result->error, "voice-connect-failed", sizeof(result->error));
            }
        }
    } else if (job->kind == STUDIO_CLOCK) {
        // The first request opens TLS. Use the shortest subsequent round trip to align clocks.
        double best = 1e9;
        for (unsigned i = 0; i < 4; ++i) {
            const double start = esp_timer_get_time() / 1000.0;
            if (esp_http_client_open(client, 0) != ESP_OK) break;
            cJSON *reply = read_response(client, result);
            const double end = esp_timer_get_time() / 1000.0;
            const cJSON *received = cJSON_GetObjectItemCaseSensitive(reply, "receivedAt");
            const cJSON *sent = cJSON_GetObjectItemCaseSensitive(reply, "sentAt");
            if (i && cJSON_IsNumber(received) && cJSON_IsNumber(sent)) {
                const double low = sent->valuedouble - end;
                const double high = received->valuedouble - start;
                if (high >= low && high - low < best) {
                    best = high - low;
                    cJSON_Delete(result->data);
                    result->data = cJSON_CreateObject();
                    cJSON_AddNumberToObject(result->data, "offsetMs", (low + high) / 2);
                    cJSON_AddNumberToObject(result->data, "uncertaintyMs", best / 2);
                }
            }
            cJSON_Delete(reply);
        }
    } else if (studio_open(client, 0, warm) == ESP_OK) {
        result->data = read_response(client, result);
    }
    if ((voice || warm) && result->data) voice_connection = client;
    else esp_http_client_cleanup(client);
    if (restore) esp_wifi_set_ps(before);
}

static void perform_voice(const studio_job_t *job, studio_result_t *result)
{
    voice_retry_t retry = {0};
    const bool requires_workstation = (job->kind == STUDIO_VOICE && !job->standalone) ||
        (job->kind == STUDIO_NOTE && board_relay_voice_token());
    for (;;) {
        if (atomic_load(&job->stream->cancelled)) return;
        if (requires_workstation && board_wifi_unpaired()) {
            strlcpy(result->error, "device-unauthorized", sizeof(result->error));
            return;
        }
        *result = (studio_result_t){.kind = job->kind, .attempts = result->attempts, .queue_us = result->queue_us};
        perform(job, result);
        if (result->data || atomic_load(&job->stream->cancelled) ||
            (requires_workstation && board_wifi_unpaired())) return;
        if (!board_wifi_online()) {
            strlcpy(result->error, "wifi-offline", sizeof(result->error));
            return;
        }
        const unsigned delay = voice_retry_ms(&retry, result->error);
        if (!delay) return;
        // perform discarded the failed client. stream_audio starts at packet zero
        // on the new connection and only consumes published, immutable packets.
        vTaskDelay(pdMS_TO_TICKS(delay));
    }
}

static void studio_task(void *arg)
{
    (void)arg;
    studio_job_t job;
    y2_activity_t network = {0};
    y2_activity_init(&network, "y2-studio");
    for (;;) {
        const TickType_t wait = voice_connection ? pdMS_TO_TICKS(STUDIO_VOICE_IDLE_MS) : portMAX_DELAY;
        if (xQueueReceive(jobs, &job, wait) != pdTRUE) {
            if (voice_connection) esp_http_client_cleanup(voice_connection);
            voice_connection = NULL;
            continue;
        }
        y2_activity_set(&network, true);
        studio_result_t result = {.kind = job.kind};
        if (job.queued_us) result.queue_us = esp_timer_get_time() - job.queued_us;
        strlcpy(result.slug, job.slug, sizeof(result.slug));
        if (job.kind == STUDIO_VOICE || job.kind == STUDIO_NOTE) {
            const bool pause_relay = studio_voice_needs_relay_pause();
            if (!pause_relay || board_wifi_pause_relay_for_voice()) {
                perform_voice(&job, &result);
                if (pause_relay) {
                    if (voice_connection) {
                        esp_http_client_cleanup(voice_connection);
                        voice_connection = NULL;
                    }
                    board_wifi_resume_relay_after_voice();
                }
            } else {
                strlcpy(result.error, board_wifi_online() ? "voice-connect-failed" : "wifi-offline", sizeof(result.error));
            }
        } else perform(&job, &result);
        y2_activity_set(&network, false);
        if (job.kind == STUDIO_WARM) {
            cJSON_Delete(result.data);
            continue;
        }
        // A note's immutable packets still belong to the buffer on failure.
        // Cancelling its producer here would truncate the recording mid-segment.
        result.note_job = job.note_job;
        result.read_id = job.read_id;
        if (job.kind == STUDIO_NOTE && atomic_load(&job.stream->finished)) {
            result.samples = job.stream->samples;
            result.encoded_samples = job.stream->encoded_samples;
        }
        if (job.kind == STUDIO_VOICE && !result.data) atomic_store(&job.stream->cancelled, true);
        const TickType_t timeout = job.stream || job.read_id ? portMAX_DELAY : pdMS_TO_TICKS(300);
        board_voice_stream_release(job.stream);
        if (xQueueSend(results, &result, timeout) != pdTRUE) cJSON_Delete(result.data);
    }
}

esp_err_t board_studio_init(void)
{
    nvs_handle_t nvs;
    if (nvs_open("mageai_studio", NVS_READONLY, &nvs) == ESP_OK) {
        size_t length = sizeof(token);
        if (nvs_get_str(nvs, "device_token", token, &length) != ESP_OK || !token_valid(token)) token[0] = 0;
        nvs_close(nvs);
    }
    jobs = xQueueCreate(3, sizeof(studio_job_t));
    results = xQueueCreate(4, sizeof(studio_result_t));
    if (!jobs || !results || xTaskCreate(studio_task, "mageai-studio", 8192, NULL, 4, NULL) != pdPASS) {
        if (jobs) vQueueDelete(jobs);
        if (results) vQueueDelete(results);
        jobs = results = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool board_studio_voice_configured(void)
{
    return jobs && (board_relay_voice_token() ? !board_wifi_unpaired() : token[0] != 0);
}

bool board_studio_transcribe(board_voice_stream_t *stream, bool standalone)
{
    if (!board_studio_voice_configured() || !stream || !board_wifi_online()) return false;
    const studio_job_t job = {
        .kind = STUDIO_VOICE, .stream = stream, .queued_us = esp_timer_get_time(), .standalone = standalone
    };
    board_voice_stream_retain(stream);
    if (xQueueSendToFront(jobs, &job, 0) == pdTRUE) return true;
    board_voice_stream_release(stream);
    return false;
}

bool board_studio_transcribe_note(board_voice_stream_t *stream, unsigned job_id)
{
    if (!board_studio_voice_configured() || !board_wifi_online()) return false;
    const studio_job_t job = {
        .kind = STUDIO_NOTE, .stream = stream, .note_job = job_id, .queued_us = esp_timer_get_time()
    };
    board_voice_stream_retain(stream);
    if (xQueueSendToBack(jobs, &job, 0) == pdTRUE) return true;
    board_voice_stream_release(stream);
    return false;
}

void board_studio_warm_voice(void)
{
    const studio_job_t job = {.kind = STUDIO_WARM};
    if (!studio_voice_needs_relay_pause() && board_studio_voice_configured() && board_wifi_online()) xQueueSend(jobs, &job, 0);
}

bool board_studio_catalog(unsigned before, unsigned read_id)
{
    const studio_job_t job = {.kind = STUDIO_CATALOG, .before = before, .read_id = read_id};
    return jobs && xQueueSend(jobs, &job, 0) == pdTRUE;
}

bool board_studio_clock(void)
{
    const studio_job_t job = {.kind = STUDIO_CLOCK};
    return board_studio_voice_configured() && xQueueSend(jobs, &job, 0) == pdTRUE;
}

bool board_studio_app(const char *slug, unsigned read_id)
{
    if (!jobs || !slug || !slug[0] || strlen(slug) > 32 ||
        strspn(slug, "abcdefghijklmnopqrstuvwxyz0123456789-") != strlen(slug)) return false;
    studio_job_t job = {.kind = STUDIO_APP, .read_id = read_id};
    strlcpy(job.slug, slug, sizeof(job.slug));
    return xQueueSend(jobs, &job, 0) == pdTRUE;
}

bool board_studio_take_result(studio_result_t *result)
{
    return results && xQueueReceive(results, result, 0) == pdTRUE;
}
