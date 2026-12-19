#include "nvs_config.h"
#include "config.h"

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/sha256.h"

static const char *TAG = "nvs_config";
static const char *NVS_NAMESPACE = "gw_cfg";

static gateway_config_t s_cfg;
static SemaphoreHandle_t s_mutex = NULL;
static bool s_recovery_mode = false;

static void set_defaults(gateway_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->dhcp_enabled = true;
    strncpy(cfg->static_ip, "192.168.1.50", sizeof(cfg->static_ip) - 1);
    strncpy(cfg->static_netmask, "255.255.255.0", sizeof(cfg->static_netmask) - 1);
    strncpy(cfg->static_gw, "192.168.1.1", sizeof(cfg->static_gw) - 1);
    strncpy(cfg->static_dns, "192.168.1.1", sizeof(cfg->static_dns) - 1);
    strncpy(cfg->hostname, HOSTNAME_DEFAULT, sizeof(cfg->hostname) - 1);

    cfg->modbus_baud = RS485_BAUD_DEFAULT;
    cfg->modbus_slave_id = RS485_SLAVE_ID_DEFAULT;
    cfg->modbus_poll_interval_s = RS485_POLL_INTERVAL_DEFAULT_S;
    cfg->modbus_word_order_high_first = RS485_WORD_ORDER_HIGH_FIRST_DEFAULT;
    cfg->uart_swap_pins = RS485_UART_SWAP_DEFAULT;

    cfg->mqtt_mode = MQTT_MODE_BROKER;
    cfg->mqtt_port = MQTT_BROKER_PORT_DEFAULT;
    strncpy(cfg->mqtt_base_topic, MQTT_BASE_TOPIC_DEFAULT, sizeof(cfg->mqtt_base_topic) - 1);
    strncpy(cfg->mqtt_ext_uri, "mqtt://192.168.1.10:1883", sizeof(cfg->mqtt_ext_uri) - 1);

    cfg->log_level = ESP_LOG_INFO;

    cfg->mbtcp_enabled = MODBUS_TCP_ENABLED_DEFAULT;
    cfg->mbtcp_port = MODBUS_TCP_PORT_DEFAULT;
    cfg->mbtcp_allow_write = false;
    cfg->mbtcp_sleep_cache = MODBUS_TCP_SLEEP_CACHE_DEFAULT;
    cfg->mbtcp_allowlist[0] = '\0';
}

