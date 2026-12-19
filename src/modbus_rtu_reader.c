#include "modbus_rtu_reader.h"
#include "config.h"
#include "nvs_config.h"
#include "data_store.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_task_wdt.h"

static const char *TAG = "modbus_rtu";

static SemaphoreHandle_t s_bus_mutex = NULL;
static TaskHandle_t s_poll_task = NULL;
static bool s_uart_installed = false;
static uint32_t s_cur_baud = 0;
static bool s_cur_swap = false;
static portMUX_TYPE s_scan_mux = portMUX_INITIALIZER_UNLOCKED;
static modbus_autoscan_status_t s_scan_status = {0};
static volatile bool s_scan_requested = false;
static volatile bool s_poll_waiting = false;
static int64_t s_last_bus_end_us = 0;

/* Register cache for sleep-mode Modbus-TCP responses */
typedef struct {
    uint16_t start_addr; /* 0-based protocol address (reg_num - 30001) */
    uint16_t count;
    bool valid;
    uint16_t regs[26];
} mb_cache_block_t;

static SemaphoreHandle_t s_cache_mutex = NULL;
static mb_cache_block_t s_cache[] = {
    { 1000, 26, false, {0} }, /* 31001..31026 Identity */
    { 1302,  9, false, {0} }, /* 31303..31311 E-Today, E-Total, H-Total, State, AirTemp */
    { 1318,  2, false, {0} }, /* 31319..31320 PV1 V/I */
    { 1358,  2, false, {0} }, /* 31359..31360 Grid L1 V/I */
    { 1367,  8, false, {0} }, /* 31368..31375 Freq, S, P, Q, PF */
    { 1376,  3, false, {0} }, /* 31377..31379 Fault, Error, Warning */
};
static bool s_cache_date_valid = false;
static int s_cache_year = 0;
static int s_cache_yday = 0;

static void check_midnight_cache_reset_locked(void)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year < (2024 - 1900)) {
        return; /* SNTP time not synced yet */
    }
    if (s_cache_date_valid &&
        (tm_now.tm_year != s_cache_year || tm_now.tm_yday != s_cache_yday)) {
        /* Midnight crossed: reset e_today (1302..1303 in block index 1) */
        if (s_cache[1].valid) {
            s_cache[1].regs[0] = 0;
            s_cache[1].regs[1] = 0;
        }
        ESP_LOGI(TAG, "Midnight rollover: reset cached e_today to 0");
    }
    s_cache_year = tm_now.tm_year;
    s_cache_yday = tm_now.tm_yday;
    s_cache_date_valid = true;
}

static void cache_update_block(uint16_t start_addr, const uint16_t *regs, uint16_t count)
{
    if (!s_cache_mutex || !regs) return;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    check_midnight_cache_reset_locked();
    for (size_t i = 0; i < sizeof(s_cache) / sizeof(s_cache[0]); i++) {
        if (s_cache[i].start_addr == start_addr && s_cache[i].count == count) {
            memcpy(s_cache[i].regs, regs, count * sizeof(uint16_t));
            s_cache[i].valid = true;
            break;
        }
    }
    xSemaphoreGive(s_cache_mutex);
}

static void enforce_bus_gap_locked(uint32_t baud)
{
    uint32_t t35_us = (baud > 0) ? (uint32_t)((3500000ULL * 11ULL) / baud) : 4000;
    uint32_t min_gap_us = (uint32_t)MODBUS_TCP_INTER_FRAME_MS * 1000U;
    if (t35_us > min_gap_us) min_gap_us = t35_us;

    if (s_last_bus_end_us > 0) {
        int64_t elapsed_us = esp_timer_get_time() - s_last_bus_end_us;
        if (elapsed_us < (int64_t)min_gap_us) {
            int64_t rem_us = (int64_t)min_gap_us - elapsed_us;
            uint32_t rem_ms = (uint32_t)((rem_us + 999) / 1000);
            if (rem_ms > 0) {
                vTaskDelay(pdMS_TO_TICKS(rem_ms));
            }
        }
    }
}

static void feed_wdt_if_poll_task(void)
{
    if (s_poll_task != NULL && xTaskGetCurrentTaskHandle() == s_poll_task) {
        esp_task_wdt_reset();
    }
}

/* Track unsupported registers (Exception 0x02) so we do not re-poll them */
typedef struct {
    bool e_today;
    bool e_total;
    bool h_total;
    bool device_state;
    bool air_temp;
    bool pv1;
    bool grid_l1;
    bool grid_freq;
    bool apparent_power;
    bool active_power;
    bool reactive_power;
    bool power_factor;
    bool faults;
} unsupported_regs_t;

static unsupported_regs_t s_unsup = {0};

