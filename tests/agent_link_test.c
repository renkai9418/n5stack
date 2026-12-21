#include <assert.h>
#include <string.h>

#include "../main/agent_link_session.h"
#include "../main/studio_voice_retry.h"

static void test_access(void)
{
    assert(!strcmp(session_phase("busy", "external-running"), "external-running"));
    assert(session_occupied(session_phase("busy", "occupied")));
    assert(!strcmp(session_phase("waiting-for-input", "confirming"), "confirming"));
    assert(!strcmp(session_phase("waiting-on-workstation", "verifying"), "verifying"));
    assert(!strcmp(session_phase("waiting-for-input", NULL), "waiting-for-input"));
    assert(!strcmp(session_phase("read-only", "running"), "read-only"));
    assert(!strcmp(session_phase("busy", "confirming"), "busy"));
    assert(!strcmp(session_phase("running", "verifying"), "running"));
    assert(!session_stop_target("busy", "external")[0]);
    assert(!strcmp(session_stop_target("waiting-for-input", "original"), "original"));
    assert(session_access("busy") == SESSION_RECHECK);
    assert(session_access("unknown") == SESSION_RECHECK);
    assert(session_access(NULL) == SESSION_RECHECK);
    assert(session_access("") == SESSION_RECHECK);
    assert(session_access("unexpected") == SESSION_RECHECK);
    assert(session_access("read-only") == SESSION_READ_ONLY);
    assert(session_access("read-only-history") == SESSION_READ_ONLY);
    assert(session_access("session-unavailable") == SESSION_READ_ONLY);
    assert(session_denied("busy") && session_denied("read-only-history"));
    assert(!session_denied(NULL) && !session_denied("ok"));
    assert(session_refresh_required("stale-workstation"));
    assert(session_refresh_required("busy") && session_refresh_required("session-unavailable"));
    assert(!session_refresh_required(NULL) && !session_refresh_required("no-active-turn"));
    assert(!session_refresh_required("timeout"));
    assert(session_access("idle") == SESSION_WRITABLE);
    assert(session_access("completed") == SESSION_WRITABLE);
    assert(session_access("cancelled") == SESSION_WRITABLE);
    assert(session_access("failed") == SESSION_WRITABLE);
    assert(session_access("running") == SESSION_WRITABLE);
    assert(session_access("cancelling") == SESSION_WRITABLE);
    assert(session_access("waiting-on-workstation") == SESSION_WRITABLE);
    assert(session_access("waiting-for-input") == SESSION_WRITABLE);
    assert(session_turn_active("waiting-for-input") && session_turn_active("running"));
    assert(!session_turn_active("busy") && !session_turn_active("completed") && !session_turn_active(NULL));
}

static void test_history_retry(void)
{
    session_retry_t retry = {0};
    int64_t now = 6000000000LL;
    assert(!session_retry_due(&retry, now));
    const unsigned delays[] = {3, 6, 12, 24, 30, 30};
    for (unsigned i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        session_retry_schedule(&retry, now);
        now += delays[i] * 1000000LL;
        assert(!session_retry_due(&retry, now - 1));
        assert(session_retry_due(&retry, now));
        retry.checking = true;
        assert(!session_retry_due(&retry, now + 30000000));
    }
    retry = (session_retry_t){0};
    assert(!session_retry_due(&retry, now + 30000000));
}

static void test_voice_retry(void)
{
    voice_retry_t retry = {0};
    assert(voice_retry_ms(&retry, voice_response_error(409, "voice-busy", false)) == 2000);
    assert(voice_retry_ms(&retry, voice_response_error(429, NULL, false)) == 4000);
    assert(!voice_retry_ms(&retry, "voice-busy"));
    const int transient[] = {408, 502, 503, 504};
    for (unsigned i = 0; i < sizeof(transient) / sizeof(transient[0]); ++i) {
        retry = (voice_retry_t){0};
        assert(voice_retry_ms(&retry, voice_response_error(transient[i], NULL, false)) == 2000);
        assert(voice_retry_ms(&retry, "cloud-audio-interrupted") == 250);
        assert(!voice_retry_ms(&retry, "transcription-unavailable"));
    }
    retry = (voice_retry_t){0};
    assert(voice_retry_ms(&retry, "voice-connect-failed") == 250);
    assert(!voice_retry_ms(&retry, "cloud-audio-interrupted"));
    assert(!voice_retry_ms(&retry, voice_response_error(0, NULL, true)));
    retry = (voice_retry_t){0};
    assert(voice_retry_ms(&retry, voice_response_error(200, NULL, true)) == 250);
    assert(!voice_retry_ms(&retry, "voice-connect-failed"));
    retry = (voice_retry_t){0};
    assert(!strcmp(voice_response_error(401, NULL, false), "device-unauthorized"));
    assert(!strcmp(voice_response_error(403, "voice-busy", true), "device-unauthorized"));
    assert(!voice_retry_ms(&retry, voice_response_error(400, "invalid-audio", false)));
    assert(!voice_retry_ms(&retry, voice_response_error(400, "voice-busy", false)));
    assert(!voice_retry_ms(&retry, voice_response_error(409, "voice-not-configured", false)));
    assert(!voice_retry_ms(&retry, voice_response_error(401, NULL, false)));
    assert(!voice_retry_ms(&retry, "wifi-offline"));
    assert(!voice_retry_ms(&retry, "recording-too-short"));
    assert(!voice_retry_ms(&retry, "voice-response-too-large"));
    assert(retry.retries == 0);
}

int main(void)
{
    test_access();
    test_history_retry();
    test_voice_retry();
    return 0;
}
