#include "eth_init.h"
#include "config.h"
#include "nvs_config.h"
#include "data_store.h"

#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "eth_init";

#define ETH_GOT_IP_BIT BIT0
static EventGroupHandle_t s_eth_events = NULL;
static esp_netif_t *s_eth_netif = NULL;
static int64_t s_last_ip_ok_ms = 0;
static uint32_t s_current_ip_nbo = 0;

static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;

    switch (event_id) {
        case ETHERNET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Ethernet link up");
            data_store_set_eth_status(true, false, NULL);
            break;
        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Ethernet link down");
            s_current_ip_nbo = 0;
            xEventGroupClearBits(s_eth_events, ETH_GOT_IP_BIT);
            data_store_set_eth_status(false, false, NULL);
            break;
        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "Ethernet started");
            break;
        case ETHERNET_EVENT_STOP:
            ESP_LOGW(TAG, "Ethernet stopped");
            break;
        default:
            break;
    }
}

static void got_ip_event_handler(void *arg, esp_event_base_t event_base,
                                 int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    (void)event_id;

    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    char ip_str[16];
    esp_ip4addr_ntoa(&event->ip_info.ip, ip_str, sizeof(ip_str));
    s_current_ip_nbo = event->ip_info.ip.addr;
    s_last_ip_ok_ms = esp_timer_get_time() / 1000;

    ESP_LOGI(TAG, "Got IP: %s (GW: " IPSTR ")", ip_str, IP2STR(&event->ip_info.gw));
    data_store_set_eth_status(true, true, ip_str);
    xEventGroupSetBits(s_eth_events, ETH_GOT_IP_BIT);

    static bool s_sntp_started = false;
    if (!s_sntp_started) {
        s_sntp_started = true;
        setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
        tzset();
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_setservername(1, "ptbtime1.ptb.de");
        esp_sntp_init();
        ESP_LOGI(TAG, "SNTP initialized (TZ=CET-1CEST)");
    }
}

/* Lightweight zero-dependency mDNS responder for <hostname>.local A records */
static void mdns_responder_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "mDNS socket creation failed");
        vTaskDelete(NULL);
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(5353),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "mDNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    struct ip_mreq mreq = {
        .imr_multiaddr.s_addr = inet_addr("224.0.0.251"),
        .imr_interface.s_addr = htonl(INADDR_ANY),
    };
    setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

    uint8_t rx_buf[512];
    while (1) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int len = recvfrom(sock, rx_buf, sizeof(rx_buf), 0, (struct sockaddr *)&src, &slen);
        if (len < 12 || s_current_ip_nbo == 0) {
            continue;
        }
        /* Check QR == 0 (query) and QDCOUNT >= 1 */
        if ((rx_buf[2] & 0x80) != 0) {
            continue;
        }
        uint16_t qdcount = (uint16_t)((rx_buf[4] << 8) | rx_buf[5]);
        if (qdcount == 0) {
            continue;
        }

        gateway_config_t cfg;
        nvs_config_get(&cfg);
        char fqdn[64];
        snprintf(fqdn, sizeof(fqdn), "%s.local", cfg.hostname);

        /* Parse first question QNAME */
        int pos = 12;
        char qname[64];
        size_t qpos = 0;
        while (pos < len && rx_buf[pos] != 0) {
            uint8_t lab_len = rx_buf[pos++];
            if ((lab_len & 0xC0) != 0 || pos + lab_len > len) {
                qpos = 0;
                break;
            }
            if (qpos > 0 && qpos < sizeof(qname) - 1) {
                qname[qpos++] = '.';
            }
            for (uint8_t i = 0; i < lab_len && qpos < sizeof(qname) - 1; i++) {
                qname[qpos++] = (char)rx_buf[pos++];
            }
        }
        qname[qpos] = '\0';
        if (pos < len && rx_buf[pos] == 0) {
            pos++;
        } else {
            continue;
        }
        if (pos + 4 > len) {
            continue;
        }
        uint16_t qtype = (uint16_t)((rx_buf[pos] << 8) | rx_buf[pos + 1]);
        /* Respond to A (1) or ANY (255) for <hostname>.local */
        if ((qtype == 1 || qtype == 255) && strcasecmp(qname, fqdn) == 0) {
            uint8_t resp[128];
            size_t r = 0;
            /* Header: ID=0, QR=1, AA=1, ANCOUNT=1 */
            memset(resp, 0, 12);
            resp[2] = 0x84;
            resp[7] = 1;
            r = 12;

            /* Encode <hostname>.local */
            size_t hlen = strlen(cfg.hostname);
            if (hlen > 31) hlen = 31;
            resp[r++] = (uint8_t)hlen;
            memcpy(&resp[r], cfg.hostname, hlen);
            r += hlen;
            resp[r++] = 5;
            memcpy(&resp[r], "local", 5);
            r += 5;
            resp[r++] = 0;

            /* TYPE A (1), CLASS IN + cache-flush (0x8001), TTL 120s, RDLENGTH 4 */
            resp[r++] = 0x00; resp[r++] = 0x01;
            resp[r++] = 0x80; resp[r++] = 0x01;
            resp[r++] = 0x00; resp[r++] = 0x00; resp[r++] = 0x00; resp[r++] = 120;
            resp[r++] = 0x00; resp[r++] = 0x04;
            memcpy(&resp[r], &s_current_ip_nbo, 4);
            r += 4;

            struct sockaddr_in dst = {
                .sin_family = AF_INET,
                .sin_port = htons(5353),
                .sin_addr.s_addr = inet_addr("224.0.0.251"),
            };
            sendto(sock, resp, r, 0, (struct sockaddr *)&dst, sizeof(dst));
        }
    }
}

