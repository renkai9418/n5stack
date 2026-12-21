#pragma once

#include "sdkconfig.h"
#include <stdbool.h>

// ESP_PM_CPU_FREQ_MAX also prevents automatic light sleep. A lock belongs
// to one task only. Calls on other boards are compiled away.
#if CONFIG_MAGEAI_YIXING_Y2 && CONFIG_PM_ENABLE
#include "esp_pm.h"
#include "esp_log.h"

typedef struct {
    esp_pm_lock_handle_t handle;
    bool held;
} y2_activity_t;

static inline void y2_activity_init(y2_activity_t *activity, const char *name)
{
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, name, &activity->handle) != ESP_OK)
        ESP_LOGW("y2-power", "No activity lock for %s", name);
}

static inline void y2_activity_set(y2_activity_t *activity, bool busy)
{
    if (!activity->handle || activity->held == busy) return;
    const esp_err_t result = busy ? esp_pm_lock_acquire(activity->handle) : esp_pm_lock_release(activity->handle);
    if (result == ESP_OK) activity->held = busy;
}
#else
typedef struct { bool held; } y2_activity_t;
static inline void y2_activity_init(y2_activity_t *activity, const char *name) { (void)activity; (void)name; }
static inline void y2_activity_set(y2_activity_t *activity, bool busy) { (void)activity; (void)busy; }
#endif
