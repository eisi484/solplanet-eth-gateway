#include "data_store.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static inverter_data_t s_data;
static SemaphoreHandle_t s_mutex = NULL;

esp_err_t data_store_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    memset(&s_data, 0, sizeof(s_data));
    return ESP_OK;
}

void data_store_get_snapshot(inverter_data_t *out)
{
    if (!out || !s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memcpy(out, &s_data, sizeof(*out));
    xSemaphoreGive(s_mutex);
}

bool data_store_is_inverter_online(void)
{
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool online = s_data.inverter_online;
    xSemaphoreGive(s_mutex);
    return online;
}

void data_store_set_identity(uint16_t device_type, uint16_t modbus_addr,
                             const char *serial, const char *machine_type)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data.identity_valid = true;
    s_data.device_type = device_type;
    s_data.modbus_addr = modbus_addr;
    if (serial) {
        strncpy(s_data.serial_number, serial, sizeof(s_data.serial_number) - 1);
        s_data.serial_number[sizeof(s_data.serial_number) - 1] = '\0';
    }
    if (machine_type) {
        strncpy(s_data.machine_type, machine_type, sizeof(s_data.machine_type) - 1);
        s_data.machine_type[sizeof(s_data.machine_type) - 1] = '\0';
    }
    xSemaphoreGive(s_mutex);
}

bool data_store_lock(uint32_t timeout_ms)
{
    if (!s_mutex) return false;
    return xSemaphoreTake(s_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

inverter_data_t *data_store_raw(void)
{
    return &s_data;
}

void data_store_unlock(void)
{
    if (s_mutex) {
        xSemaphoreGive(s_mutex);
    }
}

void data_store_set_eth_status(bool link_up, bool has_ip, const char *ip_addr)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data.eth_link_up = link_up;
    s_data.eth_has_ip = has_ip;
    if (ip_addr) {
        strncpy(s_data.ip_addr, ip_addr, sizeof(s_data.ip_addr) - 1);
        s_data.ip_addr[sizeof(s_data.ip_addr) - 1] = '\0';
    } else if (!has_ip) {
        s_data.ip_addr[0] = '\0';
    }
    xSemaphoreGive(s_mutex);
}

void data_store_set_mqtt_status(bool connected, uint8_t client_count)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data.mqtt_connected = connected;
    s_data.mqtt_client_count = client_count;
    xSemaphoreGive(s_mutex);
}

void data_store_set_mbtcp_status(bool active, uint8_t client_count)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data.mbtcp_active = active;
    s_data.mbtcp_client_count = client_count;
    xSemaphoreGive(s_mutex);
}

void data_store_inc_mbtcp_stats(bool rejected, bool bus_timeout,
                                bool frame_error, uint8_t retries)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data.mbtcp_req_total++;
    if (rejected) s_data.mbtcp_req_rejected++;
    if (bus_timeout) s_data.mbtcp_bus_timeouts++;
    if (frame_error) s_data.mbtcp_frame_errors++;
    s_data.mbtcp_retries += retries;
    xSemaphoreGive(s_mutex);
}

void data_store_inc_mbtcp_cache(void)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data.mbtcp_req_total++;
    s_data.mbtcp_cache_answers++;
    xSemaphoreGive(s_mutex);
}

void data_store_set_reset_info(const char *reason, uint32_t count)
{
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (reason) {
        strncpy(s_data.last_reset_reason, reason, sizeof(s_data.last_reset_reason) - 1);
        s_data.last_reset_reason[sizeof(s_data.last_reset_reason) - 1] = '\0';
    }
    s_data.reset_count = count;
    xSemaphoreGive(s_mutex);
}

const char *data_store_state_str(uint16_t state)
{
    switch (state) {
        case 0: return "Wait";
        case 1: return "Normal";
        case 2: return "Fault";
        case 4: return "Checking";
        default: return "Unknown";
    }
}
