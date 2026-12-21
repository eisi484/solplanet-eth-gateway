#include "http_server.h"
#include "web_ui.h"
#include "config.h"
#include "nvs_config.h"
#include "data_store.h"
#include "eth_init.h"
#include "modbus_rtu_reader.h"
#include "modbus_tcp_server.h"
#include "mqtt_broker.h"
#include "crash_info.h"
#include "mqtt_manager.h"
#include "log_ringbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "cJSON.h"

static const char *TAG = "http_srv";

typedef struct {
    bool active;
    char token[33];
    int64_t expires_ms;
} http_session_t;

#define HTTP_MAX_OPEN_SOCKETS 8

static http_session_t s_sessions[HTTP_MAX_SESSIONS];
static httpd_handle_t s_srv = NULL;

static void generate_token(char *out33)
{
    static const char hex[] = "0123456789abcdef";
    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    for (int i = 0; i < 16; i++) {
        out33[i * 2] = hex[(rnd[i] >> 4) & 0x0F];
        out33[i * 2 + 1] = hex[rnd[i] & 0x0F];
    }
    out33[32] = '\0';
}

static bool extract_cookie_sid(httpd_req_t *req, char *out33)
{
    size_t len = httpd_req_get_hdr_value_len(req, "Cookie");
    if (len == 0 || len > 512) return false;
    char *buf = malloc(len + 1);
    if (!buf) return false;
    bool found = false;
    if (httpd_req_get_hdr_value_str(req, "Cookie", buf, len + 1) == ESP_OK) {
        const char *p = strstr(buf, "sid=");
        if (p) {
            p += 4;
            size_t i = 0;
            while (i < 32 && p[i] != '\0' && p[i] != ';' && p[i] != ' ') {
                out33[i] = p[i];
                i++;
            }
            if (i == 32) {
                out33[32] = '\0';
                found = true;
            }
        }
    }
    free(buf);
    return found;
}

static bool is_authenticated(httpd_req_t *req)
{
    if (!nvs_config_is_password_set()) {
        return false;
    }
    char sid[33];
    if (!extract_cookie_sid(req, sid)) return false;

    int64_t now_ms = esp_timer_get_time() / 1000;
    for (int i = 0; i < HTTP_MAX_SESSIONS; i++) {
        if (s_sessions[i].active && strcmp(s_sessions[i].token, sid) == 0) {
            if (now_ms < s_sessions[i].expires_ms) {
                s_sessions[i].expires_ms = now_ms + (int64_t)HTTP_SESSION_TIMEOUT_S * 1000LL;
                return true;
            }
            s_sessions[i].active = false;
        }
    }
    return false;
}

static bool check_csrf_header(httpd_req_t *req)
{
    char val[32];
    if (httpd_req_get_hdr_value_str(req, "X-Requested-With", val, sizeof(val)) != ESP_OK) {
        return false;
    }
    return (strcmp(val, "XMLHttpRequest") == 0);
}

static esp_err_t send_html_page(httpd_req_t *req, const char *body)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, WEB_HTML_HEAD);
    httpd_resp_sendstr_chunk(req, body);
    httpd_resp_sendstr_chunk(req, WEB_HTML_FOOT);
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t redirect_to(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t require_auth_page(httpd_req_t *req)
{
    if (!nvs_config_is_password_set()) {
        return redirect_to(req, "/setup");
    }
    if (!is_authenticated(req)) {
        return redirect_to(req, "/login");
    }
    return ESP_ERR_INVALID_STATE; /* Sentinel: authenticated */
}

static bool require_api_auth(httpd_req_t *req, bool is_post)
{
    if (is_post && !check_csrf_header(req)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Missing X-Requested-With");
        return false;
    }
    if (!is_authenticated(req)) {
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
        return false;
    }
    return true;
}

static cJSON *read_json_body(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 4096) {
        return NULL;
    }
    char *buf = malloc((size_t)req->content_len + 1);
    if (!buf) return NULL;
    int total = 0;
    while (total < req->content_len) {
        int r = httpd_req_recv(req, buf + total, req->content_len - total);
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        total += r;
    }
    buf[total] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!str) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON error");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, str);
    cJSON_free(str);
    return err;
}

/* Page handlers */
static esp_err_t get_root_handler(httpd_req_t *req)
{
    if (require_auth_page(req) == ESP_OK) return ESP_OK;
    return send_html_page(req, WEB_STATUS_PAGE);
}

