// Drive the import server lifecycle with a fake clock, Wi-Fi address and HTTP listener.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "mageai_app_import.h"
#include "import_html.h"
#include "import_gzip.h"
#include <zlib.h>
#define esp_rom_crc32_le crc32

typedef void *httpd_handle_t;
typedef struct { int server_port, ctrl_port, stack_size, recv_wait_timeout, max_open_sockets, lru_purge_enable, open_fn; } httpd_config_t;
typedef int esp_err_t;
typedef struct {
    const char *uri, *host, *token, *body, *encoding;
    size_t content_len, offset;
    int response;
} httpd_req_t;
typedef struct { const char *uri; int method; int (*handler)(httpd_req_t *); } httpd_uri_t;
enum { ESP_OK, ESP_FAIL, HTTP_GET, HTTP_POST, open_client, HTTPD_400_BAD_REQUEST = 400,
       HTTPD_403_FORBIDDEN = 403, HTTPD_404_NOT_FOUND = 404, HTTPD_500_INTERNAL_SERVER_ERROR = 500 };
#define page NULL
#define httpd_resp_send_err(r,code,msg) (code)
#define httpd_resp_set_status(r,code) ((r)->response = atoi(code))
#define httpd_resp_sendstr(r,msg) ((r)->response)
#define HTTPD_DEFAULT_CONFIG() (httpd_config_t){0}
#define esp_timer_get_time() clock_us

#define board_wifi_setup_active() setup
#define board_wifi_ip(p,n) (wifi_ip && snprintf(p,n,"%s",wifi_ip) > 0)
static int64_t clock_us;
static unsigned session;
static unsigned board_screen_app_import_session(void) { return session; }
static cJSON *preview;
static bool board_screen_app_import_preview(unsigned id, cJSON *app)
{
    if (!id || id != session || preview) return false;
    preview = app;
    return true;
}
static int httpd_req_get_hdr_value_str(httpd_req_t *req, const char *key, char *dest, size_t len)
{
    if (!strcmp(key, "Accept-Encoding") && !req->encoding) return ESP_FAIL;
    const char *value = !strcmp(key, "Accept-Encoding") ? req->encoding :
                        !strcmp(key, "Host") ? req->host :
                        !strcmp(key, "X-MageAI-Import") ? req->token : "application/json";
    return snprintf(dest, len, "%s", value) < (int)len ? ESP_OK : ESP_FAIL;
}
static int httpd_req_recv(httpd_req_t *req, char *buf, size_t len)
{
    size_t left = strlen(req->body) - req->offset;
    if (len > left) len = left;
    if (len > 9) len = 9;
    memcpy(buf, req->body + req->offset, len);
    req->offset += len;
    return len;
}
#define PART1 "{\"slug\":\"qa\""
#define PART2 ",\"title\":\"QA\",\"kind\":\"tile-stack\",\"version\":1}"
#define B64_1 "eyJzbHVnIjoicWEi"
#define B64_2 "LCJ0aXRsZSI6IlFBIiwia2luZCI6InRpbGUtc3RhY2siLCJ2ZXJzaW9uIjoxfQ=="
// Only these two fixture chunks are decoded. The device's mbedTLS library is not linked here.
static int mbedtls_base64_decode(unsigned char *dest, size_t capacity, size_t *size,
                                 const unsigned char *src, size_t n)
{
    const char *chunk = !strcmp((const char *)src, B64_1) ? PART1 :
                        !strcmp((const char *)src, B64_2) ? PART2 : NULL;
    if (!chunk || strlen(chunk) > capacity) return -1;
    *size = strlen(chunk);
    memcpy(dest, chunk, *size);
    return 0;
}
static const char *wifi_ip;
static char import_link[APP_IMPORT_URL_BYTES];
static bool setup, fail, stop_failed;
static int starts, stops, renders;
static void board_screen_app_import_link(unsigned id, const char *url)
{
    assert(id && id == session);
    snprintf(import_link, sizeof(import_link), "%s", url ? url : "");
    ++renders;
}
static int httpd_start(httpd_handle_t *server, const httpd_config_t *config)
{
    assert(!*server && config->server_port == 8080);
    ++starts;
    *server = &starts;
    return ESP_OK;
}
static int httpd_register_uri_handler(httpd_handle_t server, const httpd_uri_t *uri)
{
    return fail && uri->method == HTTP_POST ? ESP_FAIL : ESP_OK;
}
static int httpd_stop(httpd_handle_t server)
{
    assert(server);
    if (stop_failed) return ESP_FAIL;
    ++stops;
    return ESP_OK;
}
#include "import_network.inc"

