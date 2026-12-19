#ifndef DATA_STORE_H
#define DATA_STORE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool valid;
    int64_t updated_ms;
    double value;
} ds_double_t;

typedef struct {
    bool valid;
    int64_t updated_ms;
    int32_t value;
} ds_i32_t;

typedef struct {
    bool valid;
    int64_t updated_ms;
    uint32_t value;
} ds_u32_t;

typedef struct {
    bool valid;
    int64_t updated_ms;
    uint16_t value;
} ds_u16_t;

typedef struct {
    /* Inverter identity (read at startup) */
    bool identity_valid;
    uint16_t device_type;       /* 1 = single phase, 3 = three phase */
    uint16_t modbus_addr;
    char serial_number[33];
    char machine_type[17];

    /* Live telemetry */
    ds_double_t e_today_kwh;        /* 31303-31304, 0.1 kWh */
    ds_double_t e_total_kwh;        /* 31305-31306, 0.1 kWh */
    ds_u32_t h_total;               /* 31307-31308, 1 h */
    ds_u16_t device_state;          /* 31309: 0 Wait, 1 Normal, 2 Fault, 4 Checking */
    ds_double_t air_temp_c;         /* 31311, 0.1 C */
    ds_double_t pv1_voltage_v;      /* 31319, 0.1 V */
    ds_double_t pv1_current_a;      /* 31320, 0.01 A */
    ds_double_t grid_voltage_v;     /* 31359, 0.1 V */
    ds_double_t grid_current_a;     /* 31360, 0.1 A */
    ds_double_t grid_freq_hz;       /* 31368, 0.01 Hz */
    ds_u32_t apparent_power_va;     /* 31369-31370, VA */
    ds_i32_t active_power_w;        /* 31371-31372, W */
    ds_i32_t reactive_power_var;    /* 31373-31374, var */
    ds_double_t power_factor;       /* 31375, 0.01 */
    ds_u16_t internal_fault;        /* 31377 */
    ds_u16_t error_code;            /* 31378 */
    ds_u16_t warning_code;          /* 31379 */

    /* Modbus communication health */
    bool inverter_online;
    int64_t last_success_ms;
    uint32_t timeout_count;
    uint32_t crc_error_count;
    uint32_t exception_count;
    uint8_t last_exception_code;

    /* Network & MQTT status */
    bool eth_link_up;
    bool eth_has_ip;
    char ip_addr[16];
    bool mqtt_connected;
    uint8_t mqtt_client_count;

    /* Modbus TCP Server status */
    bool mbtcp_active;
    uint8_t mbtcp_client_count;
    uint32_t mbtcp_req_total;
    uint32_t mbtcp_req_rejected;
    uint32_t mbtcp_bus_timeouts;
    uint32_t mbtcp_frame_errors;
    uint32_t mbtcp_retries;
    uint32_t mbtcp_cache_answers;

    /* Reset diagnostics */
    char last_reset_reason[16];
    uint32_t reset_count;
} inverter_data_t;

/**
 * @brief Initialize the thread-safe central data store.
 */
esp_err_t data_store_init(void);

/**
 * @brief Get a thread-safe snapshot of the entire data store.
 */
void data_store_get_snapshot(inverter_data_t *out);

/**
 * @brief Thread-safe query of inverter_online without copying the full struct.
 */
bool data_store_is_inverter_online(void);

/**
 * @brief Update inverter identity fields.
 */
void data_store_set_identity(uint16_t device_type, uint16_t modbus_addr,
                             const char *serial, const char *machine_type);

/**
 * @brief Lock data store for batch telemetry updates.
 */
bool data_store_lock(uint32_t timeout_ms);

/**
 * @brief Get mutable pointer while locked.
 */
inverter_data_t *data_store_raw(void);

/**
 * @brief Unlock data store after batch updates.
 */
void data_store_unlock(void);

/**
 * @brief Helper to update network status.
 */
void data_store_set_eth_status(bool link_up, bool has_ip, const char *ip_addr);

/**
 * @brief Helper to update MQTT status.
 */
void data_store_set_mqtt_status(bool connected, uint8_t client_count);

/**
 * @brief Helper to update Modbus-TCP server active/client status.
 */
void data_store_set_mbtcp_status(bool active, uint8_t client_count);

/**
 * @brief Increment Modbus-TCP request counters.
 */
void data_store_inc_mbtcp_stats(bool rejected, bool bus_timeout,
                                bool frame_error, uint8_t retries);

/**
 * @brief Increment Modbus-TCP sleep-mode cache answer counter (also increments mbtcp_req_total).
 */
void data_store_inc_mbtcp_cache(void);

/**
 * @brief Store boot reset reason and persistent reset counter.
 */
void data_store_set_reset_info(const char *reason, uint32_t count);

/**
 * @brief Return minimum free stack bytes of the main task.
 */
uint32_t main_get_stack_min_free(void);

/**
 * @brief Convert device_state code (0,1,2,4) to human-readable string.
 */
const char *data_store_state_str(uint16_t state);

#endif /* DATA_STORE_H */
