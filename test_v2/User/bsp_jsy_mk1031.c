/*!
    \file    bsp_jsy_mk1031.c
    \brief   JSY-MK-1031 AC/DC Energy & Power Meter Driver Implementation (Robust Polling)
    \version 2026-10-25
*/

#include "bsp_jsy_mk1031.h"
#include "bsp_flash_cfg.h"
#include "app_dyno_global.h"
#include "app_dyno_control.h"
#include <string.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"

/* 接收缓冲区大小 (单帧 35~45 字节) */
#define JSY_RX_BUF_SIZE                128U

/* 私有内部变量 */
static uint8_t           sg_rx_buf[JSY_RX_BUF_SIZE];
static volatile uint16_t sg_rx_len = 0;

static jsy_mk1031_data_t sg_jsy_data;
static uint8_t           sg_consecutive_timeouts = 0;
static uint32_t          sg_active_baud = JSY_MK1031_DEFAULT_BAUD;
static dyno_pid_state_t  sg_pin_outer_pid;
static volatile uint8_t  sg_manual_elec_mode = (uint8_t)ELEC_TYPE_AC;
static volatile uint8_t  sg_hw_elec_mode = 0U; /* 0=未知, 1=AC(0x01), 2=DC(0x02) */
static volatile bool     sg_hw_switch_pending = false;

/* 
 * ============================================================================
 * CRC-16 (Modbus RTU: 多项式 0xA001) 计算函数
 * ============================================================================
 */
uint16_t jsy_mk1031_calc_crc16(const uint8_t *data, uint16_t length)
{
    uint16_t crc = 0xFFFFU;
    uint16_t i, j;

    for (i = 0; i < length; i++) {
        crc ^= (uint16_t)data[i];
        for (j = 0; j < 8; j++) {
            if (crc & 0x0001U) {
                crc = (crc >> 1) ^ 0xA001U;
            } else {
                crc = crc >> 1;
            }
        }
    }
    return crc;
}

/* 
 * ============================================================================
 * 硬件初始化: USART1 (PD5:TX, PD6:RX, AF7)
 * ============================================================================
 */
static void jsy_uart_hw_init(uint32_t baudrate)
{
    /* 1. 使能 GPIOD 与 USART1 时钟 */
    rcu_periph_clock_enable(JSY_MK1031_GPIO_CLK);
    rcu_periph_clock_enable(JSY_MK1031_USART_CLK);

    /* 2. 配置 PD5 (TX) 与 PD6 (RX) 复用功能为 AF7 */
    gpio_af_set(JSY_MK1031_GPIO_PORT, JSY_MK1031_GPIO_AF, JSY_MK1031_TX_PIN | JSY_MK1031_RX_PIN);
    gpio_mode_set(JSY_MK1031_GPIO_PORT, GPIO_MODE_AF, GPIO_PUPD_PULLUP, JSY_MK1031_TX_PIN | JSY_MK1031_RX_PIN);
    gpio_output_options_set(JSY_MK1031_GPIO_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, JSY_MK1031_TX_PIN);

    /* 3. 复位并配置 USART1 串口参数 (8-N-1) */
    usart_deinit(JSY_MK1031_USART);
    usart_baudrate_set(JSY_MK1031_USART, baudrate);
    usart_word_length_set(JSY_MK1031_USART, USART_WL_8BIT);
    usart_stop_bit_set(JSY_MK1031_USART, USART_STB_1BIT);
    usart_parity_config(JSY_MK1031_USART, USART_PM_NONE);
    usart_hardware_flow_coherence_config(JSY_MK1031_USART, USART_HCM_NONE);

    /* 使能发送与接收 */
    usart_transmit_config(JSY_MK1031_USART, USART_TRANSMIT_ENABLE);
    usart_receive_config(JSY_MK1031_USART, USART_RECEIVE_ENABLE);

    /* 4. 使能 USART1 接收中断 (RBNE) */
    nvic_irq_enable(JSY_MK1031_IRQn, JSY_MK1031_PRE_PRIORITY, JSY_MK1031_SUB_PRIORITY);
    usart_interrupt_enable(JSY_MK1031_USART, USART_INT_RBNE);

    /* 5. 使能 USART1 */
    usart_enable(JSY_MK1031_USART);
}