static esp_err_t get_config_page_handler(httpd_req_t *req)
{
    if (require_auth_page(req) == ESP_OK) return ESP_OK;
    return send_html_page(req, WEB_CONFIG_PAGE);
}

static esp_err_t get_diag_page_handler(httpd_req_t *req)
{
    if (require_auth_page(req) == ESP_OK) return ESP_OK;
    return send_html_page(req, WEB_DIAG_PAGE);
}

static esp_err_t get_ota_page_handler(httpd_req_t *req)
{
    if (require_auth_page(req) == ESP_OK) return ESP_OK;
    return send_html_page(req, WEB_OTA_PAGE);
}

static esp_err_t get_login_handler(httpd_req_t *req)
{
    if (!nvs_config_is_password_set()) {
        return redirect_to(req, "/setup");
    }
    return send_html_page(req, WEB_LOGIN_PAGE);
}

static esp_err_t get_setup_handler(httpd_req_t *req)
{
    if (nvs_config_is_password_set()) {
        return redirect_to(req, "/login");
    }
    return send_html_page(req, WEB_SETUP_PAGE);
}

/* Auth APIs */
static void create_session_cookie(httpd_req_t *req)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    int slot = 0;
    for (int i = 0; i < HTTP_MAX_SESSIONS; i++) {
        if (!s_sessions[i].active || now_ms >= s_sessions[i].expires_ms) {
            slot = i;
            break;
        }
    }
    s_sessions[slot].active = true;
    generate_token(s_sessions[slot].token);
    s_sessions[slot].expires_ms = now_ms + (int64_t)HTTP_SESSION_TIMEOUT_S * 1000LL;

    static char hdr[96];
    snprintf(hdr, sizeof(hdr), "sid=%s; Path=/; HttpOnly; SameSite=Strict", s_sessions[slot].token);
    httpd_resp_set_hdr(req, "Set-Cookie", hdr);
}

static esp_err_t post_setup_password_handler(httpd_req_t *req)
{
    if (!check_csrf_header(req)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "CSRF");
    }
    if (nvs_config_is_password_set()) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Already set");
    }
    cJSON *body = read_json_body(req);
    const cJSON *pw = body ? cJSON_GetObjectItem(body, "password") : NULL;
    if (!cJSON_IsString(pw) || nvs_config_set_admin_password(pw->valuestring) != ESP_OK) {
        cJSON_Delete(body);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid password");
    }
    cJSON_Delete(body);
    create_session_cookie(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t post_login_handler(httpd_req_t *req)
{
    if (!check_csrf_header(req)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "CSRF");
    }
    cJSON *body = read_json_body(req);
    const cJSON *pw = body ? cJSON_GetObjectItem(body, "password") : NULL;
    bool ok = cJSON_IsString(pw) && nvs_config_verify_admin_password(pw->valuestring);
    cJSON_Delete(body);
    if (!ok) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Wrong password");
    }
    create_session_cookie(req);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t post_logout_handler(httpd_req_t *req)
{
    char sid[33];
    if (extract_cookie_sid(req, sid)) {
        for (int i = 0; i < HTTP_MAX_SESSIONS; i++) {
            if (s_sessions[i].active && strcmp(s_sessions[i].token, sid) == 0) {
                s_sessions[i].active = false;
            }
        }
    }
    httpd_resp_set_hdr(req, "Set-Cookie", "sid=; Path=/; Max-Age=0");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t post_password_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, true)) return ESP_OK;
    cJSON *body = read_json_body(req);
    const cJSON *pw = body ? cJSON_GetObjectItem(body, "password") : NULL;
    esp_err_t err = cJSON_IsString(pw) ? nvs_config_set_admin_password(pw->valuestring) : ESP_ERR_INVALID_ARG;
    cJSON_Delete(body);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid password");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* Status API */
