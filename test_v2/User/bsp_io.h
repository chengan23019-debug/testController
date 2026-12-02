/**
  ******************************************************************************
  * @file    bsp_io.h
  * @brief   测功机数字量 I/O 驱动 (继电器输出、硬件急停输入、台位号与 MCU UID)
  ******************************************************************************
  */

#ifndef __BSP_IO_H
#define __BSP_IO_H

#include "gd32f4xx.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 继电器掩码定义 (与 app_dyno_global.h 对齐) */
#define BSP_IO_RELAY_MAIN_POWER   (1U << 0)  /* Bit0: 被测工具主电源继电器 */
#define BSP_IO_RELAY_FAN          (1U << 1)  /* Bit1: 制动器散热风扇继电器 */

/*
 * 硬件引脚占位宏: 确认实际原理图引脚后取消注释 DYNO_IO_ENABLE_HW_PINS
 * 并修改对应的 RCU / PORT / PIN 定义即可立即生效。
 */
/* #define DYNO_IO_ENABLE_HW_PINS */

#ifdef DYNO_IO_ENABLE_HW_PINS
#define BSP_RELAY_PWR_RCU         RCU_GPIOC
#define BSP_RELAY_PWR_PORT        GPIOC
#define BSP_RELAY_PWR_PIN         GPIO_PIN_0

#define BSP_RELAY_FAN_RCU         RCU_GPIOC
#define BSP_RELAY_FAN_PORT        GPIOC
#define BSP_RELAY_FAN_PIN         GPIO_PIN_1

#define BSP_ESTOP_IN_RCU          RCU_GPIOC
#define BSP_ESTOP_IN_PORT         GPIOC
#define BSP_ESTOP_IN_PIN          GPIO_PIN_2
#define BSP_ESTOP_ACTIVE_LEVEL    RESET       /* 低电平触发急停 */
#endif

/* GD32F4xx 96-bit 唯一 ID 基地址 */
#define GD32_MCU_UID_BASE_ADDR    0x1FFF7A10U

void    bsp_io_init(void);
void    bsp_io_set_relays(uint8_t io_mask);
uint8_t bsp_io_get_relays(void);
bool    bsp_io_is_estop_active(void);
uint8_t bsp_io_get_station_id(void);
void    bsp_io_get_mcu_uid(uint32_t uid[3]);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_IO_H */