void bsp_jsy_mk1031_init(uint32_t baudrate)
{
    sg_active_baud = (baudrate > 0U) ? baudrate : JSY_MK1031_DEFAULT_BAUD;
    jsy_uart_hw_init(sg_active_baud);

    /* 6. 初始化测量缓存，并从片内 Flash 读取上次关机保存的交直流模式 */
    memset(&sg_jsy_data, 0, sizeof(sg_jsy_data));
    sg_jsy_data.is_online = false;
    sg_consecutive_timeouts = 0;
    dyno_pid_reset(&sg_pin_outer_pid);

    {
        uint8_t saved_mode = bsp_flash_cfg_get()->elec_mode;
        if (saved_mode == (uint8_t)ELEC_TYPE_AC || saved_mode == (uint8_t)ELEC_TYPE_DC) {
            sg_manual_elec_mode = saved_mode;
        } else {
            sg_manual_elec_mode = (uint8_t)ELEC_TYPE_AC;
        }
        sg_hw_switch_pending = true; /* 上电自动校验模块硬件模式并与持久化配置对齐 */
    }
}

/* 
 * ============================================================================
 * 底层发送辅助函数 (带超时计数，绝对不挂死)
 * ============================================================================
 */
static void jsy_usart_send_bytes(const uint8_t *data, uint16_t len)
{
    uint16_t i;
    uint32_t timeout;

    /* 清除发送完成标志 */
    usart_flag_clear(JSY_MK1031_USART, USART_FLAG_TC);

    for (i = 0; i < len; i++) {
        /* 1. 等待发送缓冲区为空 (TBE) */
        timeout = 2000000U; /* 240MHz 主频下约 10~15ms 充足超时 */
        while ((RESET == usart_flag_get(JSY_MK1031_USART, USART_FLAG_TBE)) && (timeout > 0)) {
            timeout--;
        }
        /* 2. 写入数据寄存器 */
        usart_data_transmit(JSY_MK1031_USART, (uint8_t)data[i]);
    }

    /* 3. 等待所有字节物理引脚完全移出 (TC) */
    timeout = 2000000U;
    while ((RESET == usart_flag_get(JSY_MK1031_USART, USART_FLAG_TC)) && (timeout > 0)) {
        timeout--;
    }
}

/* 
 * ============================================================================
 * USART1 中断服务回调实现 (接收单字节，极简可靠)
 * ============================================================================
 */
void jsy_mk1031_uart_isr(void)
{
    /* 1. 溢出/帧错误 (ORERR / FERR) 保护清理 */
    if (RESET != usart_flag_get(JSY_MK1031_USART, USART_FLAG_ORERR) ||
        RESET != usart_flag_get(JSY_MK1031_USART, USART_FLAG_FERR) ||
        RESET != usart_flag_get(JSY_MK1031_USART, USART_FLAG_NERR)) {
        (void)USART_STAT0(JSY_MK1031_USART);
        (void)USART_DATA(JSY_MK1031_USART);
    }

    /* 2. 接收字符中断 (RBNE) */
    if (RESET != usart_interrupt_flag_get(JSY_MK1031_USART, USART_INT_FLAG_RBNE)) {
        uint8_t ch = (uint8_t)usart_data_receive(JSY_MK1031_USART);
        if (sg_rx_len < JSY_RX_BUF_SIZE) {
            sg_rx_buf[sg_rx_len++] = ch;
        }
    }
}

/* 
 * ============================================================================
 * 同步轮询一次 JSY-MK-1031 采样数据 (0x0048 开始读 15 个寄存器)
 * ============================================================================
 */
