/*!
    \file    bsp_rs485_tc.h
    \brief   北京山河行热电偶温度采集模块 RS485 驱动与测试 (USART5: PG14-TX, PG9-RX)
    \version 2026-10-26
*/

#ifndef BSP_RS485_TC_H
#define BSP_RS485_TC_H

#include "gd32f4xx.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 
 * ============================================================================
 * RS485 硬件接口定义 (GD32F470ZGT6 立创·梁山派)
 * 硬件外设: USART5 (PG14: TX, PG9: RX), AF8 复用
 * 硬件类型: 自收发 RS485 模块 (无需 DIR/DE 流向控制引脚)
 * 连线说明:
 *   MCU PG14 (TX)  -->  自收发 485 模块 TXD
 *   MCU PG9  (RX)  <--  自收发 485 模块 RXD
 *   MCU 3.3V/5V    -->  485 模块 VCC (根据模块标称电压)
 *   MCU GND        -->  485 模块 GND (必须共地)
 *   485 模块 A     -->  山河行热电偶 A
 *   485 模块 B     -->  山河行热电偶 B
 * ============================================================================
 */
#define RS485_TC_USART               USART5
#define RS485_TC_USART_CLK           RCU_USART5
#define RS485_TC_GPIO_CLK            RCU_GPIOG
#define RS485_TC_GPIO_PORT           GPIOG
#define RS485_TC_TX_PIN              GPIO_PIN_14
#define RS485_TC_RX_PIN              GPIO_PIN_9
#define RS485_TC_GPIO_AF             GPIO_AF_8
#define RS485_TC_IRQn                USART5_IRQn
#define RS485_TC_IRQHandler          USART5_IRQHandler

/* 中断优先级配置 (FreeRTOS 安全范围: >= 5) */
#define RS485_TC_PRE_PRIORITY        6
#define RS485_TC_SUB_PRIORITY        0

/* 
 * ============================================================================
 * 北京山河行热电偶模块 Modbus 参数与寄存器地址定义
 * ============================================================================
 */
#define RS485_TC_DEFAULT_ADDR        0x01U      /* 默认设备站号 (地址2000/0x07D0，默认1，广播255) */
#define RS485_TC_DEFAULT_BAUD        9600U      /* 默认波特率 9600 8-N-1 */

/* Modbus 功能码 */
#define TC_MODBUS_FC_READ_HOLDING    0x03U      /* 读保持寄存器 */
#define TC_MODBUS_FC_WRITE_SINGLE    0x06U      /* 写单个寄存器 */
#define TC_MODBUS_FC_WRITE_MULTIPLE  0x10U      /* 写多个寄存器 */

/* 核心寄存器起始地址 (按设备手册) */
#define TC_REG_TEMP_START            0x0000U    /* 通道 1 温度起始地址 (PLC 40001, 16位有符号) */
#define TC_REG_COMM_DEV_ADDR         0x07D0U    /* 2000 (0x07D0): 设备地址 (PLC 42001) */
#define TC_REG_COMM_RS232_BAUD       0x07D1U    /* 2001 (0x07D1): RS232 波特率 (PLC 42002) */
#define TC_REG_COMM_RS485_BAUD       0x07D2U    /* 2002 (0x07D2): RS485 波特率 (PLC 42003) */
#define TC_REG_SENSOR_TYPE_START     0x08FCU    /* 2300 (0x08FC): 传感器类型配置 (PLC 408FD, 0/1: K型) */

/* 最大支持通道数 (支持 2/4/6/8/12/16 通道系列) */
#define TC_MAX_CHANNELS              16U

/* 
 * ============================================================================
 * 热电偶测量与通信状态结构体
 * ============================================================================
 */
typedef struct {
    float    temperatures[TC_MAX_CHANNELS]; /* 各通道解析后的温度值 (℃) */
    int16_t  raw_temperatures[TC_MAX_CHANNELS]; /* 各通道原始寄存器数据 */
    uint8_t  valid_channels;                /* 有效通道数 (默认采集 8 通道) */
    
    uint16_t device_address;                /* 设备站号 (读取自 0x07D0) */
    uint16_t rs485_baud_code;               /* 485 波特率代码 (读取自 0x07D2, 0:9600, 8:115200) */
    
    bool     is_online;                     /* 模块是否正常响应 */
    uint32_t rx_success_count;              /* 成功应答次数 */
    uint32_t crc_error_count;               /* CRC 校验错误次数 */
    uint32_t timeout_count;                 /* 超时无应答次数 */
    uint32_t last_update_ms;                /* 上次更新时间戳 */
} rs485_tc_data_t;

/* 
 * ============================================================================
 * 外部 API 函数声明
 * ============================================================================
 */

/*!
    \brief      初始化 USART5 硬件与接收中断 (PG14: TX, PG9: RX, 9600 8-N-1)
    \param[in]  baudrate: 波特率 (默认 9600)
*/
void bsp_rs485_tc_init(uint32_t baudrate);

/*!
    \brief      同步读取各通道温度寄存器 (Modbus 功能码 0x03)
    \param[in]  slave_addr: 设备站号 (默认 0x01)
    \param[in]  start_reg: 起始寄存器地址 (默认 0x0000)
    \param[in]  channel_cnt: 要读取的通道数量 (如 8)
    \param[in]  timeout_ms: 最大等待超时 (推荐 150~250ms)
    \retval     bool: true 成功读取且校验正确, false 超时或校验失败
*/
bool rs485_tc_poll_temperatures(uint8_t slave_addr, uint16_t start_reg, uint8_t channel_cnt, uint32_t timeout_ms);

/*!
    \brief      同步读取设备通讯参数寄存器 (0x07D0 起读 3 个寄存器)
    \param[in]  slave_addr: 设备站号 (默认 0x01)
    \param[in]  timeout_ms: 最大等待超时 (推荐 150ms)
    \retval     bool: true 成功, false 失败
*/
bool rs485_tc_poll_device_info(uint8_t slave_addr, uint32_t timeout_ms);

/*!
    \brief      获取最新热电偶温度数据快照 (线程安全)
    \param[out] out_data: 输出数据缓冲区
*/
void rs485_tc_get_data(rs485_tc_data_t *out_data);

/*!
    \brief      USART5 串口中断服务回调函数 (在 gd32f4xx_it.c 的 USART5_IRQHandler 中调用)
*/
void rs485_tc_uart_isr(void);

/*!
    \brief      计算 Modbus CRC16
*/
uint16_t rs485_tc_calc_crc16(const uint8_t *data, uint16_t length);

/*!
    \brief      FreeRTOS 后台异步温度采集与控制台调试显示任务
    \param[in]  pvParameters: 任务入参
*/
void app_task_rs485_tc(void *pvParameters);

/*!
    \brief      创建并启动热电偶测试任务
    \param[in]  priority: 任务优先级 (建议 4 或 5)
*/
void rs485_tc_create_test_task(uint32_t priority);

#ifdef __cplusplus
}
#endif

#endif /* BSP_RS485_TC_H */
