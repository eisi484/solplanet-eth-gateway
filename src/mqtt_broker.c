#include "mqtt_broker.h"
#include "config.h"
#include "nvs_config.h"
#include "data_store.h"

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"

static const char *TAG = "mqtt_broker";

/* MQTT packet types */
#define MQTT_PKT_CONNECT     1
#define MQTT_PKT_CONNACK     2
#define MQTT_PKT_PUBLISH     3
#define MQTT_PKT_PUBACK      4
#define MQTT_PKT_SUBSCRIBE   8
#define MQTT_PKT_SUBACK      9
#define MQTT_PKT_UNSUBSCRIBE 10
#define MQTT_PKT_UNSUBACK    11
#define MQTT_PKT_PINGREQ     12
#define MQTT_PKT_PINGRESP    13
#define MQTT_PKT_DISCONNECT  14

typedef struct {
    bool in_use;
    char topic[MQTT_BROKER_MAX_TOPIC_LEN];
    uint8_t payload[MQTT_BROKER_MAX_PAYLOAD_LEN];
    size_t len;
} retained_entry_t;

typedef struct {
    int sock;
    bool active;
    bool connected;
    char client_id[64];
    uint16_t keepalive_s;
    int64_t last_rx_ms;

    /* Last Will and Testament */
    bool has_will;
    bool will_retain;
    uint8_t will_qos;
    char will_topic[MQTT_BROKER_MAX_TOPIC_LEN];
    uint8_t will_payload[MQTT_BROKER_MAX_PAYLOAD_LEN];
    size_t will_len;

    /* Subscriptions */
    char subs[MQTT_BROKER_MAX_SUBS_PER_CLIENT][MQTT_BROKER_MAX_TOPIC_LEN];
    bool sub_used[MQTT_BROKER_MAX_SUBS_PER_CLIENT];

    /* Partial RX buffer */
    uint8_t rx_buf[256 + MQTT_BROKER_MAX_TOPIC_LEN + MQTT_BROKER_MAX_PAYLOAD_LEN];
    size_t rx_len;
} mqtt_client_t;

static mqtt_client_t s_clients[MQTT_BROKER_MAX_CLIENTS];
static retained_entry_t s_retained[MQTT_BROKER_MAX_RETAINED];
static SemaphoreHandle_t s_mutex = NULL;
static TaskHandle_t s_task = NULL;
static int s_listen_sock = -1;
static volatile bool s_running = false;
static uint16_t s_port = MQTT_BROKER_PORT_DEFAULT;

bool mqtt_topic_matches(const char *filter, const char *topic)
{
    if (!filter || !topic || filter[0] == '\0' || topic[0] == '\0') {
        return false;
    }
    /* MQTT 3.1.1: '#' or '+' at start must not match '$'-prefixed topics */
    if (topic[0] == '$' && (filter[0] == '#' || filter[0] == '+')) {
        return false;
    }

    const char *f = filter;
    const char *t = topic;

    while (*f != '\0') {
        if (*f == '#') {
            /* '#' must be the last character in the filter */
            return (f[1] == '\0');
        }

        if (*f == '+') {
            /* Advance topic to next '/' or end */
            while (*t != '\0' && *t != '/') {
                t++;
            }
            f++;
            if (*f == '/') {
                if (*t == '\0') {
                    /* Special case: "a/+/#" matches "a/b" */
                    if (f[1] == '#' && f[2] == '\0') {
                        return true;
                    }
                    return false;
                }
                f++;
                t++;
            } else if (*f == '\0') {
                return (*t == '\0');
            } else {
                return false;
            }
            continue;
        }

        /* Literal segment comparison */
        while (*f != '\0' && *f != '/' && *t != '\0' && *t != '/') {
            if (*f != *t) {
                return false;
            }
            f++;
            t++;
        }

        if ((*f == '\0' || *f == '/') && (*t == '\0' || *t == '/')) {
            if (*f == '/' && *t == '\0') {
                /* "a/#" matches "a" */
                return (f[1] == '#' && f[2] == '\0');
            }
            if (*f == '/' && *t == '/') {
                f++;
                t++;
            } else if (*f == '\0' && *t == '\0') {
                return true;
            } else {
                return false;
            }
        } else {
            return false;
        }
    }

    return (*t == '\0');
}