static esp_err_t get_status_api_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, false)) return ESP_OK;

    inverter_data_t d;
    data_store_get_snapshot(&d);
    gateway_config_t cfg;
    nvs_config_get(&cfg);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "recovery", nvs_config_is_recovery_mode());
    cJSON_AddBoolToObject(r, "inverter_online", d.inverter_online);
    cJSON_AddStringToObject(r, "fw_version", FW_VERSION);
    cJSON_AddNumberToObject(r, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));
    cJSON_AddStringToObject(r, "ip", d.ip_addr);
    cJSON_AddNumberToObject(r, "mqtt_mode", (double)cfg.mqtt_mode);
    cJSON_AddBoolToObject(r, "mqtt_connected", d.mqtt_connected);
    cJSON_AddNumberToObject(r, "mqtt_clients", d.mqtt_client_count);
    cJSON_AddNumberToObject(r, "timeouts", d.timeout_count);
    cJSON_AddNumberToObject(r, "crc_errors", d.crc_error_count);
    cJSON_AddNumberToObject(r, "exceptions", d.exception_count);
    cJSON_AddBoolToObject(r, "mbtcp_active", d.mbtcp_active);
    cJSON_AddNumberToObject(r, "mbtcp_clients", d.mbtcp_client_count);
    cJSON_AddNumberToObject(r, "mbtcp_req_total", d.mbtcp_req_total);
    cJSON_AddNumberToObject(r, "mbtcp_req_rejected", d.mbtcp_req_rejected);
    cJSON_AddNumberToObject(r, "mbtcp_bus_timeouts", d.mbtcp_bus_timeouts);
    cJSON_AddNumberToObject(r, "mbtcp_frame_errors", d.mbtcp_frame_errors);
    cJSON_AddNumberToObject(r, "mbtcp_retries", d.mbtcp_retries);
    cJSON_AddNumberToObject(r, "mbtcp_cache_answers", d.mbtcp_cache_answers);
    cJSON_AddStringToObject(r, "last_reset_reason", d.last_reset_reason);
    cJSON_AddNumberToObject(r, "reset_count", d.reset_count);
    cJSON_AddNumberToObject(r, "heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(r, "min_free_heap", (double)esp_get_minimum_free_heap_size());

    size_t http_open = 0;
    if (s_srv) {
        int fds[HTTP_MAX_OPEN_SOCKETS];
        size_t cnt = HTTP_MAX_OPEN_SOCKETS;
        if (httpd_get_client_list(s_srv, &cnt, fds) == ESP_OK) {
            http_open = cnt;
        }
    }
    cJSON_AddNumberToObject(r, "http_open", (double)http_open);

    cJSON *stk = cJSON_CreateObject();
    cJSON_AddNumberToObject(stk, "main", main_get_stack_min_free());
    cJSON_AddNumberToObject(stk, "modbus_poll", modbus_rtu_get_stack_min_free());
    cJSON_AddNumberToObject(stk, "modbus_tcp", modbus_tcp_get_stack_min_free());
    cJSON_AddNumberToObject(stk, "mqtt_broker", mqtt_broker_get_stack_min_free());
    cJSON_AddNumberToObject(stk, "mqtt_pub", mqtt_manager_get_stack_min_free());
    cJSON_AddNumberToObject(stk, "httpd", (double)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));
    cJSON_AddItemToObject(r, "stack_min_free", stk);
    cJSON *crash = crash_info_to_json();
    if (crash) cJSON_AddItemToObject(r, "last_crash", crash);

    if (d.identity_valid) {
        cJSON_AddStringToObject(r, "serial", d.serial_number);
        cJSON_AddStringToObject(r, "model", d.machine_type);
    }
    if (d.device_state.valid) {
        cJSON_AddNumberToObject(r, "status", d.device_state.value);
        cJSON_AddStringToObject(r, "status_text", data_store_state_str(d.device_state.value));
    }
    if (d.active_power_w.valid) cJSON_AddNumberToObject(r, "pac", d.active_power_w.value);
    if (d.e_today_kwh.valid) cJSON_AddNumberToObject(r, "e_today", d.e_today_kwh.value);
    if (d.e_total_kwh.valid) cJSON_AddNumberToObject(r, "e_total", d.e_total_kwh.value);
    if (d.pv1_voltage_v.valid) cJSON_AddNumberToObject(r, "pv1_voltage", d.pv1_voltage_v.value);
    if (d.pv1_current_a.valid) cJSON_AddNumberToObject(r, "pv1_current", d.pv1_current_a.value);
    if (d.grid_voltage_v.valid) cJSON_AddNumberToObject(r, "grid_voltage", d.grid_voltage_v.value);
    if (d.grid_current_a.valid) cJSON_AddNumberToObject(r, "grid_current", d.grid_current_a.value);
    if (d.grid_freq_hz.valid) cJSON_AddNumberToObject(r, "grid_freq", d.grid_freq_hz.value);
    if (d.air_temp_c.valid) cJSON_AddNumberToObject(r, "temp", d.air_temp_c.value);
    if (d.error_code.valid) cJSON_AddNumberToObject(r, "error_code", d.error_code.value);
    if (d.warning_code.valid) cJSON_AddNumberToObject(r, "warning_code", d.warning_code.value);

    return send_json(req, r);
}

