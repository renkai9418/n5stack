#pragma once

#include "es3c40p_wifi.h"

void board_relay_load(void);
void board_clock_start(void);
bool board_relay_configured(void);
const char *board_relay_voice_token(void);
bool board_relay_connected(void);
esp_err_t board_relay_store(const cJSON *profile);
esp_err_t board_relay_clear(void);
void board_relay_disconnect(void);
cJSON *board_relay_call(const char *path, const void *body, size_t size, const char *content_type,
    bool mutation, wifi_result_t *result, board_voice_stream_t *stream);
