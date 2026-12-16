#include "phone_frame.h"
#include "phone_update.h"

#include <atomic>
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/dma2d_struct.h"

namespace {

const char *TAG = "ph.frame";
constexpr uint32_t PPA_TIMEOUT_MS = 2000;   /* one operation takes a few ms; this includes waiting behind other clients */

std::atomic<uint32_t> s_lock_fails{0};

/* One 2D-DMA transfer at a time (phone_frame.h). Every holder is bounded: a JPEG job by its engine time-out,
 * a PPA job by PPA_TIMEOUT_MS (or a restart), so waiting for it without a limit is safe. */
SemaphoreHandle_t dma2d_lock()
{
    static StaticSemaphore_t buf;
    static SemaphoreHandle_t lock = xSemaphoreCreateMutexStatic(&buf);
    xSemaphoreTake(lock, portMAX_DELAY);
    return lock;
}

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
    SemaphoreHandle_t lock = dma2d_lock();
    esp_err_t err = ppa_do_scale_rotate_mirror(client, op);
    if (err == ESP_OK && xSemaphoreTake(done, pdMS_TO_TICKS(PPA_TIMEOUT_MS)) != pdTRUE) {
        /* axi_err: AXI read id/resp and write resp error counts of the 2D-DMA (0 when the bus saw no error) */
        ESP_LOGE(TAG, "PPA hung: no result in %u ms (task %s, axi_err %08lx), restart",
                 static_cast<unsigned>(PPA_TIMEOUT_MS), pcTaskGetName(nullptr),
                 static_cast<unsigned long>(DMA2D.axi_err.val));
        vTaskDelay(pdMS_TO_TICKS(500));   /* the log reaches the card */
        phone_update_before_failure_restart();
        esp_restart();
    }
    xSemaphoreGive(lock);
    vSemaphoreDelete(done);
    return err;
}

esp_err_t phone_jpeg_decode(jpeg_decoder_handle_t dec, const jpeg_decode_cfg_t *cfg, const uint8_t *in, uint32_t in_size,
                            uint8_t *out, uint32_t out_size, uint32_t *len)
{
    SemaphoreHandle_t lock = dma2d_lock();
    const esp_err_t err = jpeg_decoder_process(dec, cfg, in, in_size, out, out_size, len);
    xSemaphoreGive(lock);
    return err;
}

esp_err_t phone_jpeg_encode(jpeg_encoder_handle_t enc, const jpeg_encode_cfg_t *cfg, const uint8_t *in, uint32_t in_size,
                            uint8_t *out, uint32_t out_size, uint32_t *len)
{
    SemaphoreHandle_t lock = dma2d_lock();
    const esp_err_t err = jpeg_encoder_process(enc, cfg, in, in_size, out, out_size, len);
    xSemaphoreGive(lock);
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

/* The LVGL adapter copies each flushed area into the frame buffer with the 2D-DMA (TRIPLE_PARTIAL tear avoidance,
 * display_bridge_dma2d_copy_sync) under a mutex of its own, so the screen copy still ran next to the Camera PPA:
 * PPA hung ~2 s after a photo. Linker --wrap (CMakeLists.txt) puts it under the same 2D-DMA lock.
 * Raising the adapter: check the function still exists and is still called from another file (else --wrap misses). */
extern "C" esp_err_t __real_display_bridge_dma2d_copy_sync(void *trans_desc, uint32_t timeout_ms);

extern "C" esp_err_t __wrap_display_bridge_dma2d_copy_sync(void *trans_desc, uint32_t timeout_ms)
{
    SemaphoreHandle_t lock = dma2d_lock();
    const esp_err_t err = __real_display_bridge_dma2d_copy_sync(trans_desc, timeout_ms);
    xSemaphoreGive(lock);
    return err;
}
