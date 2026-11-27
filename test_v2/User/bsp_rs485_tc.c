/*!
    \file    bsp_rs485_tc.c
    \brief   北京山河行热电偶温度采集模块 RS485 驱动与调试测试 (USART5: PG14/PG9)
    \version 2026-10-26
*/

#include "bsp_rs485_tc.h"
#include <string.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"

/* 接收缓冲区大小 (16通道响应帧约为 37 字节) */
#define TC_RX_BUF_SIZE                128U

/* 私有内部变量 */
static uint8_t          sg_tc_rx_buf[TC_RX_BUF_SIZE];
static volatile uint16_t sg_tc_rx_len = 0;

static rs485_tc_data_t  sg_tc_data;
static uint8_t          sg_tc_consecutive_timeouts = 0;

/* 
 * ============================================================================
 * CRC-16 (Modbus RTU: 多项式 0xA001) 计算函数
 * ============================================================================
 */
uint16_t rs485_tc_calc_crc16(const uint8_t *data, uint16_t length)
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
 * 硬件初始化: USART5 (PG14:TX, PG9:RX, AF8 复用)
 * ============================================================================
 */
void bsp_rs485_tc_init(uint32_t baudrate)
{
    /* 1. 使能 GPIOG 与 USART5 时钟 */
    rcu_periph_clock_enable(RS485_TC_GPIO_CLK);
    rcu_periph_clock_enable(RS485_TC_USART_CLK);

    /* 2. 配置 PG14 (TX) 与 PG9 (RX) 复用功能为 AF8 */
    gpio_af_set(RS485_TC_GPIO_PORT, RS485_TC_GPIO_AF, RS485_TC_TX_PIN | RS485_TC_RX_PIN);
    gpio_mode_set(RS485_TC_GPIO_PORT, GPIO_MODE_AF, GPIO_PUPD_PULLUP, RS485_TC_TX_PIN | RS485_TC_RX_PIN);
    gpio_output_options_set(RS485_TC_GPIO_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, RS485_TC_TX_PIN);

    /* 3. 复位并配置 USART5 串口参数 (8-N-1) */
    usart_deinit(RS485_TC_USART);
    usart_baudrate_set(RS485_TC_USART, baudrate);
    usart_word_length_set(RS485_TC_USART, USART_WL_8BIT);
    usart_stop_bit_set(RS485_TC_USART, USART_STB_1BIT);
    usart_parity_config(RS485_TC_USART, USART_PM_NONE);
    usart_hardware_flow_coherence_config(RS485_TC_USART, USART_HCM_NONE);

    /* 使能发送与接收 */
    usart_transmit_config(RS485_TC_USART, USART_TRANSMIT_ENABLE);
    usart_receive_config(RS485_TC_USART, USART_RECEIVE_ENABLE);

    /* 4. 使能 USART5 接收中断 (RBNE) */
    nvic_irq_enable(RS485_TC_IRQn, RS485_TC_PRE_PRIORITY, RS485_TC_SUB_PRIORITY);
    usart_interrupt_enable(RS485_TC_USART, USART_INT_RBNE);

    /* 5. 使能 USART5 */
    usart_enable(RS485_TC_USART);

    /* 6. 初始化缓存数据 */
    memset(&sg_tc_data, 0, sizeof(sg_tc_data));
    sg_tc_data.is_online = false;
    sg_tc_data.valid_channels = 8;
    sg_tc_consecutive_timeouts = 0;
}

/* 
 * ============================================================================
 * 底层串口发送辅助函数 (带超时计数)
 * ============================================================================
 */
static void tc_usart_send_bytes(const uint8_t *data, uint16_t length)
{
    uint16_t i;
    volatile uint32_t timeout;

    usart_flag_clear(RS485_TC_USART, USART_FLAG_TC);

    for (i = 0; i < length; i++) {
        timeout = 50000U;
        while ((RESET == usart_flag_get(RS485_TC_USART, USART_FLAG_TBE)) && (timeout > 0)) {
            timeout--;
        }
        usart_data_transmit(RS485_TC_USART, (uint8_t)data[i]);
    }

    timeout = 100000U;
    while ((RESET == usart_flag_get(RS485_TC_USART, USART_FLAG_TC)) && (timeout > 0)) {
        timeout--;
    }
}

