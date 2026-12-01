/*!
    \file    bsp_timer.c
    \brief   GD32F470 Hardware Timer Input Capture M/T Speed & Frequency Measurement Driver
             Input1: PA15 (TIMER1_CH0), Input2: PA3 (TIMER1_CH3)
*/

#include "bsp_timer.h"
#include "gd32f4xx_timer.h"
#include <stdio.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

/* 无脉冲超时判定阈值 (1.5 秒无新脉冲判定为 0 Hz) */
#define SPEED_TIMEOUT_US        1500000U

typedef struct {
    volatile uint32_t total_pulses;    /* 累计总脉冲数 */
    volatile uint32_t last_cap_us;     /* 最近一次捕获时间戳 (1us/tick) */
    volatile uint32_t last_period_us;  /* 最近一次单周期 (us) */
    volatile uint32_t win_pulses;      /* 当前统计窗口内捕获脉冲数 */
    volatile uint32_t win_first_us;    /* 当前统计窗口内首个脉冲时间戳 */
    volatile uint32_t win_last_us;     /* 当前统计窗口内末个脉冲时间戳 */
    volatile uint8_t  has_captured;    /* 是否已捕获过首个脉冲 */
} speed_ch_state_t;

static uint16_t sg_ppr = SPEED_PULSE_PPR;
static speed_ch_state_t sg_ch[2];

/**
 * @brief  初始化硬件测速定时器 (TIMER1: PA15-CH0 / PA3-CH3) 与硬件数字滤波
 */
void bsp_timer_init(void)
{
    timer_parameter_struct timer_initpara;
    timer_ic_parameter_struct timer_icinitpara;

    memset(sg_ch, 0, sizeof(sg_ch));

    /* 1. 使能 GPIOA 与 TIMER1 时钟 */
    rcu_periph_clock_enable(SPEED_TIMER_GPIO_RCU);
    rcu_periph_clock_enable(SPEED_TIMER_RCU);

    /* 2. 配置 PA15 (Input1 / TIMER1_CH0) 与 PA3 (Input2 / TIMER1_CH3) 为复用输入
     *    原理图光耦输出已有外部 10k 下拉电阻 (R24/R25)，这里采用浮空输入避免内部上拉抬高低电平 */
    gpio_af_set(SPEED_TIMER_GPIO_PORT, SPEED_TIMER_AF, SPEED_TIMER_PIN | SPEED_TIMER_PIN2);
    gpio_mode_set(SPEED_TIMER_GPIO_PORT, GPIO_MODE_AF, GPIO_PUPD_NONE, SPEED_TIMER_PIN | SPEED_TIMER_PIN2);

    /* 3. 复位 TIMER1 */
    timer_deinit(SPEED_TIMER);

    /* 4. 配置 TIMER1 时基：1MHz 计数频率 (1us 分辨率)，32位自由运行计数 */
    timer_struct_para_init(&timer_initpara);
    timer_initpara.prescaler         = (rcu_clock_freq_get(CK_APB1) * 2U / 1000000U) - 1U;
    timer_initpara.alignedmode       = TIMER_COUNTER_EDGE;
    timer_initpara.counterdirection  = TIMER_COUNTER_UP;
    timer_initpara.period            = 0xFFFFFFFFU;
    timer_initpara.clockdivision     = TIMER_CKDIV_DIV1;
    timer_initpara.repetitioncounter = 0;
    timer_init(SPEED_TIMER, &timer_initpara);

    /* 5. 配置通道 0 (PA15) 与通道 3 (PA3) 硬件上升沿输入捕获 (先关闭数字滤波便于调试) */
    timer_channel_input_struct_para_init(&timer_icinitpara);
    timer_icinitpara.icpolarity  = TIMER_IC_POLARITY_RISING;
    timer_icinitpara.icselection = TIMER_IC_SELECTION_DIRECTTI;
    timer_icinitpara.icprescaler = TIMER_IC_PSC_DIV1;
    timer_icinitpara.icfilter    = 0;
    timer_input_capture_config(SPEED_TIMER, SPEED_TIMER_CHANNEL, &timer_icinitpara);
    timer_input_capture_config(SPEED_TIMER, SPEED_TIMER_CHANNEL2, &timer_icinitpara);

    /* 6. 使能通道 0 与通道 3 输入捕获中断 */
    timer_interrupt_flag_clear(SPEED_TIMER, TIMER_INT_FLAG_CH0 | TIMER_INT_FLAG_CH3);
    timer_interrupt_enable(SPEED_TIMER, TIMER_INT_CH0 | TIMER_INT_CH3);
    nvic_irq_enable(SPEED_TIMER_IRQn, 5, 0);

    /* 7. 启动定时器 */
    timer_enable(SPEED_TIMER);
}

