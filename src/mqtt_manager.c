#include "mqtt_manager.h"
#include "mqtt_broker.h"
#include "config.h"
#include "nvs_config.h"
#include "data_store.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "cJSON.h"

static const char *TAG = "mqtt_mgr";

static esp_mqtt_client_handle_t s_client = NULL;
static bool s_client_connected = false;
static mqtt_mode_t s_active_mode = MQTT_MODE_BROKER;
static char s_lwt_topic[96];
static TaskHandle_t s_pub_task = NULL;

static void mqtt_client_event_handler(void *handler_args, esp_event_base_t base,
                                      int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    (void)event;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Connected to external MQTT broker");
            s_client_connected = true;
            data_store_set_mqtt_status(true, 1);
            break;
        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Disconnected from external MQTT broker");
            s_client_connected = false;
            data_store_set_mqtt_status(false, 0);
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGW(TAG, "External MQTT client error");
            break;
        default:
            break;
    }
}

static void publish_msg(const char *topic, const char *payload, bool retain)
{
    if (!topic || !payload) return;
    if (s_active_mode == MQTT_MODE_BROKER) {
        mqtt_broker_publish(topic, payload, strlen(payload), retain);
    } else if (s_client && s_client_connected) {
        esp_mqtt_client_publish(s_client, topic, payload, (int)strlen(payload), 0, retain ? 1 : 0);
    }
}

static void publish_double(const char *base, const char *sub, const ds_double_t *v, const char *fmt)
{
    if (!v->valid) return;
    char topic[96];
    char val[32];
    snprintf(topic, sizeof(topic), "%s/%s", base, sub);
    snprintf(val, sizeof(val), fmt, v->value);
    publish_msg(topic, val, true);
}

static void publish_i32(const char *base, const char *sub, const ds_i32_t *v)
{
    if (!v->valid) return;
    char topic[96];
    char val[32];
    snprintf(topic, sizeof(topic), "%s/%s", base, sub);
    snprintf(val, sizeof(val), "%ld", (long)v->value);
    publish_msg(topic, val, true);
}

static void publish_u16(const char *base, const char *sub, const ds_u16_t *v)
{
    if (!v->valid) return;
    char topic[96];
    char val[32];
    snprintf(topic, sizeof(topic), "%s/%s", base, sub);
    snprintf(val, sizeof(val), "%u", v->value);
    publish_msg(topic, val, true);
}

static void publish_snapshot(const gateway_config_t *cfg, const inverter_data_t *d)
{
    char topic[96];
    snprintf(topic, sizeof(topic), "%s/availability", cfg->mqtt_base_topic);

    if (!d->inverter_online) {
        publish_msg(topic, "offline", true);
        return;
    }

    publish_msg(topic, "online", true);

    /* Individual retained topics */
    publish_i32(cfg->mqtt_base_topic, "pac", &d->active_power_w);
    publish_double(cfg->mqtt_base_topic, "e_today", &d->e_today_kwh, "%.1f");
    publish_double(cfg->mqtt_base_topic, "e_total", &d->e_total_kwh, "%.1f");
    publish_u16(cfg->mqtt_base_topic, "status", &d->device_state);
    publish_double(cfg->mqtt_base_topic, "pv1_voltage", &d->pv1_voltage_v, "%.1f");
    publish_double(cfg->mqtt_base_topic, "pv1_current", &d->pv1_current_a, "%.2f");
    publish_double(cfg->mqtt_base_topic, "grid_voltage", &d->grid_voltage_v, "%.1f");
    publish_double(cfg->mqtt_base_topic, "grid_current", &d->grid_current_a, "%.1f");
    publish_double(cfg->mqtt_base_topic, "grid_freq", &d->grid_freq_hz, "%.2f");
    publish_u16(cfg->mqtt_base_topic, "error_code", &d->error_code);
    publish_u16(cfg->mqtt_base_topic, "warning_code", &d->warning_code);
    publish_double(cfg->mqtt_base_topic, "temp", &d->air_temp_c, "%.1f");

    /* Combined JSON state */
    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON_AddNumberToObject(root, "timestamp_ms", (double)(esp_timer_get_time() / 1000));
    if (d->identity_valid) {
        cJSON_AddStringToObject(root, "serial", d->serial_number);
        cJSON_AddStringToObject(root, "model", d->machine_type);
    }
    if (d->active_power_w.valid) cJSON_AddNumberToObject(root, "pac", d->active_power_w.value);
    if (d->apparent_power_va.valid) cJSON_AddNumberToObject(root, "sac", d->apparent_power_va.value);
    if (d->reactive_power_var.valid) cJSON_AddNumberToObject(root, "qac", d->reactive_power_var.value);
    if (d->power_factor.valid) cJSON_AddNumberToObject(root, "pf", d->power_factor.value);
    if (d->e_today_kwh.valid) cJSON_AddNumberToObject(root, "e_today", d->e_today_kwh.value);
    if (d->e_total_kwh.valid) cJSON_AddNumberToObject(root, "e_total", d->e_total_kwh.value);
    if (d->h_total.valid) cJSON_AddNumberToObject(root, "h_total", d->h_total.value);
    if (d->device_state.valid) {
        cJSON_AddNumberToObject(root, "status", d->device_state.value);
        cJSON_AddStringToObject(root, "status_text", data_store_state_str(d->device_state.value));
    }
    if (d->pv1_voltage_v.valid) cJSON_AddNumberToObject(root, "pv1_voltage", d->pv1_voltage_v.value);
    if (d->pv1_current_a.valid) cJSON_AddNumberToObject(root, "pv1_current", d->pv1_current_a.value);
    if (d->grid_voltage_v.valid) cJSON_AddNumberToObject(root, "grid_voltage", d->grid_voltage_v.value);
    if (d->grid_current_a.valid) cJSON_AddNumberToObject(root, "grid_current", d->grid_current_a.value);
    if (d->grid_freq_hz.valid) cJSON_AddNumberToObject(root, "grid_freq", d->grid_freq_hz.value);
    if (d->air_temp_c.valid) cJSON_AddNumberToObject(root, "temp", d->air_temp_c.value);
    if (d->internal_fault.valid) cJSON_AddNumberToObject(root, "internal_fault", d->internal_fault.value);
    if (d->error_code.valid) cJSON_AddNumberToObject(root, "error_code", d->error_code.value);
    if (d->warning_code.valid) cJSON_AddNumberToObject(root, "warning_code", d->warning_code.value);

    char *json_str = cJSON_PrintUnformatted(root);
    if (json_str) {
        snprintf(topic, sizeof(topic), "%s/state", cfg->mqtt_base_topic);
        publish_msg(topic, json_str, true);
        cJSON_free(json_str);
    }
    cJSON_Delete(root);
}