/* 
 * ============================================================================
 * USART5 中断服务回调实现 (单字节存入静态缓冲)
 * ============================================================================
 */
void rs485_tc_uart_isr(void)
{
    uint8_t ch;

    /* 1. 溢出错误 (ORERR) 保护清理 */
    if (RESET != usart_flag_get(RS485_TC_USART, USART_FLAG_ORERR)) {
        (void)USART_STAT0(RS485_TC_USART);
        (void)USART_DATA(RS485_TC_USART);
    }

    /* 2. 接收字符中断 (RBNE) */
    if (RESET != usart_interrupt_flag_get(RS485_TC_USART, USART_INT_FLAG_RBNE)) {
        ch = (uint8_t)usart_data_receive(RS485_TC_USART);
        if (sg_tc_rx_len < TC_RX_BUF_SIZE) {
            sg_tc_rx_buf[sg_tc_rx_len++] = ch;
        }
    }
}

/* 
 * ============================================================================
 * 同步轮询热电偶温度数据 (Modbus FC 0x03)
 * ============================================================================
 */
bool rs485_tc_poll_temperatures(uint8_t slave_addr, uint16_t start_reg, uint8_t channel_cnt, uint32_t timeout_ms)
{
    uint8_t  tx_buf[8];
    uint16_t tx_crc;
    uint16_t rx_crc, calc_crc;
    uint16_t expected_total_len;
    uint8_t  expected_byte_len;
    uint32_t wait_ticks;
    uint16_t last_len = 0;
    uint32_t silence_ticks = 0;
    uint8_t  i;
    int16_t  raw;

    if (channel_cnt > TC_MAX_CHANNELS) {
        channel_cnt = TC_MAX_CHANNELS;
    }

    /* 1. 组装 Modbus 读保持寄存器查询帧: [Addr] [03] [RegH] [RegL] [CntH] [CntL] [CRCL] [CRCH] */
    tx_buf[0] = slave_addr;
    tx_buf[1] = TC_MODBUS_FC_READ_HOLDING;
    tx_buf[2] = (uint8_t)(start_reg >> 8);
    tx_buf[3] = (uint8_t)(start_reg & 0xFFU);
    tx_buf[4] = 0x00U;
    tx_buf[5] = channel_cnt;

    tx_crc = rs485_tc_calc_crc16(tx_buf, 6);
    tx_buf[6] = (uint8_t)(tx_crc & 0xFFU);
    tx_buf[7] = (uint8_t)((tx_crc >> 8) & 0xFFU);

    /* 2. 清空接收缓冲区 */
    sg_tc_rx_len = 0;

    /* 3. 发送 Modbus 查询指令 */
    tc_usart_send_bytes(tx_buf, 8);

    /* 4. 等待应答 (期望长度: 1地址 + 1功能码 + 1字节数 + channel_cnt*2字节数据 + 2CRC) */
    expected_byte_len = channel_cnt * 2U;
    expected_total_len = (uint16_t)expected_byte_len + 5U;

    wait_ticks = timeout_ms;
    while (wait_ticks > 0) {
        if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            volatile uint32_t wait_cnt = 20000U;
            while (wait_cnt--) { __NOP(); }
        }
        wait_ticks--;

        if (sg_tc_rx_len > 0) {
            if (sg_tc_rx_len == last_len) {
                silence_ticks++;
                /* 静默超过 10ms 且至少达到期望长度或收到完整一帧 */
                if (silence_ticks >= 10 && sg_tc_rx_len >= 5) {
                    break;
                }
            } else {
                last_len = sg_tc_rx_len;
                silence_ticks = 0;
                if (sg_tc_rx_len >= expected_total_len) {
                    break;
                }
            }
        }
    }

    /* 5. 超时判断 */
    if (sg_tc_rx_len < 5) {
        taskENTER_CRITICAL();
        sg_tc_data.timeout_count++;
        sg_tc_consecutive_timeouts++;
        if (sg_tc_consecutive_timeouts >= 3) {
            sg_tc_data.is_online = false;
        }
        taskEXIT_CRITICAL();
        return false;
    }

    /* 6. 地址与功能码校验 */
    if (sg_tc_rx_buf[0] != slave_addr || sg_tc_rx_buf[1] != TC_MODBUS_FC_READ_HOLDING) {
        return false;
    }

    /* 7. 长度校验 */
    if (sg_tc_rx_buf[2] < expected_byte_len || sg_tc_rx_len < expected_total_len) {
        return false;
    }

    /* 8. CRC16 校验 */
    calc_crc = rs485_tc_calc_crc16(sg_tc_rx_buf, expected_total_len - 2U);
    rx_crc = ((uint16_t)sg_tc_rx_buf[expected_total_len - 1U] << 8) | sg_tc_rx_buf[expected_total_len - 2U];
    if (calc_crc != rx_crc) {
        taskENTER_CRITICAL();
        sg_tc_data.crc_error_count++;
        taskEXIT_CRITICAL();
        return false;
    }

    /* 9. 解析各通道温度 (大端 Big-Endian 16位有符号整数，分辨率通常为 0.1 ℃) */
    taskENTER_CRITICAL();
    sg_tc_data.valid_channels = channel_cnt;
    for (i = 0; i < channel_cnt; i++) {
        raw = (int16_t)(((uint16_t)sg_tc_rx_buf[3 + i * 2] << 8) | sg_tc_rx_buf[4 + i * 2]);
        sg_tc_data.raw_temperatures[i] = raw;
        sg_tc_data.temperatures[i] = (float)raw / 10.0f; /* 0.1 ℃ 精度 */
    }

    sg_tc_data.rx_success_count++;
    sg_tc_data.is_online = true;
    sg_tc_consecutive_timeouts = 0;
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        sg_tc_data.last_update_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    }
    taskEXIT_CRITICAL();

    return true;
}

