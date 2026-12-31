/**
  ******************************************************************************
  * @file    app_dyno_control.c
  * @brief   测功机 160Hz 数据驱动闭环控制任务实现 (ARMCC V5 兼容)
  ******************************************************************************
  */

#include "app_dyno_control.h"
#include "bsp_dac.h"
#include "bsp_cs1237.h"
#include "bsp_timer.h"
#include "bsp_flash_cfg.h"
#include "bsp_io.h"
#include "FreeRTOS.h"
#include "task.h"

static dyno_pid_state_t sg_pid_torque;
static dyno_pid_state_t sg_pid_speed;
static dyno_pid_state_t sg_pid_pout;

static uint32_t sg_last_mode_seq = 0U;
static float    sg_last_target   = 0.0f;
static float    sg_ramp_current  = 0.0f;
static float    sg_ramp_step     = 0.0f;
static uint32_t sg_ramp_rem_ticks = 0U;

void dyno_pid_reset(dyno_pid_state_t *state)
{
    if (state == NULL) {
        return;
    }
    state->integral   = 0.0f;
    state->prev_error = 0.0f;
    state->first_run  = true;
}

float dyno_pid_compute(dyno_pid_state_t *state, const dyno_pid_config_t *cfg, float error, float dt)
{
    float p_term;
    float i_term;
    float d_term;
    float output;
    float new_integral;

    if (state == NULL || cfg == NULL || dt <= 0.0f) {
        return 0.0f;
    }

    p_term = cfg->kp * error;

    if (state->first_run) {
        d_term = 0.0f;
        state->first_run = false;
    } else {
        d_term = cfg->kd * ((error - state->prev_error) / dt);
    }
    state->prev_error = error;

    new_integral = state->integral + (error * dt);
    i_term = cfg->ki * new_integral;

    output = p_term + i_term + d_term;

    /* 抗积分饱和限幅 */
    if (output > cfg->out_max) {
        output = cfg->out_max;
        if (error < 0.0f) {
            state->integral = new_integral;
        }
    } else if (output < cfg->out_min) {
        output = cfg->out_min;
        if (error > 0.0f) {
            state->integral = new_integral;
        }
    } else {
        state->integral = new_integral;
    }

    return output;
}

static void ramp_setup(float start_val, float target_val, uint16_t ramp_ms)
{
    uint32_t ticks;
    if (ramp_ms == 0U) {
        sg_ramp_current   = target_val;
        sg_ramp_step      = 0.0f;
        sg_ramp_rem_ticks = 0U;
        return;
    }

    ticks = ((uint32_t)ramp_ms * (uint32_t)DYNO_CTRL_FREQ_HZ) / 1000U;
    if (ticks == 0U) {
        ticks = 1U;
    }
    sg_ramp_current   = start_val;
    sg_ramp_step      = (target_val - start_val) / (float)ticks;
    sg_ramp_rem_ticks = ticks;
}

static float ramp_advance(float target_val)
{
    if (sg_ramp_rem_ticks > 0U) {
        sg_ramp_current += sg_ramp_step;
        sg_ramp_rem_ticks--;
        if (sg_ramp_rem_ticks == 0U) {
            sg_ramp_current = target_val;
        }
    } else {
        sg_ramp_current = target_val;
    }
    return sg_ramp_current;
}

float dyno_pid_calc_stub(uint8_t loop_type, float target, float feedback, float dt)
{
    dyno_pid_config_t cfg;
    app_dyno_get_pid_config(loop_type, &cfg);
    return dyno_pid_compute(&sg_pid_torque, &cfg, target - feedback, dt);
}

/* PA5 (DAC0_OUT1) 待机手动测试输出码值 (0 ~ 4095, 默认 0), 由上位机 CMD_SET_DAC 实时更新 */
static volatile uint16_t g_test_dac_ch1_raw = 0U;

void app_dyno_set_test_dac_raw(uint16_t raw_value)
{
    if (raw_value > 4095U) {
        raw_value = 4095U;
    }
    g_test_dac_ch1_raw = raw_value;
}

