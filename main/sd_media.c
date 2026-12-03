#include "sd_media.h"

#include <stdlib.h>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static QueueHandle_t requests;
static QueueHandle_t completions;

void sd_media_free(sd_media_result_t *result)
{
    if (result && result->op == SD_READ_IMAGE) free(result->data.image.pixels);
    free(result);
}

static void sd_worker(void *arg)
{
    (void)arg;
    sd_media_request_t req;
    while (xQueueReceive(requests, &req, portMAX_DELAY) == pdTRUE) {
        sd_media_result_t *result = heap_caps_calloc(1, sizeof(*result), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        // A small result still reports the failure if the image heap is exhausted.
        if (!result) result = calloc(1, sizeof(*result));
        if (!result) {
            free(req.note);
            continue;
        }
        result->ticket = req.ticket;
        result->op = req.op;
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
        // LCDWiki ES3C40P microSD SDIO on the GPIO matrix, separate from the panel SPI bus.
        slot.clk = 38;
        slot.cmd = 40;
        slot.d0 = 39;
        slot.d1 = 41;
        slot.d2 = 48;
        slot.d3 = 47;
        slot.width = 4;
        host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        const esp_vfs_fat_mount_config_t config = {
            .format_if_mount_failed = false, .max_files = 3,
        };
        sdmmc_card_t *card;
        if (esp_vfs_fat_sdmmc_mount(SD_MEDIA_ROOT, &host, &slot, &config, &card) == ESP_OK) {
            sd_media_read(&req, result);
            esp_vfs_fat_sdcard_unmount(SD_MEDIA_ROOT, card);
        } else {
            result->status = SD_NO_CARD;
        }
        free(req.note);
        xQueueSend(completions, &result, portMAX_DELAY);
    }
}

bool sd_media_request(const sd_media_request_t *req)
{
    if (!requests) {
        requests = xQueueCreateWithCaps(2, sizeof(*req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        completions = xQueueCreate(2, sizeof(sd_media_result_t *));
        if (!requests || !completions ||
            xTaskCreateWithCaps(sd_worker, "sd_media", 12288, NULL, 3, NULL,
                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            if (requests) vQueueDeleteWithCaps(requests);
            if (completions) vQueueDelete(completions);
            requests = completions = NULL;
            return false;
        }
    }
    return xQueueSend(requests, req, 0) == pdTRUE;
}

sd_media_result_t *sd_media_take(void)
{
    sd_media_result_t *value;
    if (!completions || xQueueReceive(completions, &value, 0) != pdTRUE) return NULL;
    return value;
}
