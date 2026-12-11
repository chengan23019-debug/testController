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
 * 硬件引脚配置:
 * - RELAY_CTRL (K1 工具主电源 + JSY_L_IN 供电继电器) -> PE2 (高电平有效, 经与门 U23 + Q3 S8050H 驱动)
 * - 注意: PC0/PC2 已用于 EXMC SDRAM，切勿复用
 */
#define DYNO_IO_ENABLE_HW_PINS

#ifdef DYNO_IO_ENABLE_HW_PINS
#define BSP_RELAY_PWR_RCU         RCU_GPIOE
#define BSP_RELAY_PWR_PORT        GPIOE
#define BSP_RELAY_PWR_PIN         GPIO_PIN_2

/* 散热风扇与硬件急停输入引脚待原理图确认后取消注释 */
/*
#define BSP_RELAY_FAN_RCU         RCU_GPIOC
#define BSP_RELAY_FAN_PORT        GPIOC
#define BSP_RELAY_FAN_PIN         GPIO_PIN_1

#define BSP_ESTOP_IN_RCU          RCU_GPIOC
#define BSP_ESTOP_IN_PORT         GPIOC
#define BSP_ESTOP_IN_PIN          GPIO_PIN_2
#define BSP_ESTOP_ACTIVE_LEVEL    RESET
*/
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
