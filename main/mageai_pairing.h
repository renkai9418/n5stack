#pragma once

#include <stdbool.h>
#include "cJSON.h"

typedef enum {
    MAGEAI_PAIRING_CODE,
    MAGEAI_PAIRING_PROFILE,
    MAGEAI_PAIRING_EXPIRED,
    MAGEAI_PAIRING_UNAVAILABLE
} mageai_pairing_event_t;

typedef struct {
    mageai_pairing_event_t event;
    char code[9];
    cJSON *profile;
} mageai_pairing_result_t;

bool mageai_pairing_start(void);
void mageai_pairing_cancel(void);
bool mageai_pairing_take(mageai_pairing_result_t *result);
