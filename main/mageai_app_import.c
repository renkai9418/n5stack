#include "mageai_app_import.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "es3c40p.h"
#include "esp_http_server.h"
#include "esp_rom_crc.h"
#include "import_gzip.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mbedtls/base64.h"

#define APP_IMPORT_PORT 8080
#define APP_IMPORT_ROUTE "/import"
#define SESSION_MARKER "__MAGEAI_IMPORT_SESSION__"

extern const char import_page[] asm("_binary_app_import_html_start");

static httpd_handle_t server;
static unsigned active_session;
static char host[24];
static char token[9];

static struct {
    char *body;
    size_t size;
    size_t used;
} usb;

typedef enum { IMPORT_PENDING, IMPORT_BUSY, IMPORT_INVALID } import_result_t;

static import_result_t offer_package(unsigned session, char *body, size_t size, const char **reason)
{
    cJSON *app;
    *reason = board_app_package_parse(body, size, &app);
    if (*reason) return IMPORT_INVALID;
    if (board_screen_app_import_preview(session, app)) return IMPORT_PENDING;
    cJSON_Delete(app);
    return IMPORT_BUSY;
}

static bool allowed(httpd_req_t *req, bool read_only)
{
    char request_host[sizeof(host)];
    const bool route = !strcmp(req->uri, APP_IMPORT_ROUTE) ||
        (read_only && (!strcmp(req->uri, APP_IMPORT_ROUTE "?") || !strcmp(req->uri, "/")));
    return active_session && board_screen_app_import_session() == active_session && route &&
        httpd_req_get_hdr_value_str(req, "Host", request_host, sizeof(request_host)) == ESP_OK &&
        !strcmp(request_host, host);
}

static bool accepts_gzip(httpd_req_t *req)
{
    char value[128];
    if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", value, sizeof(value)) != ESP_OK) return false;
    char *next;
    for (char *part = strtok_r(value, ",", &next); part; part = strtok_r(NULL, ",", &next)) {
        part += strspn(part, " \t");
        // Use identity for weighted preferences, including gzip;q=0.
        if (!strncasecmp(part, "gzip", 4) && !part[4 + strspn(part + 4, " \t")]) return true;
    }
    return false;
}

static char *render_page(bool gzip, size_t *length)
{
    const char *marker = strstr(import_page, SESSION_MARKER);
    if (!marker || strlen(token) != 8) return NULL;
    const size_t prefix = marker - import_page;
    const char *suffix = marker + sizeof(SESSION_MARKER) - 1;
    const size_t rest = strlen(suffix);
    *length = gzip ? sizeof(import_gzip) : prefix + 8 + rest;
    char *html = malloc(*length);
    if (!html) return NULL;
    if (gzip) {
        memcpy(html, import_gzip, *length);
        memcpy(html + IMPORT_TOKEN_OFFSET, token, 8);
        uint32_t crc = esp_rom_crc32_le(0, (const uint8_t *)html + IMPORT_TOKEN_OFFSET - prefix, prefix + 8);
        crc = esp_rom_crc32_le(crc, (const uint8_t *)suffix, rest);
        memcpy(html + *length - 8, &crc, sizeof(crc));
    } else {
        memcpy(html, import_page, prefix);
        memcpy(html + prefix, token, 8);
        memcpy(html + prefix + 8, suffix, rest);
    }
    return html;
}

static esp_err_t page(httpd_req_t *req)
{
    if (!allowed(req, true)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    const bool gzip = accepts_gzip(req);
    size_t length;
    char *html = render_page(gzip, &length);
    if (!html) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    if (gzip) httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Vary", "Accept-Encoding");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-MageAI-Import", token);
    httpd_resp_set_hdr(req, "Content-Security-Policy", "default-src 'none'; connect-src 'self'; "
        "script-src 'unsafe-inline'; style-src 'unsafe-inline'; frame-ancestors 'none'");
    // Avoid missing ACKs during the page transfer, without keeping the radio
    // awake for the entire three-minute import window.
    wifi_ps_type_t previous;
    const bool restore = esp_wifi_get_ps(&previous) == ESP_OK && previous != WIFI_PS_NONE &&
        esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;
    esp_err_t err = httpd_resp_send(req, html, length);
    if (restore) esp_wifi_set_ps(previous);
    free(html);
    return err;
}