/* Config API */
static esp_err_t get_config_api_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, false)) return ESP_OK;

    gateway_config_t cfg;
    nvs_config_get(&cfg);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "dhcp", cfg.dhcp_enabled);
    cJSON_AddStringToObject(r, "ip", cfg.static_ip);
    cJSON_AddStringToObject(r, "mask", cfg.static_netmask);
    cJSON_AddStringToObject(r, "gw", cfg.static_gw);
    cJSON_AddStringToObject(r, "dns", cfg.static_dns);
    cJSON_AddStringToObject(r, "host", cfg.hostname);
    cJSON_AddNumberToObject(r, "baud", cfg.modbus_baud);
    cJSON_AddNumberToObject(r, "slave", cfg.modbus_slave_id);
    cJSON_AddNumberToObject(r, "interval", cfg.modbus_poll_interval_s);
    cJSON_AddBoolToObject(r, "word_hi", cfg.modbus_word_order_high_first);
    cJSON_AddBoolToObject(r, "uart_swap", cfg.uart_swap_pins);
    cJSON_AddNumberToObject(r, "mq_mode", cfg.mqtt_mode);
    cJSON_AddNumberToObject(r, "mq_port", cfg.mqtt_port);
    cJSON_AddStringToObject(r, "mq_user", cfg.mqtt_user);
    cJSON_AddStringToObject(r, "mq_base", cfg.mqtt_base_topic);
    cJSON_AddStringToObject(r, "mq_uri", cfg.mqtt_ext_uri);
    cJSON_AddNumberToObject(r, "log_lvl", cfg.log_level);
    cJSON_AddBoolToObject(r, "mtcp_en", cfg.mbtcp_enabled);
    cJSON_AddNumberToObject(r, "mtcp_port", cfg.mbtcp_port);
    cJSON_AddBoolToObject(r, "mtcp_wr", cfg.mbtcp_allow_write);
    cJSON_AddBoolToObject(r, "mtcp_cache", cfg.mbtcp_sleep_cache);
    cJSON_AddStringToObject(r, "mtcp_acl", cfg.mbtcp_allowlist);

    return send_json(req, r);
}

static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t max_len)
{
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(it)) {
        strncpy(dst, it->valuestring, max_len - 1);
        dst[max_len - 1] = '\0';
    }
}

