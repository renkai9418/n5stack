#include "es3c40p_portal.h"
#include "es3c40p_strings.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "esp_http_server.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"

#define AP_ADDRESS "192.168.4.1"
#define AP_URL "http://" AP_ADDRESS "/"

static httpd_handle_t server;
static QueueHandle_t submissions;
static SemaphoreHandle_t state_lock;
static int dns_fd = -1;
static char secret[33];
static char state[96];
static bool connecting;
static char saved_names[BOARD_KNOWN_NETWORKS][33];
static size_t saved_count;

void board_portal_state(const char *message, bool busy)
{
    xSemaphoreTake(state_lock, portMAX_DELAY);
    snprintf(state, sizeof(state), "%s", message);
    connecting = busy;
    xSemaphoreGive(state_lock);
}

static bool ap_only(httpd_req_t *req)
{
    struct sockaddr_storage local = {0};
    socklen_t length = sizeof(local);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &length) != 0) return false;
    if (local.ss_family == AF_INET) {
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)&local;
        return v4->sin_addr.s_addr == inet_addr(AP_ADDRESS);
    }
#if CONFIG_LWIP_IPV6
    if (local.ss_family == AF_INET6) {
        const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)&local;
        const uint32_t ap = inet_addr(AP_ADDRESS);
        return IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr) && !memcmp(v6->sin6_addr.s6_addr + 12, &ap, 4);
    }
#endif
    return false;
}

static bool portal_host(httpd_req_t *req)
{
    char host[24];
    return httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
        (!strcmp(host, AP_ADDRESS) || !strcmp(host, AP_ADDRESS ":80"));
}

static void escaped(httpd_req_t *req, const char *text)
{
    char safe[200];
    size_t offset = 0;
    for (; *text; ++text) {
        if (offset >= sizeof(safe) - 6) {
            httpd_resp_send_chunk(req, safe, offset);
            offset = 0;
        }
        const char *entity = *text == '&' ? "&amp;" : *text == '<' ? "&lt;" :
            *text == '>' ? "&gt;" : *text == '"' ? "&quot;" : NULL;
        if (entity) {
            size_t length = strlen(entity);
            memcpy(safe + offset, entity, length);
            offset += length;
        } else if ((unsigned char)*text >= 0x20) {
            safe[offset++] = *text;
        }
    }
    if (offset) httpd_resp_send_chunk(req, safe, offset);
}

static const char *html_lang(void)
{
    const board_ui_language_t current = board_ui_language();
    return current == BOARD_UI_ZH ? "zh-CN" : current == BOARD_UI_JA ? "ja" : "en";
}