void app_dyno_control_init(void)
{
    bsp_dac_init();
    g_test_dac_ch1_raw = 0U;
    bsp_dac_set_voltage(0, 0.0f);  /* PA4 (DAC0_OUT0) 默认输出 0V */
    bsp_dac_set_raw(1, 0U);        /* PA5 (DAC0_OUT1) 默认输出 0V */
    dyno_pid_reset(&sg_pid_torque);
    dyno_pid_reset(&sg_pid_speed);
    dyno_pid_reset(&sg_pid_pout);
    app_dyno_update_mech(0.0f, 0.0f, 0.0f, 0.0f);
}

/**
  * @brief  Task_Control: CS1237 DRDY 驱动 160Hz (6.25ms) 强实时闭环任务
  *         严禁包含网络、串口或阻塞打印操作
  */
void app_task_dyno_control(void *pvParameters)
{
    dyno_ctrl_ctx_t ctx;
    dyno_pid_config_t pid_cfg;
    const dyno_persist_cfg_t *flash_cfg;
    float torque_nm;
    float torque_disp_nm;
    float speed_rpm;
    float mech_power_w;
    float mech_power_disp_w;
    float dac_out;
    float dac_hw;
    float ramp_target;
    float start_val;

    (void)pvParameters;

    app_dyno_control_init();
    cs1237_register_ctrl_task((void *)xTaskGetCurrentTaskHandle());

    for (;;) {
        /* 等待 CS1237 4点均值就绪通知 (6.25ms / 160Hz), 25ms 超时兜底 */
        uint8_t wait_ms = 0U;
        while (ulTaskNotifyTake(pdTRUE, 0) == 0U && wait_ms < 25U) {
            vTaskDelay(pdMS_TO_TICKS(1));
            wait_ms++;
        }

        flash_cfg = bsp_flash_cfg_get();
        torque_nm = cs1237_get_160hz_torque_nm(flash_cfg->torque_zero_mv, flash_cfg->torque_gain);
        torque_disp_nm = cs1237_get_stable_torque_nm(flash_cfg->torque_zero_mv, flash_cfg->torque_gain);
        speed_rpm = bsp_timer_get_speed_rpm();

        if (speed_rpm > 0.1f || speed_rpm < -0.1f) {
            mech_power_w = (torque_nm * speed_rpm) / 9.549297f;
            mech_power_disp_w = (torque_disp_nm * speed_rpm) / 9.549297f;
        } else {
            mech_power_w = 0.0f;
            mech_power_disp_w = 0.0f;
        }

        app_dyno_get_ctrl_ctx(&ctx);

        /* 故障锁存或待机模式: 立即强制 DAC 归零 */
        if (ctx.fault_locked || ctx.mode == DYNO_MODE_IDLE) {
            if (sg_last_mode_seq != ctx.mode_change_seq) {
                sg_last_mode_seq = ctx.mode_change_seq;
                dyno_pid_reset(&sg_pid_torque);
                dyno_pid_reset(&sg_pid_speed);
                dyno_pid_reset(&sg_pid_pout);
                sg_ramp_rem_ticks = 0U;
                sg_ramp_current   = 0.0f;
                sg_last_target    = 0.0f;
            }
            /* 故障锁存强制归零；待机模式跟随上位机 CMD_SET_DAC 下发的 PA5 码值实时输出 */
            if (ctx.fault_locked) {
                g_test_dac_ch1_raw = 0U;
                bsp_dac_set_raw(1, 0U);
                app_dyno_update_mech(torque_disp_nm, speed_rpm, mech_power_disp_w, 0.0f);
            } else {
                uint16_t idle_raw = g_test_dac_ch1_raw;
                float idle_v = ((float)idle_raw / 4095.0f) * 3.3f;
                bsp_dac_set_raw(1, idle_raw);
                app_dyno_update_mech(torque_disp_nm, speed_rpm, mech_power_disp_w, idle_v);
            }
            continue;
        }

        /* 模式切换检测: 无扰切换起点 + 清零历史积分 */
        if (sg_last_mode_seq != ctx.mode_change_seq) {
            sg_last_mode_seq = ctx.mode_change_seq;
            dyno_pid_reset(&sg_pid_torque);
            dyno_pid_reset(&sg_pid_speed);
            dyno_pid_reset(&sg_pid_pout);

            switch (ctx.mode) {
                case DYNO_MODE_CONST_TORQUE: start_val = torque_nm;    break;
                case DYNO_MODE_CONST_SPEED:  start_val = speed_rpm;    break;
                case DYNO_MODE_CONST_POUT:   start_val = mech_power_w; break;
                case DYNO_MODE_CONST_PIN:    start_val = torque_nm;    break;
                case DYNO_MODE_OPEN_LOOP:
                default:                     start_val = 0.0f;         break;
            }
            ramp_setup(start_val, ctx.target_value, ctx.ramp_ms);
            sg_last_target = ctx.target_value;
        } else if (ctx.target_value != sg_last_target && ctx.mode != DYNO_MODE_CONST_PIN) {
            /* 同模式下目标值更新: 从当前斜坡值平滑过渡 */
            ramp_setup(sg_ramp_current, ctx.target_value, ctx.ramp_ms);
            sg_last_target = ctx.target_value;
        }

        dac_out = 0.0f;

        switch (ctx.mode) {
            case DYNO_MODE_OPEN_LOOP:
                dac_out = ramp_advance(ctx.target_value);
                break;

            case DYNO_MODE_CONST_TORQUE:
                ramp_target = ramp_advance(ctx.target_value);
                app_dyno_get_pid_config(DYNO_PID_LOOP_TORQUE, &pid_cfg);
                dac_out = dyno_pid_compute(&sg_pid_torque, &pid_cfg, ramp_target - torque_nm, DYNO_CTRL_DT_SEC);
                break;

            case DYNO_MODE_CONST_SPEED:
                /* 恒转速为负相关: 转速高于目标时增大制动电流 */
                ramp_target = ramp_advance(ctx.target_value);
                app_dyno_get_pid_config(DYNO_PID_LOOP_SPEED, &pid_cfg);
                dac_out = dyno_pid_compute(&sg_pid_speed, &pid_cfg, speed_rpm - ramp_target, DYNO_CTRL_DT_SEC);
                break;

            case DYNO_MODE_CONST_POUT:
                /* 恒输出功率防堵转失速保护 */
                if (ctx.pout_min_speed_rpm > 0.0f && speed_rpm < ctx.pout_min_speed_rpm) {
                    app_dyno_trigger_fault_latch(DYNO_ALARM_STALL);
                    bsp_io_set_relays(BSP_IO_RELAY_FAN);
                    bsp_dac_set_voltage(1, 0.0f);
                    app_dyno_update_mech(torque_disp_nm, speed_rpm, mech_power_disp_w, 0.0f);
                    continue;
                }
                ramp_target = ramp_advance(ctx.target_value);
                app_dyno_get_pid_config(DYNO_PID_LOOP_POUT, &pid_cfg);
                dac_out = dyno_pid_compute(&sg_pid_pout, &pid_cfg, ramp_target - mech_power_w, DYNO_CTRL_DT_SEC);
                break;

            case DYNO_MODE_CONST_PIN:
                /* 串级内环: 160Hz 恒扭矩环跟踪外环输出的 pin_target_torque */
                app_dyno_get_pid_config(DYNO_PID_LOOP_TORQUE, &pid_cfg);
                dac_out = dyno_pid_compute(&sg_pid_torque, &pid_cfg, ctx.pin_target_torque - torque_nm, DYNO_CTRL_DT_SEC);
                break;

            default:
                dac_out = 0.0f;
                break;
        }

        /* DAC 软件校准与硬件安全限幅 */
        if (dac_out < 0.0f) {
            dac_out = 0.0f;
        }
        if (dac_out > ctx.safety.max_dac_limit) {
            dac_out = ctx.safety.max_dac_limit;
        }

        dac_hw = (dac_out * flash_cfg->dac_gain) + flash_cfg->dac_offset;
        if (dac_hw < 0.0f) {
            dac_hw = 0.0f;
        }
        if (dac_hw > ctx.safety.max_dac_limit) {
            dac_hw = ctx.safety.max_dac_limit;
        }

        bsp_dac_set_voltage(1, dac_hw);
        app_dyno_update_mech(torque_disp_nm, speed_rpm, mech_power_disp_w, dac_out);
    }
}