static esp_err_t upload(httpd_req_t *req)
{
    if (!allowed(req, false)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    char submitted_token[sizeof(token)];
    if (httpd_req_get_hdr_value_str(req, "X-MageAI-Import", submitted_token, sizeof(submitted_token)) != ESP_OK ||
        strcmp(submitted_token, token)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, NULL);
    char type[80];
    if (!req->content_len || httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strncasecmp(type, "application/json", 16) || (type[16] && type[16] != ';')) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "type");
    }
    if (req->content_len > APP_PACKAGE_BYTES) {
        httpd_resp_set_status(req, "413 Content Too Large");
        return httpd_resp_sendstr(req, "Package too large");
    }
    char *body = malloc(req->content_len + 1);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    size_t read = 0;
    while (read < req->content_len && board_screen_app_import_session() == active_session) {
        const int n = httpd_req_recv(req, body + read, req->content_len - read);
        if (n <= 0) break;
        read += n;
    }
    if (read != req->content_len) {
        free(body);
        return ESP_FAIL;
    }
    const char *reason;
    const import_result_t result = offer_package(active_session, body, read, &reason);
    free(body);
    if (result == IMPORT_INVALID) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, reason);
    }
    if (result == IMPORT_BUSY) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "Check the device");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "Confirm on the device");
}

static void clear_usb(void)
{
    free(usb.body);
    usb.body = NULL;
    usb.size = usb.used = 0;
}

void board_app_import_poll(void)
{
    static int64_t next_check;
    static bool listening;
    const unsigned requested = board_screen_app_import_session();
    const bool changed = requested != active_session;
    if (!requested && !changed) return;
    const int64_t now = esp_timer_get_time();
    if (!changed && now < next_check) return;
    next_check = now + 1000000;

    char address[16], endpoint[sizeof(host)] = "";
    if (requested && !board_wifi_setup_active() && board_wifi_ip(address, sizeof(address))) {
        snprintf(endpoint, sizeof(endpoint), "%s:%u", address, APP_IMPORT_PORT);
    }
    if (!changed && listening && !strcmp(host, endpoint)) return;
    // Wait for handlers to exit before changing their session, token or Host check.
    const bool was_online = listening;
    if (server) {
        if (httpd_stop(server) != ESP_OK) return;
        server = NULL;
        listening = false;
    }
    if (changed) {
        clear_usb();
        active_session = requested;
    }
    if (!requested) return;
    if (endpoint[0]) {
        strlcpy(host, endpoint, sizeof(host));
        snprintf(token, sizeof(token), "%08x", requested);
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = APP_IMPORT_PORT;
        config.ctrl_port += 1;
        config.stack_size = 6144;
        config.recv_wait_timeout = 3;
        config.max_open_sockets = 3;
        config.lru_purge_enable = true;
        // Keep Nagle enabled. HTTPD writes each header in several tiny sends.
        const httpd_uri_t get = {.uri = APP_IMPORT_ROUTE, .method = HTTP_GET, .handler = page};
        const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = page};
        const httpd_uri_t post = {.uri = APP_IMPORT_ROUTE, .method = HTTP_POST, .handler = upload};
        if (httpd_start(&server, &config) == ESP_OK &&
            httpd_register_uri_handler(server, &get) == ESP_OK &&
            httpd_register_uri_handler(server, &root) == ESP_OK &&
            httpd_register_uri_handler(server, &post) == ESP_OK) {
            listening = true;
            char url[APP_IMPORT_URL_BYTES];
            snprintf(url, sizeof(url), "http://%s%s", host, APP_IMPORT_ROUTE);
            board_screen_app_import_link(requested, url);
            return;
        }
        // Keep a partially registered listener until it can be stopped safely.
        if (server && httpd_stop(server) == ESP_OK) server = NULL;
    }
    if (changed || was_online) board_screen_app_import_link(requested, NULL);
}

const char *board_app_import_serial(const char *line)
{
    const char begin[] = "app-import-begin ";
    const char data[] = "app-import-data ";
    const bool starting = !strncmp(line, begin, sizeof(begin) - 1);
    if (!starting && strncmp(line, data, sizeof(data) - 1)) return NULL;
    const unsigned session = board_screen_app_import_session();
    if (!session || session != active_session) return "app-import-closed";
    if (starting) {
        clear_usb();
        const char *length = line + sizeof(begin) - 1;
        char *end;
        const unsigned long size = strtoul(length, &end, 10);
        if (*length < '1' || *length > '9' || *end || size > APP_PACKAGE_BYTES) return "app-import-invalid";
        usb.body = malloc(size + 1);
        if (!usb.body) return "app-import-busy";
        usb.size = size;
        return "app-import-ready";
    }
    if (!usb.body) return "app-import-closed";
    const char *encoded = line + sizeof(data) - 1;
    size_t decoded;
    if (mbedtls_base64_decode((unsigned char *)usb.body + usb.used, usb.size - usb.used, &decoded,
            (const unsigned char *)encoded, strlen(encoded)) != 0 || !decoded) {
        clear_usb();
        return "app-import-invalid";
    }
    usb.used += decoded;
    if (usb.used < usb.size) return "app-import-more";
    const char *reason;
    const import_result_t result = offer_package(session, usb.body, usb.used, &reason);
    clear_usb();
    return result == IMPORT_PENDING ? "app-import-pending" :
        result == IMPORT_BUSY ? "app-import-busy" : "app-import-invalid";
}