static esp_err_t page(httpd_req_t *req)
{
    if (!ap_only(req)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, NULL);
    }
    if (!portal_host(req) || (strcmp(req->uri, "/") && strncmp(req->uri, "/?", 2))) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", AP_URL);
        return httpd_resp_send(req, NULL, 0);
    }
    char message[sizeof(state)];
    xSemaphoreTake(state_lock, portMAX_DELAY);
    strcpy(message, state);
    bool busy = connecting;
    xSemaphoreGive(state_lock);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'");
    httpd_resp_sendstr_chunk(req, "<!doctype html><html lang=");
    httpd_resp_sendstr_chunk(req, html_lang());
    httpd_resp_sendstr_chunk(req, "><meta charset=utf-8><meta name=viewport content='width=device-width, initial-scale=1'><title>");
    escaped(req, tr("声递 Wi-Fi"));
    httpd_resp_sendstr_chunk(req,
        "</title><style>main{max-width:28rem;margin:2rem auto;padding:1rem;font:17px system-ui}"
        "label,input,select,button{display:block;margin:.5rem 0;font:inherit}input,select{width:100%;padding:.4rem;box-sizing:border-box}</style>"
        "<main><h1>");
    escaped(req, tr("声递 Wi-Fi"));
    httpd_resp_sendstr_chunk(req, "</h1><p>");
    escaped(req, tr(message));
    httpd_resp_sendstr_chunk(req, "</p>");
    if (busy) {
        httpd_resp_sendstr_chunk(req, "<p><a href='/'>");
        escaped(req, tr("刷新状态"));
        httpd_resp_sendstr_chunk(req, "</a></p><p>");
        escaped(req, tr("热点用户现在可退出配网 Wi-Fi 并开启个人热点。"));
        httpd_resp_sendstr_chunk(req, "</p></main>");
        return httpd_resp_sendstr_chunk(req, NULL);
    }
    bool same_phone = strcmp(req->uri, "/?hotspot=1") == 0;
    if (saved_count) {
        httpd_resp_sendstr_chunk(req, "<form method=post action='/connect'><input type=hidden name=key value='");
        httpd_resp_sendstr_chunk(req, secret);
        httpd_resp_sendstr_chunk(req, "'><label>");
        escaped(req, tr("已保存网络"));
        httpd_resp_sendstr_chunk(req, "<select name=saved required><option value=''>");
        escaped(req, tr("请选择"));
        httpd_resp_sendstr_chunk(req, "</option>");
        for (size_t i = 0; i < saved_count; ++i) {
            char option[32];
            snprintf(option, sizeof(option), "<option value='%u'>", (unsigned)i);
            httpd_resp_sendstr_chunk(req, option);
            escaped(req, saved_names[i]);
            httpd_resp_sendstr_chunk(req, "</option>");
        }
        httpd_resp_sendstr_chunk(req, "</select></label><button>");
        escaped(req, tr("连接已保存网络"));
        httpd_resp_sendstr_chunk(req, "</button></form><hr>");
    }
    if (same_phone) {
        httpd_resp_sendstr_chunk(req, "<p>");
        escaped(req, tr("同一台手机配网并开热点。请先填写热点资料。"));
        httpd_resp_sendstr_chunk(req, "</p><p><a href='/'>");
        escaped(req, tr("返回附近网络"));
        httpd_resp_sendstr_chunk(req, "</a></p>");
    } else {
        httpd_resp_sendstr_chunk(req, "<p><a href='/'>");
        escaped(req, tr("重新扫描"));
        httpd_resp_sendstr_chunk(req, "</a> | <a href='/?hotspot=1'>");
        escaped(req, tr("用这台手机开热点"));
        httpd_resp_sendstr_chunk(req, "</a></p>");
    }
    httpd_resp_sendstr_chunk(req, "<form method=post action='/connect'><input type=hidden name=key value='");
    httpd_resp_sendstr_chunk(req, secret);
    if (same_phone) {
        httpd_resp_sendstr_chunk(req, "'><input type=hidden name=network value=''>");
    } else {
        httpd_resp_sendstr_chunk(req, "'><label>");
        escaped(req, tr("附近 Wi-Fi / 已开启的热点"));
        httpd_resp_sendstr_chunk(req, "<select name=network><option value=''>");
        escaped(req, tr("请选择"));
        httpd_resp_sendstr_chunk(req, "</option>");
    }
    wifi_ap_record_t *records = same_phone ? NULL : calloc(20, sizeof(*records));
    wifi_scan_config_t scan = {.scan_type = WIFI_SCAN_TYPE_ACTIVE, .scan_time.active = {.min = 30, .max = 75}};
    uint16_t count = 20;
    if (records && esp_wifi_scan_start(&scan, true) == ESP_OK &&
        esp_wifi_scan_get_ap_records(&count, records) == ESP_OK) {
        for (uint16_t i = 0; i < count; i++) {
            if (!records[i].ssid[0]) continue;
            bool duplicate = false;
            for (uint16_t j = 0; j < i; j++) {
                if (!strcmp((const char *)records[i].ssid, (const char *)records[j].ssid)) duplicate = true;
            }
            if (duplicate) continue;
            httpd_resp_sendstr_chunk(req, "<option>");
            escaped(req, (const char *)records[i].ssid);
            httpd_resp_sendstr_chunk(req, "</option>");
        }
    }
    free(records);
    if (same_phone) {
        httpd_resp_sendstr_chunk(req, "<label>");
        escaped(req, tr("个人热点名称"));
        httpd_resp_sendstr_chunk(req, "<input name=ssid maxlength=32 required></label>");
    } else {
        httpd_resp_sendstr_chunk(req, "</select></label><label>");
        escaped(req, tr("或手填 Wi-Fi / 热点名称"));
        httpd_resp_sendstr_chunk(req, "<input name=ssid maxlength=32></label>");
    }
    httpd_resp_sendstr_chunk(req, "<label>");
    escaped(req, tr("密码"));
    httpd_resp_sendstr_chunk(req, "<input name=password type=password maxlength=63 autocomplete=off></label><button>");
    escaped(req, tr("连接"));
    httpd_resp_sendstr_chunk(req, "</button></form><p>");
    escaped(req, tr("其他手机的热点开启后可重新扫描并直接选择。若用这台手机开热点，提交后退出 声递 Wi-Fi，再开启个人热点和「最大兼容性」。"));
    httpd_resp_sendstr_chunk(req, "</p></main>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static int hex(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static bool form_value(const char *encoded, const char *key, char *out, size_t capacity)
{
    size_t key_len = strlen(key);
    while (*encoded) {
        const char *end = strchr(encoded, '&');
        if (!end) end = encoded + strlen(encoded);
        if ((size_t)(end - encoded) > key_len && !strncmp(encoded, key, key_len) && encoded[key_len] == '=') {
            size_t n = 0;
            for (const char *p = encoded + key_len + 1; p < end; ++p) {
                unsigned char ch = *p == '+' ? ' ' : *p;
                if (*p == '%') {
                    if (end - p < 3 || hex(p[1]) < 0 || hex(p[2]) < 0) return false;
                    ch = (hex(p[1]) << 4) | hex(p[2]);
                    p += 2;
                }
                if (ch < 0x20 || n + 1 >= capacity) return false;
                out[n++] = ch;
            }
            out[n] = '\0';
            return true;
        }
        encoded = *end ? end + 1 : end;
    }
    return false;
}

static esp_err_t submit(httpd_req_t *req)
{
    if (!ap_only(req) || !portal_host(req)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, NULL);
    }
    char body[512];
    if (!req->content_len || req->content_len >= sizeof(body)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, NULL);
    }
    size_t read = 0;
    while (read < req->content_len) {
        int n = httpd_req_recv(req, body + read, req->content_len - read);
        if (n <= 0) return ESP_FAIL;
        read += n;
    }
    body[read] = '\0';
    char token[33];
    if (!form_value(body, "key", token, sizeof(token)) || strcmp(token, secret)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, NULL);
    }
    portal_submission_t next = {.saved_index = -1};
    char saved[4];
    if (form_value(body, "saved", saved, sizeof(saved))) {
        if (strlen(saved) != 1 || saved[0] < '0' || (size_t)(saved[0] - '0') >= saved_count) {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, tr("请选择已保存的网络。"));
        }
        next.saved_index = saved[0] - '0';
    } else {
        char chosen[33];
        if (!form_value(body, "ssid", next.network.ssid, sizeof(next.network.ssid)) ||
            !form_value(body, "network", chosen, sizeof(chosen)) ||
            !form_value(body, "password", next.network.password, sizeof(next.network.password))) {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, tr("Wi-Fi 参数无效。"));
        }
        if (!next.network.ssid[0]) strcpy(next.network.ssid, chosen);
        if (!next.network.ssid[0] || (next.network.password[0] && strlen(next.network.password) < 8)) {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, tr("请检查网络名称和密码长度。"));
        }
    }
    xSemaphoreTake(state_lock, portMAX_DELAY);
    bool queued = !connecting && xQueueSend(submissions, &next, 0) == pdTRUE;
    if (queued) {
        connecting = true;
        strcpy(state, "正在连接新网络。");
    }
    xSemaphoreGive(state_lock);
    if (!queued) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, tr("正在连接中，请稍候。"));
    }
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", AP_URL);
    return httpd_resp_send(req, NULL, 0);
}