/**
 * @brief  设置测速编码器每转脉冲数 PPR
 */
void bsp_timer_set_ppr(uint16_t ppr)
{
    if (ppr > 0) {
        sg_ppr = ppr;
    }
}

/**
 * @brief  获取指定通道累计总脉冲数 (ch: 0=PA15/IN1, 1=PA3/IN2)
 */
uint32_t bsp_timer_get_total_pulses_ch(uint8_t ch)
{
    if (ch > SPEED_CH_IN2) {
        return 0U;
    }
    return sg_ch[ch].total_pulses;
}

/**
 * @brief  获取默认通道 (PA15/IN1) 累计总脉冲数
 */
uint32_t bsp_timer_get_total_pulses(void)
{
    return sg_ch[SPEED_CH_IN1].total_pulses;
}

/**
 * @brief  多周期精确 M/T 测频法获取实时脉冲频率 (Hz)
 * @param  ch: 0=PA15(IN1), 1=PA3(IN2)
 * @return 脉冲频率 (Hz)
 */
float bsp_timer_get_freq_hz(uint8_t ch)
{
    uint32_t now_us;
    uint32_t win_pulses;
    uint32_t win_first_us;
    uint32_t win_last_us;
    uint32_t last_cap_us;
    uint32_t last_period_us;
    uint8_t  has_cap;
    uint32_t span_us;

    if (ch > SPEED_CH_IN2) {
        return 0.0f;
    }

    /* 原子快照并复位当前统计窗口 */
    timer_interrupt_disable(SPEED_TIMER, (ch == SPEED_CH_IN1) ? TIMER_INT_CH0 : TIMER_INT_CH3);
    now_us         = timer_counter_read(SPEED_TIMER);
    win_pulses     = sg_ch[ch].win_pulses;
    win_first_us   = sg_ch[ch].win_first_us;
    win_last_us    = sg_ch[ch].win_last_us;
    last_cap_us    = sg_ch[ch].last_cap_us;
    last_period_us = sg_ch[ch].last_period_us;
    has_cap        = sg_ch[ch].has_captured;
    sg_ch[ch].win_pulses = 0U;
    timer_interrupt_enable(SPEED_TIMER, (ch == SPEED_CH_IN1) ? TIMER_INT_CH0 : TIMER_INT_CH3);

    if (!has_cap) {
        return 0.0f;
    }

    /* 超时未收到新脉冲，判定信号停止 */
    if ((uint32_t)(now_us - last_cap_us) > SPEED_TIMEOUT_US) {
        return 0.0f;
    }

    /* 窗口内收到 >=2 个脉冲：采用多周期精准 M/T 法，无 ±1 脉冲误差 */
    if (win_pulses >= 2U) {
        span_us = (uint32_t)(win_last_us - win_first_us);
        if (span_us > 0U) {
            return ((float)(win_pulses - 1U) * 1000000.0f) / (float)span_us;
        }
    }

    /* 低频场景 (窗口内仅 0~1 个脉冲但未超时)：回退使用最近一次单周期 */
    if (last_period_us > 0U) {
        return 1000000.0f / (float)last_period_us;
    }

    return 0.0f;
}

/**
 * @brief  获取指定通道实时转速 (RPM)
 */
float bsp_timer_get_speed_rpm_ch(uint8_t ch)
{
    float freq_hz = bsp_timer_get_freq_hz(ch);
    if (sg_ppr == 0U) {
        return 0.0f;
    }
    return (freq_hz * 60.0f) / (float)sg_ppr;
}

/**
 * @brief  获取默认通道 (PA15/IN1) 实时转速 (RPM)
 */
float bsp_timer_get_speed_rpm(void)
{
    return bsp_timer_get_speed_rpm_ch(SPEED_CH_IN1);
}

/**
 * @brief  单通道捕获记录辅助函数 (ISR 内部调用)
 */
static void speed_capture_record_isr(speed_ch_state_t *st, uint32_t cap_us)
{
    st->total_pulses++;

    if (st->has_captured) {
        st->last_period_us = (uint32_t)(cap_us - st->last_cap_us);
    } else {
        st->has_captured = 1U;
    }
    st->last_cap_us = cap_us;

    if (st->win_pulses == 0U) {
        st->win_first_us = cap_us;
    }
    st->win_last_us = cap_us;
    st->win_pulses++;
}

/**
 * @brief  TIMER1 捕获中断服务例程 (CH0: PA15/IN1, CH3: PA3/IN2)
 */
