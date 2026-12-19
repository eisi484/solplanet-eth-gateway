#include "modbus_tcp_server.h"
#include "config.h"
#include "nvs_config.h"
#include "data_store.h"
#include "modbus_rtu_reader.h"

#include <string.h>
#include <errno.h>
#include <arpa/inet.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "modbus_tcp";

typedef struct {
    int sock;
    bool active;
    char ip_str[16];
    int64_t last_rx_ms;
    uint8_t rx_buf[264];
    size_t rx_len;
} mbtcp_client_t;

typedef struct {
    bool enabled;
    uint16_t port;
    bool allow_write;
    bool sleep_cache;
    uint8_t slave_id;
    char allowlist[MODBUS_TCP_ALLOWLIST_LEN];
} mbtcp_runtime_cfg_t;

static mbtcp_client_t s_clients[MODBUS_TCP_MAX_CLIENTS];
static mbtcp_runtime_cfg_t s_rt_cfg;
static uint8_t s_resp_pdu[256];
static uint8_t s_tx_frame[264];
static TaskHandle_t s_task = NULL;
static int s_listen_sock = -1;
static volatile bool s_reload_requested = true;
static uint16_t s_bound_port = 0;

static void load_runtime_cfg(void)
{
    static gateway_config_t s_tmp_cfg;
    nvs_config_get(&s_tmp_cfg);
    s_rt_cfg.enabled = s_tmp_cfg.mbtcp_enabled;
    s_rt_cfg.port = s_tmp_cfg.mbtcp_port;
    s_rt_cfg.allow_write = s_tmp_cfg.mbtcp_allow_write;
    s_rt_cfg.sleep_cache = s_tmp_cfg.mbtcp_sleep_cache;
    s_rt_cfg.slave_id = s_tmp_cfg.modbus_slave_id;
    strncpy(s_rt_cfg.allowlist, s_tmp_cfg.mbtcp_allowlist, sizeof(s_rt_cfg.allowlist) - 1);
    s_rt_cfg.allowlist[sizeof(s_rt_cfg.allowlist) - 1] = '\0';
}

static bool is_ip_allowed(const char *allowlist, const char *client_ip)
{
    if (!allowlist || allowlist[0] == '\0') {
        return true; /* Empty allowlist = all allowed */
    }
    char buf[MODBUS_TCP_ALLOWLIST_LEN];
    strncpy(buf, allowlist, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *saveptr = NULL;
    char *tok = strtok_r(buf, ",", &saveptr);
    bool any_entry = false;
    while (tok != NULL) {
        while (*tok == ' ' || *tok == '\t') tok++;
        size_t len = strlen(tok);
        while (len > 0 && (tok[len - 1] == ' ' || tok[len - 1] == '\t')) {
            tok[--len] = '\0';
        }
        if (len > 0) {
            any_entry = true;
            if (strcmp(tok, client_ip) == 0) {
                return true;
            }
        }
        tok = strtok_r(NULL, ",", &saveptr);
    }
    return !any_entry;
}

static bool send_all_timeout(int sock, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int r = send(sock, data + sent, len - sent, 0);
        if (r <= 0) {
            return false;
        }
        sent += (size_t)r;
    }
    return true;
}

static void send_mbap_response(int sock, uint16_t tx_id, uint8_t unit_id,
                               const uint8_t *pdu, size_t pdu_len)
{
    if (7 + pdu_len > sizeof(s_tx_frame)) return;
    uint16_t mbap_len = (uint16_t)(1 + pdu_len);

    s_tx_frame[0] = (uint8_t)(tx_id >> 8);
    s_tx_frame[1] = (uint8_t)(tx_id & 0xFF);
    s_tx_frame[2] = 0x00;
    s_tx_frame[3] = 0x00;
    s_tx_frame[4] = (uint8_t)(mbap_len >> 8);
    s_tx_frame[5] = (uint8_t)(mbap_len & 0xFF);
    s_tx_frame[6] = unit_id;
    memcpy(&s_tx_frame[7], pdu, pdu_len);

    send_all_timeout(sock, s_tx_frame, 7 + pdu_len);
}

