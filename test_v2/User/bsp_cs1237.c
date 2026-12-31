#include "bsp_cs1237.h"
#include <stdlib.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"

/* Global state tracking for CS1237 */
static volatile cs1237_pga_t sg_current_pga = CS1237_PGA_64X;
static cs1237_speed_t sg_current_speed = CS1237_SPEED_640HZ;
static cs1237_ch_t    sg_current_ch    = CS1237_CH_A;
static cs1237_vref_t  sg_current_vref  = CS1237_VREF_ON;

/* 16点环形缓冲区实例 */
static torque_ring_buffer_t g_torque_buf = {0};

/* 调试统计变量 */
static volatile uint32_t sg_cs1237_isr_count = 0;
static volatile int32_t  sg_cs1237_last_raw  = 0;
static uint8_t           sg_cs1237_init_reg  = 0;

/* 动态量程 (Auto-Range) 状态机 (当前暂时锁定 64x 观察效果) */
static volatile uint8_t  sg_auto_range_en    = 0U;
static uint8_t           sg_settle_skip      = 0U;
static uint8_t           sg_range_down_cnt   = 0U;
static uint8_t           sg_range_up_cnt     = 0U;

/* 160Hz 控制环 (4点去极值 + 4点25ms滑窗) 与 100ms 自适应工频陷波显示/标定滤波 (均为物理 mV) */
#define CS1237_CTRL_WIN_SIZE     4U     /* 4 * 6.25ms = 25ms, 兼顾 PID 响应与抗噪 */
#define CS1237_STABLE_WIN_SIZE   16U    /* 16 * 6.25ms = 100.0ms = 5x50Hz / 6x60Hz 精确陷波 */
#define CS1237_STEP_THRESH_MV    0.015f /* 突变快跟踪阈值 (mV): 超过此值连续2帧立即重置滤波窗口 */
#define CS1237_STABLE_EMA_ALPHA  0.08f  /* 稳态附加一阶低通系数: 进一步压制第4位小数抖动 */
#define CS1237_ZERO_CLAMP_IN_NM  0.0010f /* 进入零点死区阈值 (N.m): 低于此值稳稳显示 0.0000 */
#define CS1237_ZERO_CLAMP_OUT_NM 0.0015f /* 退出零点死区阈值 (N.m): 滞回防临界抖动 */

static TaskHandle_t      sg_ctrl_task_handle = NULL;
static float             sg_4pt_mv[4]        = {0.0f};
static uint8_t           sg_4pt_idx          = 0U;

static float             sg_ctrl_mv_buf[CS1237_CTRL_WIN_SIZE]     = {0.0f};
static uint8_t           sg_ctrl_mv_idx      = 0U;
static uint8_t           sg_ctrl_mv_cnt      = 0U;
static double            sg_ctrl_mv_sum      = 0.0;
static volatile float    sg_160hz_avg_mv     = 0.0f;

static float             sg_stable_mv_buf[CS1237_STABLE_WIN_SIZE] = {0.0f};
static uint8_t           sg_stable_mv_idx    = 0U;
static uint8_t           sg_stable_mv_cnt    = 0U;
static double            sg_stable_mv_sum    = 0.0;
static volatile float    sg_stable_avg_mv    = 0.0f;
static uint8_t           sg_step_fast_cnt    = 0U;
static uint8_t           sg_zero_clamped     = 0U;

/* Clock delay helper */
static void cs1237_delay_us(uint32_t us)
{
    /* GD32F470 at 240MHz runs 240 cycles per microsecond.
       We use a multiplier (120) to ensure SCLK high/low time 
       is safely above the 455ns minimum limit even under compiler optimizations. */
    volatile uint32_t count = us * 120;
    while (count--) {
        __NOP();
    }
}

/* Configure DOUT/DRDY pin as INPUT (with pull-up) */
static void cs1237_dout_as_input(void)
{
    gpio_mode_set(CS1237_DOUT_PORT, GPIO_MODE_INPUT, GPIO_PUPD_PULLUP, CS1237_DOUT_PIN);
}

/* Configure DOUT/DRDY pin as OUTPUT (push-pull) */
static void cs1237_dout_as_output(void)
{
    gpio_mode_set(CS1237_DOUT_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_PULLUP, CS1237_DOUT_PIN);
    gpio_output_options_set(CS1237_DOUT_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, CS1237_DOUT_PIN);
}

/* CLK line helper macros */
#define CS1237_CLK_H()    gpio_bit_set(CS1237_CLK_PORT, CS1237_CLK_PIN)
#define CS1237_CLK_L()    gpio_bit_reset(CS1237_CLK_PORT, CS1237_CLK_PIN)

