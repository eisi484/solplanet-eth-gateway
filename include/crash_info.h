#ifndef CRASH_INFO_H
#define CRASH_INFO_H

#include <stdint.h>
#include "cJSON.h"

/**
 * @brief Pick up the crash record left in RTC memory by the panic handler (if any),
 *        store it in NVS and log it. Call once after nvs_config_init().
 */
void crash_info_init(uint32_t reset_count);

/**
 * @brief Last recorded crash as JSON object, or NULL if none was ever recorded.
 *        Caller owns the returned object.
 */
cJSON *crash_info_to_json(void);

#endif /* CRASH_INFO_H */