static esp_err_t post_config_api_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, true)) return ESP_OK;
    cJSON *body = read_json_body(req);
    if (!body) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    }

    gateway_config_t cfg;
    nvs_config_get(&cfg);

    const cJSON *it;
    if (cJSON_IsBool(it = cJSON_GetObjectItem(body, "dhcp"))) cfg.dhcp_enabled = cJSON_IsTrue(it);
    copy_json_str(body, "ip", cfg.static_ip, sizeof(cfg.static_ip));
    copy_json_str(body, "mask", cfg.static_netmask, sizeof(cfg.static_netmask));
    copy_json_str(body, "gw", cfg.static_gw, sizeof(cfg.static_gw));
    copy_json_str(body, "dns", cfg.static_dns, sizeof(cfg.static_dns));
    copy_json_str(body, "host", cfg.hostname, sizeof(cfg.hostname));

    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "baud"))) cfg.modbus_baud = (uint32_t)it->valueint;
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "slave"))) cfg.modbus_slave_id = (uint8_t)it->valueint;
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "interval"))) cfg.modbus_poll_interval_s = (uint16_t)it->valueint;
    if (cJSON_IsBool(it = cJSON_GetObjectItem(body, "word_hi"))) cfg.modbus_word_order_high_first = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(body, "uart_swap"))) cfg.uart_swap_pins = cJSON_IsTrue(it);

    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "mq_mode"))) cfg.mqtt_mode = (mqtt_mode_t)it->valueint;
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "mq_port"))) cfg.mqtt_port = (uint16_t)it->valueint;
    copy_json_str(body, "mq_user", cfg.mqtt_user, sizeof(cfg.mqtt_user));
    it = cJSON_GetObjectItem(body, "mq_pass");
    if (cJSON_IsString(it) && it->valuestring[0] != '\0') {
        strncpy(cfg.mqtt_pass, it->valuestring, sizeof(cfg.mqtt_pass) - 1);
        cfg.mqtt_pass[sizeof(cfg.mqtt_pass) - 1] = '\0';
    }
    copy_json_str(body, "mq_base", cfg.mqtt_base_topic, sizeof(cfg.mqtt_base_topic));
    copy_json_str(body, "mq_uri", cfg.mqtt_ext_uri, sizeof(cfg.mqtt_ext_uri));
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "log_lvl"))) cfg.log_level = (uint8_t)it->valueint;
    if (cJSON_IsBool(it = cJSON_GetObjectItem(body, "mtcp_en"))) cfg.mbtcp_enabled = cJSON_IsTrue(it);
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(body, "mtcp_port"))) {
        int p = it->valueint;
        if (p >= 1 && p <= 65535) cfg.mbtcp_port = (uint16_t)p;
    }
    if (cJSON_IsBool(it = cJSON_GetObjectItem(body, "mtcp_wr"))) cfg.mbtcp_allow_write = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(body, "mtcp_cache"))) cfg.mbtcp_sleep_cache = cJSON_IsTrue(it);
    copy_json_str(body, "mtcp_acl", cfg.mbtcp_allowlist, sizeof(cfg.mbtcp_allowlist));

    cJSON_Delete(body);

    esp_err_t err = nvs_config_save(&cfg);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Save failed");
    }

    /* Apply runtime changes immediately without reboot */
    log_ringbuf_set_level((esp_log_level_t)cfg.log_level);
    modbus_rtu_reconfigure(cfg.modbus_baud, cfg.uart_swap_pins);
    modbus_tcp_server_reload();
    mqtt_manager_reload();

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* Diagnostics APIs */
static esp_err_t post_diag_read_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, true)) return ESP_OK;
    cJSON *body = read_json_body(req);
    if (!body) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");

    uint16_t reg = (uint16_t)cJSON_GetObjectItem(body, "reg")->valueint;
    uint16_t cnt = (uint16_t)cJSON_GetObjectItem(body, "cnt")->valueint;
    uint8_t fc = (uint8_t)cJSON_GetObjectItem(body, "fc")->valueint;
    cJSON_Delete(body);

    if (fc != 0x04 && fc != 0x03) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Only FC 0x04 or 0x03 allowed");
    }

    modbus_diag_read_result_t res;
    if (modbus_rtu_diag_read(reg, cnt, fc, &res) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid range");
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", res.ok);
    cJSON_AddBoolToObject(r, "timeout", res.timeout);
    cJSON_AddBoolToObject(r, "crc_error", res.crc_error);
    cJSON_AddNumberToObject(r, "exception", res.exception_code);

    if (res.ok) {
        cJSON *arr = cJSON_CreateArray();
        for (uint16_t i = 0; i < res.count; i++) {
            cJSON *item = cJSON_CreateObject();
            char hex[8];
            snprintf(hex, sizeof(hex), "0x%04X", res.values[i]);
            cJSON_AddNumberToObject(item, "reg", reg + i);
            cJSON_AddStringToObject(item, "hex", hex);
            cJSON_AddNumberToObject(item, "dec", res.values[i]);
            cJSON_AddItemToArray(arr, item);
        }
        cJSON_AddItemToObject(r, "registers", arr);
    }
    return send_json(req, r);
}

static esp_err_t post_diag_autoscan_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, true)) return ESP_OK;

    esp_err_t err = modbus_rtu_autoscan_start();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "started", err == ESP_OK);
    cJSON_AddBoolToObject(r, "running", true);
    return send_json(req, r);
}

static esp_err_t get_diag_autoscan_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, false)) return ESP_OK;

    modbus_autoscan_status_t st;
    modbus_rtu_autoscan_get_status(&st);

    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "running", st.running);
    cJSON_AddBoolToObject(r, "done", st.done);
    cJSON_AddNumberToObject(r, "baud", st.current_baud);
    cJSON_AddBoolToObject(r, "swap", st.current_swap);
    cJSON_AddNumberToObject(r, "ids_scanned", st.ids_scanned);
    cJSON_AddNumberToObject(r, "pass", st.pass_index);
    cJSON_AddNumberToObject(r, "total_passes", st.total_passes);

    if (st.done) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddBoolToObject(res, "found", st.result.found);
        if (st.result.found) {
            cJSON_AddNumberToObject(res, "slave_id", st.result.slave_id);
            cJSON_AddNumberToObject(res, "baudrate", st.result.baudrate);
            cJSON_AddBoolToObject(res, "uart_swap_pins", st.result.uart_swap_pins);
            char hex[8];
            snprintf(hex, sizeof(hex), "0x%04X", st.result.reg_31001_raw);
            cJSON_AddStringToObject(res, "reg_31001_hex", hex);
        }
        cJSON_AddItemToObject(r, "result", res);
    }
    return send_json(req, r);
}

