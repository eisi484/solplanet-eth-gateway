#include "log_ringbuf.h"
#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static char s_ring[LOG_RINGBUF_SIZE][LOG_LINE_MAX_LEN];
static size_t s_head = 0;
static size_t s_count = 0;
static SemaphoreHandle_t s_mutex = NULL;
static vprintf_like_t s_orig_vprintf = NULL;

static int ringbuf_vprintf(const char *fmt, va_list args)
{
    va_list args_copy;
    va_copy(args_copy, args);

    int ret = 0;
    if (s_orig_vprintf) {
        ret = s_orig_vprintf(fmt, args);
    } else {
        ret = vprintf(fmt, args);
    }

    if (s_mutex != NULL && xPortInIsrContext() == pdFALSE) {
        char line[LOG_LINE_MAX_LEN];
        int len = vsnprintf(line, sizeof(line), fmt, args_copy);
        if (len > 0) {
            /* Strip trailing newlines */
            size_t slen = strlen(line);
            while (slen > 0 && (line[slen - 1] == '\n' || line[slen - 1] == '\r')) {
                line[--slen] = '\0';
            }
            if (slen > 0 && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                memcpy(s_ring[s_head], line, slen + 1);
                s_head = (s_head + 1) % LOG_RINGBUF_SIZE;
                if (s_count < LOG_RINGBUF_SIZE) {
                    s_count++;
                }
                xSemaphoreGive(s_mutex);
            }
        }
    }

    va_end(args_copy);
    return ret;
}

void log_ringbuf_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if (s_orig_vprintf == NULL) {
        s_orig_vprintf = esp_log_set_vprintf(ringbuf_vprintf);
    }
}

void log_ringbuf_set_level(esp_log_level_t level)
{
    if (level > ESP_LOG_VERBOSE) {
        level = ESP_LOG_INFO;
    }
    esp_log_level_set("*", level);
}

cJSON *log_ringbuf_to_json(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        return NULL;
    }

    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        size_t start = (s_count < LOG_RINGBUF_SIZE) ? 0 : s_head;
        for (size_t i = 0; i < s_count; i++) {
            size_t idx = (start + i) % LOG_RINGBUF_SIZE;
            cJSON_AddItemToArray(arr, cJSON_CreateString(s_ring[idx]));
        }
        xSemaphoreGive(s_mutex);
    }

    return arr;
}
