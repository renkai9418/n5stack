#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"

// The network worker owns the snapshot. Only the opaque ticket travels through
// LVGL and the command queue. Never use a ticket supplied by the workstation.
#define CHOICE_TICKET "_boardChoice"
#define CHOICE_TICKET_BYTES 9
#define CHOICE_RECENT 8

typedef struct {
    cJSON *shown;
    char session[33], turn[513];
    double fence;
    uint32_t revision;
    char ticket[CHOICE_TICKET_BYTES];
    char submitted[CHOICE_RECENT][25];
    unsigned next;
} choice_guard_t;

static inline const char *choice_string(const cJSON *item, const char *key)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, key));
    return s ? s : "";
}

// A legacy approval is identified by its complete, ordered labels.
// Explicit decisions must match those labels and their positions.
static inline bool choice_approval_layout(const cJSON *options)
{
    static const char *const actions[] = {"accept", "decline", "cancel"};
    static const char *const labels[][3] = {
        {"批准一次", "拒绝", "取消请求"},
        {"Approve once", "Decline", "Cancel request"},
        {"一度だけ承認", "拒否", "リクエストを取り消す"},
    };
    const int count = cJSON_GetArraySize(options);
    if (!cJSON_IsArray(options) || (count != 2 && count != 3)) return false;
    for (int i = 0; i < count; ++i) {
        const cJSON *option = cJSON_GetArrayItem(options, i);
        const cJSON *description = cJSON_GetObjectItemCaseSensitive(option, "description");
        const cJSON *action = cJSON_GetObjectItemCaseSensitive(option, "action");
        if (!cJSON_IsObject(option) || cJSON_GetArraySize(option) != 1 + !!description + !!action ||
            (description && (!cJSON_IsString(description) || description->valuestring[0])) ||
            (action && strcmp(choice_string(option, "action"), actions[i]))) return false;
        const char *label = choice_string(option, "label");
        if (strcmp(label, labels[0][i]) && strcmp(label, labels[1][i]) && strcmp(label, labels[2][i])) return false;
    }
    return true;
}

static inline bool choice_supported(const cJSON *choice, const char *state, int64_t server_ms)
{
    const char *id = choice_string(choice, "id");
    if (!state || strlen(id) != 24 || strspn(id, "0123456789abcdef") != 24 ||
        !choice_string(choice, "question")[0] || cJSON_HasObjectItem(choice, CHOICE_TICKET)) return false;
    const cJSON *expiry = cJSON_GetObjectItemCaseSensitive(choice, "expiresAt");
    if (expiry && (!cJSON_IsNumber(expiry) || expiry->valuedouble <= server_ms)) return false;
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(choice, "promptKind");
    const cJSON *options = cJSON_GetObjectItemCaseSensitive(choice, "options");
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(choice, "allowText");
    if (!strcmp(state, "waiting-on-workstation")) {
        if (strcmp(choice_string(choice, "promptKind"), "approval") || (text && !cJSON_IsFalse(text))) return false;
        // Extra fields could change the scope of a legacy grant.
        if (cJSON_GetArraySize(choice) != 4 + !!text + !!expiry) return false;
        return choice_approval_layout(options);
    }
    if (strcmp(state, "waiting-for-input") || kind) return false;
    const int count = cJSON_GetArraySize(options);
    if ((options && !cJSON_IsArray(options)) || count > 3 || (!count && !cJSON_IsTrue(text))) return false;
    for (int i = 0; i < count; ++i) {
        if (!choice_string(cJSON_GetArrayItem(options, i), "label")[0]) return false;
    }
    return true;
}

static inline void choice_forget(choice_guard_t *guard)
{
    cJSON_Delete(guard->shown);
    guard->shown = NULL;
    guard->ticket[0] = 0;
}

static inline void choice_observe(choice_guard_t *guard, cJSON *choice, const char *state,
    const char *session, const char *turn, double fence, int64_t server_ms)
{
    const char *id = choice_string(choice, "id");
    bool valid = session[0] && strlen(session) < sizeof(guard->session) && turn[0] &&
        strlen(turn) < sizeof(guard->turn) && choice_supported(choice, state, server_ms);
    for (unsigned i = 0; valid && i < CHOICE_RECENT; ++i)
        if (!strcmp(guard->submitted[i], id)) valid = false;
    if (!valid) {
        choice_forget(guard);
        while (cJSON_GetObjectItemCaseSensitive(choice, CHOICE_TICKET))
            cJSON_DeleteItemFromObjectCaseSensitive(choice, CHOICE_TICKET);
        return;
    }
    if (!guard->shown || strcmp(guard->session, session) || strcmp(guard->turn, turn) ||
        guard->fence != fence || !cJSON_Compare(guard->shown, choice, true)) {
        choice_forget(guard);
        guard->shown = cJSON_Duplicate(choice, true);
        if (!guard->shown) return;
        strcpy(guard->session, session);
        strcpy(guard->turn, turn);
        guard->fence = fence;
        snprintf(guard->ticket, sizeof(guard->ticket), "%08lx", (unsigned long)++guard->revision);
    }
    if (!cJSON_AddStringToObject(choice, CHOICE_TICKET, guard->ticket)) choice_forget(guard);
}

// 'a' is generated only by the second confirmation. Numeric answers cannot
// select the grant, even if a stale event is delivered to the wrong handler.
static inline const char *choice_answer(const choice_guard_t *guard, const char *session,
    const char *command, size_t text_limit)
{
    if (!guard->shown || strcmp(guard->session, session)) return NULL;
    const bool approval = !strcmp(choice_string(guard->shown, "promptKind"), "approval");
    const char *answer;
    if (!strncmp(command, guard->ticket, 8) && command[8] == ':') answer = command + 9;
    else if (!approval && !strncmp(command, choice_string(guard->shown, "id"), 24) && command[24] == ':')
        answer = command + 25; // Legacy serial answers, never approvals.
    else return NULL;
    if (!answer[0]) return NULL;
    if (*answer == 't') {
        return !approval && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(guard->shown, "allowText")) &&
            answer[1] && strlen(answer + 1) <= text_limit ? answer : NULL;
    }
    if (answer[1]) return NULL;
    if (*answer == 'a') return approval ? answer : NULL;
    const int count = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(guard->shown, "options"));
    return *answer >= (approval ? '1' : '0') && *answer < '0' + count ? answer : NULL;
}

static inline void choice_dispatched(choice_guard_t *guard)
{
    strcpy(guard->submitted[guard->next++ % CHOICE_RECENT], choice_string(guard->shown, "id"));
    choice_forget(guard);
}
