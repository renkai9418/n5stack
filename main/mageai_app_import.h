#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

#define APP_IMPORT_URL_BYTES 48
#define APP_PACKAGE_BYTES 6000

// body has room for one trailing NUL. On success the caller owns *out.
cJSON *board_app_json_parse(char *body, size_t size, bool stored_list);
const char *board_app_package_parse(char *body, size_t size, cJSON **out);
bool board_app_package_valid(const cJSON *app);
void board_app_import_poll(void);
const char *board_app_import_serial(const char *line);
