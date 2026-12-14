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
static inline bool mageai_ota_installing(void)
{
    const mageai_ota_state_t state = mageai_ota_status().state;
    return state == OTA_DOWNLOADING || state == OTA_REBOOTING;
}
void mageai_ota_validate_boot(bool healthy);
bool board_screen_has_unsaved_text(void);
void board_screen_ota_changed(void);
