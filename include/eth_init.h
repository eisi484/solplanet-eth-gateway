#ifndef ETH_INIT_H
#define ETH_INIT_H

#include <stdbool.h>
#include "esp_err.h"

/**
 * @brief Initialize WT32-ETH01 Ethernet (LAN8720A), DHCP or static IP,
 *        hostname, and lightweight mDNS (.local) responder.
 */
esp_err_t eth_init_start(void);

/**
 * @brief Block until IP is obtained or timeout_ms expires.
 *
 * @return true if IP was obtained within timeout_ms.
 */
bool eth_wait_for_ip(uint32_t timeout_ms);

/**
 * @brief Check network self-healing watchdog (reboots if no IP for >10 min).
 */
void eth_check_watchdog(void);

/**
 * @brief Power down the LAN8720A PHY (GPIO16 LOW) before esp_restart().
 */
void eth_phy_power_off(void);

#endif /* ETH_INIT_H */
