#pragma once

typedef enum { BOARD_UI_EN, BOARD_UI_ZH, BOARD_UI_JA } board_ui_language_t;

board_ui_language_t board_ui_language(void);
void board_ui_set_language(board_ui_language_t selected);
const char *tr(const char *text);