static esp_err_t get_logs_api_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, false)) return ESP_OK;
    cJSON *arr = log_ringbuf_to_json();
    return send_json(req, arr);
}

/* OTA & Reboot */
static esp_err_t post_ota_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, true)) return ESP_OK;

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
    }

    esp_ota_handle_t ota_handle = 0;
    size_t ota_size = (req->content_len > 0) ? (size_t)req->content_len : OTA_WITH_SEQUENTIAL_WRITES;
    esp_err_t err = esp_ota_begin(update_part, ota_size, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
    }

    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota_handle);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }

    int remaining = req->content_len;
    while (remaining > 0) {
        int to_read = (remaining > 4096) ? 4096 : remaining;
        int r = httpd_req_recv(req, buf, to_read);
        if (r <= 0) {
            free(buf);
            esp_ota_abort(ota_handle);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA recv error");
        }
        err = esp_ota_write(ota_handle, buf, (size_t)r);
        if (err != ESP_OK) {
            free(buf);
            esp_ota_abort(ota_handle);
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write error");
        }
        remaining -= r;
    }
    free(buf);

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK || esp_ota_set_boot_partition(update_part) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA finalize failed");
    }

    ESP_LOGI(TAG, "OTA update written to %s, rebooting...", update_part->label);
    httpd_resp_sendstr(req, "OTA erfolgreich! Gerät startet neu...");
    vTaskDelay(pdMS_TO_TICKS(500));
    eth_phy_power_off();
    esp_restart();
    return ESP_OK;
}

static esp_err_t post_reboot_handler(httpd_req_t *req)
{
    if (!require_api_auth(req, true)) return ESP_OK;
    httpd_resp_sendstr(req, "{\"ok\":true}");
    vTaskDelay(pdMS_TO_TICKS(300));
    eth_phy_power_off();
    esp_restart();
    return ESP_OK;
}

esp_err_t http_server_start(void)
{
    memset(s_sessions, 0, sizeof(s_sessions));

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_open_sockets = HTTP_MAX_OPEN_SOCKETS;
    cfg.max_uri_handlers = 24;
    cfg.stack_size = 8192;
    cfg.lru_purge_enable = true;
    cfg.keep_alive_enable = true;
    cfg.keep_alive_idle = 5;
    cfg.keep_alive_interval = 5;
    cfg.keep_alive_count = 3;

    httpd_handle_t srv = NULL;
    esp_err_t err = httpd_start(&srv, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %s", esp_err_to_name(err));
        return err;
    }
    s_srv = srv;

    const httpd_uri_t uris[] = {
        { "/",                   HTTP_GET,  get_root_handler,          NULL },
        { "/config",             HTTP_GET,  get_config_page_handler,   NULL },
        { "/diag",               HTTP_GET,  get_diag_page_handler,     NULL },
        { "/ota",                HTTP_GET,  get_ota_page_handler,      NULL },
        { "/login",              HTTP_GET,  get_login_handler,         NULL },
        { "/setup",              HTTP_GET,  get_setup_handler,         NULL },
        { "/api/setup_password", HTTP_POST, post_setup_password_handler, NULL },
        { "/api/login",          HTTP_POST, post_login_handler,        NULL },
        { "/api/logout",         HTTP_POST, post_logout_handler,       NULL },
        { "/api/password",       HTTP_POST, post_password_handler,     NULL },
        { "/api/status",         HTTP_GET,  get_status_api_handler,    NULL },
        { "/api/config",         HTTP_GET,  get_config_api_handler,    NULL },
        { "/api/config",         HTTP_POST, post_config_api_handler,   NULL },
        { "/api/diag/read",      HTTP_POST, post_diag_read_handler,    NULL },
        { "/api/diag/autoscan",  HTTP_POST, post_diag_autoscan_handler,NULL },
        { "/api/diag/autoscan",  HTTP_GET,  get_diag_autoscan_handler, NULL },
        { "/api/logs",           HTTP_GET,  get_logs_api_handler,      NULL },
        { "/api/ota",            HTTP_POST, post_ota_handler,          NULL },
        { "/api/reboot",         HTTP_POST, post_reboot_handler,       NULL },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }

    ESP_LOGI(TAG, "HTTP server started on port %u", cfg.server_port);
    return ESP_OK;
}