static size_t encode_remaining_len(uint8_t *out, size_t len)
{
    size_t idx = 0;
    do {
        uint8_t encoded = (uint8_t)(len % 128);
        len /= 128;
        if (len > 0) {
            encoded |= 0x80;
        }
        out[idx++] = encoded;
    } while (len > 0 && idx < 4);
    return idx;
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

static void send_connack(int sock, uint8_t rc)
{
    uint8_t pkt[4] = { (MQTT_PKT_CONNACK << 4), 2, 0, rc };
    send_all_timeout(sock, pkt, sizeof(pkt));
}

static void send_publish_to_client(mqtt_client_t *c, const char *topic,
                                   const uint8_t *payload, size_t len, bool retain)
{
    if (!c->active || !c->connected || c->sock < 0) return;

    size_t tlen = strlen(topic);
    size_t rem_len = 2 + tlen + len;
    uint8_t hdr[8];
    hdr[0] = (uint8_t)((MQTT_PKT_PUBLISH << 4) | (retain ? 0x01 : 0x00));
    size_t rlen_bytes = encode_remaining_len(&hdr[1], rem_len);

    /* Send header + topic len + topic + payload */
    uint8_t tlen_be[2] = { (uint8_t)(tlen >> 8), (uint8_t)(tlen & 0xFF) };

    bool ok = send_all_timeout(c->sock, hdr, 1 + rlen_bytes) &&
              send_all_timeout(c->sock, tlen_be, 2) &&
              send_all_timeout(c->sock, (const uint8_t *)topic, tlen) &&
              (len == 0 || send_all_timeout(c->sock, payload, len));

    if (!ok) {
        ESP_LOGW(TAG, "Send timeout/error to client '%s', closing", c->client_id);
        close(c->sock);
        c->sock = -1;
        c->active = false;
        c->connected = false;
    }
}

static void store_retained_locked(const char *topic, const uint8_t *payload, size_t len)
{
    if (strlen(topic) >= MQTT_BROKER_MAX_TOPIC_LEN || len > MQTT_BROKER_MAX_PAYLOAD_LEN) {
        return;
    }

    int empty_idx = -1;
    for (int i = 0; i < MQTT_BROKER_MAX_RETAINED; i++) {
        if (s_retained[i].in_use && strcmp(s_retained[i].topic, topic) == 0) {
            if (len == 0) {
                /* Empty retained payload deletes the entry */
                s_retained[i].in_use = false;
                s_retained[i].len = 0;
            } else {
                memcpy(s_retained[i].payload, payload, len);
                s_retained[i].len = len;
            }
            return;
        }
        if (!s_retained[i].in_use && empty_idx < 0) {
            empty_idx = i;
        }
    }

    if (len == 0) {
        return;
    }

    int target = (empty_idx >= 0) ? empty_idx : 0;
    s_retained[target].in_use = true;
    strncpy(s_retained[target].topic, topic, MQTT_BROKER_MAX_TOPIC_LEN - 1);
    s_retained[target].topic[MQTT_BROKER_MAX_TOPIC_LEN - 1] = '\0';
    memcpy(s_retained[target].payload, payload, len);
    s_retained[target].len = len;
}

static void dispatch_publish_locked(const char *topic, const uint8_t *payload,
                                    size_t len, bool retain)
{
    if (retain) {
        store_retained_locked(topic, payload, len);
    }

    for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) {
        mqtt_client_t *c = &s_clients[i];
        if (!c->active || !c->connected) continue;
        for (int s = 0; s < MQTT_BROKER_MAX_SUBS_PER_CLIENT; s++) {
            if (c->sub_used[s] && mqtt_topic_matches(c->subs[s], topic)) {
                send_publish_to_client(c, topic, payload, len, false);
                break;
            }
        }
    }
}

