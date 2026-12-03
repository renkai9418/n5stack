#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SD_MEDIA_ROOT "/sdcard"
#define SD_NOTES_ROOT SD_MEDIA_ROOT "/MageAI-Notes"
#define SD_MEDIA_PATH 768
#define SD_MEDIA_NAME 256
#define SD_MEDIA_ENTRIES 10

typedef enum { SD_LIST_TEXT, SD_LIST_IMAGES, SD_READ_TEXT, SD_READ_IMAGE,
    SD_SAVE_NOTE, SD_LIST_NOTES, SD_READ_NOTE, SD_DELETE_NOTE } sd_media_op_t;
typedef enum { SD_OK, SD_NO_CARD, SD_IO, SD_FORMAT, SD_TOO_LARGE, SD_NO_MEMORY } sd_media_status_t;

typedef struct {
    uint32_t ticket;
    sd_media_op_t op;
    char path[SD_MEDIA_PATH];
    uint32_t page;
    uint16_t width, height;
    char *note; // A successful request takes ownership of the text.
} sd_media_request_t;

typedef struct {
    char name[SD_MEDIA_NAME];
    bool directory;
} sd_media_entry_t;

typedef struct {
    uint32_t ticket;
    sd_media_op_t op;
    sd_media_status_t status;
    bool more;
    union {
        struct { unsigned count; sd_media_entry_t items[SD_MEDIA_ENTRIES]; } list;
        char text[8192];
        struct {
            uint16_t *pixels;
            uint16_t width, height, stride;
        } image;
    } data;
} sd_media_result_t;

bool sd_media_request(const sd_media_request_t *request);
sd_media_result_t *sd_media_take(void);
void sd_media_free(sd_media_result_t *result);

// File operations are also usable with ordinary files in host verification.
void sd_media_read(const sd_media_request_t *request, sd_media_result_t *result);