static void bytes_to_hex(const uint8_t *in, size_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hex[(in[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static void compute_salted_sha256(const char *salt_hex, const char *password, char *out_hex)
{
    uint8_t digest[32];
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char *)salt_hex, strlen(salt_hex));
    mbedtls_sha256_update(&ctx, (const unsigned char *)password, strlen(password));
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    bytes_to_hex(digest, sizeof(digest), out_hex);
}

static void nvs_get_str_safe(nvs_handle_t h, const char *key, char *dst, size_t max_len)
{
    size_t len = max_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        /* Keep existing default */
    }
}

esp_err_t nvs_config_init(bool recovery_mode)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
    }
    s_recovery_mode = recovery_mode;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash due to %s", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }

    set_defaults(&s_cfg);

    nvs_handle_t h;
    err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_OK) {
        uint8_t u8v = 0;
        uint16_t u16v = 0;
        uint32_t u32v = 0;

        if (nvs_get_u8(h, "dhcp", &u8v) == ESP_OK) s_cfg.dhcp_enabled = (u8v != 0);
        nvs_get_str_safe(h, "ip", s_cfg.static_ip, sizeof(s_cfg.static_ip));
        nvs_get_str_safe(h, "mask", s_cfg.static_netmask, sizeof(s_cfg.static_netmask));
        nvs_get_str_safe(h, "gw", s_cfg.static_gw, sizeof(s_cfg.static_gw));
        nvs_get_str_safe(h, "dns", s_cfg.static_dns, sizeof(s_cfg.static_dns));
        nvs_get_str_safe(h, "host", s_cfg.hostname, sizeof(s_cfg.hostname));

        nvs_get_str_safe(h, "adm_salt", s_cfg.admin_pass_salt, sizeof(s_cfg.admin_pass_salt));
        nvs_get_str_safe(h, "adm_hash", s_cfg.admin_pass_hash, sizeof(s_cfg.admin_pass_hash));

        if (nvs_get_u32(h, "mb_baud", &u32v) == ESP_OK) s_cfg.modbus_baud = u32v;
        if (nvs_get_u8(h, "mb_id", &u8v) == ESP_OK) s_cfg.modbus_slave_id = u8v;
        if (nvs_get_u16(h, "mb_int", &u16v) == ESP_OK) s_cfg.modbus_poll_interval_s = u16v;
        if (nvs_get_u8(h, "mb_word", &u8v) == ESP_OK) s_cfg.modbus_word_order_high_first = (u8v != 0);
        if (nvs_get_u8(h, "uart_swap", &u8v) == ESP_OK) s_cfg.uart_swap_pins = (u8v != 0);

        if (nvs_get_u8(h, "mq_mode", &u8v) == ESP_OK) s_cfg.mqtt_mode = (mqtt_mode_t)u8v;
        if (nvs_get_u16(h, "mq_port", &u16v) == ESP_OK) s_cfg.mqtt_port = u16v;
        nvs_get_str_safe(h, "mq_user", s_cfg.mqtt_user, sizeof(s_cfg.mqtt_user));
        nvs_get_str_safe(h, "mq_pass", s_cfg.mqtt_pass, sizeof(s_cfg.mqtt_pass));
        nvs_get_str_safe(h, "mq_base", s_cfg.mqtt_base_topic, sizeof(s_cfg.mqtt_base_topic));
        nvs_get_str_safe(h, "mq_uri", s_cfg.mqtt_ext_uri, sizeof(s_cfg.mqtt_ext_uri));

        if (nvs_get_u8(h, "log_lvl", &u8v) == ESP_OK) s_cfg.log_level = u8v;

        if (nvs_get_u8(h, "mtcp_en", &u8v) == ESP_OK) s_cfg.mbtcp_enabled = (u8v != 0);
        if (nvs_get_u16(h, "mtcp_port", &u16v) == ESP_OK) s_cfg.mbtcp_port = u16v;
        if (nvs_get_u8(h, "mtcp_wr", &u8v) == ESP_OK) s_cfg.mbtcp_allow_write = (u8v != 0);
        if (nvs_get_u8(h, "mtcp_cache", &u8v) == ESP_OK) s_cfg.mbtcp_sleep_cache = (u8v != 0);
        nvs_get_str_safe(h, "mtcp_acl", s_cfg.mbtcp_allowlist, sizeof(s_cfg.mbtcp_allowlist));
        nvs_close(h);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No stored config found, using defaults");
    } else {
        ESP_LOGW(TAG, "Failed to open NVS: %s", esp_err_to_name(err));
    }

    if (s_recovery_mode) {
        ESP_LOGW(TAG, "RECOVERY MODE ACTIVE: forcing DHCP and clearing admin password in RAM only");
        s_cfg.dhcp_enabled = true;
        memset(s_cfg.admin_pass_hash, 0, sizeof(s_cfg.admin_pass_hash));
        memset(s_cfg.admin_pass_salt, 0, sizeof(s_cfg.admin_pass_salt));
    }

    return ESP_OK;
}

void nvs_config_get(gateway_config_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memcpy(out, &s_cfg, sizeof(*out));
    xSemaphoreGive(s_mutex);
}

