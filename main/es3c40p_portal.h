#pragma once
#include <stdbool.h>
#include <stddef.h>

#define BOARD_KNOWN_NETWORKS 3
#include "esp_err.h"

typedef struct {
    char ssid[33];
    char password[64];
} portal_network_t;

typedef struct {
    portal_network_t network;
    int saved_index;
} portal_submission_t;

esp_err_t board_portal_start(const char *const *known_ssids, size_t count);
void board_portal_stop(void);
bool board_portal_take(portal_submission_t *submission);
void board_portal_state(const char *message, bool busy);