bool jsy_mk1031_poll_sync(uint8_t slave_addr, uint32_t timeout_ms)
{
    uint8_t  tx_buf[8];
    uint16_t tx_crc;
    uint16_t rx_crc, calc_crc;
    uint8_t  expected_data_len;
    uint16_t expected_total_len;
    uint16_t reg_count = JSY_READ_REG_COUNT_STANDARD; /* 读 15 个寄存器 (30字节数据) */

    uint32_t wait_ticks;
    uint16_t last_len = 0;
    uint32_t silence_ticks = 0;

    uint16_t raw_u;
    uint32_t raw_i;
    uint32_t raw_p;
    uint32_t raw_e;
    int16_t  raw_pf;
    uint16_t raw_f;

    /* 1. 组装 Modbus 查询帧: 01 03 00 48 00 0F [CRC_L] [CRC_H] */
    tx_buf[0] = slave_addr;
    tx_buf[1] = MODBUS_FC_READ_HOLDING_REGS;
    tx_buf[2] = (uint8_t)(JSY_REG_VOLTAGE >> 8);
    tx_buf[3] = (uint8_t)(JSY_REG_VOLTAGE & 0xFFU);
    tx_buf[4] = (uint8_t)(reg_count >> 8);
    tx_buf[5] = (uint8_t)(reg_count & 0xFFU);

    tx_crc = jsy_mk1031_calc_crc16(tx_buf, 6);
    tx_buf[6] = (uint8_t)(tx_crc & 0xFFU);        /* CRC 低字节在前 */
    tx_buf[7] = (uint8_t)((tx_crc >> 8) & 0xFFU); /* CRC 高字节在后 */

    /* 2. 清空接收缓冲区计数 */
    sg_rx_len = 0;

    /* 3. 发送 Modbus 查询指令 */
    jsy_usart_send_bytes(tx_buf, 8);

    /* 4. 等待应答接收：收到 35 字节或静默超时 */
    wait_ticks = timeout_ms;
    while (wait_ticks > 0) {
        if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            volatile uint32_t wait_cnt = 20000U;
            while (wait_cnt--) { __NOP(); }
        }
        wait_ticks--;

        if (sg_rx_len > 0) {
            if (sg_rx_len == last_len) {
                silence_ticks++;
                /* 静默超过 4ms (19200bps) 且至少收到了 5 字节，认为报文发送完毕 */
                if (silence_ticks >= JSY_MK1031_SILENCE_MS && sg_rx_len >= 5) {
                    break;
                }
            } else {
                last_len = sg_rx_len;
                silence_ticks = 0;
                /* 已收满 35 字节标准响应帧，直接跳出 */
                if (sg_rx_len >= 35) {
                    break;
                }
            }
        }
    }

    /* 5. 超时/残帧/校验失败统一自愈辅助 */
    if (sg_rx_len < 5) {
        bool need_uart_reset = false;
        taskENTER_CRITICAL();
        sg_jsy_data.timeout_count++;
        sg_consecutive_timeouts++;
        if (sg_consecutive_timeouts >= 3U) {
            sg_jsy_data.is_online = false;
            need_uart_reset = true;
            sg_consecutive_timeouts = 0U;
        }
        taskEXIT_CRITICAL();

        if (need_uart_reset) {
            /* 连续 3 次超时: 复位 USART1 清除潜在 ORE/FE 硬件锁死标志 */
            jsy_uart_hw_init(sg_active_baud);
        }
        return false;
    }

    /* 6. 校验地址与功能码 */
    if (sg_rx_buf[0] != slave_addr || sg_rx_buf[1] != MODBUS_FC_READ_HOLDING_REGS) {
        taskENTER_CRITICAL();
        sg_consecutive_timeouts++;
        if (sg_consecutive_timeouts >= 5U) {
            sg_jsy_data.is_online = false;
            sg_consecutive_timeouts = 0U;
        }
        taskEXIT_CRITICAL();
        return false;
    }

    /* 7. CRC 校验 */
    expected_data_len = sg_rx_buf[2];
    expected_total_len = (uint16_t)expected_data_len + 5U; /* 站号(1) + 功能码(1) + 字节数(1) + 数据(N) + CRC(2) */
    if (sg_rx_len < expected_total_len) {
        taskENTER_CRITICAL();
        sg_jsy_data.timeout_count++;
        sg_consecutive_timeouts++;
        if (sg_consecutive_timeouts >= 5U) {
            sg_jsy_data.is_online = false;
            sg_consecutive_timeouts = 0U;
        }
        taskEXIT_CRITICAL();
        return false;
    }

    calc_crc = jsy_mk1031_calc_crc16(sg_rx_buf, expected_total_len - 2U);
    rx_crc = ((uint16_t)sg_rx_buf[expected_total_len - 1U] << 8) | sg_rx_buf[expected_total_len - 2U];
    if (calc_crc != rx_crc) {
        taskENTER_CRITICAL();
        sg_jsy_data.crc_error_count++;
        sg_consecutive_timeouts++;
        if (sg_consecutive_timeouts >= 5U) {
            sg_jsy_data.is_online = false;
            sg_consecutive_timeouts = 0U;
        }
        taskEXIT_CRITICAL();
        return false;
    }

    /* 8. 数据解包与物理单位转换 (大端字节序 Big-Endian) */
    raw_u   = ((uint16_t)sg_rx_buf[3] << 8) | sg_rx_buf[4];
    raw_i   = ((uint32_t)sg_rx_buf[5] << 24) | ((uint32_t)sg_rx_buf[6] << 16) |
              ((uint32_t)sg_rx_buf[7] << 8)  | sg_rx_buf[8];
    raw_p   = ((uint32_t)sg_rx_buf[9] << 24) | ((uint32_t)sg_rx_buf[10] << 16) |
              ((uint32_t)sg_rx_buf[11] << 8) | sg_rx_buf[12];
    raw_e   = ((uint32_t)sg_rx_buf[13] << 24) | ((uint32_t)sg_rx_buf[14] << 16) |
              ((uint32_t)sg_rx_buf[15] << 8) | sg_rx_buf[16];
    raw_pf  = (int16_t)(((uint16_t)sg_rx_buf[17] << 8) | sg_rx_buf[18]);
    raw_f   = ((uint16_t)sg_rx_buf[19] << 8) | sg_rx_buf[20];

    /* 9. 原子更新内部测量数据 */
    taskENTER_CRITICAL();

    sg_jsy_data.voltage         = (float)raw_u / 100.0f;           /* 0.01V 分辨率 */
    sg_jsy_data.current         = (float)raw_i / 10000.0f;         /* 0.0001A 分辨率 */
    sg_jsy_data.active_power    = (float)raw_p / 10000.0f;         /* 0.0001W 分辨率，单位 W */
    sg_jsy_data.active_power_kw = sg_jsy_data.active_power / 1000.0f; /* 换算为 kW */
    sg_jsy_data.active_energy   = (float)raw_e / 100.0f;           /* 0.01kWh 分辨率 */
    sg_jsy_data.power_factor    = (float)raw_pf / 1000.0f;         /* 0.001 分辨率 */
    sg_jsy_data.frequency       = (float)raw_f / 100.0f;           /* 0.01Hz 分辨率 */

    sg_jsy_data.rx_success_count++;
    sg_jsy_data.is_online = true;
    sg_consecutive_timeouts = 0;
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        sg_jsy_data.last_update_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    }

    taskEXIT_CRITICAL();

    return true;
}

