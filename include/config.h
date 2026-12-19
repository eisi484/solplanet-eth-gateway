#ifndef CONFIG_H
#define CONFIG_H

#include "driver/uart.h"

#define FW_VERSION                  "1.2.0"

/* WT32-ETH01 Ethernet (LAN8720A) */
#define ETH_PHY_POWER_GPIO          16
#define ETH_MDC_GPIO                23
#define ETH_MDIO_GPIO               18
#define ETH_PHY_ADDR                1
#define ETH_PHY_RST_GPIO            -1
#define ETH_RMII_CLK_GPIO           0

/* Recovery pin (CFG button / header, active LOW on boot with internal pull-up) */
#define RECOVERY_GPIO               32

/* RS485 UART defaults (UART1, never UART0) */
#define RS485_UART_NUM              UART_NUM_1
#define RS485_RX_GPIO_DEFAULT       4
#define RS485_TX_GPIO_DEFAULT       33
#define RS485_BAUD_DEFAULT          9600
#define RS485_SLAVE_ID_DEFAULT      3
#define RS485_POLL_INTERVAL_DEFAULT_S 10
#define RS485_WORD_ORDER_HIGH_FIRST_DEFAULT true
#define RS485_UART_SWAP_DEFAULT     false

/* Modbus RTU timing & retries */
#define MODBUS_RESPONSE_TIMEOUT_MS  1000
#define MODBUS_MAX_RETRIES          3
#define MODBUS_RX_BUF_SIZE          256
#define MODBUS_TX_BUF_SIZE          256

/* Network & Hostname */
#define HOSTNAME_DEFAULT            "solplanet-gateway"
#define NET_WATCHDOG_TIMEOUT_MS     (10 * 60 * 1000)

/* Embedded MQTT 3.1.1 Broker limits */
#define MQTT_BROKER_MAX_CLIENTS     8
#define MQTT_BROKER_MAX_SUBS_PER_CLIENT 16
#define MQTT_BROKER_MAX_RETAINED    32
#define MQTT_BROKER_MAX_TOPIC_LEN   128
#define MQTT_BROKER_MAX_PAYLOAD_LEN 1024
#define MQTT_BROKER_SEND_TIMEOUT_MS 1000
#define MQTT_BROKER_PORT_DEFAULT    1883
#define MQTT_BASE_TOPIC_DEFAULT     "solplanet/asw2000"

/* Logging */
#define LOG_RINGBUF_SIZE            50
#define LOG_LINE_MAX_LEN            192

/* HTTP Server & Auth */
#define HTTP_SESSION_TIMEOUT_S      3600
#define HTTP_MAX_SESSIONS           4

/* Modbus TCP Server */
#define MODBUS_TCP_ENABLED_DEFAULT  true
#define MODBUS_TCP_PORT_DEFAULT     502
#define MODBUS_TCP_MAX_CLIENTS      4
#define MODBUS_TCP_IDLE_TIMEOUT_MS  60000
#define MODBUS_TCP_INTER_FRAME_MS   20
#define MODBUS_TCP_ALLOWLIST_LEN    128
#define MODBUS_TCP_SLEEP_CACHE_DEFAULT true

#endif /* CONFIG_H */
