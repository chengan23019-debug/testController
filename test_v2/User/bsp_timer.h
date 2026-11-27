#ifndef BSP_TIMER_H
#define BSP_TIMER_H

#include "gd32f4xx.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 测速码盘默认每转脉冲数 PPR (Pulses Per Revolution) */
#ifndef SPEED_PULSE_PPR
#define SPEED_PULSE_PPR         60U
#endif

/* 定时器引脚映射 (Input1: PA15 -> TIMER1_CH0, Input2: PA3 -> TIMER1_CH3) */
#define SPEED_TIMER_RCU         RCU_TIMER1
#define SPEED_TIMER             TIMER1
#define SPEED_TIMER_GPIO_RCU    RCU_GPIOA
#define SPEED_TIMER_GPIO_PORT   GPIOA
#define SPEED_TIMER_PIN         GPIO_PIN_15
#define SPEED_TIMER_PIN2        GPIO_PIN_3
#define SPEED_TIMER_AF          GPIO_AF_1
#define SPEED_TIMER_CHANNEL     TIMER_CH_0
#define SPEED_TIMER_CHANNEL2    TIMER_CH_3
#define SPEED_TIMER_IRQn        TIMER1_IRQn

/* 通道索引定义 */
#define SPEED_CH_IN1            0U  /* PA15 / Input1 */
#define SPEED_CH_IN2            1U  /* PA3  / Input2 */

/* 驱动接口声明 */
void     bsp_timer_init(void);
float    bsp_timer_get_freq_hz(uint8_t ch);
float    bsp_timer_get_speed_rpm(void);
float    bsp_timer_get_speed_rpm_ch(uint8_t ch);
void     bsp_timer_set_ppr(uint16_t ppr);
uint32_t bsp_timer_get_total_pulses(void);
uint32_t bsp_timer_get_total_pulses_ch(uint8_t ch);
void     bsp_timer_irq_handler(void);

/* 测速频率测试日志任务 */
void     app_task_speed_test(void *pvParameters);
void     bsp_timer_create_test_task(uint32_t priority);

#ifdef __cplusplus
}
#endif

#endif /* BSP_TIMER_H */
