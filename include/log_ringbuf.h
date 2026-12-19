#ifndef LOG_RINGBUF_H
#define LOG_RINGBUF_H

#include "esp_log.h"
#include "cJSON.h"

/**
 * @brief Initialize the log ringbuffer and install the ESP_LOG vprintf hook.
 */
void log_ringbuf_init(void);

/**
 * @brief Set the runtime global log level.
 *
 * @param level ESP log level (0=None .. 5=Verbose).
 */
void log_ringbuf_set_level(esp_log_level_t level);

/**
 * @brief Export the last LOG_RINGBUF_SIZE log lines as a cJSON array of strings.
 *
 * @return Newly allocated cJSON array (caller must call cJSON_Delete).
 */
cJSON *log_ringbuf_to_json(void);

#endif /* LOG_RINGBUF_H */