static void send_mbap_exception(int sock, uint16_t tx_id, uint8_t unit_id,
                                uint8_t fc, uint8_t exc_code)
{
    uint8_t pdu[2] = { (uint8_t)(fc | 0x80), exc_code };
    send_mbap_response(sock, tx_id, unit_id, pdu, sizeof(pdu));
}

static void close_client(mbtcp_client_t *c, const char *reason)
{
    if (!c->active) return;
    if (c->sock >= 0) {
        close(c->sock);
        c->sock = -1;
    }
    ESP_LOGI(TAG, "Client disconnected: %s (%s)", c->ip_str, reason ? reason : "closed");
    c->active = false;
    c->rx_len = 0;
}

static void close_all_sockets(void)
{
    for (int i = 0; i < MODBUS_TCP_MAX_CLIENTS; i++) {
        close_client(&s_clients[i], "server reload");
    }
    if (s_listen_sock >= 0) {
        close(s_listen_sock);
        s_listen_sock = -1;
    }
    s_bound_port = 0;
}

static uint8_t count_active_clients(void)
{
    uint8_t cnt = 0;
    for (int i = 0; i < MODBUS_TCP_MAX_CLIENTS; i++) {
        if (s_clients[i].active) cnt++;
    }
    return cnt;
}

static bool handle_mbap_frame(mbtcp_client_t *c, const uint8_t *frame, size_t frame_len)
{
    if (frame_len < 8) return false;

    uint16_t tx_id = (uint16_t)((frame[0] << 8) | frame[1]);
    uint16_t proto_id = (uint16_t)((frame[2] << 8) | frame[3]);
    if (proto_id != 0x0000) {
        ESP_LOGW(TAG, "Invalid MBAP protocol ID 0x%04X from %s", proto_id, c->ip_str);
        return false;
    }

    uint8_t unit_id = frame[6];
    const uint8_t *req_pdu = &frame[7];
    size_t req_pdu_len = frame_len - 7;
    uint8_t fc = req_pdu[0];

    /* Function code check */
    bool is_read = (fc == 0x03 || fc == 0x04);
    bool is_write = (fc == 0x05 || fc == 0x06 || fc == 0x0F || fc == 0x10);
    if (!is_read && !(is_write && s_rt_cfg.allow_write)) {
        ESP_LOGW(TAG, "Rejected FC 0x%02X from %s (write_allow=%d)",
                 fc, c->ip_str, s_rt_cfg.allow_write ? 1 : 0);
        data_store_inc_mbtcp_stats(true, false, false, 0);
        send_mbap_exception(c->sock, tx_id, unit_id, fc, 0x01); /* Illegal Function */
        return true;
    }

    /* Unit ID check: 0, 1, 255, or configured slave ID -> forward to configured slave ID */
    if (unit_id != 0 && unit_id != 1 && unit_id != 255 && unit_id != s_rt_cfg.slave_id) {
        ESP_LOGW(TAG, "Rejected Unit-ID %u from %s", unit_id, c->ip_str);
        data_store_inc_mbtcp_stats(true, false, false, 0);
        send_mbap_exception(c->sock, tx_id, unit_id, fc, 0x0A); /* Gateway Path Unavailable */
        return true;
    }

    size_t resp_pdu_len = 0;

    /* Sleep-mode cache: if inverter is offline and FC 0x04 is fully within cached blocks */
    if (fc == 0x04 && req_pdu_len == 5 && s_rt_cfg.sleep_cache) {
        if (!data_store_is_inverter_online()) {
            uint16_t addr = (uint16_t)((req_pdu[1] << 8) | req_pdu[2]);
            uint16_t cnt = (uint16_t)((req_pdu[3] << 8) | req_pdu[4]);
            if (modbus_rtu_cache_read_fc04(addr, cnt, s_resp_pdu, sizeof(s_resp_pdu), &resp_pdu_len)) {
                data_store_inc_mbtcp_cache();
                send_mbap_response(c->sock, tx_id, unit_id, s_resp_pdu, resp_pdu_len);
            } else {
                data_store_inc_mbtcp_stats(false, true, false, 0);
                send_mbap_exception(c->sock, tx_id, unit_id, fc, 0x0B);
            }
            return true;
        }
    }

    uint8_t retries = 0;
    mb_raw_status_t st = modbus_rtu_raw_pdu(s_rt_cfg.slave_id,
                                            req_pdu, req_pdu_len,
                                            s_resp_pdu, sizeof(s_resp_pdu),
                                            &resp_pdu_len, &retries);

    if (st == MB_RAW_OK || st == MB_RAW_EXCEPTION) {
        data_store_inc_mbtcp_stats(false, false, false, retries);
        send_mbap_response(c->sock, tx_id, unit_id, s_resp_pdu, resp_pdu_len);
    } else if (st == MB_RAW_BUSY) {
        ESP_LOGW(TAG, "Rejected TCP request from %s: auto-scan busy (0x06)", c->ip_str);
        data_store_inc_mbtcp_stats(true, false, false, retries);
        send_mbap_exception(c->sock, tx_id, unit_id, fc, 0x06); /* Slave Device Busy */
    } else if (st == MB_RAW_TIMEOUT) {
        data_store_inc_mbtcp_stats(false, true, false, retries);
        send_mbap_exception(c->sock, tx_id, unit_id, fc, 0x0B); /* Gateway Target Failed to Respond */
    } else {
        /* MB_RAW_FRAME_ERR: count in mbtcp_frame_errors, NOT mbtcp_req_rejected */
        data_store_inc_mbtcp_stats(false, false, true, retries);
        send_mbap_exception(c->sock, tx_id, unit_id, fc, 0x0B);
    }

    return true;
}