static uint16_t modbus_crc16(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 0x0001) {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

static uint32_t calc_t35_us(uint32_t baud)
{
    if (baud == 0) baud = 9600;
    uint32_t us = (uint32_t)((3500000ULL * 11ULL) / baud);
    return (us < 1750) ? 1750 : us;
}

static esp_err_t uart_apply_config_locked(uint32_t baud, bool swap_pins)
{
    if (s_uart_installed && s_cur_baud == baud && s_cur_swap == swap_pins) {
        return ESP_OK;
    }

    if (s_uart_installed) {
        uart_driver_delete(RS485_UART_NUM);
        s_uart_installed = false;
    }

    uart_config_t uart_cfg = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(RS485_UART_NUM, MODBUS_RX_BUF_SIZE, MODBUS_TX_BUF_SIZE, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
    s_uart_installed = true;

    err = uart_param_config(RS485_UART_NUM, &uart_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_param_config failed: %s", esp_err_to_name(err));
        return err;
    }

    int rx_pin = swap_pins ? RS485_TX_GPIO_DEFAULT : RS485_RX_GPIO_DEFAULT;
    int tx_pin = swap_pins ? RS485_RX_GPIO_DEFAULT : RS485_TX_GPIO_DEFAULT;
    err = uart_set_pin(RS485_UART_NUM, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_set_pin failed: %s", esp_err_to_name(err));
        return err;
    }

    s_cur_baud = baud;
    s_cur_swap = swap_pins;
    ESP_LOGI(TAG, "UART1 configured: baud=%lu, RX=GPIO%d, TX=GPIO%d (swap=%d)",
             (unsigned long)baud, rx_pin, tx_pin, swap_pins ? 1 : 0);
    return ESP_OK;
}

esp_err_t modbus_rtu_reconfigure(uint32_t baud, bool swap_pins)
{
    if (!s_bus_mutex) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
    esp_err_t err = uart_apply_config_locked(baud, swap_pins);
    memset(&s_unsup, 0, sizeof(s_unsup));
    xSemaphoreGive(s_bus_mutex);
    return err;
}

typedef enum {
    MB_RES_OK = 0,
    MB_RES_TIMEOUT,
    MB_RES_CRC_ERR,
    MB_RES_EXCEPTION,
    MB_RES_FRAME_ERR
} mb_status_t;

static void log_rx_hex_debug(const char *label, const uint8_t *rx, size_t rx_len)
{
    char hex[3 * 8 + 1];
    size_t n = (rx_len < 8) ? rx_len : 8;
    size_t pos = 0;
    for (size_t i = 0; i < n; i++) {
        pos += (size_t)snprintf(hex + pos, sizeof(hex) - pos, "%s%02X", (i > 0) ? " " : "", rx[i]);
    }
    hex[pos] = '\0';
    ESP_LOGD(TAG, "%s (len=%u): [%s]", label, (unsigned)rx_len, hex);
}

/*
 * Scan rx[0..rx_len-1] for a valid Modbus frame start (slave_id + fc or
 * slave_id + (fc | 0x80)), skipping any leading noise bytes.
 * Returns offset >= 0 if a complete frame (normal or exception) is present;
 * *is_exc_out is set accordingly. Returns -1 if not yet complete.
 */
static int find_modbus_frame_offset(const uint8_t *rx, size_t rx_len,
                                    uint8_t slave_id, uint8_t fc,
                                    size_t expected_len, bool *is_exc_out)
{
    for (size_t off = 0; off + 2 <= rx_len; off++) {
        if (rx[off] != slave_id) continue;
        if (rx[off + 1] == (fc | 0x80)) {
            if (off + 5 <= rx_len) {
                *is_exc_out = true;
                return (int)off;
            }
        } else if (rx[off + 1] == fc) {
            if ((fc == 0x03 || fc == 0x04) && off + 3 <= rx_len) {
                if (rx[off + 2] != (uint8_t)(expected_len - 5)) continue;
            }
            if (off + expected_len <= rx_len) {
                *is_exc_out = false;
                return (int)off;
            }
        }
    }
    return -1;
}

static mb_status_t send_read_request_locked(uint8_t slave_id, uint8_t func_code,
                                            uint16_t frame_addr, uint16_t count,
                                            uint32_t timeout_ms,
                                            uint16_t *out_regs, uint8_t *out_exc)
{
    /* Enforce read-only function codes */
    if (func_code != 0x04 && func_code != 0x03) {
        return MB_RES_FRAME_ERR;
    }
    if (count == 0 || count > 64) {
        return MB_RES_FRAME_ERR;
    }

    uint8_t tx[8];
    tx[0] = slave_id;
    tx[1] = func_code;
    tx[2] = (uint8_t)(frame_addr >> 8);
    tx[3] = (uint8_t)(frame_addr & 0xFF);
    tx[4] = (uint8_t)(count >> 8);
    tx[5] = (uint8_t)(count & 0xFF);
    uint16_t crc = modbus_crc16(tx, 6);
    tx[6] = (uint8_t)(crc & 0xFF);
    tx[7] = (uint8_t)(crc >> 8);

    uint32_t t35_us = calc_t35_us(s_cur_baud);
    enforce_bus_gap_locked(s_cur_baud);
    uart_flush_input(RS485_UART_NUM);
    esp_rom_delay_us(t35_us);
    s_last_bus_end_us = esp_timer_get_time();

    uart_write_bytes(RS485_UART_NUM, (const char *)tx, sizeof(tx));
    uart_wait_tx_done(RS485_UART_NUM, pdMS_TO_TICKS(100));

    size_t expected_len = 5 + (size_t)count * 2;
    uint8_t rx[MODBUS_RX_BUF_SIZE];
    size_t rx_len = 0;
    int frame_off = -1;
    bool is_exc = false;
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;

    while (rx_len < sizeof(rx)) {
        int64_t rem_us = deadline_us - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        TickType_t wait_ticks = pdMS_TO_TICKS((uint32_t)(rem_us / 1000LL) + 1);
        if (wait_ticks > pdMS_TO_TICKS(50)) {
            wait_ticks = pdMS_TO_TICKS(50);
        }
        int r = uart_read_bytes(RS485_UART_NUM, rx + rx_len,
                                sizeof(rx) - rx_len, wait_ticks);
        if (r > 0) {
            rx_len += (size_t)r;
            frame_off = find_modbus_frame_offset(rx, rx_len, slave_id, func_code,
                                                 expected_len, &is_exc);
            if (frame_off >= 0) {
                break;
            }
        }
    }

    esp_rom_delay_us(t35_us);
    s_last_bus_end_us = esp_timer_get_time();

    if (rx_len == 0) {
        return MB_RES_TIMEOUT;
    }

    if (frame_off < 0) {
        log_rx_hex_debug("Poll FRAME_ERR/partial", rx, rx_len);
        return (rx_len < expected_len) ? MB_RES_TIMEOUT : MB_RES_FRAME_ERR;
    }

    const uint8_t *f = rx + frame_off;
    if (is_exc) {
        uint16_t rx_crc = (uint16_t)(f[3] | (f[4] << 8));
        if (modbus_crc16(f, 3) != rx_crc) {
            log_rx_hex_debug("Poll exc CRC_ERR", f, 5);
            return MB_RES_CRC_ERR;
        }
        if (out_exc) *out_exc = f[2];
        return MB_RES_EXCEPTION;
    }

    uint16_t rx_crc = (uint16_t)(f[expected_len - 2] | (f[expected_len - 1] << 8));
    if (modbus_crc16(f, expected_len - 2) != rx_crc) {
        log_rx_hex_debug("Poll CRC_ERR", f, expected_len);
        return MB_RES_CRC_ERR;
    }

    for (uint16_t i = 0; i < count; i++) {
        out_regs[i] = (uint16_t)((f[3 + i * 2] << 8) | f[4 + i * 2]);
    }
    return MB_RES_OK;
}

static mb_status_t read_input_regs_with_retry_locked(uint8_t slave_id, uint16_t reg_num,
                                                     uint16_t count, uint16_t *out_regs,
                                                     uint8_t *out_exc)
{
    uint16_t frame_addr = (reg_num >= 30001) ? (uint16_t)(reg_num - 30001) : reg_num;
    mb_status_t status = MB_RES_TIMEOUT;

    for (int attempt = 0; attempt < MODBUS_MAX_RETRIES; attempt++) {
        feed_wdt_if_poll_task();
        uint8_t exc = 0;
        status = send_read_request_locked(slave_id, 0x04, frame_addr, count,
                                            MODBUS_RESPONSE_TIMEOUT_MS, out_regs, &exc);
        if (status == MB_RES_OK) {
            return MB_RES_OK;
        }
        if (status == MB_RES_EXCEPTION) {
            if (out_exc) *out_exc = exc;
            if (data_store_lock(50)) {
                inverter_data_t *d = data_store_raw();
                d->exception_count++;
                d->last_exception_code = exc;
                data_store_unlock();
            }
            return MB_RES_EXCEPTION;
        }
        if (status == MB_RES_CRC_ERR) {
            if (data_store_lock(50)) {
                data_store_raw()->crc_error_count++;
                data_store_unlock();
            }
        } else if (status == MB_RES_TIMEOUT) {
            if (data_store_lock(50)) {
                data_store_raw()->timeout_count++;
                data_store_unlock();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return status;
}

static void decode_ascii_regs(const uint16_t *regs, size_t reg_count, char *out, size_t out_size)
{
    size_t pos = 0;
    for (size_t i = 0; i < reg_count && pos + 2 < out_size; i++) {
        if (regs[i] == 0x0000 || regs[i] == 0xFFFF) {
            break;
        }
        char hi = (char)(regs[i] >> 8);
        char lo = (char)(regs[i] & 0xFF);
        if (hi >= 0x20 && hi <= 0x7E) {
            out[pos++] = hi;
        }
        if (lo >= 0x20 && lo <= 0x7E && pos + 1 < out_size) {
            out[pos++] = lo;
        }
    }
    out[pos] = '\0';
}

static uint32_t combine_u32(uint16_t r0, uint16_t r1, bool high_first)
{
    return high_first ? (((uint32_t)r0 << 16) | r1) : (((uint32_t)r1 << 16) | r0);
}

static bool poll_identity_locked(uint8_t slave_id)
{
    uint16_t regs[26];
    uint8_t exc = 0;
    mb_status_t st = read_input_regs_with_retry_locked(slave_id, 31001, 26, regs, &exc);
    if (st != MB_RES_OK) {
        return false;
    }
    cache_update_block(1000, regs, 26);

    uint16_t dev_type = regs[0];
    if ((dev_type >> 8) == '1' || (dev_type & 0xFF) == '1') dev_type = 1;
    else if ((dev_type >> 8) == '3' || (dev_type & 0xFF) == '3') dev_type = 3;

    uint16_t mb_addr = regs[1];
    char serial[33];
    char model[17];
    decode_ascii_regs(&regs[2], 16, serial, sizeof(serial));
    decode_ascii_regs(&regs[18], 8, model, sizeof(model));

    data_store_set_identity(dev_type, mb_addr, serial, model);
    ESP_LOGI(TAG, "Inverter detected: Type=%u, Addr=%u, SN=%s, Model=%s",
             dev_type, mb_addr, serial, model);
    return true;
}

static bool poll_telemetry_locked(const gateway_config_t *cfg)
{
    bool any_ok = false;
    int64_t now_ms = esp_timer_get_time() / 1000;
    uint8_t exc = 0;
    uint16_t buf[20];
    bool hi_first = cfg->modbus_word_order_high_first;

    /* Block A: 31303..31311 (9 regs: E-Today, E-Total, H-Total, State, ConnectTime, AirTemp) */
    if (!s_unsup.e_today || !s_unsup.e_total || !s_unsup.h_total ||
        !s_unsup.device_state || !s_unsup.air_temp) {
        mb_status_t st = read_input_regs_with_retry_locked(cfg->modbus_slave_id, 31303, 9, buf, &exc);
        if (st == MB_RES_OK) {
            any_ok = true;
            cache_update_block(1302, buf, 9);
            if (data_store_lock(100)) {
                inverter_data_t *d = data_store_raw();
                uint32_t e_today_raw = combine_u32(buf[0], buf[1], hi_first);
                if (e_today_raw != 0xFFFFFFFFUL) {
                    d->e_today_kwh = (ds_double_t){true, now_ms, e_today_raw * 0.1};
                } else {
                    d->e_today_kwh.valid = false;
                }

                uint32_t e_total_raw = combine_u32(buf[2], buf[3], hi_first);
                if (e_total_raw != 0xFFFFFFFFUL) {
                    d->e_total_kwh = (ds_double_t){true, now_ms, e_total_raw * 0.1};
                } else {
                    d->e_total_kwh.valid = false;
                }

                uint32_t h_total_raw = combine_u32(buf[4], buf[5], hi_first);
                if (h_total_raw != 0xFFFFFFFFUL) {
                    d->h_total = (ds_u32_t){true, now_ms, h_total_raw};
                } else {
                    d->h_total.valid = false;
                }

                if (buf[6] != 0xFFFF) {
                    d->device_state = (ds_u16_t){true, now_ms, buf[6]};
                } else {
                    d->device_state.valid = false;
                }

                int16_t temp_raw = (int16_t)buf[8];
                if ((uint16_t)temp_raw != 0x8000) {
                    d->air_temp_c = (ds_double_t){true, now_ms, temp_raw * 0.1};
                } else {
                    d->air_temp_c.valid = false;
                }
                data_store_unlock();
            }
        } else if (st == MB_RES_EXCEPTION && exc == 0x02) {
            /* Mark air_temp unsupported if 31311 caused 0x02 */
            ESP_LOGW(TAG, "Block 31303..31311 returned 0x02; marking air_temp unsupported");
            s_unsup.air_temp = true;
        } else if (st == MB_RES_TIMEOUT) {
            /* Inverter is sleeping/offline; skip remaining blocks this cycle */
            goto done;
        }
    }

    /* Block B: 31319..31320 (2 regs: PV1 voltage, PV1 current) */
    if (!s_unsup.pv1) {
        mb_status_t st = read_input_regs_with_retry_locked(cfg->modbus_slave_id, 31319, 2, buf, &exc);
        if (st == MB_RES_OK) {
            any_ok = true;
            cache_update_block(1318, buf, 2);
            if (data_store_lock(100)) {
                inverter_data_t *d = data_store_raw();
                d->pv1_voltage_v = (buf[0] != 0xFFFF)
                    ? (ds_double_t){true, now_ms, buf[0] * 0.1}
                    : (ds_double_t){false, now_ms, 0};
                d->pv1_current_a = (buf[1] != 0xFFFF)
                    ? (ds_double_t){true, now_ms, buf[1] * 0.01}
                    : (ds_double_t){false, now_ms, 0};
                data_store_unlock();
            }
        } else if (st == MB_RES_EXCEPTION && exc == 0x02) {
            s_unsup.pv1 = true;
            ESP_LOGW(TAG, "Registers 31319..31320 unsupported (0x02)");
        }
    }

    /* Block C: 31359..31360 (2 regs: Grid L1 voltage, L1 current) */
    if (!s_unsup.grid_l1) {
        mb_status_t st = read_input_regs_with_retry_locked(cfg->modbus_slave_id, 31359, 2, buf, &exc);
        if (st == MB_RES_OK) {
            any_ok = true;
            cache_update_block(1358, buf, 2);
            if (data_store_lock(100)) {
                inverter_data_t *d = data_store_raw();
                d->grid_voltage_v = (buf[0] != 0xFFFF)
                    ? (ds_double_t){true, now_ms, buf[0] * 0.1}
                    : (ds_double_t){false, now_ms, 0};
                d->grid_current_a = (buf[1] != 0xFFFF)
                    ? (ds_double_t){true, now_ms, buf[1] * 0.1}
                    : (ds_double_t){false, now_ms, 0};
                data_store_unlock();
            }
        } else if (st == MB_RES_EXCEPTION && exc == 0x02) {
            s_unsup.grid_l1 = true;
            ESP_LOGW(TAG, "Registers 31359..31360 unsupported (0x02)");
        }
    }

    /* Block D: 31368..31375 (8 regs: Freq, Apparent, Active, Reactive, PF) */
    if (!s_unsup.grid_freq) {
        mb_status_t st = read_input_regs_with_retry_locked(cfg->modbus_slave_id, 31368, 8, buf, &exc);
        if (st == MB_RES_OK) {
            any_ok = true;
            cache_update_block(1367, buf, 8);
            if (data_store_lock(100)) {
                inverter_data_t *d = data_store_raw();
                d->grid_freq_hz = (buf[0] != 0xFFFF)
                    ? (ds_double_t){true, now_ms, buf[0] * 0.01}
                    : (ds_double_t){false, now_ms, 0};

                uint32_t app_raw = combine_u32(buf[1], buf[2], hi_first);
                d->apparent_power_va = (app_raw != 0xFFFFFFFFUL)
                    ? (ds_u32_t){true, now_ms, app_raw}
                    : (ds_u32_t){false, now_ms, 0};

                int32_t act_raw = (int32_t)combine_u32(buf[3], buf[4], hi_first);
                d->active_power_w = ((uint32_t)act_raw != 0x80000000UL)
                    ? (ds_i32_t){true, now_ms, act_raw}
                    : (ds_i32_t){false, now_ms, 0};

                int32_t react_raw = (int32_t)combine_u32(buf[5], buf[6], hi_first);
                d->reactive_power_var = ((uint32_t)react_raw != 0x80000000UL)
                    ? (ds_i32_t){true, now_ms, react_raw}
                    : (ds_i32_t){false, now_ms, 0};

                int16_t pf_raw = (int16_t)buf[7];
                d->power_factor = ((uint16_t)pf_raw != 0x8000)
                    ? (ds_double_t){true, now_ms, pf_raw * 0.01}
                    : (ds_double_t){false, now_ms, 0};
                data_store_unlock();
            }
        } else if (st == MB_RES_EXCEPTION && exc == 0x02) {
            s_unsup.grid_freq = true;
            ESP_LOGW(TAG, "Registers 31368..31375 unsupported (0x02)");
        }
    }

    /* Block E: 31377..31379 (3 regs: internal fault, error code, warning code) */
    if (!s_unsup.faults) {
        mb_status_t st = read_input_regs_with_retry_locked(cfg->modbus_slave_id, 31377, 3, buf, &exc);
        if (st == MB_RES_OK) {
            any_ok = true;
            cache_update_block(1376, buf, 3);
            if (data_store_lock(100)) {
                inverter_data_t *d = data_store_raw();
                d->internal_fault = (buf[0] != 0xFFFF) ? (ds_u16_t){true, now_ms, buf[0]} : (ds_u16_t){false, now_ms, 0};
                d->error_code = (buf[1] != 0xFFFF) ? (ds_u16_t){true, now_ms, buf[1]} : (ds_u16_t){false, now_ms, 0};
                d->warning_code = (buf[2] != 0xFFFF) ? (ds_u16_t){true, now_ms, buf[2]} : (ds_u16_t){false, now_ms, 0};
                data_store_unlock();
            }
        } else if (st == MB_RES_EXCEPTION && exc == 0x02) {
            s_unsup.faults = true;
            ESP_LOGW(TAG, "Registers 31377..31379 unsupported (0x02)");
        }
    }

done:
    if (data_store_lock(100)) {
        inverter_data_t *d = data_store_raw();
        if (any_ok) {
            d->inverter_online = true;
            d->last_success_ms = now_ms;
        } else {
            d->inverter_online = false;
        }
        data_store_unlock();
    }

    return any_ok;
}

static void run_autoscan_locked(const gateway_config_t *cfg);

static void modbus_poll_task(void *arg)
{
    (void)arg;
    esp_task_wdt_add(NULL);

    bool identity_logged = false;

    while (1) {
        esp_task_wdt_reset();

        gateway_config_t cfg;
        nvs_config_get(&cfg);

        s_poll_waiting = true;
        xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
        s_poll_waiting = false;
        if (s_scan_requested) {
            s_scan_requested = false;
            run_autoscan_locked(&cfg);
        }
        uart_apply_config_locked(cfg.modbus_baud, cfg.uart_swap_pins);

        if (!identity_logged) {
            if (poll_identity_locked(cfg.modbus_slave_id)) {
                identity_logged = true;
            }
        }

        poll_telemetry_locked(&cfg);
        xSemaphoreGive(s_bus_mutex);

        uint16_t interval_s = cfg.modbus_poll_interval_s;
        if (interval_s < 2) interval_s = 2;
        for (uint16_t i = 0; i < interval_s; i++) {
            esp_task_wdt_reset();
            if (s_scan_requested) break;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        }
    }
}

esp_err_t modbus_rtu_start(void)
{
    if (s_bus_mutex == NULL) {
        s_bus_mutex = xSemaphoreCreateMutex();
    }
    if (s_cache_mutex == NULL) {
        s_cache_mutex = xSemaphoreCreateMutex();
    }
    gateway_config_t cfg;
    nvs_config_get(&cfg);

    xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
    esp_err_t err = uart_apply_config_locked(cfg.modbus_baud, cfg.uart_swap_pins);
    xSemaphoreGive(s_bus_mutex);
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ok = xTaskCreate(modbus_poll_task, "modbus_poll", 4096, NULL, 5, &s_poll_task);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t modbus_rtu_diag_read(uint16_t reg_addr, uint16_t count, uint8_t func_code,
                               modbus_diag_read_result_t *out)
{
    if (!out || count == 0 || count > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    if (func_code != 0x04 && func_code != 0x03) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    gateway_config_t cfg;
    nvs_config_get(&cfg);

    uint16_t frame_addr = reg_addr;
    if (func_code == 0x04 && reg_addr >= 30001) {
        frame_addr = (uint16_t)(reg_addr - 30001);
    } else if (func_code == 0x03 && reg_addr >= 40001) {
        frame_addr = (uint16_t)(reg_addr - 40001);
    }

    xSemaphoreTake(s_bus_mutex, portMAX_DELAY);
    uart_apply_config_locked(cfg.modbus_baud, cfg.uart_swap_pins);

    uint8_t exc = 0;
    mb_status_t st = send_read_request_locked(cfg.modbus_slave_id, func_code, frame_addr,
                                                count, MODBUS_RESPONSE_TIMEOUT_MS,
                                                out->values, &exc);
    xSemaphoreGive(s_bus_mutex);

    if (st == MB_RES_OK) {
        out->ok = true;
        out->count = count;
    } else if (st == MB_RES_EXCEPTION) {
        out->exception_code = exc;
    } else if (st == MB_RES_CRC_ERR) {
        out->crc_error = true;
    } else {
        out->timeout = true;
    }
    return ESP_OK;
}

static void run_autoscan_locked(const gateway_config_t *cfg)
{
    static const uint32_t bauds[] = {9600, 19200, 38400, 115200};
    static const bool swaps[] = {false, true};
    const uint8_t total_passes = (uint8_t)((sizeof(bauds) / sizeof(bauds[0])) *
                                           (sizeof(swaps) / sizeof(swaps[0])));

    modbus_autoscan_result_t res = {0};
    uint8_t pass = 0;

    for (size_t b = 0; b < sizeof(bauds) / sizeof(bauds[0]) && !res.found; b++) {
        for (size_t s = 0; s < sizeof(swaps) / sizeof(swaps[0]) && !res.found; s++) {
            pass++;
            uart_apply_config_locked(bauds[b], swaps[s]);
            ESP_LOGI(TAG, "Auto-Scan pass %u/%u: baud=%lu swap=%d scanning IDs 0-247 ...",
                     pass, total_passes, (unsigned long)bauds[b], swaps[s] ? 1 : 0);

            portENTER_CRITICAL(&s_scan_mux);
            s_scan_status.current_baud = bauds[b];
            s_scan_status.current_swap = swaps[s];
            s_scan_status.pass_index = pass;
            s_scan_status.total_passes = total_passes;
            s_scan_status.ids_scanned = 0;
            portEXIT_CRITICAL(&s_scan_mux);

            for (uint16_t id = 0; id <= 247 && !res.found; id++) {
                esp_task_wdt_reset();
                uint16_t val = 0;
                uint8_t exc = 0;
                /* FC 0x04, Register 31001 (frame addr 0x03E8 = 1000), 120 ms timeout */
                mb_status_t st = send_read_request_locked((uint8_t)id, 0x04, 0x03E8,
                                                          1, 120, &val, &exc);
                if (st == MB_RES_OK) {
                    res.found = true;
                    res.slave_id = (uint8_t)id;
                    res.baudrate = bauds[b];
                    res.uart_swap_pins = swaps[s];
                    res.reg_31001_raw = val;
                    ESP_LOGI(TAG, "Auto-Scan found: slave=%u, baud=%lu, swap=%d, reg31001=0x%04X",
                             res.slave_id, (unsigned long)res.baudrate,
                             res.uart_swap_pins ? 1 : 0, res.reg_31001_raw);
                }

                portENTER_CRITICAL(&s_scan_mux);
                s_scan_status.ids_scanned = (uint16_t)(id + 1u);
                portEXIT_CRITICAL(&s_scan_mux);
            }
        }
    }

    /* Restore configured UART parameters without saving scan results */
    uart_apply_config_locked(cfg->modbus_baud, cfg->uart_swap_pins);

    portENTER_CRITICAL(&s_scan_mux);
    s_scan_status.result = res;
    s_scan_status.running = false;
    s_scan_status.done = true;
    portEXIT_CRITICAL(&s_scan_mux);
}

esp_err_t modbus_rtu_autoscan_start(void)
{
    bool already_running = false;
    portENTER_CRITICAL(&s_scan_mux);
    if (s_scan_status.running || s_scan_requested) {
        already_running = true;
    } else {
        memset(&s_scan_status, 0, sizeof(s_scan_status));
        s_scan_status.running = true;
        s_scan_status.total_passes = 8;
        s_scan_requested = true;
    }
    portEXIT_CRITICAL(&s_scan_mux);

    if (already_running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_poll_task != NULL) {
        xTaskNotifyGive(s_poll_task);
    }
    return ESP_OK;
}

void modbus_rtu_autoscan_get_status(modbus_autoscan_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_scan_mux);
    *out = s_scan_status;
    portEXIT_CRITICAL(&s_scan_mux);
}

static mb_raw_status_t raw_pdu_once_locked(uint8_t slave_id, uint8_t fc,
                                           const uint8_t *tx, size_t tx_len,
                                           size_t expected_rtu_len,
                                           uint8_t *resp_pdu, size_t *out_resp_pdu_len)
{
    static gateway_config_t s_raw_cfg;
    nvs_config_get(&s_raw_cfg);
    uart_apply_config_locked(s_raw_cfg.modbus_baud, s_raw_cfg.uart_swap_pins);

    uint32_t t35_us = calc_t35_us(s_cur_baud);
    enforce_bus_gap_locked(s_cur_baud);
    uart_flush_input(RS485_UART_NUM);
    esp_rom_delay_us(t35_us);

    uart_write_bytes(RS485_UART_NUM, (const char *)tx, tx_len);
    uart_wait_tx_done(RS485_UART_NUM, pdMS_TO_TICKS(150));

    static uint8_t rx[260];
    size_t rx_len = 0;
    int frame_off = -1;
    bool is_exc = false;
    int64_t deadline_us = esp_timer_get_time() + (int64_t)MODBUS_RESPONSE_TIMEOUT_MS * 1000LL;

    while (rx_len < sizeof(rx)) {
        int64_t rem_us = deadline_us - esp_timer_get_time();
        if (rem_us <= 0) break;
        TickType_t wait_ticks = pdMS_TO_TICKS((uint32_t)(rem_us / 1000LL) + 1);
        if (wait_ticks > pdMS_TO_TICKS(50)) wait_ticks = pdMS_TO_TICKS(50);

        int r = uart_read_bytes(RS485_UART_NUM, rx + rx_len, sizeof(rx) - rx_len, wait_ticks);
        if (r > 0) {
            rx_len += (size_t)r;
            frame_off = find_modbus_frame_offset(rx, rx_len, slave_id, fc,
                                                 expected_rtu_len, &is_exc);
            if (frame_off >= 0) {
                break;
            }
        }
    }

    esp_rom_delay_us(t35_us);
    s_last_bus_end_us = esp_timer_get_time();

    if (rx_len == 0) {
        return MB_RAW_TIMEOUT;
    }

    if (frame_off < 0) {
        log_rx_hex_debug("TCP FRAME_ERR", rx, rx_len);
        return (rx_len < expected_rtu_len) ? MB_RAW_TIMEOUT : MB_RAW_FRAME_ERR;
    }

    const uint8_t *f = rx + frame_off;
    if (is_exc) {
        uint16_t rx_crc = (uint16_t)(f[3] | (f[4] << 8));
        if (modbus_crc16(f, 3) != rx_crc) {
            log_rx_hex_debug("TCP exc CRC_ERR", f, 5);
            return MB_RAW_FRAME_ERR;
        }
        resp_pdu[0] = f[1];
        resp_pdu[1] = f[2];
        *out_resp_pdu_len = 2;
        return MB_RAW_EXCEPTION;
    }

    uint16_t rx_crc = (uint16_t)(f[expected_rtu_len - 2] | (f[expected_rtu_len - 1] << 8));
    if (modbus_crc16(f, expected_rtu_len - 2) != rx_crc) {
        log_rx_hex_debug("TCP CRC_ERR", f, expected_rtu_len);
        return MB_RAW_FRAME_ERR;
    }

    size_t pdu_len = expected_rtu_len - 3; /* strip slave_id (1) and crc (2) */
    memcpy(resp_pdu, &f[1], pdu_len);
    *out_resp_pdu_len = pdu_len;
    return MB_RAW_OK;
}

mb_raw_status_t modbus_rtu_raw_pdu(uint8_t slave_id,
                                   const uint8_t *req_pdu, size_t req_pdu_len,
                                   uint8_t *resp_pdu, size_t max_resp_pdu,
                                   size_t *out_resp_pdu_len,
                                   uint8_t *out_retries)
{
    if (!req_pdu || !resp_pdu || !out_resp_pdu_len ||
        req_pdu_len == 0 || req_pdu_len > 253) {
        return MB_RAW_FRAME_ERR;
    }
    *out_resp_pdu_len = 0;
    if (out_retries) *out_retries = 0;

    uint8_t fc = req_pdu[0];
    size_t expected_rtu_len = 0;
    if (fc == 0x03 || fc == 0x04) {
        if (req_pdu_len != 5) return MB_RAW_FRAME_ERR;
        uint16_t cnt = (uint16_t)((req_pdu[3] << 8) | req_pdu[4]);
        if (cnt == 0 || cnt > 125 || (size_t)(2 + cnt * 2) > max_resp_pdu) {
            return MB_RAW_FRAME_ERR;
        }
        expected_rtu_len = 5 + (size_t)cnt * 2;
    } else if (fc == 0x05 || fc == 0x06 || fc == 0x0F || fc == 0x10) {
        if (max_resp_pdu < 5) return MB_RAW_FRAME_ERR;
        expected_rtu_len = 8;
    } else {
        return MB_RAW_FRAME_ERR;
    }

    if (!s_bus_mutex) return MB_RAW_FRAME_ERR;

    static uint8_t tx[256];
    tx[0] = slave_id;
    memcpy(&tx[1], req_pdu, req_pdu_len);
    uint16_t crc = modbus_crc16(tx, 1 + req_pdu_len);
    tx[1 + req_pdu_len] = (uint8_t)(crc & 0xFF);
    tx[2 + req_pdu_len] = (uint8_t)(crc >> 8);
    size_t tx_len = 3 + req_pdu_len;

    mb_raw_status_t st = MB_RAW_TIMEOUT;
    for (int attempt = 0; attempt < MODBUS_MAX_RETRIES; attempt++) {
        /* Reject immediately while Auto-Scan is active */
        bool scan_busy = false;
        portENTER_CRITICAL(&s_scan_mux);
        scan_busy = s_scan_status.running || s_scan_requested;
        portEXIT_CRITICAL(&s_scan_mux);
        if (scan_busy) {
            return MB_RAW_BUSY;
        }

        /* Yield to internal 10 s poll task so TCP load never starves it */
        while (s_poll_waiting) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        xSemaphoreTake(s_bus_mutex, portMAX_DELAY);

        portENTER_CRITICAL(&s_scan_mux);
        scan_busy = s_scan_status.running || s_scan_requested;
        portEXIT_CRITICAL(&s_scan_mux);
        if (scan_busy) {
            xSemaphoreGive(s_bus_mutex);
            return MB_RAW_BUSY;
        }

        st = raw_pdu_once_locked(slave_id, fc, tx, tx_len, expected_rtu_len,
                                 resp_pdu, out_resp_pdu_len);
        xSemaphoreGive(s_bus_mutex);

        if (st == MB_RAW_OK || st == MB_RAW_EXCEPTION) {
            return st;
        }
        if (attempt + 1 < MODBUS_MAX_RETRIES) {
            if (out_retries) (*out_retries)++;
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    return st;
}

static bool is_sleep_zero_reg(uint16_t addr)
{
    /* Sleep-mode overrides: Status (1308=0), PV1_I (1319), Grid_I (1359), S/P/Q (1368..1373) */
    return addr == 1308 || addr == 1319 || addr == 1359 ||
           (addr >= 1368 && addr <= 1373);
}

bool modbus_rtu_cache_read_fc04(uint16_t frame_addr, uint16_t count,
                                uint8_t *resp_pdu, size_t max_resp_pdu,
                                size_t *out_resp_pdu_len)
{
    if (!resp_pdu || !out_resp_pdu_len || !s_cache_mutex ||
        count == 0 || count > 125 || (size_t)(2 + count * 2) > max_resp_pdu) {
        return false;
    }

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    check_midnight_cache_reset_locked();

    const mb_cache_block_t *blk = NULL;
    uint32_t req_end = (uint32_t)frame_addr + count;
    for (size_t i = 0; i < sizeof(s_cache) / sizeof(s_cache[0]); i++) {
        uint32_t blk_end = (uint32_t)s_cache[i].start_addr + s_cache[i].count;
        if (s_cache[i].valid &&
            frame_addr >= s_cache[i].start_addr &&
            req_end <= blk_end) {
            blk = &s_cache[i];
            break;
        }
    }

    if (!blk) {
        xSemaphoreGive(s_cache_mutex);
        return false;
    }

    resp_pdu[0] = 0x04;
    resp_pdu[1] = (uint8_t)(count * 2);
    for (uint16_t i = 0; i < count; i++) {
        uint16_t addr = (uint16_t)(frame_addr + i);
        uint16_t val = is_sleep_zero_reg(addr) ? 0 : blk->regs[addr - blk->start_addr];
        resp_pdu[2 + i * 2] = (uint8_t)(val >> 8);
        resp_pdu[3 + i * 2] = (uint8_t)(val & 0xFF);
    }
    *out_resp_pdu_len = 2 + (size_t)count * 2;
    xSemaphoreGive(s_cache_mutex);
    return true;
}

uint32_t modbus_rtu_get_stack_min_free(void)
{
    if (!s_poll_task) return 0;
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_poll_task) * sizeof(StackType_t));
}
