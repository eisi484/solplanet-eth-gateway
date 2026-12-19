#ifndef NVS_CONFIG_H
#define NVS_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    MQTT_MODE_BROKER = 0,
    MQTT_MODE_CLIENT = 1,
} mqtt_mode_t;

typedef struct {
    /* Network */
    bool dhcp_enabled;
    char static_ip[16];
    char static_netmask[16];
    char static_gw[16];
    char static_dns[16];
    char hostname[32];

    /* Admin auth (salted SHA-256 hex) */
    char admin_pass_salt[33];
    char admin_pass_hash[65];

    /* Modbus RTU */
    uint32_t modbus_baud;
    uint8_t modbus_slave_id;
    uint16_t modbus_poll_interval_s;
    bool modbus_word_order_high_first;
    bool uart_swap_pins;

    /* MQTT */
    mqtt_mode_t mqtt_mode;
    uint16_t mqtt_port;
    char mqtt_user[32];
    char mqtt_pass[64];
    char mqtt_base_topic[64];
    char mqtt_ext_uri[128];

    /* Logging */
    uint8_t log_level;

    /* Modbus TCP Server */
    bool mbtcp_enabled;
    uint16_t mbtcp_port;
    bool mbtcp_allow_write;
    bool mbtcp_sleep_cache;
    char mbtcp_allowlist[128];
} gateway_config_t;

/**
 * @brief Initialize NVS config, load stored values (or defaults).
 *
 * @param recovery_mode If true, forces DHCP and clears admin password in RAM only.
 * @return ESP_OK on success.
 */
esp_err_t nvs_config_init(bool recovery_mode);

/**
 * @brief Thread-safe copy of the current configuration.
 */
void nvs_config_get(gateway_config_t *out);

/**
 * @brief Save configuration to NVS (preserves existing password hash if not changed).
 */
esp_err_t nvs_config_save(const gateway_config_t *cfg);

/**
 * @brief Check if recovery mode was triggered at boot.
 */
bool nvs_config_is_recovery_mode(void);

/**
 * @brief Check if an admin password is set (in current RAM config).
 */
bool nvs_config_is_password_set(void);

/**
 * @brief Hash and store a new admin password in NVS.
 */
esp_err_t nvs_config_set_admin_password(const char *plain_password);

/**
 * @brief Verify a plaintext password against the stored salted SHA-256 hash.
 */
bool nvs_config_verify_admin_password(const char *plain_password);

/**
 * @brief Increment and return the persistent boot/reset counter in NVS.
 */
uint32_t nvs_config_inc_reset_count(void);

#endif /* NVS_CONFIG_H */