/* DOUT line helper macros */
#define CS1237_DOUT_H()   gpio_bit_set(CS1237_DOUT_PORT, CS1237_DOUT_PIN)
#define CS1237_DOUT_L()   gpio_bit_reset(CS1237_DOUT_PORT, CS1237_DOUT_PIN)
#define CS1237_DOUT_R()   gpio_input_bit_get(CS1237_DOUT_PORT, CS1237_DOUT_PIN)

/**
 * @brief Wait for DOUT/DRDY pin to fall LOW (Data Ready) with configurable millisecond timeout
 * @param timeout_ms Maximum time to wait in milliseconds (e.g. 10ms for 640Hz data rate)
 * @return 1 if DRDY went LOW, 0 if timed out
 */
static uint8_t cs1237_wait_drdy_low(uint32_t timeout_ms)
{
    uint32_t max_us = timeout_ms * 1000U;
    /* 调度器未启动(初始化阶段)允许完整等待，避免 CS1237 上电默认 10Hz(100ms) 时 1ms 超时导致 640Hz 写入失败 */
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED && max_us > 20000U) {
        max_us = 20000U;
    }
    while (CS1237_DOUT_R() == SET) {
        if (max_us < 5U) {
            return 0U; /* Timed out */
        }
        cs1237_delay_us(5U);
        max_us -= 5U;
    }
    return 1U;
}

/**
 * @brief Initialize GPIO pins and default 640Hz config for CS1237
 */
void cs1237_init(void)
{
    /* Enable clocks for GPIO ports */
    rcu_periph_clock_enable(CS1237_CLK_RCU);
    rcu_periph_clock_enable(CS1237_DOUT_RCU);

    /* SCLK as push-pull output, no pull-up/pull-down */
    gpio_mode_set(CS1237_CLK_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, CS1237_CLK_PIN);
    gpio_output_options_set(CS1237_CLK_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, CS1237_CLK_PIN);

    /* SCLK initially low */
    CS1237_CLK_L();

    /* DOUT/DRDY initially as input with pull-up */
    cs1237_dout_as_input();

    /* Force a reset/wake-up sequence to place the chip in a known working state */
    CS1237_CLK_H();
    cs1237_delay_us(200); /* Keep SCLK high for >100us to trigger power-down/reset */
    CS1237_CLK_L();
    cs1237_delay_us(2000); /* Delay 2ms for startup/wake-up stabilization */

    /* Wait up to 400ms for chip power-up conversion completion (default 10Hz = 100ms/frame) */
    (void)cs1237_wait_drdy_low(400U);

    /* Default configuration: PGA 64X, 640Hz, Channel A, VREF On */
    cs1237_configure(CS1237_PGA_64X, CS1237_SPEED_640HZ, CS1237_CH_A, CS1237_VREF_ON);

    /* Read back configuration register before enabling EXTI (expected: 0x2C) */
    sg_cs1237_init_reg = cs1237_read_reg();

    /* Initialize EXTI interrupt for DOUT falling edge */
    cs1237_exti_init();
}

/**
 * @brief Initialize EXTI Falling Edge Interrupt for CS1237 DOUT (PE5)
 */
void cs1237_exti_init(void)
{
    /* Enable SYSCFG clock */
    rcu_periph_clock_enable(RCU_SYSCFG);

    /* Connect EXTI Line 5 to GPIO Port E */
    syscfg_exti_line_config(CS1237_EXTI_PORT_SOURCE, CS1237_EXTI_PIN_SOURCE);

    /* Configure EXTI Line 5 for Falling Edge */
    exti_init(CS1237_EXTI_LINE, EXTI_INTERRUPT, EXTI_TRIG_FALLING);
    exti_interrupt_flag_clear(CS1237_EXTI_LINE);

    /* Enable NVIC IRQ with FreeRTOS-safe priority (Priority 6) */
    nvic_irq_enable(CS1237_EXTI_IRQn, 6, 0);
}

/**
 * @brief Fast 27-pulse read of 24-bit ADC data (MSB first) + 3 release pulses
 *        Designed for ISR or high-speed polling execution (~15us total)
 * @return 32-bit signed ADC value
 */
