#ifndef MQTT_MANAGER_H
#define MQTT_MANAGER_H

#include <stdint.h>
#include "esp_err.h"

/**
 * @brief Start the MQTT manager (either embedded broker or external client)
 *        and the telemetry publishing task.
 */
esp_err_t mqtt_manager_start(void);

/**
 * @brief Reload MQTT configuration (restarts broker or client if mode/settings changed).
 */
esp_err_t mqtt_manager_reload(void);

/**
 * @brief Return minimum free stack bytes of the mqtt_pub task.
 */
uint32_t mqtt_manager_get_stack_min_free(void);

#endif /* MQTT_MANAGER_H */
