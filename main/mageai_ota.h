#pragma once

#include <stdbool.h>

typedef enum {
    OTA_IDLE, OTA_CHECKING, OTA_CURRENT, OTA_AVAILABLE, OTA_DOWNLOADING, OTA_ERROR, OTA_REBOOTING,
} mageai_ota_state_t;

typedef struct {
    mageai_ota_state_t state;
    char version[32];
    unsigned percent;
    unsigned revision;
    int error;
} mageai_ota_status_t;

bool mageai_ota_request(bool install);
void mageai_ota_process(void);
mageai_ota_status_t mageai_ota_status(void);
void mageai_ota_validate_boot(bool healthy);
void board_screen_ota_changed(void);
