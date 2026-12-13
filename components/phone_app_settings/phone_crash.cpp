#include "phone_crash.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "riscv/rvruntime-frames.h"
#include "soc/lp_system_reg.h"
#include "soc/soc.h"
#include "soc/soc_caps.h"

#define TAG "ph.crash"

/* ESP-IDF (esp_system/panic.c, panic_handler.c): the abort() / assert text and the exception frame of each core */
extern "C" char *g_panic_abort_details;
extern "C" bool g_panic_abort;
extern "C" void *g_exc_frames[SOC_CPU_CORES_NUM];
extern "C" void __real_esp_panic_handler(panic_info_t *info);
/* linker script: code in IRAM and in flash (XIP from PSRAM) */
extern "C" char _iram_text_start[], _iram_text_end[], _text_start[], _text_end[];

/* Where the record survives. The updater (factory app) runs at every boot before the phone: it tests all of PSRAM
 * and uses the free LP RAM as heap. So the summary goes into four LP_SYSTEM store registers that neither ESP-IDF
 * (v6.1, ESP32-P4: STORE0..11) nor the updater use; they are cleared only at power on. The full record stays in
 * LP RAM (checksum) and is logged when the updater left it alone.
 *   STORE12: 0xC5 << 24 | kind << 20 | core << 19 | mcause (5 bits) << 14 | uptime in minutes (14 bits)
 *   STORE13: PC (mepc), STORE14: RA, STORE15: abort() caller, else the first code address on the stack */
#define REG_HEAD LP_SYSTEM_REG_LP_STORE12_REG
#define REG_PC LP_SYSTEM_REG_LP_STORE13_REG
#define REG_RA LP_SYSTEM_REG_LP_STORE14_REG
#define REG_CALLER LP_SYSTEM_REG_LP_STORE15_REG

namespace {

constexpr uint32_t HEAD_MAGIC = 0xC5;
constexpr uint32_t MAGIC = 0x50435232;      // "PCR2"
constexpr int STACK_WORDS = 64;             // words of the stack searched for return addresses
constexpr int CODE_MAX = 12;

enum : uint8_t { KIND_PANIC = 1, KIND_RESTART = 2, KIND_POWER_OFF = 3 };

struct trace_t {
    uint32_t magic;
    uint32_t sum;
    uint8_t core;
    uint8_t n_code;
    uint16_t pad;
    uint32_t uptime_ms;
    uint32_t mepc, ra, sp, mcause, mtval;
    uint32_t other_mepc, other_ra;          // the other core, when ESP-IDF had stopped it already
    uint32_t code[CODE_MAX];                // stack words that point into code: likely return addresses
    char task[16];
    char reason[48];
    char detail[112];                       // abort() / assert text
};

/* skip the updater's own RTC data at the start of LP RAM (0x50108180..0x501081cc in updater v1) */
constexpr size_t UPDATER_SKIP = 256;
RTC_NOINIT_ATTR alignas(8) uint8_t s_rtc_area[UPDATER_SKIP + sizeof(trace_t)];

trace_t *rec()
{
    return reinterpret_cast<trace_t *>(s_rtc_area + UPDATER_SKIP);
}

uint32_t checksum(const trace_t *t)
{
    const uint32_t *w = reinterpret_cast<const uint32_t *>(t);
    uint32_t s = 0x9E3779B9;
    for (size_t i = 2; i < sizeof(trace_t) / 4; i++) {       // past magic and sum
        s = (s ^ w[i]) * 0x01000193;
    }
    return s;
}

void copy_str(char *dst, size_t n, const char *src)
{
    size_t i = 0;
    if (src && esp_ptr_byte_accessible(src)) {
        for (; i + 1 < n && src[i]; i++) {
            dst[i] = src[i];
        }
    }
    dst[i] = 0;
}

/* "abort() was called at PC 0x48050f55 on core 0" */
uint32_t abort_caller(const char *s)
{
    const char *p = s ? strstr(s, "PC 0x") : nullptr;
    if (!p) {
        return 0;
    }
    uint32_t v = 0;
    for (p += 5; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); p++) {
        v = v * 16 + (uint32_t)(*p <= '9' ? *p - '0' : *p - 'a' + 10);
    }
    return v;
}