int32_t cs1237_read_27pulse_fast(void)
{
    int32_t raw_data = 0;
    int i;

    /* Read 24-bit data */
    for (i = 0; i < 24; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        raw_data = (raw_data << 1);
        if (CS1237_DOUT_R() == SET) {
            raw_data |= 1;
        }
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* Send 3 extra clock pulses (pulses 25, 26, 27) to release DOUT to high */
    for (i = 0; i < 3; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* Sign extension from 24-bit to 32-bit */
    if (raw_data & 0x800000) {
        raw_data |= 0xFF000000;
    }

    return raw_data;
}

/**
 * @brief Push raw ADC sample into 16-point ring buffer (Called from ISR or 640Hz poll)
 */
void torque_filter_push_isr(int32_t raw_adc)
{
    if (g_torque_buf.count >= TORQUE_RING_BUF_SIZE) {
        g_torque_buf.sum -= g_torque_buf.buffer[g_torque_buf.head];
    } else {
        g_torque_buf.count++;
    }

    g_torque_buf.buffer[g_torque_buf.head] = raw_adc;
    g_torque_buf.sum += raw_adc;
    g_torque_buf.head = (g_torque_buf.head + 1U) % TORQUE_RING_BUF_SIZE;
}

/**
 * @brief Fetch 20ms oversampled arithmetic average from ring buffer (Called from 50Hz task)
 * @return 32-bit averaged signed ADC raw value
 */
int32_t torque_filter_get_averaged(void)
{
    int32_t avg_val = 0;
    
    exti_interrupt_disable(CS1237_EXTI_LINE);
    if (g_torque_buf.count > 0) {
        avg_val = (int32_t)(g_torque_buf.sum / (int64_t)g_torque_buf.count);
    }
    exti_interrupt_enable(CS1237_EXTI_LINE);

    return avg_val;
}

/**
 * @brief Get filtered physical torque in N.m based on 20ms oversampling
 */
float cs1237_get_filtered_torque_nm(float coeff)
{
    float mv = 0.0f;
    uint8_t success = 0;
    int32_t avg_raw = torque_filter_get_averaged();
    if (avg_raw == 0 && g_torque_buf.count == 0) {
        /* If ring buffer has not received EXTI interrupts yet, do a fast synchronous read */
        avg_raw = cs1237_read_adc_signed(&success);
        if (success) {
            torque_filter_push_isr(avg_raw);
        }
    }
    mv = cs1237_raw_to_voltage_mv(avg_raw, sg_current_pga, 3.3f);
    return mv * coeff;
}

void cs1237_register_ctrl_task(void *task_handle)
{
    sg_ctrl_task_handle = (TaskHandle_t)task_handle;
}

void cs1237_set_auto_range(uint8_t enable)
{
    sg_auto_range_en = enable ? 1U : 0U;
}

uint8_t cs1237_get_auto_range(void)
{
    return sg_auto_range_en;
}

float cs1237_get_latest_mv(void)
{
    float mv;
    exti_interrupt_disable(CS1237_EXTI_LINE);
    mv = sg_160hz_avg_mv;
    exti_interrupt_enable(CS1237_EXTI_LINE);
    return mv;
}

float cs1237_get_stable_mv(void)
{
    float mv;
    exti_interrupt_disable(CS1237_EXTI_LINE);
    mv = sg_stable_avg_mv;
    exti_interrupt_enable(CS1237_EXTI_LINE);
    return mv;
}

float cs1237_get_160hz_torque_nm(float zero_mv, float gain)
{
    float mv = cs1237_get_latest_mv();
    return (mv - zero_mv) * gain;
}

float cs1237_get_stable_torque_nm(float zero_mv, float gain)
{
    float mv = cs1237_get_stable_mv();
    float torque_nm = (mv - zero_mv) * gain;
    float abs_t = (torque_nm < 0.0f) ? -torque_nm : torque_nm;

    /* 零点滞回死区: 去皮后消除第 4 位小数热噪声残余抖动，稳定归 0.0000 */
    if (sg_zero_clamped != 0U) {
        if (abs_t >= CS1237_ZERO_CLAMP_OUT_NM) {
            sg_zero_clamped = 0U;
        } else {
            return 0.0f;
        }
    } else {
        if (abs_t <= CS1237_ZERO_CLAMP_IN_NM) {
            sg_zero_clamped = 1U;
            return 0.0f;
        }
    }
    return torque_nm;
}

/**
 * @brief 在 ISR 中紧接第 27 脉冲之后续发第 28~46 脉冲写入配置寄存器 (无缝切 PGA)
 */
static void cs1237_write_reg_tail_isr(uint8_t reg_val)
{
    int i;
    uint8_t cmd = CS1237_CMD_WRITE;

    cs1237_dout_as_output();
    CS1237_DOUT_L();

    /* 脉冲 28, 29 */
    for (i = 0; i < 2; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 脉冲 30~36: 7-bit WRITE 命令 (0x65) */
    for (i = 0; i < 7; i++) {
        CS1237_CLK_H();
        if ((cmd >> (6 - i)) & 0x01U) {
            CS1237_DOUT_H();
        } else {
            CS1237_DOUT_L();
        }
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 脉冲 37 */
    CS1237_CLK_H();
    cs1237_delay_us(1);
    CS1237_CLK_L();
    cs1237_delay_us(1);

    /* 脉冲 38~45: 8-bit 寄存器值 */
    for (i = 0; i < 8; i++) {
        CS1237_CLK_H();
        if ((reg_val >> (7 - i)) & 0x01U) {
            CS1237_DOUT_H();
        } else {
            CS1237_DOUT_L();
        }
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 脉冲 46 */
    CS1237_CLK_H();
    cs1237_delay_us(1);
    CS1237_CLK_L();
    cs1237_delay_us(1);

    cs1237_dout_as_input();
}

/**
 * @brief EXTI5_9 IRQ Handler subroutine for CS1237 DOUT falling edge
 */
void cs1237_exti_isr(void)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    int32_t raw;
    int32_t abs_raw;
    float sample_mv;
    float min_v, max_v, sum_v, mv_160;
    cs1237_pga_t target_pga;
    uint8_t pga_changed;
    uint8_t reg_val;
    uint8_t i;

    if (RESET != exti_interrupt_flag_get(CS1237_EXTI_LINE)) {
        /* 1. 立即暂时关闭 EXTI 中断，防止移位读取/写寄存器期间 DOUT 跳变产生中断风暴 */
        exti_interrupt_disable(CS1237_EXTI_LINE);
        exti_interrupt_flag_clear(CS1237_EXTI_LINE);

        if (CS1237_DOUT_R() == RESET) {
            raw = cs1237_read_27pulse_fast();
            sg_cs1237_last_raw = raw;
            sg_cs1237_isr_count++;

            if (sg_settle_skip > 0U) {
                /* 切档建立期: 丢弃过渡脏数据，保持上一次稳定滤波值 */
                sg_settle_skip--;
            } else {
                sample_mv = cs1237_raw_to_voltage_mv(raw, sg_current_pga, 3.3f);
                torque_filter_push_isr(raw);

                /* 2. 动态自动量程状态机 (带滞回 + 连续帧防抖, 切档在 ISR 尾部无缝完成) */
                if (sg_auto_range_en != 0U) {
                    abs_raw = (raw < 0) ? -raw : raw;
                    target_pga = sg_current_pga;
                    pga_changed = 0U;

                    if (abs_raw > 7500000) {
                        sg_range_up_cnt = 0U;
                        if (sg_range_down_cnt < 255U) {
                            sg_range_down_cnt++;
                        }
                        if (sg_range_down_cnt >= 3U) {
                            if (sg_current_pga == CS1237_PGA_128X) {
                                target_pga = CS1237_PGA_64X;
                                pga_changed = 1U;
                            } else if (sg_current_pga == CS1237_PGA_64X) {
                                target_pga = CS1237_PGA_2X;
                                pga_changed = 1U;
                            } else if (sg_current_pga == CS1237_PGA_2X) {
                                target_pga = CS1237_PGA_1X;
                                pga_changed = 1U;
                            }
                        }
                    } else {
                        sg_range_down_cnt = 0U;
                        if ((sg_current_pga == CS1237_PGA_64X && abs_raw < 3200000) ||
                            (sg_current_pga == CS1237_PGA_2X  && abs_raw < 180000)  ||
                            (sg_current_pga == CS1237_PGA_1X  && abs_raw < 3200000)) {
                            if (sg_range_up_cnt < 255U) {
                                sg_range_up_cnt++;
                            }
                            if (sg_range_up_cnt >= 8U) {
                                if (sg_current_pga == CS1237_PGA_64X) {
                                    target_pga = CS1237_PGA_128X;
                                    pga_changed = 1U;
                                } else if (sg_current_pga == CS1237_PGA_2X) {
                                    target_pga = CS1237_PGA_64X;
                                    pga_changed = 1U;
                                } else if (sg_current_pga == CS1237_PGA_1X) {
                                    target_pga = CS1237_PGA_2X;
                                    pga_changed = 1U;
                                }
                            }
                        } else {
                            sg_range_up_cnt = 0U;
                        }
                    }

                    if (pga_changed != 0U) {
                        reg_val = (uint8_t)(((sg_current_vref  & 0x01U) << 6) |
                                            ((sg_current_speed & 0x03U) << 4) |
                                            ((target_pga       & 0x03U) << 2) |
                                            (sg_current_ch     & 0x03U));
                        cs1237_write_reg_tail_isr(reg_val);
                        sg_current_pga    = target_pga;
                        sg_settle_skip    = 4U;
                        sg_range_down_cnt = 0U;
                        sg_range_up_cnt   = 0U;
                    }
                }

                /* 3. 4 点去尖峰均值 (640Hz -> 160Hz, 物理 mV 域, 切档不跳变) */
                sg_4pt_mv[sg_4pt_idx++] = sample_mv;
                if (sg_4pt_idx >= 4U) {
                    sg_4pt_idx = 0U;
                    min_v = sg_4pt_mv[0];
                    max_v = sg_4pt_mv[0];
                    sum_v = sg_4pt_mv[0];
                    for (i = 1U; i < 4U; i++) {
                        float v = sg_4pt_mv[i];
                        if (v < min_v) min_v = v;
                        if (v > max_v) max_v = v;
                        sum_v += v;
                    }
                    mv_160 = (sum_v - min_v - max_v) * 0.5f;

                    /* 3a. 控制环 25ms 滑窗均值 (4点 @ 160Hz) */
                    if (sg_ctrl_mv_cnt >= CS1237_CTRL_WIN_SIZE) {
                        sg_ctrl_mv_sum -= (double)sg_ctrl_mv_buf[sg_ctrl_mv_idx];
                    } else {
                        sg_ctrl_mv_cnt++;
                    }
                    sg_ctrl_mv_buf[sg_ctrl_mv_idx] = mv_160;
                    sg_ctrl_mv_sum += (double)mv_160;
                    sg_ctrl_mv_idx = (uint8_t)((sg_ctrl_mv_idx + 1U) % CS1237_CTRL_WIN_SIZE);
                    sg_160hz_avg_mv = (float)(sg_ctrl_mv_sum / (double)sg_ctrl_mv_cnt);

                    /* 3b. 显示/标定 100ms 自适应工频陷波滑窗 (稳态强滤波, 突变<20ms秒跟) */
                    if (sg_stable_mv_cnt > 0U) {
                        float diff_mv = mv_160 - sg_stable_avg_mv;
                        if (diff_mv < 0.0f) {
                            diff_mv = -diff_mv;
                        }
                        if (diff_mv > CS1237_STEP_THRESH_MV) {
                            sg_step_fast_cnt++;
                            if (sg_step_fast_cnt >= 2U) {
                                sg_stable_mv_buf[0] = mv_160;
                                sg_stable_mv_sum    = (double)mv_160;
                                sg_stable_mv_cnt    = 1U;
                                sg_stable_mv_idx    = 1U;
                                sg_stable_avg_mv    = mv_160;
                                sg_step_fast_cnt    = 0U;
                            } else {
                                if (sg_stable_mv_cnt >= CS1237_STABLE_WIN_SIZE) {
                                    sg_stable_mv_sum -= (double)sg_stable_mv_buf[sg_stable_mv_idx];
                                } else {
                                    sg_stable_mv_cnt++;
                                }
                                sg_stable_mv_buf[sg_stable_mv_idx] = mv_160;
                                sg_stable_mv_sum += (double)mv_160;
                                sg_stable_mv_idx = (uint8_t)((sg_stable_mv_idx + 1U) % CS1237_STABLE_WIN_SIZE);
                                sg_stable_avg_mv = (float)(sg_stable_mv_sum / (double)sg_stable_mv_cnt);
                            }
                        } else {
                            float boxcar_mv;
                            sg_step_fast_cnt = 0U;
                            if (sg_stable_mv_cnt >= CS1237_STABLE_WIN_SIZE) {
                                sg_stable_mv_sum -= (double)sg_stable_mv_buf[sg_stable_mv_idx];
                            } else {
                                sg_stable_mv_cnt++;
                            }
                            sg_stable_mv_buf[sg_stable_mv_idx] = mv_160;
                            sg_stable_mv_sum += (double)mv_160;
                            sg_stable_mv_idx = (uint8_t)((sg_stable_mv_idx + 1U) % CS1237_STABLE_WIN_SIZE);
                            boxcar_mv = (float)(sg_stable_mv_sum / (double)sg_stable_mv_cnt);
                            if (sg_stable_mv_cnt >= CS1237_STABLE_WIN_SIZE) {
                                sg_stable_avg_mv += CS1237_STABLE_EMA_ALPHA * (boxcar_mv - sg_stable_avg_mv);
                            } else {
                                sg_stable_avg_mv = boxcar_mv;
                            }
                        }
                    } else {
                        sg_stable_mv_buf[0] = mv_160;
                        sg_stable_mv_sum    = (double)mv_160;
                        sg_stable_mv_cnt    = 1U;
                        sg_stable_mv_idx    = 1U;
                        sg_stable_avg_mv    = mv_160;
                    }

                    if (sg_ctrl_task_handle != NULL &&
                        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
                        vTaskNotifyGiveFromISR(sg_ctrl_task_handle, &xHigherPriorityTaskWoken);
                    }
                }
            }
        }

        /* 4. DOUT 已释放为高电平，彻底清除期间产生的所有挂起标志并重新使能 */
        exti_interrupt_flag_clear(CS1237_EXTI_LINE);
        exti_interrupt_enable(CS1237_EXTI_LINE);
        portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }
}

/**
 * @brief Read raw 24-bit data from CS1237 ADC
 * @param success Pointer to status flag (1 = success, 0 = timeout/error)
 * @return 24-bit unsigned raw data
 */
int32_t cs1237_read_adc_raw(uint8_t *success)
{
    int32_t raw_data = 0;
    int i;

    /* Wait for DOUT/DRDY to go LOW (data ready) up to 20ms */
    if (!cs1237_wait_drdy_low(20U)) {
        if (success) {
            *success = 0U;
        }
        return 0;
    }

    if (success) {
        *success = 1U;
    }

    /* Read 24-bit data */
    for (i = 0; i < 24; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        raw_data = (raw_data << 1);
        if (CS1237_DOUT_R() == SET) {
            raw_data |= 1;
        }
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* Send 3 extra clock pulses (pulses 25, 26, 27) */
    for (i = 0; i < 3; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    return raw_data;
}

/**
 * @brief Read 24-bit signed data from CS1237 ADC (includes sign extension)
 * @param success Pointer to status flag (1 = success, 0 = timeout/error)
 * @return 32-bit signed ADC value
 */
int32_t cs1237_read_adc_signed(uint8_t *success)
{
    int32_t val = cs1237_read_adc_raw(success);
    
    /* Sign extension from 24-bit to 32-bit */
    if (val & 0x800000) {
        val |= 0xFF000000;
    }
    
    return val;
}

/**
 * @brief Write data to CS1237 configuration register
 * @param reg_val New register byte to write
 */
void cs1237_write_reg(uint8_t reg_val)
{
    int i;
    uint8_t cmd = CS1237_CMD_WRITE;

    /* 1. Wait for DOUT/DRDY to go LOW (allow up to 150ms when switching from 10Hz default) */
    if (!cs1237_wait_drdy_low(150U)) {
        return; /* Timeout occurred */
    }

    /* 2. Clock out 24 dummy/ADC pulses (pulses 1-24) */
    for (i = 0; i < 24; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 3. Clock 3 dummy pulses (pulses 25, 26, 27) */
    for (i = 0; i < 3; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 4. Configure DOUT pin as output to write the command */
    cs1237_dout_as_output();

    /* 5. Clock 2 transit pulses (pulses 28, 29), keep DOUT low */
    CS1237_DOUT_L();
    for (i = 0; i < 2; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 6. Shift out the 7-bit WRITE command (0x65, MSB first, pulses 30-36) */
    for (i = 0; i < 7; i++) {
        CS1237_CLK_H();
        if ((cmd >> (6 - i)) & 0x01) {
            CS1237_DOUT_H();
        } else {
            CS1237_DOUT_L();
        }
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 7. Clock 37 (transit pulse, DOUT remains output) */
    CS1237_CLK_H();
    cs1237_delay_us(1);
    CS1237_CLK_L();
    cs1237_delay_us(1);

    /* 8. Shift out the 8-bit register data (MSB first, pulses 38-45) */
    for (i = 0; i < 8; i++) {
        CS1237_CLK_H();
        if ((reg_val >> (7 - i)) & 0x01) {
            CS1237_DOUT_H();
        } else {
            CS1237_DOUT_L();
        }
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 9. Clock 46 (finalize clock) */
    CS1237_CLK_H();
    cs1237_delay_us(1);
    CS1237_CLK_L();
    cs1237_delay_us(1);

    /* 10. Restore DOUT as input for future readings */
    cs1237_dout_as_input();
}

/**
 * @brief Read data from CS1237 configuration register
 * @return The 8-bit register byte read
 */
uint8_t cs1237_read_reg(void)
{
    uint8_t reg_val = 0;
    int i;
    uint8_t cmd = CS1237_CMD_READ;

    /* 1. Wait for DOUT/DRDY to go LOW */
    if (!cs1237_wait_drdy_low(20U)) {
        return 0; /* Timeout occurred */
    }

    /* 2. Clock out 24 dummy/ADC pulses (pulses 1-24) */
    for (i = 0; i < 24; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 3. Clock 3 dummy pulses (pulses 25, 26, 27) */
    for (i = 0; i < 3; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 4. Configure DOUT pin as output to write the command */
    cs1237_dout_as_output();

    /* 5. Clock 2 transit pulses (pulses 28, 29), keep DOUT low */
    CS1237_DOUT_L();
    for (i = 0; i < 2; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 6. Shift out the 7-bit READ command (0x56, MSB first, pulses 30-36) */
    for (i = 0; i < 7; i++) {
        CS1237_CLK_H();
        if ((cmd >> (6 - i)) & 0x01) {
            CS1237_DOUT_H();
        } else {
            CS1237_DOUT_L();
        }
        cs1237_delay_us(1);
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 7. Clock 37 (transit pulse, switch DOUT back to input mode) */
    CS1237_CLK_H();
    cs1237_delay_us(1);
    CS1237_CLK_L();
    cs1237_dout_as_input(); /* Switch to input mode to read the response */
    cs1237_delay_us(1);

    /* 8. Shift in the 8-bit register data (MSB first, pulses 38-45) */
    for (i = 0; i < 8; i++) {
        CS1237_CLK_H();
        cs1237_delay_us(1);
        reg_val = (reg_val << 1);
        if (CS1237_DOUT_R() == SET) {
            reg_val |= 1;
        }
        CS1237_CLK_L();
        cs1237_delay_us(1);
    }

    /* 9. Clock 46 (finalize clock) */
    CS1237_CLK_H();
    cs1237_delay_us(1);
    CS1237_CLK_L();
    cs1237_delay_us(1);

    return reg_val;
}

/**
 * @brief Configure CS1237 parameters high-level helper
 * @param gain PGA gain (1x, 2x, 64x, 128x)
 * @param speed Sampling rate (10Hz, 40Hz, 640Hz, 1280Hz)
 * @param ch Input channel (AIN, Temp Sensor, Short)
 * @param vref VREF status (On, Off)
 */
void cs1237_configure(cs1237_pga_t gain, cs1237_speed_t speed, cs1237_ch_t ch, cs1237_vref_t vref)
{
    uint8_t reg_val = 0;
    
    sg_current_pga   = gain;
    sg_current_speed = speed;
    sg_current_ch    = ch;
    sg_current_vref  = vref;

    /* Construct configuration register byte:
       Bit 7: Reserved (0)
       Bit 6: REFO_OFF (vref: 0 = on, 1 = off)
       Bit 5-4: SPEED
       Bit 3-2: PGA
       Bit 1-0: CH_SEL */
    reg_val |= (vref & 0x01) << 6;
    reg_val |= (speed & 0x03) << 4;
    reg_val |= (gain & 0x03) << 2;
    reg_val |= (ch & 0x03);
    
    cs1237_write_reg(reg_val);
}

/**
 * @brief Get numerical multiplier value for PGA enum
 */
uint16_t cs1237_get_pga_multiplier(cs1237_pga_t pga)
{
    switch (pga) {
        case CS1237_PGA_1X:   return 1;
        case CS1237_PGA_2X:   return 2;
        case CS1237_PGA_64X:  return 64;
        case CS1237_PGA_128X: return 128;
        default: return 1;
    }
}

/**
 * @brief Get currently active PGA gain
 */
cs1237_pga_t cs1237_get_current_pga(void)
{
    return sg_current_pga;
}

/**
 * @brief Read CS1237 ADC value with automatic PGA gain range adjustment
 * @param success Pointer to status flag (1 = success, 0 = timeout/error)
 * @param out_pga Pointer to store the active PGA gain used for the returned sample
 * @return 32-bit signed ADC value
 */
int32_t cs1237_read_adc_auto_range(uint8_t *success, cs1237_pga_t *out_pga)
{
    int32_t adc_val = cs1237_read_adc_signed(success);
    int32_t abs_val = 0;
    cs1237_pga_t target_pga = sg_current_pga;
    uint8_t pga_changed = 0;

    if (success && *success == 0) {
        if (out_pga) *out_pga = sg_current_pga;
        return 0;
    }

    abs_val = (adc_val < 0) ? -adc_val : adc_val;

    if (abs_val > 7500000) {
        /* High Signal: Step DOWN gain */
        if (sg_current_pga == CS1237_PGA_128X) {
            target_pga = CS1237_PGA_64X;
            pga_changed = 1;
        } else if (sg_current_pga == CS1237_PGA_64X) {
            target_pga = CS1237_PGA_2X;
            pga_changed = 1;
        } else if (sg_current_pga == CS1237_PGA_2X) {
            target_pga = CS1237_PGA_1X;
            pga_changed = 1;
        }
    } else {
        /* Low Signal: Step UP gain */
        if (sg_current_pga == CS1237_PGA_1X && abs_val < 3500000) {
            target_pga = CS1237_PGA_2X;
            pga_changed = 1;
        } else if (sg_current_pga == CS1237_PGA_2X && abs_val < 100000) {
            target_pga = CS1237_PGA_64X;
            pga_changed = 1;
        } else if (sg_current_pga == CS1237_PGA_64X && abs_val < 3500000) {
            target_pga = CS1237_PGA_128X;
            pga_changed = 1;
        }
    }

    if (pga_changed) {
        /* Reconfigure CS1237 with new PGA setting */
        cs1237_configure(target_pga, sg_current_speed, sg_current_ch, sg_current_vref);

        /* Discard 1 transition frame for PGA gain settling */
        (void)cs1237_read_adc_signed(NULL);

        /* Read fresh measurement with updated gain */
        adc_val = cs1237_read_adc_signed(success);
    }

    if (out_pga) {
        *out_pga = sg_current_pga;
    }

    return adc_val;
}

/**
 * @brief Convert raw ADC signed value to physical voltage in millivolts (mV)
 * @param raw_val 24-bit signed raw ADC reading
 * @param pga Active PGA setting
 * @param vref_volts Reference voltage in volts (e.g. 3.3f)
 * @return Calculated voltage in millivolts (mV)
 */
float cs1237_raw_to_voltage_mv(int32_t raw_val, cs1237_pga_t pga, float vref_volts)
{
    uint16_t mult = cs1237_get_pga_multiplier(pga);
    /* Full scale voltage for differential input = (Vref / 2.0) / Gain */
    float full_scale_mv = (vref_volts * 1000.0f / 2.0f) / (float)mult;
    return ((float)raw_val / 8388607.0f) * full_scale_mv;
}

/**
 * @brief Get total EXTI5 ISR sample count
 */
uint32_t cs1237_get_isr_count(void)
{
    return sg_cs1237_isr_count;
}

/**
 * @brief Get configuration register value read back during cs1237_init()
 */
uint8_t cs1237_get_init_reg(void)
{
    return sg_cs1237_init_reg;
}

/**
 * @brief FreeRTOS 后台周期打印 CS1237 采样与状态测试日志 (1Hz)
 */
void app_task_cs1237_test(void *pvParameters)
{
    uint32_t cycle = 0;
    uint32_t last_isr_cnt = 0;
    uint32_t curr_isr_cnt = 0;
    uint32_t sample_rate_hz = 0;
    int32_t  last_raw = 0;
    int32_t  avg_raw = 0;
    float    voltage_mv = 0.0f;
    float    torque_nm = 0.0f;
    uint8_t  dout_lvl = 0;

    (void)pvParameters;

    vTaskDelay(pdMS_TO_TICKS(500));

    for (;;) {
        cycle++;
        curr_isr_cnt   = sg_cs1237_isr_count;
        sample_rate_hz = curr_isr_cnt - last_isr_cnt;
        last_isr_cnt   = curr_isr_cnt;

        last_raw   = sg_cs1237_last_raw;
        avg_raw    = torque_filter_get_averaged();
        voltage_mv = cs1237_raw_to_voltage_mv(avg_raw, sg_current_pga, 3.3f);
        torque_nm  = voltage_mv * DYN_TORQUE_COEFF;
        dout_lvl   = (CS1237_DOUT_R() == SET) ? 1U : 0U;

        printf("[CS1237 #%u] Reg:0x%02X | ISR:%u (%u Hz) | LastRaw:%ld | AvgRaw:%ld | Volt:%.4f mV | Torque:%.4f N.m | DOUT:%u\r\n",
               (unsigned int)cycle,
               (unsigned int)sg_cs1237_init_reg,
               (unsigned int)curr_isr_cnt,
               (unsigned int)sample_rate_hz,
               (long)last_raw,
               (long)avg_raw,
               voltage_mv,
               torque_nm,
               (unsigned int)dout_lvl);

        if (sample_rate_hz == 0U) {
            printf("[CS1237 #%u] WARN: No EXTI5 sample in last 1s (check PE6-CLK, PE5-DOUT, power & GND)\r\n",
                   (unsigned int)cycle);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/**
 * @brief 创建并启动 CS1237 测试日志任务
 */
void cs1237_create_test_task(uint32_t priority)
{
    xTaskCreate(app_task_cs1237_test, "CS1237_TestTask", 512, NULL, priority, NULL);
}