static esp_err_t start_backend(void)
{
    gateway_config_t cfg;
    nvs_config_get(&cfg);
    s_active_mode = cfg.mqtt_mode;

    if (s_active_mode == MQTT_MODE_BROKER) {
        return mqtt_broker_start(cfg.mqtt_port);
    }

    snprintf(s_lwt_topic, sizeof(s_lwt_topic), "%s/availability", cfg.mqtt_base_topic);
    esp_mqtt_client_config_t mcfg = {
        .broker.address.uri = cfg.mqtt_ext_uri,
        .credentials.username = cfg.mqtt_user[0] ? cfg.mqtt_user : NULL,
        .credentials.authentication.password = cfg.mqtt_pass[0] ? cfg.mqtt_pass : NULL,
        .session.last_will = {
            .topic = s_lwt_topic,
            .msg = "offline",
            .msg_len = 7,
            .qos = 0,
            .retain = 1,
        },
        .network.reconnect_timeout_ms = 5000,
    };
    s_client = esp_mqtt_client_init(&mcfg);
    if (!s_client) return ESP_FAIL;

    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_client_event_handler, NULL);
    return esp_mqtt_client_start(s_client);
}

static void mqtt_pub_task(void *arg)
{
    (void)arg;
    int64_t last_pub_ms = 0;
    bool last_online = false;
    bool first_run = true;

    while (1) {
        gateway_config_t cfg;
        nvs_config_get(&cfg);
        inverter_data_t snap;
        data_store_get_snapshot(&snap);

        bool should_pub = first_run ||
                          (snap.inverter_online != last_online) ||
                          (snap.inverter_online && snap.last_success_ms > last_pub_ms);

        if (should_pub && snap.eth_has_ip) {
            publish_snapshot(&cfg, &snap);
            last_pub_ms = snap.last_success_ms;
            last_online = snap.inverter_online;
            first_run = false;
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t mqtt_manager_start(void)
{
    esp_err_t err = start_backend();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MQTT backend start returned %s", esp_err_to_name(err));
    }
    /* Config and data snapshot live on this stack, plus cJSON float formatting and lwIP send */
    if (xTaskCreate(mqtt_pub_task, "mqtt_pub", 8192, NULL, 4, &s_pub_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t mqtt_manager_reload(void)
{
    if (s_active_mode == MQTT_MODE_BROKER) {
        mqtt_broker_stop();
    } else if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        s_client_connected = false;
    }
    return start_backend();
}

uint32_t mqtt_manager_get_stack_min_free(void)
{
    if (!s_pub_task) return 0;
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_pub_task) * sizeof(StackType_t));
}