/* 
 * ============================================================================
 * 线程安全获取最新测量数据快照
 * ============================================================================
 */
void jsy_mk1031_get_data(jsy_mk1031_data_t *out_data)
{
    if (out_data == NULL) {
        return;
    }

    taskENTER_CRITICAL();
    memcpy(out_data, &sg_jsy_data, sizeof(jsy_mk1031_data_t));
    taskEXIT_CRITICAL();
}

static void jsy_wait_modbus_rx(uint16_t expected_len, uint32_t timeout_ms)
{
    uint32_t wait_ticks;
    uint16_t last_len = 0U;
    uint32_t silence_ticks = 0U;

    wait_ticks = timeout_ms;
    while (wait_ticks > 0U) {
        if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            volatile uint32_t wait_cnt = 20000U;
            while (wait_cnt--) { __NOP(); }
        }
        wait_ticks--;

        if (sg_rx_len > 0U) {
            if (sg_rx_len == last_len) {
                silence_ticks++;
                if (silence_ticks >= JSY_MK1031_SILENCE_MS && sg_rx_len >= 5U) {
                    break;
                }
            } else {
                last_len = sg_rx_len;
                silence_ticks = 0U;
                if (sg_rx_len >= expected_len) {
                    break;
                }
            }
        }
    }
}

