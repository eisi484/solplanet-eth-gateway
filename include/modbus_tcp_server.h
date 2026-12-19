#ifndef MODBUS_TCP_SERVER_H
#define MODBUS_TCP_SERVER_H

#include "esp_err.h"

/**
 * @brief Start the Modbus-TCP server task (respects NVS config enabled/port/allowlist).
 */
esp_err_t modbus_tcp_server_start(void);

/**
 * @brief Apply updated Modbus-TCP configuration at runtime without reboot.
 */
void modbus_tcp_server_reload(void);

/**
 * @brief Return minimum free stack bytes of the modbus_tcp task.
 */
uint32_t modbus_tcp_get_stack_min_free(void);

#endif /* MODBUS_TCP_SERVER_H */