static void process_client_rx(mbtcp_client_t *c)
{
    while (c->active && c->rx_len >= 7) {
        uint16_t mbap_len = (uint16_t)((c->rx_buf[4] << 8) | c->rx_buf[5]);
        if (mbap_len < 2 || mbap_len > 254) {
            close_client(c, "invalid MBAP length");
            return;
        }
        size_t total_len = 6 + (size_t)mbap_len;
        if (total_len > sizeof(c->rx_buf)) {
            close_client(c, "frame too large");
            return;
        }
        if (c->rx_len < total_len) {
            return; /* Wait for remaining bytes */
        }

        bool keep = handle_mbap_frame(c, c->rx_buf, total_len);
        if (!keep) {
            close_client(c, "protocol error");
            return;
        }

        size_t leftover = c->rx_len - total_len;
        if (leftover > 0) {
            memmove(c->rx_buf, c->rx_buf + total_len, leftover);
        }
        c->rx_len = leftover;
    }
}

static bool open_listen_socket(uint16_t port)
{
    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        return false;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind(port=%u) failed: errno=%d", port, errno);
        close(sock);
        return false;
    }
    if (listen(sock, MODBUS_TCP_MAX_CLIENTS) != 0) {
        ESP_LOGE(TAG, "listen() failed: errno=%d", errno);
        close(sock);
        return false;
    }

    s_listen_sock = sock;
    s_bound_port = port;
    ESP_LOGI(TAG, "Modbus-TCP server listening on port %u", port);
    return true;
}

