/*
 * Crash record without a coredump partition (the partition table cannot be changed by OTA):
 * esp_panic_handler() is wrapped at link time (-Wl,--wrap, see platformio.ini). The wrapper
 * writes a small record to RTC memory, which survives the panic restart, and then continues
 * with the original handler. The next boot moves the record to NVS.
 *
 * Decode the backtrace with the firmware.elf of the same version:
 *   xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf <addresses>
 */
#include "crash_info.h"
#include "config.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_private/cache_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_timer.h"
#include "nvs.h"
#include "xtensa_context.h"

#define CRASH_MAGIC      0x43525331UL /* "CRS1" */
#define CRASH_NVS_NS     "crash"
#define CRASH_NVS_KEY    "last"
#define CRASH_BT_DEPTH   16

typedef struct {
    uint32_t magic;
    uint32_t reset_count; /* reset_count of the boot after the crash */
    uint32_t uptime_s;
    uint32_t core;
    uint32_t exccause;
    uint32_t excvaddr;
    uint32_t bt_len;
    uint32_t bt[CRASH_BT_DEPTH];
    char fw[16];
    char task[16];
    char reason[96];
    uint32_t check;
} crash_record_t;

static RTC_NOINIT_ATTR crash_record_t s_rtc;
static crash_record_t s_last;
static bool s_have_last = false;
static const DRAM_ATTR char s_fw[] = FW_VERSION;
static const char *TAG = "crash";

static uint32_t IRAM_ATTR __attribute__((noinline)) record_check(const crash_record_t *r)
{
    const volatile uint32_t *w = (const volatile uint32_t *)r;
    uint32_t c = 0x5A5A1234UL;
    for (size_t i = 0; i < offsetof(crash_record_t, check) / sizeof(uint32_t); i++) {
        c = ((c << 5) | (c >> 27)) ^ w[i];
    }
    return c;
}

/* Bounded copy that never touches flash-mapped strings while the flash cache is off. */
static void IRAM_ATTR __attribute__((noinline)) copy_str(char *dst, size_t size, const char *src)
{
    size_t i = 0;
    if (src && (esp_ptr_in_dram(src) || spi_flash_cache_enabled())) {
        for (; i + 1 < size; i++) {
            char ch = ((const volatile char *)src)[i];
            if (ch == '\0') break;
            ((volatile char *)dst)[i] = ch;
        }
    }
    ((volatile char *)dst)[i] = '\0';
}

void __real_esp_panic_handler(panic_info_t *info);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    static DRAM_ATTR bool s_entered = false;

    /* A fault inside this wrapper must not loop: record only once. */
    if (!s_entered) {
        s_entered = true;
        s_rtc.magic = 0;
        s_rtc.reset_count = 0;
        s_rtc.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
        s_rtc.core = (uint32_t)info->core;
        s_rtc.exccause = 0;
        s_rtc.excvaddr = 0;
        s_rtc.bt_len = 0;
        for (size_t i = 0; i < CRASH_BT_DEPTH; i++) {
            ((volatile uint32_t *)s_rtc.bt)[i] = 0;
        }
        for (size_t i = 0; i < sizeof(s_rtc.reason); i++) {
            ((volatile char *)s_rtc.reason)[i] = '\0';
        }
        for (size_t i = 0; i < sizeof(s_rtc.task); i++) {
            ((volatile char *)s_rtc.task)[i] = '\0';
            ((volatile char *)s_rtc.fw)[i] = '\0';
        }
        copy_str(s_rtc.fw, sizeof(s_rtc.fw), s_fw);
        copy_str(s_rtc.reason, sizeof(s_rtc.reason),
                 g_panic_abort ? g_panic_abort_details : info->reason);
        if (spi_flash_cache_enabled()) {
            copy_str(s_rtc.task, sizeof(s_rtc.task), pcTaskGetName(NULL));
        }

        const XtExcFrame *f = (const XtExcFrame *)info->frame;
        if (f) {
            s_rtc.exccause = (uint32_t)f->exccause;
            s_rtc.excvaddr = (uint32_t)f->excvaddr;
            esp_backtrace_frame_t bt = {
                .pc = (uint32_t)f->pc,
                .sp = (uint32_t)f->a1,
                .next_pc = (uint32_t)f->a0,
                .exc_frame = f,
            };
            uint32_t n = 0;
            s_rtc.bt[n++] = esp_cpu_process_stack_pc(bt.pc);
            while (n < CRASH_BT_DEPTH && bt.next_pc != 0 && esp_stack_ptr_is_sane(bt.sp)) {
                if (!esp_backtrace_get_next_frame(&bt)) break;
                s_rtc.bt[n++] = esp_cpu_process_stack_pc(bt.pc);
            }
            s_rtc.bt_len = n;
        }
        s_rtc.magic = CRASH_MAGIC;
        s_rtc.check = record_check(&s_rtc);
    }

    __real_esp_panic_handler(info);
}