/* HP SRAM is executable too: esp_ptr_executable() would take stack and heap words */
bool is_code(uint32_t v)
{
    return (v >= (uint32_t)_iram_text_start && v < (uint32_t)_iram_text_end) ||
           (v >= (uint32_t)_text_start && v < (uint32_t)_text_end);
}

uint32_t uptime_ms()
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

uint32_t head(uint32_t kind, uint32_t core, uint32_t mcause, uint32_t ms)
{
    uint32_t min = ms / 60000;
    if (min > 0x3FFF) {
        min = 0x3FFF;
    }
    return HEAD_MAGIC << 24 | (kind & 0xF) << 20 | (core & 1) << 19 | (mcause & 0x1F) << 14 | min;
}

void record_panic(const panic_info_t *info)
{
    trace_t *t = rec();
    memset(t, 0, sizeof(*t));
    t->core = (uint8_t)info->core;
    t->uptime_ms = uptime_ms();
    copy_str(t->reason, sizeof(t->reason), info->reason);
    if (g_panic_abort) {
        copy_str(t->detail, sizeof(t->detail), g_panic_abort_details);
    }
    TaskHandle_t cur = xTaskGetCurrentTaskHandleForCore(info->core);
    if (cur) {
        copy_str(t->task, sizeof(t->task), pcTaskGetName(cur));
    }
    const RvExcFrame *f = static_cast<const RvExcFrame *>(info->frame);
    if (f && esp_ptr_byte_accessible(f)) {
        t->mepc = f->mepc;
        t->ra = f->ra;
        t->sp = f->sp;
        t->mcause = f->mcause;
        t->mtval = f->mtval;
        if (esp_stack_ptr_is_sane(f->sp)) {
            const uint32_t *p = reinterpret_cast<const uint32_t *>(f->sp);
            for (int i = 0; i < STACK_WORDS && t->n_code < CODE_MAX; i++, p++) {
                if (!esp_ptr_internal(p) && !esp_ptr_external_ram(p)) {
                    break;
                }
                const uint32_t v = *p;
                if (v != t->mepc && v != t->ra && is_code(v)) {
                    t->code[t->n_code++] = v;
                }
            }
        }
    }
    for (int c = 0; c < SOC_CPU_CORES_NUM; c++) {
        const RvExcFrame *o = static_cast<const RvExcFrame *>(g_exc_frames[c]);
        if (c != info->core && o && esp_ptr_byte_accessible(o)) {
            t->other_mepc = o->mepc;
            t->other_ra = o->ra;
        }
    }
    t->sum = checksum(t);
    t->magic = MAGIC;

    const uint32_t caller = g_panic_abort ? abort_caller(t->detail) : 0;
    REG_WRITE(REG_PC, t->mepc);
    REG_WRITE(REG_RA, t->ra);
    REG_WRITE(REG_CALLER, caller ? caller : t->code[0]);
    REG_WRITE(REG_HEAD, head(KIND_PANIC, t->core, t->mcause, t->uptime_ms));
}

bool panic_recorded()
{
    const uint32_t h = REG_READ(REG_HEAD);
    return h >> 24 == HEAD_MAGIC && (h >> 20 & 0xF) == KIND_PANIC;
}

void mark(uint32_t kind)
{
    if (panic_recorded()) {
        return;                             // keep the panic: the restart that follows it is ESP-IDF's
    }
    REG_WRITE(REG_HEAD, head(kind, 0, 0, uptime_ms()));
}

void on_shutdown()
{
    mark(KIND_RESTART);
}

bool watchdog(esp_reset_reason_t r)
{
    return r == ESP_RST_WDT || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT;
}