void bsp_timer_irq_handler(void)
{
    uint32_t cap_us;

    if (RESET != timer_interrupt_flag_get(SPEED_TIMER, TIMER_INT_FLAG_CH0)) {
        timer_interrupt_flag_clear(SPEED_TIMER, TIMER_INT_FLAG_CH0);
        cap_us = timer_channel_capture_value_register_read(SPEED_TIMER, SPEED_TIMER_CHANNEL);
        speed_capture_record_isr(&sg_ch[SPEED_CH_IN1], cap_us);
    }

    if (RESET != timer_interrupt_flag_get(SPEED_TIMER, TIMER_INT_FLAG_CH3)) {
        timer_interrupt_flag_clear(SPEED_TIMER, TIMER_INT_FLAG_CH3);
        cap_us = timer_channel_capture_value_register_read(SPEED_TIMER, SPEED_TIMER_CHANNEL2);
        speed_capture_record_isr(&sg_ch[SPEED_CH_IN2], cap_us);
    }
}

/**
 * @brief  FreeRTOS 周期打印脉冲频率与转速测试日志 (1Hz)
 */
void app_task_speed_test(void *pvParameters)
{
    uint32_t cycle = 0;
    uint32_t last_cnt = 0;
    uint32_t curr_cnt = 0;
    uint32_t dcnt = 0;
    float freq1, rpm1;
    float freq2, rpm2;
    uint32_t p1, p2;
    uint8_t pin1, pin2;
    uint8_t prev1, prev2;
    uint32_t edge1, edge2;
    uint32_t i;

    (void)pvParameters;

    vTaskDelay(pdMS_TO_TICKS(500));
    last_cnt = timer_counter_read(SPEED_TIMER);

    for (;;) {
        cycle++;

        /* 短暂扫描 PA15 / PA3 电平翻转，直接判断引脚是否收到高低电平变化 */
        edge1 = 0U;
        edge2 = 0U;
        prev1 = (gpio_input_bit_get(SPEED_TIMER_GPIO_PORT, SPEED_TIMER_PIN) == SET) ? 1U : 0U;
        prev2 = (gpio_input_bit_get(SPEED_TIMER_GPIO_PORT, SPEED_TIMER_PIN2) == SET) ? 1U : 0U;
        for (i = 0U; i < 40U; i++) {
            vTaskDelay(pdMS_TO_TICKS(1));
            pin1 = (gpio_input_bit_get(SPEED_TIMER_GPIO_PORT, SPEED_TIMER_PIN) == SET) ? 1U : 0U;
            pin2 = (gpio_input_bit_get(SPEED_TIMER_GPIO_PORT, SPEED_TIMER_PIN2) == SET) ? 1U : 0U;
            if (pin1 != prev1) {
                edge1++;
                prev1 = pin1;
            }
            if (pin2 != prev2) {
                edge2++;
                prev2 = pin2;
            }
        }

        curr_cnt = timer_counter_read(SPEED_TIMER);
        dcnt     = (uint32_t)(curr_cnt - last_cnt);
        last_cnt = curr_cnt;

        freq1 = bsp_timer_get_freq_hz(SPEED_CH_IN1);
        rpm1  = (sg_ppr > 0U) ? ((freq1 * 60.0f) / (float)sg_ppr) : 0.0f;
        p1    = bsp_timer_get_total_pulses_ch(SPEED_CH_IN1);

        freq2 = bsp_timer_get_freq_hz(SPEED_CH_IN2);
        rpm2  = (sg_ppr > 0U) ? ((freq2 * 60.0f) / (float)sg_ppr) : 0.0f;
        p2    = bsp_timer_get_total_pulses_ch(SPEED_CH_IN2);

        // printf("[SPEED #%u] IN1(PA15): %.2f Hz (%.1f RPM, P:%u, Pin:%u, Edge:%u) | IN2(PA3): %.2f Hz (%.1f RPM, P:%u, Pin:%u, Edge:%u) | dCNT:%u\r\n",
        //        (unsigned int)cycle,
        //        freq1, rpm1, (unsigned int)p1, (unsigned int)pin1, (unsigned int)edge1,
        //        freq2, rpm2, (unsigned int)p2, (unsigned int)pin2, (unsigned int)edge2,
        //        (unsigned int)dcnt);
        (void)dcnt;
        (void)rpm1;
        (void)rpm2;
        (void)p1;
        (void)p2;

        vTaskDelay(pdMS_TO_TICKS(960));
    }
}

/**
 * @brief  创建并启动转速频率测试日志任务
 */
void bsp_timer_create_test_task(uint32_t priority)
{
    xTaskCreate(app_task_speed_test, "SpeedTestTask", 512, NULL, priority, NULL);
}