static bool jsy_read_hw_elec_mode(uint8_t slave_addr, uint32_t timeout_ms, uint8_t *out_mode)
{
    uint8_t tx_buf[8];
    uint16_t tx_crc;
    uint16_t rx_crc, calc_crc;

    if (out_mode == NULL) {
        return false;
    }

    tx_buf[0] = slave_addr;
    tx_buf[1] = MODBUS_FC_READ_HOLDING_REGS;
    tx_buf[2] = (uint8_t)(JSY_REG_MODEL_2 >> 8);
    tx_buf[3] = (uint8_t)(JSY_REG_MODEL_2 & 0xFFU);
    tx_buf[4] = 0x00U;
    tx_buf[5] = 0x01U;
    tx_crc = jsy_mk1031_calc_crc16(tx_buf, 6U);
    tx_buf[6] = (uint8_t)(tx_crc & 0xFFU);
    tx_buf[7] = (uint8_t)((tx_crc >> 8) & 0xFFU);

    sg_rx_len = 0U;
    jsy_usart_send_bytes(tx_buf, 8U);
    jsy_wait_modbus_rx(7U, timeout_ms);

    if (sg_rx_len < 7U) {
        return false;
    }
    if (sg_rx_buf[0] != slave_addr || sg_rx_buf[1] != MODBUS_FC_READ_HOLDING_REGS || sg_rx_buf[2] != 2U) {
        return false;
    }

    calc_crc = jsy_mk1031_calc_crc16(sg_rx_buf, 5U);
    rx_crc = ((uint16_t)sg_rx_buf[6] << 8) | sg_rx_buf[5];
    if (calc_crc != rx_crc) {
        return false;
    }

    *out_mode = sg_rx_buf[3];
    return true;
}

static bool jsy_read_hw_info(uint8_t slave_addr, uint32_t timeout_ms, uint16_t *out_model1, uint16_t *out_model2)
{
    uint8_t tx_buf[8];
    uint16_t tx_crc;
    uint16_t rx_crc, calc_crc;

    tx_buf[0] = slave_addr;
    tx_buf[1] = MODBUS_FC_READ_HOLDING_REGS;
    tx_buf[2] = (uint8_t)(JSY_REG_MODEL_1 >> 8);
    tx_buf[3] = (uint8_t)(JSY_REG_MODEL_1 & 0xFFU);
    tx_buf[4] = 0x00U;
    tx_buf[5] = 0x02U;
    tx_crc = jsy_mk1031_calc_crc16(tx_buf, 6U);
    tx_buf[6] = (uint8_t)(tx_crc & 0xFFU);
    tx_buf[7] = (uint8_t)((tx_crc >> 8) & 0xFFU);

    sg_rx_len = 0U;
    jsy_usart_send_bytes(tx_buf, 8U);
    jsy_wait_modbus_rx(9U, timeout_ms);

    if (sg_rx_len < 9U) {
        return false;
    }
    if (sg_rx_buf[0] != slave_addr || sg_rx_buf[1] != MODBUS_FC_READ_HOLDING_REGS || sg_rx_buf[2] != 4U) {
        return false;
    }

    calc_crc = jsy_mk1031_calc_crc16(sg_rx_buf, 7U);
    rx_crc = ((uint16_t)sg_rx_buf[8] << 8) | sg_rx_buf[7];
    if (calc_crc != rx_crc) {
        return false;
    }

    if (out_model1 != NULL) {
        *out_model1 = ((uint16_t)sg_rx_buf[3] << 8) | sg_rx_buf[4];
    }
    if (out_model2 != NULL) {
        *out_model2 = ((uint16_t)sg_rx_buf[5] << 8) | sg_rx_buf[6];
    }
    return true;
}

static bool jsy_send_hw_sig_src_switch(uint8_t slave_addr, uint16_t reg_val, uint32_t timeout_ms)
{
    uint8_t tx_buf[11];
    uint16_t tx_crc;
    uint16_t rx_crc, calc_crc;

    /* 功能码 0x10 写 0x0005 = reg_val (手册标准为 0x0001; 部分固件兼容 0x0002) */
    tx_buf[0]  = slave_addr;
    tx_buf[1]  = MODBUS_FC_WRITE_MULTIPLE_REGS;
    tx_buf[2]  = (uint8_t)(JSY_REG_SIG_SRC_CFG >> 8);
    tx_buf[3]  = (uint8_t)(JSY_REG_SIG_SRC_CFG & 0xFFU);
    tx_buf[4]  = 0x00U;
    tx_buf[5]  = 0x01U;
    tx_buf[6]  = 0x02U;
    tx_buf[7]  = (uint8_t)((reg_val >> 8) & 0xFFU);
    tx_buf[8]  = (uint8_t)(reg_val & 0xFFU);
    tx_crc = jsy_mk1031_calc_crc16(tx_buf, 9U);
    tx_buf[9]  = (uint8_t)(tx_crc & 0xFFU);
    tx_buf[10] = (uint8_t)((tx_crc >> 8) & 0xFFU);

    sg_rx_len = 0U;
    jsy_usart_send_bytes(tx_buf, 11U);
    jsy_wait_modbus_rx(8U, timeout_ms);

    if (sg_rx_len < 8U) {
        return false;
    }
    if (sg_rx_buf[0] != slave_addr || sg_rx_buf[1] != MODBUS_FC_WRITE_MULTIPLE_REGS) {
        return false;
    }

    calc_crc = jsy_mk1031_calc_crc16(sg_rx_buf, 6U);
    rx_crc = ((uint16_t)sg_rx_buf[7] << 8) | sg_rx_buf[6];
    return (calc_crc == rx_crc);
}

