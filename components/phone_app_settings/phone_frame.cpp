#include "phone_frame.h"
#include "phone_update.h"

#include <atomic>
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {

const char *TAG = "ph.frame";
constexpr uint32_t PPA_TIMEOUT_MS = 2000;   /* one operation takes a few ms; this includes waiting behind other clients */

std::atomic<uint32_t> s_lock_fails{0};

bool IRAM_ATTR on_done(ppa_client_handle_t, ppa_event_data_t *, void *user_data)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(static_cast<SemaphoreHandle_t>(user_data), &woken);
    return woken == pdTRUE;
}

} // namespace

esp_err_t phone_ppa_srm(ppa_client_handle_t client, ppa_srm_oper_config_t *op)
{
    const ppa_event_callbacks_t cbs = {.on_trans_done = on_done};
    ppa_client_register_event_callbacks(client, &cbs);
    /* on this stack frame: on a time-out the function never returns, so the interrupt cannot give a dead semaphore */
    StaticSemaphore_t buf;
    SemaphoreHandle_t done = xSemaphoreCreateBinaryStatic(&buf);
    op->mode = PPA_TRANS_MODE_NON_BLOCKING;
    op->user_data = done;
    esp_err_t err = ppa_do_scale_rotate_mirror(client, op);
    if (err == ESP_OK && xSemaphoreTake(done, pdMS_TO_TICKS(PPA_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "PPA hung: no result in %u ms (task %s), restart", static_cast<unsigned>(PPA_TIMEOUT_MS),
                 pcTaskGetName(nullptr));
        vTaskDelay(pdMS_TO_TICKS(500));   /* the log reaches the card */
        phone_update_before_failure_restart();
        esp_restart();
    }
    vSemaphoreDelete(done);
    return err;
}

bool phone_frame_lock(uint32_t timeout_ms)
{
    if (bsp_display_lock(timeout_ms)) {
        return true;
    }
    s_lock_fails.fetch_add(1, std::memory_order_relaxed);
    return false;
}

uint32_t phone_frame_lock_fails(void)
{
    return s_lock_fails.load(std::memory_order_relaxed);
}