/* 
 * ============================================================================
 * 同步读取设备参数信息 (0x07D0 读 3 寄存器: 设备地址与波特率)
 * ============================================================================
 */
bool rs485_tc_poll_device_info(uint8_t slave_addr, uint32_t timeout_ms)
{
    uint8_t  tx_buf[8];
    uint16_t tx_crc, rx_crc, calc_crc;
    uint32_t wait_ticks;

    tx_buf[0] = slave_addr;
    tx_buf[1] = TC_MODBUS_FC_READ_HOLDING;
    tx_buf[2] = (uint8_t)(TC_REG_COMM_DEV_ADDR >> 8);
    tx_buf[3] = (uint8_t)(TC_REG_COMM_DEV_ADDR & 0xFFU);
    tx_buf[4] = 0x00U;
    tx_buf[5] = 0x03U; /* 读 3 个寄存器 */

    tx_crc = rs485_tc_calc_crc16(tx_buf, 6);
    tx_buf[6] = (uint8_t)(tx_crc & 0xFFU);
    tx_buf[7] = (uint8_t)((tx_crc >> 8) & 0xFFU);

    sg_tc_rx_len = 0;
    tc_usart_send_bytes(tx_buf, 8);

    wait_ticks = timeout_ms;
    while (wait_ticks > 0) {
        if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            volatile uint32_t wait_cnt = 20000U;
            while (wait_cnt--) { __NOP(); }
        }
        wait_ticks--;
        if (sg_tc_rx_len >= 11) break; /* 1+1+1+6+2 = 11字节 */
    }

    if (sg_tc_rx_len < 11) return false;
    if (sg_tc_rx_buf[0] != slave_addr || sg_tc_rx_buf[1] != TC_MODBUS_FC_READ_HOLDING) return false;

    calc_crc = rs485_tc_calc_crc16(sg_tc_rx_buf, 9);
    rx_crc = ((uint16_t)sg_tc_rx_buf[10] << 8) | sg_tc_rx_buf[9];
    if (calc_crc != rx_crc) return false;

    taskENTER_CRITICAL();
    sg_tc_data.device_address  = ((uint16_t)sg_tc_rx_buf[3] << 8) | sg_tc_rx_buf[4];
    sg_tc_data.rs485_baud_code = ((uint16_t)sg_tc_rx_buf[7] << 8) | sg_tc_rx_buf[8];
    taskEXIT_CRITICAL();

    return true;
}

/* 
 * ============================================================================
 * 获取最新电量快照 (线程安全)
 * ============================================================================
 */
