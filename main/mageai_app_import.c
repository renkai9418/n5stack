#include "mageai_app_import.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "es3c40p.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"

#define APP_IMPORT_PORT 8080
#define APP_IMPORT_ROUTE "/import"
#define SESSION_MARKER "__MAGEAI_IMPORT_SESSION__"
#define APP_PACKAGE_BYTES 6000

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

static const char *string_field(const cJSON *app, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(app, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

bool board_app_package_valid(const cJSON *app)
{
    const char *slug = string_field(app, "slug");
    const char *title = string_field(app, "title");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    if (!cJSON_IsObject(app) || !slug[0] || strlen(slug) > 32 || !title[0] || strlen(title) > 72 ||
        !cJSON_IsNumber(version) || version->valueint < 1) return false;
    const char *kind = string_field(app, "kind");
    if (!strcmp(kind, "page")) {
        const char *content = string_field(app, "content");
        return content[0] && strlen(content) <= 1200;
    }
    if (!strcmp(kind, "tile-stack")) return true;
    if (!strcmp(kind, "merge-2048")) return !strcmp(slug, "mageai-2048");
#if CONFIG_MAGEAI_ES3C40P
    if (!strcmp(kind, "sd-text")) return !strcmp(slug, "mageai-sd-text");
    if (!strcmp(kind, "sd-images")) return !strcmp(slug, "mageai-sd-images");
#endif
    if (!strcmp(kind, "reader")) {
        const cJSON *pages = cJSON_GetObjectItemCaseSensitive(app, "pages");
        const int count = cJSON_GetArraySize(pages);
        if (!cJSON_IsArray(pages) || count < 2 || count > 8) return false;
        const cJSON *page;
        cJSON_ArrayForEach(page, pages) {
            if (!cJSON_IsString(page) || !page->valuestring[0] || strlen(page->valuestring) > 360) return false;
        }
        return true;
    }
    const cJSON *seconds = cJSON_GetObjectItemCaseSensitive(app, "seconds");
    return !strcmp(kind, "timer") && cJSON_IsNumber(seconds) && seconds->valueint >= 5 && seconds->valueint <= 7200;
}

static bool package_depth_valid(const char *body, size_t size)
{
    // Bound recursion before cJSON parses an untrusted package on the device stack.
    int depth = 0;
    bool quoted = false;
    for (size_t i = 0; i < size; ++i) {
        const char ch = body[i];
        if (ch == '"') quoted = !quoted;
        else if (quoted && ch == '\\') ++i;
        else if (!quoted && (ch == '{' || ch == '[') && ++depth > 8) return false;
        else if (!quoted && (ch == '}' || ch == ']') && --depth < 0) return false;
    }
    return depth == 0 && !quoted;
}

static bool import_manifest_valid(const cJSON *app)
{
    if (!board_app_package_valid(app) || strlen(string_field(app, "description")) > 360) return false;
    const char *slug = string_field(app, "slug");
    if (slug[0] < 'a' || slug[0] > 'z' || !slug[1]) return false;
    for (const char *p = slug + 1; *p; ++p) {
        if ((*p < 'a' || *p > 'z') && (*p < '0' || *p > '9') && *p != '-') return false;
    }
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(app, "version");
    return version->valueint <= 1000000 && version->valuedouble == version->valueint;
}

typedef enum { IMPORT_INVALID, IMPORT_BUSY, IMPORT_PENDING } import_result_t;

static import_result_t offer_package(unsigned session, char *body, size_t size)
{
    if (memchr(body, '\0', size) || !package_depth_valid(body, size)) return IMPORT_INVALID;
    body[size] = '\0';
    cJSON *app = cJSON_ParseWithLengthOpts(body, size + 1, NULL, true);
    const bool valid = import_manifest_valid(app);
    if (valid && board_screen_app_import_preview(session, app)) return IMPORT_PENDING;
    cJSON_Delete(app);
    return valid ? IMPORT_BUSY : IMPORT_INVALID;
}

static bool allowed(httpd_req_t *req)
{
    char request_host[sizeof(host)];
    return board_screen_app_import_session() == active_session && !strcmp(req->uri, APP_IMPORT_ROUTE) &&
        httpd_req_get_hdr_value_str(req, "Host", request_host, sizeof(request_host)) == ESP_OK &&
        !strcmp(request_host, host);
}

static esp_err_t page(httpd_req_t *req)
{
    if (!allowed(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    const char *marker = strstr(import_page, SESSION_MARKER);
    if (!marker) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    const size_t prefix = marker - import_page;
    const char *suffix = marker + sizeof(SESSION_MARKER) - 1;
    const size_t token_length = strlen(token);
    const size_t length = prefix + token_length + strlen(suffix);
    char *html = malloc(length);
    if (!html) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    memcpy(html, import_page, prefix);
    memcpy(html + prefix, token, token_length);
    memcpy(html + prefix + token_length, suffix, length - prefix - token_length);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Content-Security-Policy", "default-src 'none'; connect-src 'self'; "
        "script-src 'unsafe-inline'; style-src 'unsafe-inline'; frame-ancestors 'none'");
    esp_err_t err = httpd_resp_send(req, html, length);
    free(html);
    return err;
}

static esp_err_t upload(httpd_req_t *req)
{
    if (!allowed(req)) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, NULL);
    char submitted_token[sizeof(token)];
    if (httpd_req_get_hdr_value_str(req, "X-MageAI-Import", submitted_token, sizeof(submitted_token)) != ESP_OK ||
        strcmp(submitted_token, token)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, NULL);
    char type[sizeof("application/json")];
    if (!req->content_len || httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "application/json")) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, NULL);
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
    const bool complete = read == req->content_len;
    const import_result_t result = complete ? offer_package(active_session, body, read) : IMPORT_INVALID;
    free(body);
    if (!complete) return ESP_FAIL;
    if (result == IMPORT_INVALID) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, NULL);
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

