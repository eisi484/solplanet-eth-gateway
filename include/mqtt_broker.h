#ifndef MQTT_BROKER_H
#define MQTT_BROKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/**
 * @brief Start the embedded MQTT 3.1.1 broker on the configured port.
 */
esp_err_t mqtt_broker_start(uint16_t port);

/**
 * @brief Stop the embedded MQTT broker and disconnect all clients.
 */
void mqtt_broker_stop(void);

/**
 * @brief Publish a message from the local gateway to all matching subscribers
 *        (and store in retained table if retain == true).
 */
esp_err_t mqtt_broker_publish(const char *topic, const void *payload, size_t len, bool retain);

/**
 * @brief Return the number of currently connected MQTT clients.
 */
uint8_t mqtt_broker_get_client_count(void);

/**
 * @brief MQTT 3.1.1 topic filter matcher supporting '+' and '#' on all levels.
 */
bool mqtt_topic_matches(const char *filter, const char *topic);

/**
 * @brief Return minimum free stack bytes of the mqtt_broker task.
 */
uint32_t mqtt_broker_get_stack_min_free(void);

#endif /* MQTT_BROKER_H */