esp_err_t eth_init_start(void)
{
    s_eth_events = xEventGroupCreate();
    s_last_ip_ok_ms = esp_timer_get_time() / 1000;

    /* Clean power-cycle of LAN8720A PHY + 50 MHz clock on GPIO16 before PHY init */
    gpio_reset_pin(ETH_PHY_POWER_GPIO);
    gpio_set_direction(ETH_PHY_POWER_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(ETH_PHY_POWER_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(ETH_PHY_POWER_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);

    gateway_config_t cfg;
    nvs_config_get(&cfg);

    if (cfg.hostname[0] != '\0') {
        esp_netif_set_hostname(s_eth_netif, cfg.hostname);
    }

    if (!cfg.dhcp_enabled) {
        esp_netif_dhcpc_stop(s_eth_netif);
        esp_netif_ip_info_t ip_info = {0};
        ip_info.ip.addr = ipaddr_addr(cfg.static_ip);
        ip_info.netmask.addr = ipaddr_addr(cfg.static_netmask);
        ip_info.gw.addr = ipaddr_addr(cfg.static_gw);
        if (ip_info.ip.addr != IPADDR_NONE && ip_info.netmask.addr != IPADDR_NONE) {
            esp_netif_set_ip_info(s_eth_netif, &ip_info);
            esp_netif_dns_info_t dns = {0};
            dns.ip.u_addr.ip4.addr = ipaddr_addr(cfg.static_dns);
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            if (dns.ip.u_addr.ip4.addr != IPADDR_NONE) {
                esp_netif_set_dns_info(s_eth_netif, ESP_NETIF_DNS_MAIN, &dns);
            }
            ESP_LOGI(TAG, "Static IP configured: %s", cfg.static_ip);
        } else {
            ESP_LOGW(TAG, "Invalid static IP config, falling back to DHCP");
            esp_netif_dhcpc_start(s_eth_netif);
        }
    }

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t esp32_emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    esp32_emac_config.smi_gpio.mdc_num = ETH_MDC_GPIO;
    esp32_emac_config.smi_gpio.mdio_num = ETH_MDIO_GPIO;
    esp32_emac_config.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    esp32_emac_config.clock_config.rmii.clock_gpio = ETH_RMII_CLK_GPIO;

    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = ETH_PHY_ADDR;
    phy_config.reset_gpio_num = ETH_PHY_RST_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&esp32_emac_config, &mac_config);
    esp_eth_phy_t *phy = esp_eth_phy_new_lan87xx(&phy_config);
    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);

    esp_eth_handle_t eth_handle = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &eth_handle));
    ESP_ERROR_CHECK(esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(eth_handle)));

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, &eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &got_ip_event_handler, NULL));

    ESP_ERROR_CHECK(esp_eth_start(eth_handle));

    xTaskCreate(mdns_responder_task, "mdns_resp", 3072, NULL, 3, NULL);
    return ESP_OK;
}

bool eth_wait_for_ip(uint32_t timeout_ms)
{
    EventBits_t bits = xEventGroupWaitBits(s_eth_events, ETH_GOT_IP_BIT, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & ETH_GOT_IP_BIT) != 0;
}

void eth_phy_power_off(void)
{
    gpio_reset_pin(ETH_PHY_POWER_GPIO);
    gpio_set_direction(ETH_PHY_POWER_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(ETH_PHY_POWER_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
}

void eth_check_watchdog(void)
{
    inverter_data_t snap;
    data_store_get_snapshot(&snap);
    int64_t now_ms = esp_timer_get_time() / 1000;

    if (snap.eth_has_ip) {
        s_last_ip_ok_ms = now_ms;
    } else if ((now_ms - s_last_ip_ok_ms) > NET_WATCHDOG_TIMEOUT_MS) {
        ESP_LOGE(TAG, "No Ethernet IP for >%d min, restarting for self-healing!",
                 NET_WATCHDOG_TIMEOUT_MS / 60000);
        vTaskDelay(pdMS_TO_TICKS(200));
        eth_phy_power_off();
        esp_restart();
    }
}