static void close_client_locked(mqtt_client_t *c, bool publish_will)
{
    if (!c->active) return;

    bool had_will = publish_will && c->connected && c->has_will && c->will_topic[0] != '\0';
    char will_topic[MQTT_BROKER_MAX_TOPIC_LEN];
    uint8_t will_payload[MQTT_BROKER_MAX_PAYLOAD_LEN];
    size_t will_len = c->will_len;
    bool will_retain = c->will_retain;

    if (had_will) {
        strncpy(will_topic, c->will_topic, sizeof(will_topic) - 1);
        will_topic[sizeof(will_topic) - 1] = '\0';
        if (will_len > 0) {
            memcpy(will_payload, c->will_payload, will_len);
        }
    }

    if (c->sock >= 0) {
        close(c->sock);
    }
    memset(c, 0, sizeof(*c));
    c->sock = -1;

    if (had_will) {
        ESP_LOGI(TAG, "Publishing LWT for '%s' on topic '%s'", c->client_id, will_topic);
        dispatch_publish_locked(will_topic, will_payload, will_len, will_retain);
    }
}

static bool read_utf8_str(const uint8_t *buf, size_t buf_len, size_t *pos,
                          char *out, size_t out_size)
{
    if (*pos + 2 > buf_len) return false;
    uint16_t slen = (uint16_t)((buf[*pos] << 8) | buf[*pos + 1]);
    *pos += 2;
    if (*pos + slen > buf_len) return false;
    size_t copy_len = (slen < out_size - 1) ? slen : (out_size - 1);
    memcpy(out, buf + *pos, copy_len);
    out[copy_len] = '\0';
    *pos += slen;
    return true;
}

static bool read_bin_str(const uint8_t *buf, size_t buf_len, size_t *pos,
                         uint8_t *out, size_t out_max, size_t *out_len)
{
    if (*pos + 2 > buf_len) return false;
    uint16_t slen = (uint16_t)((buf[*pos] << 8) | buf[*pos + 1]);
    *pos += 2;
    if (*pos + slen > buf_len) return false;
    size_t copy_len = (slen <= out_max) ? slen : out_max;
    if (copy_len > 0) {
        memcpy(out, buf + *pos, copy_len);
    }
    *out_len = copy_len;
    *pos += slen;
    return true;
}

static bool handle_connect_locked(mqtt_client_t *c, const uint8_t *pkt, size_t pkt_len)
{
    if (c->connected) {
        /* Second CONNECT is a protocol violation */
        return false;
    }

    size_t pos = 0;
    char proto[16];
    if (!read_utf8_str(pkt, pkt_len, &pos, proto, sizeof(proto))) {
        return false;
    }
    if (pos + 4 > pkt_len) return false;
    uint8_t proto_lvl = pkt[pos++];
    uint8_t flags = pkt[pos++];
    uint16_t keepalive = (uint16_t)((pkt[pos] << 8) | pkt[pos + 1]);
    pos += 2;

    if (strcmp(proto, "MQTT") != 0 && strcmp(proto, "MQIsdp") != 0) {
        send_connack(c->sock, 0x01);
        return false;
    }
    (void)proto_lvl;

    if (!read_utf8_str(pkt, pkt_len, &pos, c->client_id, sizeof(c->client_id))) {
        return false;
    }

    bool will_flag = (flags & 0x04) != 0;
    c->will_qos = (uint8_t)((flags >> 3) & 0x03);
    c->will_retain = (flags & 0x20) != 0;
    c->has_will = false;

    if (will_flag) {
        if (!read_utf8_str(pkt, pkt_len, &pos, c->will_topic, sizeof(c->will_topic))) {
            return false;
        }
        if (!read_bin_str(pkt, pkt_len, &pos, c->will_payload,
                          sizeof(c->will_payload), &c->will_len)) {
            return false;
        }
        c->has_will = true;
    }

    char username[32] = {0};
    char password[64] = {0};
    bool has_user = (flags & 0x80) != 0;
    bool has_pass = (flags & 0x40) != 0;

    if (has_user && !read_utf8_str(pkt, pkt_len, &pos, username, sizeof(username))) {
        return false;
    }
    if (has_pass && !read_utf8_str(pkt, pkt_len, &pos, password, sizeof(password))) {
        return false;
    }

    gateway_config_t cfg;
    nvs_config_get(&cfg);
    if (cfg.mqtt_user[0] != '\0') {
        if (!has_user || strcmp(username, cfg.mqtt_user) != 0 ||
            (cfg.mqtt_pass[0] != '\0' && (!has_pass || strcmp(password, cfg.mqtt_pass) != 0))) {
            ESP_LOGW(TAG, "Auth failed for client '%s'", c->client_id);
            send_connack(c->sock, 0x04);
            return false;
        }
    }

    c->connected = true;
    c->keepalive_s = keepalive;
    send_connack(c->sock, 0x00);
    ESP_LOGI(TAG, "Client connected: '%s' (keepalive=%us, will=%d)",
             c->client_id, keepalive, c->has_will ? 1 : 0);
    return true;
}