static void check_page(httpd_req_t *req)
{
    assert(!accepts_gzip(req));
    req->encoding = "br, gzip;q=0, xgzip";
    assert(!accepts_gzip(req));
    req->encoding = "deflate, GZip , br";
    assert(accepts_gzip(req));
    req->encoding = NULL;
    size_t size, plain_size;
    char *page_bytes = render_page(true, &size);
    char *plain = render_page(false, &plain_size);
    assert(page_bytes && plain && size + 512 < 5760);
    char decoded[sizeof(import_page)] = {0};
    z_stream stream = {.next_in = (Bytef *)page_bytes, .avail_in = size,
                       .next_out = (Bytef *)decoded, .avail_out = sizeof(decoded) - 1};
    assert(inflateInit2(&stream, 31) == Z_OK);
    assert(inflate(&stream, Z_FINISH) == Z_STREAM_END);
    assert(stream.total_out == plain_size && !memcmp(decoded, plain, plain_size));
    assert(strstr(decoded, token) && !strstr(decoded, SESSION_MARKER));
    assert(inflateEnd(&stream) == Z_OK);
    printf("PASS import page gzip=%zu identity=%zu\n", size, plain_size);
    free(page_bytes);
    free(plain);
}

static void tick(void)
{
    clock_us += 2000000;
    board_app_import_poll();
}
int main(void)
{
    session = 1;
    tick();
    assert(!server && !import_link[0] && renders == 1);
    // Simulate an in-progress USB transfer during a Wi-Fi recovery.
    assert(!strcmp(board_app_import_serial("app-import-begin 6001"), "app-import-invalid"));
    assert(!strcmp(board_app_import_serial("app-import-begin 58"), "app-import-ready"));
    assert(!strcmp(board_app_import_serial("app-import-data " B64_1), "app-import-more"));
    wifi_ip = "192.0.2.10";
    tick();
    assert(server && !strcmp(import_link,"http://192.0.2.10:8080/import"));
    for (int i = 0; i < 6; i++) tick();
    assert(starts == 1 && renders == 2 && !stops);
    wifi_ip = "192.0.2.11";
    tick();
    assert(starts == 2 && stops == 1 && !strcmp(host, "192.0.2.11:8080"));
    assert(!strcmp(import_link,"http://192.0.2.11:8080/import"));
    httpd_req_t req = {.uri = "/import", .host = "192.0.2.10:8080", .token = "00000001",
                       .body = PART1 PART2, .content_len = 58};
    assert(upload(&req) == 404 && !preview);
    req.host = "192.0.2.11:8080";
    check_page(&req);
    req.uri = "/import?";
    assert(allowed(&req, true) && upload(&req) == 404 && !preview);
    req.uri = "/";
    assert(allowed(&req, true) && upload(&req) == 404 && !preview);
    req.uri = "/import?other";
    assert(!allowed(&req, true));
    req.uri = "/import";
    req.content_len = 59;
    assert(upload(&req) == ESP_FAIL && !preview);
    req.content_len = 6001;
    assert(upload(&req) == 413 && !preview);
    setup = true;
    tick();
    tick();
    assert(!server && !import_link[0] && renders == 4);
    setup = false;
    fail = stop_failed = true;
    tick();
    for (int i = 0; i < 100; i++) board_app_import_poll();
    assert(server && !import_link[0] && starts == 3 && stops == 2);
    stop_failed = false;
    tick();
    assert(!server && !import_link[0] && starts == 4 && stops == 4);
    fail = false;
    tick();
    assert(server && !strcmp(token, "00000001") && usb.used == 12 && !memcmp(usb.body, PART1, 12));
    wifi_ip = NULL;
    tick();
    assert(!server && !import_link[0] && usb.used == 12);
    assert(!strcmp(board_app_import_serial("app-import-data " B64_2), "app-import-pending"));
    assert(preview && !usb.body);
    cJSON_Delete(preview);
    preview = NULL;
    assert(!strcmp(board_app_import_serial("app-import-begin 58"), "app-import-ready"));
    wifi_ip = "192.0.2.12";
    ++session;
    board_app_import_poll();
    assert(server && !strcmp(token, "00000002") && !usb.body && !usb.used);
    assert(!strcmp(board_app_import_serial("app-import-data " B64_2), "app-import-closed"));
    req.host = "192.0.2.12:8080";
    req.content_len = 58;
    req.offset = 0;
    assert(upload(&req) == 403 && !preview);
    check_page(&req);
    req.token = "00000002";
    assert(upload(&req) == 202 && preview);
    cJSON *first = preview;
    req.offset = 0;
    assert(upload(&req) == 409 && preview == first);
    cJSON_Delete(preview);
    preview = NULL;
    session = 0;
    assert(upload(&req) == 404 && !preview);
    board_app_import_poll();
    assert(!server && !active_session && stops == starts);
    puts("PASS HTTP 403/404/413/202/409, DHCP, partial read, bind retry, USB chunks and session close");
}
