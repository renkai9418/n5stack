#pragma once

#include <stdbool.h>
#include <string.h>

// Only retry the transcription request. A transcript is a draft, never a send.
static inline const char *voice_response_error(int status, const char *error, bool interrupted)
{
    if (status == 401 || status == 403 || (error && !strcmp(error, "device-unauthorized"))) {
        return "device-unauthorized";
    }
    if (status == 429) return "voice-busy";
    if (status == 408 || status == 502 || status == 503 || status == 504) return "voice-service-unavailable";
    if (interrupted && (!status || status == 200)) return "voice-response-interrupted";
    if (status >= 400 && status < 500 && status != 409 && error &&
        (!strcmp(error, "voice-busy") || !strcmp(error, "transcription-unavailable"))) return "studio-unavailable";
    return error && error[0] ? error : "studio-unavailable";
}

typedef struct {
    unsigned retries;
    bool reconnected;
} voice_retry_t;

static inline unsigned voice_retry_ms(voice_retry_t *retry, const char *error)
{
    if (retry->retries >= 2) return 0;
    if (!strcmp(error, "voice-busy") || !strcmp(error, "voice-service-unavailable") ||
        !strcmp(error, "transcription-unavailable")) {
        const unsigned delay = 2000U << retry->retries;
        ++retry->retries;
        return delay;
    }
    if (!retry->reconnected && (!strcmp(error, "voice-connect-failed") || !strcmp(error, "cloud-audio-interrupted") ||
        !strcmp(error, "voice-response-interrupted"))) {
        retry->reconnected = true;
        ++retry->retries;
        return 250;
    }
    return 0;
}