static void modbus_tcp_task(void *arg)
{
    (void)arg;
    memset(s_clients, 0, sizeof(s_clients));
    for (int i = 0; i < MODBUS_TCP_MAX_CLIENTS; i++) {
        s_clients[i].sock = -1;
    }

    while (1) {
        if (s_reload_requested) {
            s_reload_requested = false;
            load_runtime_cfg();
            if (!s_rt_cfg.enabled || s_rt_cfg.port != s_bound_port) {
                close_all_sockets();
            }
        }

        if (!s_rt_cfg.enabled) {
            if (s_listen_sock >= 0) {
                close_all_sockets();
            }
            data_store_set_mbtcp_status(false, 0);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }

        if (s_listen_sock < 0) {
            uint16_t port = (s_rt_cfg.port > 0) ? s_rt_cfg.port : MODBUS_TCP_PORT_DEFAULT;
            if (!open_listen_socket(port)) {
                data_store_set_mbtcp_status(false, 0);
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s_listen_sock, &rfds);
        int max_fd = s_listen_sock;

        for (int i = 0; i < MODBUS_TCP_MAX_CLIENTS; i++) {
            if (s_clients[i].active && s_clients[i].sock >= 0) {
                FD_SET(s_clients[i].sock, &rfds);
                if (s_clients[i].sock > max_fd) {
                    max_fd = s_clients[i].sock;
                }
            }
        }

        struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
        int sel = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        int64_t now_ms = esp_timer_get_time() / 1000;

        if (sel > 0 && FD_ISSET(s_listen_sock, &rfds)) {
            struct sockaddr_in cli_addr;
            socklen_t clen = sizeof(cli_addr);
            int csock = accept(s_listen_sock, (struct sockaddr *)&cli_addr, &clen);
            if (csock >= 0) {
                char ip_str[16] = {0};
                inet_ntoa_r(cli_addr.sin_addr, ip_str, sizeof(ip_str));

                if (!is_ip_allowed(s_rt_cfg.allowlist, ip_str)) {
                    ESP_LOGW(TAG, "Rejected Modbus-TCP client %s (not in allowlist)", ip_str);
                    data_store_inc_mbtcp_stats(true, false, false, 0);
                    close(csock);
                } else {
                    int free_idx = -1;
                    for (int i = 0; i < MODBUS_TCP_MAX_CLIENTS; i++) {
                        if (!s_clients[i].active) {
                            free_idx = i;
                            break;
                        }
                    }
                    if (free_idx >= 0) {
                        struct timeval snd_to = { .tv_sec = 2, .tv_usec = 0 };
                        setsockopt(csock, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

                        memset(&s_clients[free_idx], 0, sizeof(s_clients[free_idx]));
                        s_clients[free_idx].sock = csock;
                        s_clients[free_idx].active = true;
                        strncpy(s_clients[free_idx].ip_str, ip_str,
                                sizeof(s_clients[free_idx].ip_str) - 1);
                        s_clients[free_idx].last_rx_ms = now_ms;
                        ESP_LOGI(TAG, "Client connected: %s", ip_str);
                    } else {
                        ESP_LOGW(TAG, "Max Modbus-TCP clients (%d) reached, rejecting %s",
                                 MODBUS_TCP_MAX_CLIENTS, ip_str);
                        data_store_inc_mbtcp_stats(true, false, false, 0);
                        close(csock);
                    }
                }
            }
        }

        for (int i = 0; i < MODBUS_TCP_MAX_CLIENTS; i++) {
            mbtcp_client_t *c = &s_clients[i];
            if (!c->active || c->sock < 0) continue;

            if (sel > 0 && FD_ISSET(c->sock, &rfds)) {
                size_t space = sizeof(c->rx_buf) - c->rx_len;
                if (space == 0) {
                    close_client(c, "rx buffer full");
                    continue;
                }
                int r = recv(c->sock, c->rx_buf + c->rx_len, space, 0);
                if (r <= 0) {
                    close_client(c, (r == 0) ? "peer closed" : "recv error");
                    continue;
                }
                c->rx_len += (size_t)r;
                c->last_rx_ms = now_ms;
                process_client_rx(c);
            } else if ((now_ms - c->last_rx_ms) > MODBUS_TCP_IDLE_TIMEOUT_MS) {
                close_client(c, "idle timeout");
            }
        }

        data_store_set_mbtcp_status(true, count_active_clients());
    }
}

esp_err_t modbus_tcp_server_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    /* Priority 4 (< modbus_poll_task priority 5) so internal 10s polling is never starved */
    BaseType_t ok = xTaskCreate(modbus_tcp_task, "modbus_tcp", 8192, NULL, 4, &s_task);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

void modbus_tcp_server_reload(void)
{
    s_reload_requested = true;
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

uint32_t modbus_tcp_get_stack_min_free(void)
{
    if (!s_task) return 0;
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_task) * sizeof(StackType_t));
}
