#include "config.h"
#include "log_ringbuf.h"
#include "nvs_config.h"
#include "crash_info.h"
#include "data_store.h"
#include "eth_init.h"
#include "modbus_rtu_reader.h"
#include "modbus_tcp_server.h"
#include "mqtt_manager.h"
#include "http_server.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"

static const char *TAG = "main";
static TaskHandle_t s_main_task = NULL;

uint32_t main_get_stack_min_free(void)
{
    if (!s_main_task) return 0;
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_main_task) * sizeof(StackType_t));
}

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT";
        case ESP_RST_SW:        return "SW";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "UNKNOWN";
    }
}

static bool check_recovery_pin(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << RECOVERY_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    vTaskDelay(pdMS_TO_TICKS(20));
    return (gpio_get_level(RECOVERY_GPIO) == 0);
}

static bool is_ota_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        return (ota_state == ESP_OTA_IMG_PENDING_VERIFY);
    }
    return false;
}

static void mark_ota_valid_if_pending(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGI(TAG, "Marking OTA image '%s' as valid (cancel rollback)", running->label);
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }
}

void app_main(void)
{
    s_main_task = xTaskGetCurrentTaskHandle();
    log_ringbuf_init();
    ESP_LOGI(TAG, "Solplanet Ethernet Gateway v%s starting...", FW_VERSION);

    bool recovery = check_recovery_pin();
    ESP_ERROR_CHECK(nvs_config_init(recovery));

    gateway_config_t cfg;
    nvs_config_get(&cfg);
    log_ringbuf_set_level((esp_log_level_t)cfg.log_level);

    ESP_ERROR_CHECK(data_store_init());

    const char *rst_str = reset_reason_str(esp_reset_reason());
    uint32_t rst_cnt = nvs_config_inc_reset_count();
    data_store_set_reset_info(rst_str, rst_cnt);
    ESP_LOGW(TAG, "Reset reason: %s (reset_count=%lu)", rst_str, (unsigned long)rst_cnt);
    crash_info_init(rst_cnt);

    esp_err_t eth_err = eth_init_start();
    esp_err_t mb_err = modbus_rtu_start();
    ESP_ERROR_CHECK(modbus_tcp_server_start());
    ESP_ERROR_CHECK(mqtt_manager_start());
    ESP_ERROR_CHECK(http_server_start());

    bool core_init_ok = (eth_err == ESP_OK && mb_err == ESP_OK);
    bool ota_pending_verify = is_ota_pending_verify();
    if (ota_pending_verify && !core_init_ok) {
        ESP_LOGE(TAG, "Core subsystem init failed (eth=%s, modbus=%s); skipping OTA mark valid",
                 esp_err_to_name(eth_err), esp_err_to_name(mb_err));
    }

    esp_task_wdt_add(NULL);
    while (1) {
        esp_task_wdt_reset();
        if (ota_pending_verify) {
            int64_t uptime_s = esp_timer_get_time() / 1000000LL;
            inverter_data_t snap;
            data_store_get_snapshot(&snap);

            if (uptime_s >= 120 && core_init_ok && snap.eth_has_ip) {
                mark_ota_valid_if_pending();
                ota_pending_verify = false;
            } else if (uptime_s >= 300 && !snap.eth_has_ip) {
                ESP_LOGE(TAG, "OTA image still PENDING_VERIFY without Ethernet IP after 5 min; restarting for rollback");
                vTaskDelay(pdMS_TO_TICKS(200));
                eth_phy_power_off();
                esp_restart();
            }
        }
        eth_check_watchdog();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
