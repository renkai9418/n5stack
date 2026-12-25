#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "es3c40p_voice.h"
#include "workstation_send.h"

#define BOARD_ANSWER_MAX_BYTES 768
#define BOARD_WIFI_SCAN_MAX 12
#define WIFI_WORKSTATION_UNPAIRED "workstation-unpaired"

typedef struct {
    char ssid[33];
    bool secured;
} board_wifi_network_t;

typedef struct {
    uint32_t seq;
    char action[16];
    char session[33];
    char request_id[REQUEST_ID_CAPACITY];
    cJSON *data;
    char error[96];
    bool delivery_unknown;
} wifi_result_t;

esp_err_t board_wifi_init(void);
bool board_wifi_configured(void);
bool board_wifi_full_history_available(void);
bool board_wifi_history_browse_available(void);
bool board_wifi_unpaired(void);
bool board_wifi_online(void);
void board_wifi_set_low_power(bool low_power);
bool board_wifi_pause_relay_for_voice(void);
bool board_wifi_voice_pause_requested(void);
void board_wifi_resume_relay_after_voice(void);
bool board_wifi_ip(char *address, size_t capacity);
bool board_wifi_ssid(char *ssid, size_t capacity);
esp_err_t board_wifi_store(const cJSON *frame);
esp_err_t board_wifi_bind(const cJSON *frame);
esp_err_t board_wifi_clear(void);
bool board_wifi_has_network(void);
void board_wifi_remember_connected(void);
size_t board_wifi_known_count(void);
size_t board_wifi_saved_networks(board_wifi_network_t *networks, size_t capacity);
bool board_wifi_setup_active(void);
typedef struct {
    char ssid[24];
    char password[13];
} wifi_setup_info_t;
esp_err_t board_wifi_setup_start(wifi_setup_info_t *info);
esp_err_t board_wifi_setup_stop(void);
const char *board_wifi_setup_poll(char *message, size_t capacity);
esp_err_t board_wifi_device_scan(void);
bool board_wifi_device_scan_result(board_wifi_network_t *networks, size_t *count);
// NULL requests the saved password for a previously secured network.
esp_err_t board_wifi_device_connect(const char *ssid, const char *password);

// On success the worker owns pcm and retains stream. The caller owns returned data.
bool board_wifi_submit(uint32_t seq, const char *action, const char *session,
    const char *text, uint8_t *pcm, size_t bytes, board_voice_stream_t *stream);
bool board_wifi_take_result(wifi_result_t *result);
bool board_wifi_cancel_choice(unsigned seq);
bool board_wifi_close_send(uint32_t seq, char request_id[REQUEST_ID_CAPACITY]);
esp_err_t board_http_read_response(esp_http_client_handle_t client, char *response, size_t capacity,
    size_t *response_length, int *status_code);
esp_err_t board_http_exchange(esp_http_client_handle_t client, const void *body, size_t body_size,
    char *response, size_t capacity, size_t *response_length, int *status_code);
