#ifndef MODBUS_RTU_READER_H
#define MODBUS_RTU_READER_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool found;
    uint8_t slave_id;
    uint32_t baudrate;
    bool uart_swap_pins;
    uint16_t reg_31001_raw;
} modbus_autoscan_result_t;

typedef struct {
    bool ok;
    uint8_t exception_code;
    bool crc_error;
    bool timeout;
    uint16_t count;
    uint16_t values[32];
} modbus_diag_read_result_t;

/**
 * @brief Start the Modbus RTU reader FreeRTOS task.
 */
esp_err_t modbus_rtu_start(void);

/**
 * @brief Reconfigure UART baudrate and pin swap at runtime without reboot.
 */
esp_err_t modbus_rtu_reconfigure(uint32_t baud, bool swap_pins);

/**
 * @brief Diagnostic raw register read (read-only: FC 0x04 or 0x03 only).
 */
esp_err_t modbus_rtu_diag_read(uint16_t reg_addr, uint16_t count, uint8_t func_code,
                               modbus_diag_read_result_t *out);

typedef struct {
    bool running;
    bool done;
    uint32_t current_baud;
    bool current_swap;
    uint16_t ids_scanned;
    uint8_t pass_index;
    uint8_t total_passes;
    modbus_autoscan_result_t result;
} modbus_autoscan_status_t;

/**
 * @brief Start non-blocking background auto-scan of Slave IDs (0–247),
 *        Baudrates (9600, 19200, 38400, 115200), and pin-swap states using
 *        ONLY FC 0x04 on register 31001 (frame addr 0x03E8).
 *        Does not save found parameters to NVS.
 *
 * @return ESP_OK if started, ESP_ERR_INVALID_STATE if already running.
 */
esp_err_t modbus_rtu_autoscan_start(void);

/**
 * @brief Get current status/progress/result of the background auto-scan.
 */
void modbus_rtu_autoscan_get_status(modbus_autoscan_status_t *out);

typedef enum {
    MB_RAW_OK = 0,
    MB_RAW_BUSY,        /* Auto-scan running -> TCP Exception 0x06 */
    MB_RAW_TIMEOUT,     /* Bus timeout -> TCP Exception 0x0B */
    MB_RAW_EXCEPTION,   /* Inverter returned Modbus exception */
    MB_RAW_FRAME_ERR,   /* CRC / framing / invalid request error */
} mb_raw_status_t;

/**
 * @brief Forward a raw Modbus PDU (FC + data, without slave ID or CRC) to the
 *        RS485 bus under the shared bus mutex with >= 20 ms inter-frame gap.
 *        Does not translate register addresses or swap words.
 */
mb_raw_status_t modbus_rtu_raw_pdu(uint8_t slave_id,
                                   const uint8_t *req_pdu, size_t req_pdu_len,
                                   uint8_t *resp_pdu, size_t max_resp_pdu,
                                   size_t *out_resp_pdu_len,
                                   uint8_t *out_retries);

/**
 * @brief Answer an FC 0x04 read request from the last-known polling cache
 *        when the inverter is sleeping (offline). Zeroes power/current
 *        registers and sets status (31309) to 0 (Wait). Returns false if
 *        the requested range is not completely covered by a valid cached block.
 */
bool modbus_rtu_cache_read_fc04(uint16_t frame_addr, uint16_t count,
                                uint8_t *resp_pdu, size_t max_resp_pdu,
                                size_t *out_resp_pdu_len);

/**
 * @brief Return minimum free stack bytes of the modbus_poll task.
 */
uint32_t modbus_rtu_get_stack_min_free(void);

#endif /* MODBUS_RTU_READER_H */