esp_err_t nvs_config_save(const gateway_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    nvs_set_u8(h, "dhcp", cfg->dhcp_enabled ? 1 : 0);
    nvs_set_str(h, "ip", cfg->static_ip);
    nvs_set_str(h, "mask", cfg->static_netmask);
    nvs_set_str(h, "gw", cfg->static_gw);
    nvs_set_str(h, "dns", cfg->static_dns);
    nvs_set_str(h, "host", cfg->hostname);

    nvs_set_u32(h, "mb_baud", cfg->modbus_baud);
    nvs_set_u8(h, "mb_id", cfg->modbus_slave_id);
    nvs_set_u16(h, "mb_int", cfg->modbus_poll_interval_s);
    nvs_set_u8(h, "mb_word", cfg->modbus_word_order_high_first ? 1 : 0);
    nvs_set_u8(h, "uart_swap", cfg->uart_swap_pins ? 1 : 0);

    nvs_set_u8(h, "mq_mode", (uint8_t)cfg->mqtt_mode);
    nvs_set_u16(h, "mq_port", cfg->mqtt_port);
    nvs_set_str(h, "mq_user", cfg->mqtt_user);
    nvs_set_str(h, "mq_pass", cfg->mqtt_pass);
    nvs_set_str(h, "mq_base", cfg->mqtt_base_topic);
    nvs_set_str(h, "mq_uri", cfg->mqtt_ext_uri);

    nvs_set_u8(h, "log_lvl", cfg->log_level);

    nvs_set_u8(h, "mtcp_en", cfg->mbtcp_enabled ? 1 : 0);
    nvs_set_u16(h, "mtcp_port", cfg->mbtcp_port);
    nvs_set_u8(h, "mtcp_wr", cfg->mbtcp_allow_write ? 1 : 0);
    nvs_set_u8(h, "mtcp_cache", cfg->mbtcp_sleep_cache ? 1 : 0);
    nvs_set_str(h, "mtcp_acl", cfg->mbtcp_allowlist);

    err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        /* Preserve password hash/salt from RAM */
        char saved_salt[33];
        char saved_hash[65];
        memcpy(saved_salt, s_cfg.admin_pass_salt, sizeof(saved_salt));
        memcpy(saved_hash, s_cfg.admin_pass_hash, sizeof(saved_hash));
        memcpy(&s_cfg, cfg, sizeof(s_cfg));
        memcpy(s_cfg.admin_pass_salt, saved_salt, sizeof(saved_salt));
        memcpy(s_cfg.admin_pass_hash, saved_hash, sizeof(saved_hash));
    }

    xSemaphoreGive(s_mutex);
    return err;
}

bool nvs_config_is_recovery_mode(void)
{
    return s_recovery_mode;
}

bool nvs_config_is_password_set(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool set = (s_cfg.admin_pass_hash[0] != '\0');
    xSemaphoreGive(s_mutex);
    return set;
}

esp_err_t nvs_config_set_admin_password(const char *plain_password)
{
    if (!plain_password || strlen(plain_password) < 4) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t salt_raw[16];
    esp_fill_random(salt_raw, sizeof(salt_raw));
    char salt_hex[33];
    bytes_to_hex(salt_raw, sizeof(salt_raw), salt_hex);

    char hash_hex[65];
    compute_salted_sha256(salt_hex, plain_password, hash_hex);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    nvs_set_str(h, "adm_salt", salt_hex);
    nvs_set_str(h, "adm_hash", hash_hex);
    err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        memcpy(s_cfg.admin_pass_salt, salt_hex, sizeof(s_cfg.admin_pass_salt));
        memcpy(s_cfg.admin_pass_hash, hash_hex, sizeof(s_cfg.admin_pass_hash));
        xSemaphoreGive(s_mutex);
    }

    return err;
}

bool nvs_config_verify_admin_password(const char *plain_password)
{
    if (!plain_password) return false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_cfg.admin_pass_hash[0] == '\0') {
        xSemaphoreGive(s_mutex);
        return false;
    }
    char salt_hex[33];
    char stored_hash[65];
    memcpy(salt_hex, s_cfg.admin_pass_salt, sizeof(salt_hex));
    memcpy(stored_hash, s_cfg.admin_pass_hash, sizeof(stored_hash));
    xSemaphoreGive(s_mutex);

    char candidate_hash[65];
    compute_salted_sha256(salt_hex, plain_password, candidate_hash);

    /* Constant-time comparison */
    uint8_t diff = 0;
    for (size_t i = 0; i < 64; i++) {
        diff |= (uint8_t)(candidate_hash[i] ^ stored_hash[i]);
    }
    return diff == 0;
}

uint32_t nvs_config_inc_reset_count(void)
{
    uint32_t cnt = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u32(h, "rst_cnt", &cnt);
        cnt++;
        nvs_set_u32(h, "rst_cnt", cnt);
        nvs_commit(h);
        nvs_close(h);
    }
    return cnt;
}