void log_full(const trace_t &t)
{
    ESP_LOGW(TAG, "  task '%s' at %lu s: %s", t.task, (unsigned long)(t.uptime_ms / 1000),
             t.reason[0] ? t.reason : "?");
    if (t.detail[0]) {
        ESP_LOGW(TAG, "  %s", t.detail);
    }
    ESP_LOGW(TAG, "  SP 0x%08lx MTVAL 0x%08lx", (unsigned long)t.sp, (unsigned long)t.mtval);
    if (t.other_mepc) {
        ESP_LOGW(TAG, "  other core: PC 0x%08lx RA 0x%08lx", (unsigned long)t.other_mepc, (unsigned long)t.other_ra);
    }
    char line[CODE_MAX * 11 + 1];
    size_t len = 0;
    line[0] = 0;
    for (int i = 0; i < t.n_code && i < CODE_MAX; i++) {
        len += snprintf(line + len, sizeof(line) - len, " 0x%08lx", (unsigned long)t.code[i]);
    }
    if (len) {
        ESP_LOGW(TAG, "  stack code addresses:%s", line);
    }
}

}  // namespace

/* Linked in place of esp_panic_handler (-Wl,--wrap): record first, then ESP-IDF prints and restarts. A panic
 * handler that hangs ends in the RTC watchdog, and the record is already there. */
extern "C" void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    if (!panic_recorded()) {                // the first panic, not one inside the handler
        record_panic(info);
    }
    __real_esp_panic_handler(info);
}

extern "C" void phone_crash_mark(const char *what)
{
    mark(what && strcmp(what, "power off") == 0 ? KIND_POWER_OFF : KIND_RESTART);
}

extern "C" void phone_crash_boot(void)
{
    const esp_reset_reason_t r = esp_reset_reason();
    const uint32_t h = REG_READ(REG_HEAD);
    const uint32_t pc = REG_READ(REG_PC), ra = REG_READ(REG_RA), caller = REG_READ(REG_CALLER);
    trace_t t;
    memcpy(&t, rec(), sizeof(t));
    REG_WRITE(REG_HEAD, 0);
    memset(rec(), 0, sizeof(t));
    esp_register_shutdown_handler(on_shutdown);

    const bool have = h >> 24 == HEAD_MAGIC && r != ESP_RST_POWERON && r != ESP_RST_BROWNOUT;
    const uint32_t kind = h >> 20 & 0xF;
    if (have && kind == KIND_PANIC) {
        ESP_LOGW(TAG, "previous run: panic on core %lu after %lu min, MCAUSE %lu: PC 0x%08lx RA 0x%08lx caller 0x%08lx",
                 (unsigned long)(h >> 19 & 1), (unsigned long)(h & 0x3FFF), (unsigned long)(h >> 14 & 0x1F),
                 (unsigned long)pc, (unsigned long)ra, (unsigned long)caller);
        if (t.magic == MAGIC && t.sum == checksum(&t) && t.mepc == pc) {
            t.task[sizeof(t.task) - 1] = t.reason[sizeof(t.reason) - 1] = t.detail[sizeof(t.detail) - 1] = 0;
            log_full(t);
        } else {
            ESP_LOGW(TAG, "  (the rest of the record is gone: the updater used that memory)");
        }
        if (watchdog(r)) {
            ESP_LOGW(TAG, "  the panic handler did not finish: watchdog reset (%d)", (int)r);
        }
    } else if (watchdog(r)) {
        if (have && (kind == KIND_RESTART || kind == KIND_POWER_OFF)) {
            ESP_LOGW(TAG, "previous run: watchdog reset after '%s' at %lu min: the stop hung",
                     kind == KIND_POWER_OFF ? "power off" : "restart", (unsigned long)(h & 0x3FFF));
        } else {
            ESP_LOGW(TAG, "previous run: watchdog reset (%d) with no panic and no restart: the chip hung", (int)r);
        }
    }
}