void rs485_tc_get_data(rs485_tc_data_t *out_data)
{
    if (out_data == NULL) return;
    taskENTER_CRITICAL();
    memcpy(out_data, &sg_tc_data, sizeof(rs485_tc_data_t));
    taskEXIT_CRITICAL();
}

/* 
 * ============================================================================
 * FreeRTOS 异步温度采集与控制台调试显示任务 (1秒周期)
 * ============================================================================
 */
void app_task_rs485_tc(void *pvParameters)
{
    uint32_t cycle = 0;
    uint16_t b;
    bool ok;

    (void)pvParameters;
    (void)b;
    (void)ok;

    // printf("\r\n[RS485-TC] Task Started! Target: Shanhexing Thermocouple Module (USART5: PG14-TX, PG9-RX, 9600 8N1)\r\n");

    /* 启动初次延迟 500ms，等待传感器上电稳定 */
    vTaskDelay(pdMS_TO_TICKS(500));

    for (;;) {
        cycle++;

        /* 1. 尝试读取前 8 路温度 (Modbus 起始 0x0000, 8寄存器) */
        ok = rs485_tc_poll_temperatures(RS485_TC_DEFAULT_ADDR, TC_REG_TEMP_START, 8, 200);

#if 0   /* 临时屏蔽 RS485-TC 周期打印日志 */
        if (ok) {
            /* 格式化控制台输出 */
            printf("\r\n======================================================================\r\n");
            printf("[RS485-TC #%u] COMM SUCCESS! Module is ONLINE (OK:%u, Timeout:%u, CRC_Err:%u)\r\n",
                   (unsigned int)cycle,
                   (unsigned int)sg_tc_data.rx_success_count,
                   (unsigned int)sg_tc_data.timeout_count,
                   (unsigned int)sg_tc_data.crc_error_count);

            /* 打印收到的原始十六进制报文 (方便现场硬件排查) */
            printf("[RAW-RX %uB]: ", (unsigned int)sg_tc_rx_len);
            for (b = 0; b < sg_tc_rx_len && b < 32; b++) {
                printf("%02X ", sg_tc_rx_buf[b]);
            }
            printf("\r\n");

            /* 打印各通道解析温度 */
            printf("----------------------------------------------------------------------\r\n");
            printf("CH1: %6.1f C | CH2: %6.1f C | CH3: %6.1f C | CH4: %6.1f C\r\n",
                   sg_tc_data.temperatures[0], sg_tc_data.temperatures[1],
                   sg_tc_data.temperatures[2], sg_tc_data.temperatures[3]);
            printf("CH5: %6.1f C | CH6: %6.1f C | CH7: %6.1f C | CH8: %6.1f C\r\n",
                   sg_tc_data.temperatures[4], sg_tc_data.temperatures[5],
                   sg_tc_data.temperatures[6], sg_tc_data.temperatures[7]);
            printf("======================================================================\r\n");
        } else {
            printf("[RS485-TC #%u] COMM TIMEOUT or ERROR! (Timeout Count: %u, CRC Error: %u)\r\n",
                   (unsigned int)cycle,
                   (unsigned int)sg_tc_data.timeout_count,
                   (unsigned int)sg_tc_data.crc_error_count);
            printf("  --> Check: 1. A/B wiring (try swap A/B); 2. 485 GND with LiangShanPi; 3. Module Power 9-30V\r\n");
        }
#endif

        /* 2. 每 5 个周期测试一次读取设备地址与波特率寄存器 (0x07D0) */
        if (cycle % 5 == 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            if (rs485_tc_poll_device_info(RS485_TC_DEFAULT_ADDR, 200)) {
                // printf("[RS485-TC] Device Info Read: Addr=%u, RS485 BaudCode=%u (0:9600)\r\n",
                //        (unsigned int)sg_tc_data.device_address, (unsigned int)sg_tc_data.rs485_baud_code);
            }
        }

        /* 3. 周期延时 1000ms (1Hz) */
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* 
 * ============================================================================
 * 创建 FreeRTOS 任务
 * ============================================================================
 */
void rs485_tc_create_test_task(uint32_t priority)
{
    xTaskCreate(app_task_rs485_tc, "RS485_TC_Task", 1024, NULL, priority, NULL);
}