bool jsy_mk1031_request_elec_mode(uint8_t elec_type)
{
    if (elec_type != (uint8_t)ELEC_TYPE_AC && elec_type != (uint8_t)ELEC_TYPE_DC) {
        return false;
    }

    taskENTER_CRITICAL();
    sg_manual_elec_mode = elec_type;
    sg_hw_switch_pending = true;
    taskEXIT_CRITICAL();

    printf("[JSY] Manual elec_mode = %u (%s), trigger HW 0x0005\r\n",
           (unsigned int)elec_type,
           (elec_type == (uint8_t)ELEC_TYPE_DC) ? "DC" : "AC");
    return true;
}

/* 
 * ============================================================================
 * Task_ElecSensor: 10Hz (100ms) 电参采集、效率计算与恒输入功率外环 PID
 * ============================================================================
 */
void app_task_jsy_mk1031(void *pvParameters)
{
    uint8_t slave_addr = JSY_MK1031_DEFAULT_ADDR;
    TickType_t last_wake_tick;
    jsy_mk1031_data_t cur_data;
    dyno_telemetry_snapshot_t snap;
    dyno_ctrl_ctx_t ctx;
    dyno_pid_config_t pin_cfg;
    uint32_t last_mode_seq = 0U;
    uint8_t elec_type;
    bool do_hw_switch;
    float elec_p;
    float pf;
    float freq;
    float eff;
    float t_ref;
    uint32_t dbg_cnt = 0U;

    (void)pvParameters;

    last_wake_tick = xTaskGetTickCount();

    /* 上电先读取一次模块 0x0001 寄存器，同步模块真实硬件模式 (避免默认 AC 与模块实际 DC 错位) */
    {
        uint8_t init_hw_mode = 0U;
        vTaskDelay(pdMS_TO_TICKS(100));
        if (jsy_read_hw_elec_mode(slave_addr, 200U, &init_hw_mode) &&
            (init_hw_mode == (uint8_t)ELEC_TYPE_AC || init_hw_mode == (uint8_t)ELEC_TYPE_DC)) {
            taskENTER_CRITICAL();
            sg_hw_elec_mode = init_hw_mode;
            if (!sg_hw_switch_pending) {
                sg_manual_elec_mode = init_hw_mode;
            }
            taskEXIT_CRITICAL();
            printf("[JSY] Init HW 0x0001 = 0x%02X (%s)\r\n",
                   (unsigned int)init_hw_mode,
                   (init_hw_mode == (uint8_t)ELEC_TYPE_DC) ? "DC" : "AC");
        }
    }

    for (;;) {
        uint8_t target_mode;
        taskENTER_CRITICAL();
        do_hw_switch = sg_hw_switch_pending;
        sg_hw_switch_pending = false;
        target_mode = sg_manual_elec_mode;
        taskEXIT_CRITICAL();

        if (do_hw_switch) {
            uint8_t hw_mode = 0U;
            uint16_t model1 = 0U;
            uint16_t model2 = 0U;
            uint8_t retry;
            bool read_ok;
            bool ok10;

            vTaskDelay(pdMS_TO_TICKS(50));

            /* 1. 先读 0x0000 & 0x0001 确认模块型号、固件版本与当前真实硬件模式 */
            read_ok = jsy_read_hw_info(slave_addr, 200U, &model1, &model2);
            if (read_ok) {
                hw_mode = (uint8_t)(model2 >> 8);
                if (hw_mode == (uint8_t)ELEC_TYPE_AC || hw_mode == (uint8_t)ELEC_TYPE_DC) {
                    sg_hw_elec_mode = hw_mode;
                }
            }
            printf("[JSY] Pre-switch ok=%u model1=0x%04X model2=0x%04X (mode=0x%02X ver=0x%02X) target=%u (%s)\r\n",
                   (unsigned int)read_ok,
                   (unsigned int)model1,
                   (unsigned int)model2,
                   (unsigned int)hw_mode,
                   (unsigned int)(model2 & 0xFFU),
                   (unsigned int)target_mode,
                   (target_mode == (uint8_t)ELEC_TYPE_DC) ? "DC" : "AC");

            if (!read_ok || hw_mode != target_mode) {
                /* 2. 实测 ver=0x05 固件: 0x0005 写 0x0001=AC, 0x0002=DC */
                uint16_t switch_val = (target_mode == (uint8_t)ELEC_TYPE_DC) ? 0x0002U : 0x0001U;
                ok10 = jsy_send_hw_sig_src_switch(slave_addr, switch_val, 400U);
                printf("[JSY] HW switch FC10 0x0005=0x%04X ok=%u rx_len=%u\r\n",
                       (unsigned int)switch_val, (unsigned int)ok10, (unsigned int)sg_rx_len);

                /* 3. 等待模块重启 (~1s) 并校验 0x0001 确实切换到目标模式 */
                for (retry = 0U; retry < 8U; retry++) {
                    vTaskDelay(pdMS_TO_TICKS(250));
                    if (jsy_read_hw_elec_mode(slave_addr, 200U, &hw_mode)) {
                        if (hw_mode == (uint8_t)ELEC_TYPE_AC || hw_mode == (uint8_t)ELEC_TYPE_DC) {
                            sg_hw_elec_mode = hw_mode;
                        }
                        printf("[JSY] HW 0x0001 after switch (try %u): 0x%02X (%s)\r\n",
                               (unsigned int)(retry + 1U),
                               (unsigned int)hw_mode,
                               (hw_mode == (uint8_t)ELEC_TYPE_DC) ? "DC" :
                               ((hw_mode == (uint8_t)ELEC_TYPE_AC) ? "AC" : "UNKNOWN"));
                        if (hw_mode == target_mode) {
                            break;
                        }
                    }
                }
            }

            /* 4. 将用户目标模式持久化到片内 Flash (仅在值变化时写入，避免磨损 Flash) */
            if (bsp_flash_cfg_get()->elec_mode != target_mode) {
                dyno_persist_cfg_t cfg;
                memcpy(&cfg, bsp_flash_cfg_get(), sizeof(dyno_persist_cfg_t));
                cfg.elec_mode = target_mode;
                if (bsp_flash_cfg_update(&cfg, true)) {
                    printf("[JSY] Saved elec_mode=%u (%s) to Flash\r\n",
                           (unsigned int)target_mode,
                           (target_mode == (uint8_t)ELEC_TYPE_DC) ? "DC" : "AC");
                } else {
                    printf("[JSY] WARN: Failed to save elec_mode=%u to Flash\r\n",
                           (unsigned int)target_mode);
                }
            }
            last_wake_tick = xTaskGetTickCount();
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        /* 若上电时模块尚未就绪导致 sg_hw_elec_mode 未知，模块上线后补读一次 0x0001 */
        if (sg_hw_elec_mode == 0U && sg_jsy_data.is_online) {
            uint8_t sync_mode = 0U;
            if (jsy_read_hw_elec_mode(slave_addr, 200U, &sync_mode) &&
                (sync_mode == (uint8_t)ELEC_TYPE_AC || sync_mode == (uint8_t)ELEC_TYPE_DC)) {
                sg_hw_elec_mode = sync_mode;
                printf("[JSY] Synced HW 0x0001 = 0x%02X (%s)\r\n",
                       (unsigned int)sync_mode,
                       (sync_mode == (uint8_t)ELEC_TYPE_DC) ? "DC" : "AC");
            }
        }

        /* 9600bps 下单帧收发约 40~50ms, 最大等待 JSY_MK1031_POLL_TIMEOUT_MS */
        (void)jsy_mk1031_poll_sync(slave_addr, JSY_MK1031_POLL_TIMEOUT_MS);
        jsy_mk1031_get_data(&cur_data);

        app_dyno_get_snapshot(&snap);
        app_dyno_get_ctrl_ctx(&ctx);

        if (cur_data.is_online) {
            /* 优先上报模块 0x0001 真实硬件模式，避免“上位机显示 DC 但硬件仍在 AC”的假象 */
            if (sg_hw_elec_mode == (uint8_t)ELEC_TYPE_AC || sg_hw_elec_mode == (uint8_t)ELEC_TYPE_DC) {
                elec_type = sg_hw_elec_mode;
            } else {
                elec_type = sg_manual_elec_mode;
            }
            elec_p = cur_data.active_power;
            if (elec_type == (uint8_t)ELEC_TYPE_DC) {
                if (elec_p <= 0.001f) {
                    elec_p = cur_data.voltage * cur_data.current;
                }
                pf = 0.0f;
                freq = 0.0f;
            } else {
                pf = cur_data.power_factor;
                freq = cur_data.frequency;
            }
            if (elec_p > 1.0f && snap.mech_power_w > 0.0f) {
                eff = (snap.mech_power_w / elec_p) * 100.0f;
                if (eff > 100.0f) {
                    eff = 100.0f;
                }
            } else {
                eff = 0.0f;
            }
            app_dyno_update_elec(elec_type,
                                 cur_data.voltage,
                                 cur_data.current,
                                 elec_p,
                                 pf,
                                 freq,
                                 eff);
        } else {
            app_dyno_update_elec((uint8_t)ELEC_TYPE_OFFLINE, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        }

        if (++dbg_cnt >= 30U) {
            dbg_cnt = 0U;
            printf("[JSY] online=%u hw_mode=0x%02X U=%.2fV I=%.4fA P=%.2fW F=%.2fHz (ok=%u to=%u crc=%u)\r\n",
                   (unsigned int)cur_data.is_online,
                   (unsigned int)sg_hw_elec_mode,
                   cur_data.voltage,
                   cur_data.current,
                   cur_data.active_power,
                   cur_data.frequency,
                   (unsigned int)cur_data.rx_success_count,
                   (unsigned int)cur_data.timeout_count,
                   (unsigned int)cur_data.crc_error_count);
        }

        /* 恒输入功率 (MODE_CONST_PIN) 10Hz 串级外环 PID */
        if (ctx.mode == DYNO_MODE_CONST_PIN && !ctx.fault_locked && cur_data.is_online) {
            if (last_mode_seq != ctx.mode_change_seq) {
                last_mode_seq = ctx.mode_change_seq;
                dyno_pid_reset(&sg_pin_outer_pid);
            }
            app_dyno_get_pid_config(DYNO_PID_LOOP_PIN_OUTER, &pin_cfg);
            t_ref = dyno_pid_compute(&sg_pin_outer_pid, &pin_cfg,
                                     ctx.target_value - elec_p, 0.1f);
            app_dyno_set_pin_target_torque(t_ref);
        } else {
            last_mode_seq = ctx.mode_change_seq;
            dyno_pid_reset(&sg_pin_outer_pid);
            app_dyno_set_pin_target_torque(0.0f);
        }

        /* 严格 10Hz (100ms) 周期 */
        vTaskDelayUntil(&last_wake_tick, pdMS_TO_TICKS(100));
    }
}

/* 
 * ============================================================================
 * 启动 JSY-MK-1031 采样任务 API (分配 1024 字充足堆栈)
 * ============================================================================
 */
void jsy_mk1031_create_task(uint32_t priority)
{
    BaseType_t ret;
    ret = xTaskCreate(app_task_jsy_mk1031, "JSY_MK1031", 1024, NULL, priority, NULL);
    (void)ret;
#if 0
    if (ret != pdPASS) {
        printf("[ERROR] Failed to create JSY_MK1031 Task! ret = %d (Free Heap: %u bytes)\r\n", 
               (int)ret, (unsigned int)xPortGetFreeHeapSize());
    } else {
        printf("JSY_MK1031 Task Created (Stack: 1024, Priority: %u, Free Heap: %u bytes)\r\n", 
               (unsigned int)priority, (unsigned int)xPortGetFreeHeapSize());
    }
#endif
}