static bool handle_packet_locked(mqtt_client_t *c, uint8_t hdr0, const uint8_t *body, size_t body_len)
{
    uint8_t pkt_type = (uint8_t)(hdr0 >> 4);

    if (pkt_type == MQTT_PKT_CONNECT) {
        return handle_connect_locked(c, body, body_len);
    }

    /* Enforce CONNECT before any other packet */
    if (!c->connected) {
        ESP_LOGW(TAG, "Protocol violation: packet type %u before CONNECT", pkt_type);
        return false;
    }

    switch (pkt_type) {
        case MQTT_PKT_PUBLISH: {
            uint8_t qos = (uint8_t)((hdr0 >> 1) & 0x03);
            bool retain = (hdr0 & 0x01) != 0;
            size_t pos = 0;
            char topic[MQTT_BROKER_MAX_TOPIC_LEN];
            if (!read_utf8_str(body, body_len, &pos, topic, sizeof(topic))) {
                return false;
            }
            if (qos > 0) {
                if (pos + 2 > body_len) return false;
                uint16_t pid = (uint16_t)((body[pos] << 8) | body[pos + 1]);
                pos += 2;
                if (qos == 1) {
                    uint8_t puback[4] = { (MQTT_PKT_PUBACK << 4), 2, (uint8_t)(pid >> 8), (uint8_t)(pid & 0xFF) };
                    send_all_timeout(c->sock, puback, sizeof(puback));
                }
            }
            size_t payload_len = body_len - pos;
            if (payload_len > MQTT_BROKER_MAX_PAYLOAD_LEN) {
                payload_len = MQTT_BROKER_MAX_PAYLOAD_LEN;
            }
            dispatch_publish_locked(topic, body + pos, payload_len, retain);
            return true;
        }

        case MQTT_PKT_SUBSCRIBE: {
            if (body_len < 2) return false;
            uint16_t pid = (uint16_t)((body[0] << 8) | body[1]);
            size_t pos = 2;

            uint8_t granted[MQTT_BROKER_MAX_SUBS_PER_CLIENT];
            const char *matched_filters[MQTT_BROKER_MAX_SUBS_PER_CLIENT];
            size_t gcount = 0;

            while (pos < body_len && gcount < MQTT_BROKER_MAX_SUBS_PER_CLIENT) {
                char filter[MQTT_BROKER_MAX_TOPIC_LEN];
                if (!read_utf8_str(body, body_len, &pos, filter, sizeof(filter))) {
                    return false;
                }
                if (pos >= body_len) return false;
                uint8_t req_qos = body[pos++];
                (void)req_qos;

                int slot = -1;
                for (int s = 0; s < MQTT_BROKER_MAX_SUBS_PER_CLIENT; s++) {
                    if (c->sub_used[s] && strcmp(c->subs[s], filter) == 0) {
                        slot = s;
                        break;
                    }
                    if (!c->sub_used[s] && slot < 0) {
                        slot = s;
                    }
                }
                if (slot >= 0) {
                    c->sub_used[slot] = true;
                    strncpy(c->subs[slot], filter, MQTT_BROKER_MAX_TOPIC_LEN - 1);
                    c->subs[slot][MQTT_BROKER_MAX_TOPIC_LEN - 1] = '\0';
                    matched_filters[gcount] = c->subs[slot];
                    granted[gcount++] = 0x00; /* Documented QoS 0 */
                } else {
                    matched_filters[gcount] = NULL;
                    granted[gcount++] = 0x80; /* Failure */
                }
            }

            uint8_t suback[4 + MQTT_BROKER_MAX_SUBS_PER_CLIENT];
            suback[0] = (MQTT_PKT_SUBACK << 4);
            suback[1] = (uint8_t)(2 + gcount);
            suback[2] = (uint8_t)(pid >> 8);
            suback[3] = (uint8_t)(pid & 0xFF);
            memcpy(&suback[4], granted, gcount);
            send_all_timeout(c->sock, suback, 4 + gcount);

            /* Immediately deliver matching retained messages AFTER SUBACK */
            for (size_t gi = 0; gi < gcount; gi++) {
                if (!matched_filters[gi]) continue;
                for (int r = 0; r < MQTT_BROKER_MAX_RETAINED; r++) {
                    if (s_retained[r].in_use && mqtt_topic_matches(matched_filters[gi], s_retained[r].topic)) {
                        send_publish_to_client(c, s_retained[r].topic,
                                               s_retained[r].payload, s_retained[r].len, true);
                    }
                }
            }
            return true;
        }

        case MQTT_PKT_UNSUBSCRIBE: {
            if (body_len < 2) return false;
            uint16_t pid = (uint16_t)((body[0] << 8) | body[1]);
            size_t pos = 2;
            while (pos < body_len) {
                char filter[MQTT_BROKER_MAX_TOPIC_LEN];
                if (!read_utf8_str(body, body_len, &pos, filter, sizeof(filter))) {
                    return false;
                }
                for (int s = 0; s < MQTT_BROKER_MAX_SUBS_PER_CLIENT; s++) {
                    if (c->sub_used[s] && strcmp(c->subs[s], filter) == 0) {
                        c->sub_used[s] = false;
                    }
                }
            }
            uint8_t unsuback[4] = { (MQTT_PKT_UNSUBACK << 4), 2, (uint8_t)(pid >> 8), (uint8_t)(pid & 0xFF) };
            send_all_timeout(c->sock, unsuback, sizeof(unsuback));
            return true;
        }

        case MQTT_PKT_PINGREQ: {
            uint8_t pingresp[2] = { (MQTT_PKT_PINGRESP << 4), 0 };
            send_all_timeout(c->sock, pingresp, sizeof(pingresp));
            return true;
        }

        case MQTT_PKT_DISCONNECT: {
            /* Clean disconnect: do not publish Will */
            c->has_will = false;
            return false;
        }

        default:
            return false;
    }
}