static void dns_task(void *arg)
{
    int fd = (intptr_t)arg;
    for (;;) {
        uint8_t packet[512];
        struct sockaddr_in peer;
        socklen_t peer_size = sizeof(peer);
        int n = recvfrom(fd, packet, sizeof(packet) - 16, 0, (struct sockaddr *)&peer, &peer_size);
        if (n < 0) break;
        if (n < 17 || (packet[2] & 0xf8) || packet[4] || packet[5] != 1) continue;
        size_t end = 12;
        while (end < (size_t)n && packet[end] && packet[end] <= 63) end += packet[end] + 1;
        if (end + 5 > (size_t)n || packet[end]) continue;
        bool answer = packet[end + 1] == 0 && packet[end + 2] == 1 &&
            packet[end + 3] == 0 && packet[end + 4] == 1;
        end += 5;
        packet[2] = 0x81; packet[3] = 0x80;
        packet[6] = 0; packet[7] = answer ? 1 : 0;
        memset(packet + 8, 0, 4);
        if (answer) {
            const uint8_t record[] = {0xc0,12, 0,1, 0,1, 0,0,0,0, 0,4, 192,168,4,1};
            memcpy(packet + end, record, sizeof(record));
            end += sizeof(record);
        }
        sendto(fd, packet, end, 0, (struct sockaddr *)&peer, peer_size);
    }
    vTaskDelete(NULL);
}

