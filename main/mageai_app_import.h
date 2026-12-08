#pragma once

#include <stdbool.h>

#include "cJSON.h"

#define APP_IMPORT_URL_BYTES 48

bool board_app_package_valid(const cJSON *app);
void board_app_import_poll(void);
const char *board_app_import_serial(const char *line);