static bool record_valid(const crash_record_t *r)
{
    return r->magic == CRASH_MAGIC && r->check == record_check(r) && r->bt_len <= CRASH_BT_DEPTH;
}

static void backtrace_str(const crash_record_t *r, char *out, size_t size)
{
    size_t pos = 0;
    out[0] = '\0';
    for (uint32_t i = 0; i < r->bt_len && pos + 12 < size; i++) {
        pos += (size_t)snprintf(out + pos, size - pos, "%s0x%08" PRIx32, i ? " " : "", r->bt[i]);
    }
}

void crash_info_init(uint32_t reset_count)
{
    nvs_handle_t h;

    if (record_valid(&s_rtc)) {
        s_last = s_rtc;
        s_last.fw[sizeof(s_last.fw) - 1] = '\0';
        s_last.task[sizeof(s_last.task) - 1] = '\0';
        s_last.reason[sizeof(s_last.reason) - 1] = '\0';
        s_last.reset_count = reset_count;
        s_last.check = record_check(&s_last);
        s_have_last = true;

        esp_err_t err = nvs_open(CRASH_NVS_NS, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, CRASH_NVS_KEY, &s_last, sizeof(s_last));
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Crash record not saved: %s", esp_err_to_name(err));
        }

        static char bt[CRASH_BT_DEPTH * 11 + 1];
        backtrace_str(&s_last, bt, sizeof(bt));
        ESP_LOGE(TAG, "Crash in task '%s' (fw %s, uptime %" PRIu32 " s): %s",
                 s_last.task, s_last.fw, s_last.uptime_s, s_last.reason);
        ESP_LOGE(TAG, "Backtrace: %s", bt);
    } else if (nvs_open(CRASH_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_last);
        s_have_last = nvs_get_blob(h, CRASH_NVS_KEY, &s_last, &len) == ESP_OK &&
                      len == sizeof(s_last) && record_valid(&s_last);
        nvs_close(h);
    }
    s_rtc.magic = 0;
}

cJSON *crash_info_to_json(void)
{
    if (!s_have_last) return NULL;
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    char bt[CRASH_BT_DEPTH * 11 + 1];
    backtrace_str(&s_last, bt, sizeof(bt));
    cJSON_AddNumberToObject(o, "reset_count", s_last.reset_count);
    cJSON_AddStringToObject(o, "fw_version", s_last.fw);
    cJSON_AddNumberToObject(o, "uptime_s", s_last.uptime_s);
    cJSON_AddStringToObject(o, "task", s_last.task);
    cJSON_AddStringToObject(o, "reason", s_last.reason);
    cJSON_AddNumberToObject(o, "exccause", s_last.exccause);
    cJSON_AddNumberToObject(o, "excvaddr", s_last.excvaddr);
    cJSON_AddStringToObject(o, "backtrace", bt);
    return o;
}