static void process_client_rx_locked(mqtt_client_t *c)
{
    while (c->active && c->rx_len >= 2) {
        size_t pos = 1;
        size_t rem_len = 0;
        size_t mult = 1;
        bool len_complete = false;

        while (pos < c->rx_len && pos <= 4) {
            uint8_t b = c->rx_buf[pos++];
            rem_len += (size_t)(b & 0x7F) * mult;
            if ((b & 0x80) == 0) {
                len_complete = true;
                break;
            }
            mult *= 128;
        }

        if (!len_complete) {
            if (pos > 4) {
                close_client_locked(c, true);
            }
            return;
        }

        size_t total_len = pos + rem_len;
        if (total_len > sizeof(c->rx_buf)) {
            close_client_locked(c, true);
            return;
        }
        if (c->rx_len < total_len) {
            return; /* Wait for more bytes */
        }

        bool keep = handle_packet_locked(c, c->rx_buf[0], &c->rx_buf[pos], rem_len);
        if (!keep) {
            close_client_locked(c, c->has_will);
            return;
        }

        size_t leftover = c->rx_len - total_len;
        if (leftover > 0) {
            memmove(c->rx_buf, c->rx_buf + total_len, leftover);
        }
        c->rx_len = leftover;
    }
}

static uint8_t count_connected_locked(void)
{
    uint8_t cnt = 0;
    for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) {
        if (s_clients[i].active && s_clients[i].connected) {
            cnt++;
        }
    }
    return cnt;
}