esp_err_t board_portal_start(const char *const *known_ssids, size_t count)
{
    if (count > BOARD_KNOWN_NETWORKS) return ESP_ERR_INVALID_ARG;
    saved_count = count;
    for (size_t i = 0; i < count; ++i) snprintf(saved_names[i], sizeof(saved_names[i]), "%s", known_ssids[i]);
    if (!submissions) submissions = xQueueCreate(1, sizeof(portal_submission_t));
    if (!state_lock) state_lock = xSemaphoreCreateMutex();
    if (!submissions || !state_lock) return ESP_ERR_NO_MEM;
    xQueueReset(submissions);
    snprintf(secret, sizeof(secret), "%08lx%08lx%08lx%08lx", (unsigned long)esp_random(),
        (unsigned long)esp_random(), (unsigned long)esp_random(), (unsigned long)esp_random());
    board_portal_state("选择网络，或手填手机热点。", false);
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.stack_size = 6144;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) return err;
    const httpd_uri_t post = {.uri = "/connect", .method = HTTP_POST, .handler = submit};
    const httpd_uri_t get = {.uri = "/*", .method = HTTP_GET, .handler = page};
    if (httpd_register_uri_handler(server, &post) != ESP_OK ||
        httpd_register_uri_handler(server, &get) != ESP_OK) {
        board_portal_stop();
        return ESP_FAIL;
    }
    dns_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = inet_addr(AP_ADDRESS)};
    if (dns_fd < 0 || bind(dns_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        xTaskCreate(dns_task, "mageai-dns", 3072, (void *)(intptr_t)dns_fd, 3, NULL) != pdPASS) {
        if (dns_fd >= 0) close(dns_fd);
        dns_fd = -1;
        // The numeric address remains usable when the OS does not open the captive page.
    }
    return ESP_OK;
}

void board_portal_stop(void)
{
    if (dns_fd >= 0) {
        shutdown(dns_fd, SHUT_RDWR);
        close(dns_fd);
        dns_fd = -1;
    }
    if (server) {
        httpd_stop(server);
        server = NULL;
    }
}

bool board_portal_take(portal_submission_t *submission)
{
    return submissions && xQueueReceive(submissions, submission, 0) == pdTRUE;
}