static esp_err_t open_client(httpd_handle_t handle, int socket)
{
    (void)handle;
    const int nodelay = 1;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return ESP_OK;
}

void board_app_import_poll(void)
{
    const unsigned requested = board_screen_app_import_session();
    if (requested == active_session) return;
    if (server) {
        httpd_stop(server);
        server = NULL;
    }
    clear_usb();
    active_session = requested;
    if (!requested) return;

    char address[16];
    if (!board_wifi_setup_active() && board_wifi_ip(address, sizeof(address))) {
        snprintf(host, sizeof(host), "%s:%u", address, APP_IMPORT_PORT);
        snprintf(token, sizeof(token), "%08x", requested);
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = APP_IMPORT_PORT;
        config.ctrl_port += 1;
        config.stack_size = 6144;
        config.recv_wait_timeout = 1;
        config.max_open_sockets = 3;
        config.lru_purge_enable = true;
        config.open_fn = open_client;
        const httpd_uri_t get = {.uri = APP_IMPORT_ROUTE, .method = HTTP_GET, .handler = page};
        const httpd_uri_t post = {.uri = APP_IMPORT_ROUTE, .method = HTTP_POST, .handler = upload};
        if (httpd_start(&server, &config) == ESP_OK &&
            httpd_register_uri_handler(server, &get) == ESP_OK &&
            httpd_register_uri_handler(server, &post) == ESP_OK) {
            char url[APP_IMPORT_URL_BYTES];
            snprintf(url, sizeof(url), "http://%s%s", host, APP_IMPORT_ROUTE);
            board_screen_app_import_link(requested, url);
            return;
        }
        if (server) {
            httpd_stop(server);
            server = NULL;
        }
    }
    board_screen_app_import_link(requested, NULL);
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
    const import_result_t result = offer_package(session, usb.body, usb.used);
    clear_usb();
    return result == IMPORT_PENDING ? "app-import-pending" :
        result == IMPORT_INVALID ? "app-import-invalid" : "app-import-busy";
}
