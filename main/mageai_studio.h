#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include "es3c40p_voice.h"

typedef enum { STUDIO_VOICE, STUDIO_NOTE, STUDIO_CATALOG, STUDIO_APP, STUDIO_CLOCK, STUDIO_WARM } studio_job_kind_t;

typedef struct {
    studio_job_kind_t kind;
    cJSON *data;
    char slug[33];
    char error[48];
    int64_t queue_us;
    int64_t connected_us;
    int64_t upload_end_us;
    int64_t received_us;
    unsigned frames;
    unsigned attempts;
    unsigned note_job, read_id;
    unsigned samples, encoded_samples;
    int http_status;
} studio_result_t;

esp_err_t board_studio_init(void);
esp_err_t board_studio_configure(const cJSON *frame);
bool board_studio_voice_configured(void);
bool board_studio_transcribe(board_voice_stream_t *stream, bool standalone);
bool board_studio_transcribe_note(board_voice_stream_t *stream, unsigned job_id);
void board_studio_warm_voice(void);
bool board_studio_catalog(unsigned before, unsigned read_id);
bool board_studio_app(const char *slug, unsigned read_id);
bool board_studio_clock(void);
bool board_studio_take_result(studio_result_t *result);