static void broker_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Embedded MQTT broker listening on port %u", s_port);

    while (s_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        int max_fd = s_listen_sock;
        if (s_listen_sock >= 0) {
            FD_SET(s_listen_sock, &rfds);
        }

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) {
            if (s_clients[i].active && s_clients[i].sock >= 0) {
                FD_SET(s_clients[i].sock, &rfds);
                if (s_clients[i].sock > max_fd) {
                    max_fd = s_clients[i].sock;
                }
            }
        }
        xSemaphoreGive(s_mutex);

        struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
        int sel = select(max_fd + 1, &rfds, NULL, NULL, &tv);

        int64_t now_ms = esp_timer_get_time() / 1000;

        if (sel > 0 && s_listen_sock >= 0 && FD_ISSET(s_listen_sock, &rfds)) {
            struct sockaddr_in cli_addr;
            socklen_t clen = sizeof(cli_addr);
            int csock = accept(s_listen_sock, (struct sockaddr *)&cli_addr, &clen);
            if (csock >= 0) {
                struct timeval snd_to = {
                    .tv_sec = MQTT_BROKER_SEND_TIMEOUT_MS / 1000,
                    .tv_usec = (MQTT_BROKER_SEND_TIMEOUT_MS % 1000) * 1000
                };
                setsockopt(csock, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

                xSemaphoreTake(s_mutex, portMAX_DELAY);
                int free_idx = -1;
                for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) {
                    if (!s_clients[i].active) {
                        free_idx = i;
                        break;
                    }
                }
                if (free_idx >= 0) {
                    memset(&s_clients[free_idx], 0, sizeof(s_clients[free_idx]));
                    s_clients[free_idx].sock = csock;
                    s_clients[free_idx].active = true;
                    s_clients[free_idx].last_rx_ms = now_ms;
                } else {
                    ESP_LOGW(TAG, "Max MQTT clients (%d) reached, rejecting", MQTT_BROKER_MAX_CLIENTS);
                    close(csock);
                }
                xSemaphoreGive(s_mutex);
            }
        }

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) {
            mqtt_client_t *c = &s_clients[i];
            if (!c->active || c->sock < 0) continue;

            if (sel > 0 && FD_ISSET(c->sock, &rfds)) {
                size_t space = sizeof(c->rx_buf) - c->rx_len;
                if (space == 0) {
                    close_client_locked(c, true);
                    continue;
                }
                int r = recv(c->sock, c->rx_buf + c->rx_len, space, 0);
                if (r <= 0) {
                    close_client_locked(c, true);
                    continue;
                }
                c->rx_len += (size_t)r;
                c->last_rx_ms = now_ms;
                process_client_rx_locked(c);
            } else if (c->connected && c->keepalive_s > 0) {
                int64_t timeout_ms = (int64_t)c->keepalive_s * 1500LL;
                if ((now_ms - c->last_rx_ms) > timeout_ms) {
                    ESP_LOGW(TAG, "Client '%s' keepalive timeout", c->client_id);
                    close_client_locked(c, true);
                }
            }
        }
        uint8_t cnt = count_connected_locked();
        xSemaphoreGive(s_mutex);

        data_store_set_mqtt_status(true, cnt);
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) {
        close_client_locked(&s_clients[i], false);
    }
    if (s_listen_sock >= 0) {
        close(s_listen_sock);
        s_listen_sock = -1;
    }
    xSemaphoreGive(s_mutex);
    data_store_set_mqtt_status(false, 0);
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t mqtt_broker_start(uint16_t port)
{
    if (s_running) return ESP_OK;
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
    }

    s_port = port;
    s_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s_listen_sock < 0) {
        ESP_LOGE(TAG, "Failed to create broker socket");
        return ESP_FAIL;
    }

    int reuse = 1;
    setsockopt(s_listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_listen_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s_listen_sock, MQTT_BROKER_MAX_CLIENTS) != 0) {
        ESP_LOGE(TAG, "Failed to bind/listen on port %u", port);
        close(s_listen_sock);
        s_listen_sock = -1;
        return ESP_FAIL;
    }

    memset(s_clients, 0, sizeof(s_clients));
    for (int i = 0; i < MQTT_BROKER_MAX_CLIENTS; i++) s_clients[i].sock = -1;
    memset(s_retained, 0, sizeof(s_retained));

    s_running = true;
    xTaskCreate(broker_task, "mqtt_broker", 6144, NULL, 5, &s_task);
    return ESP_OK;
}

void mqtt_broker_stop(void)
{
    s_running = false;
    for (int i = 0; i < 20 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

esp_err_t mqtt_broker_publish(const char *topic, const void *payload, size_t len, bool retain)
{
    if (!s_running || !s_mutex || !topic) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    dispatch_publish_locked(topic, (const uint8_t *)payload, len, retain);
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

uint8_t mqtt_broker_get_client_count(void)
{
    if (!s_running || !s_mutex) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    uint8_t cnt = count_connected_locked();
    xSemaphoreGive(s_mutex);
    return cnt;
}

uint32_t mqtt_broker_get_stack_min_free(void)
{
    if (!s_running || !s_task) return 0;
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_task) * sizeof(StackType_t));
}
