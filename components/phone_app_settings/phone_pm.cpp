#include "phone_pm.h"

#include "sdkconfig.h"

#if CONFIG_PM_ENABLE
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

const char *TAG = "ph.pm";
#if CONFIG_PHONE_LIGHT_SLEEP
constexpr bool LIGHT_SLEEP = true;
#else
constexpr bool LIGHT_SLEEP = false;
#endif

esp_pm_lock_handle_t s_hold;
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
int s_holders;
bool s_configured;

/* made on first use: phone_pm_hold() may come before phone_pm_init() (battery task at boot) */
bool hold_lock()
{
    static bool s_failed;
    if (!s_hold && !s_failed && esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "hold", &s_hold) != ESP_OK) {
        ESP_LOGE(TAG, "hold lock create failed");
        s_hold = nullptr;
        s_failed = true;
    }
    return s_hold != nullptr;
}

#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
/* counted from the light sleep exit callback (in the idle task, interrupts off, cache on) */
volatile uint32_t s_sleeps;
volatile int64_t s_sleep_us;
/* wakeups by cause: timer, GPIO, UART (any), Wi-Fi, USB, others, none (the sleep was refused at once) */
enum { W_TIMER, W_GPIO, W_UART, W_WIFI, W_USB, W_OTHER, W_NONE, W_COUNT };
volatile uint32_t s_wakes[W_COUNT];
volatile uint32_t s_len[5];        /* sleeps by length: < 0.2 ms, < 1 ms, < 10 ms, < 100 ms, longer */

esp_err_t on_sleep_exit(int64_t sleep_time_us, void *)
{
    s_sleeps = s_sleeps + 1;
    s_sleep_us = s_sleep_us + sleep_time_us;
    const int li = sleep_time_us < 200 ? 0 : sleep_time_us < 1000 ? 1 : sleep_time_us < 10000 ? 2 : sleep_time_us < 100000 ? 3 : 4;
    s_len[li] = s_len[li] + 1;
    const uint32_t c = esp_sleep_get_wakeup_causes();
    constexpr uint32_t UARTS = BIT(ESP_SLEEP_WAKEUP_UART0) | BIT(ESP_SLEEP_WAKEUP_UART1) | BIT(ESP_SLEEP_WAKEUP_UART2) |
                               BIT(ESP_SLEEP_WAKEUP_UART3) | BIT(ESP_SLEEP_WAKEUP_UART4);
    int w = W_OTHER;
    if (c == 0) {
        w = W_NONE;
    } else if (c & BIT(ESP_SLEEP_WAKEUP_GPIO)) {
        w = W_GPIO;
    } else if (c & UARTS) {
        w = W_UART;
    } else if (c & BIT(ESP_SLEEP_WAKEUP_WIFI)) {
        w = W_WIFI;
    } else if (c & BIT(ESP_SLEEP_WAKEUP_USB)) {
        w = W_USB;
    } else if (c & BIT(ESP_SLEEP_WAKEUP_TIMER)) {
        w = W_TIMER;
    }
    s_wakes[w] = s_wakes[w] + 1;
    return ESP_OK;
}
#endif

} // namespace

extern "C" void phone_pm_init(void)
{
    if (s_configured) {
        return;
    }
    s_configured = true;
    hold_lock();
    /* min = max: no frequency scaling (the screen off path lowers the maximum, phone_lock cpu_slow) */
    esp_pm_config_t cfg = {};
    cfg.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    cfg.min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    cfg.light_sleep_enable = LIGHT_SLEEP;
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_pm_configure: %s", esp_err_to_name(err));
        return;
    }
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    esp_pm_sleep_cbs_register_config_t cbs = {};
    cbs.exit_cb = on_sleep_exit;
    if (esp_pm_light_sleep_register_cbs(&cbs) != ESP_OK) {
        ESP_LOGW(TAG, "light sleep callback not registered");
    }
#endif
    ESP_LOGI(TAG, "%d MHz, light sleep with the screen off: %s", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
             LIGHT_SLEEP ? "on" : "off");
}

extern "C" void phone_pm_sleep_stats(unsigned *count, long long *us)
{
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    uint32_t w[W_COUNT], len[5];
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < 5; i++) {
        len[i] = s_len[i];
        s_len[i] = 0;
    }

    *count = s_sleeps;
    *us = s_sleep_us;
    s_sleeps = 0;
    s_sleep_us = 0;
    for (int i = 0; i < W_COUNT; i++) {
        w[i] = s_wakes[i];
        s_wakes[i] = 0;
    }
    taskEXIT_CRITICAL(&s_mux);
    if (*count) {
        ESP_LOGI(TAG, "wakeups: timer %u, GPIO %u, UART %u, Wi-Fi %u, USB %u, other %u, none %u",
                 (unsigned)w[W_TIMER], (unsigned)w[W_GPIO], (unsigned)w[W_UART], (unsigned)w[W_WIFI],
                 (unsigned)w[W_USB], (unsigned)w[W_OTHER], (unsigned)w[W_NONE]);
        ESP_LOGI(TAG, "sleep lengths: <0.2 ms %u, <1 ms %u, <10 ms %u, <100 ms %u, longer %u", (unsigned)len[0],
                 (unsigned)len[1], (unsigned)len[2], (unsigned)len[3], (unsigned)len[4]);
    }
#else
    *count = 0;
    *us = 0;
#endif
}

extern "C" void phone_pm_hold(bool hold)
{
    if (!hold_lock()) {
        return;
    }
    /* the PM lock calls are ISR safe, so they stay inside: a take and a give from two tasks cannot swap */
    taskENTER_CRITICAL(&s_mux);
    if (hold) {
        if (s_holders++ == 0) {
            esp_pm_lock_acquire(s_hold);
        }
    } else if (s_holders > 0 && --s_holders == 0) {
        esp_pm_lock_release(s_hold);
    }
    taskEXIT_CRITICAL(&s_mux);
}

#else  /* !CONFIG_PM_ENABLE */

extern "C" void phone_pm_init(void) {}
extern "C" void phone_pm_hold(bool) {}
extern "C" void phone_pm_sleep_stats(unsigned *count, long long *us)
{
    *count = 0;
    *us = 0;
}

#endif
