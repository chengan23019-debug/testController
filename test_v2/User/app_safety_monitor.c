/**
  ******************************************************************************
  * @file    app_safety_monitor.c
  * @brief   测功机 50Hz 安全巡检任务 (双源心跳/急停/过温/红线防抖/故障锁存/FWDGT)
  ******************************************************************************
  */

#include "app_safety_monitor.h"
#include "app_dyno_global.h"
#include "bsp_io.h"
#include "bsp_dac.h"
#include "bsp_rs485_tc.h"
#include "FreeRTOS.h"
#include "task.h"
#include <math.h>

#define SAFETY_DEBOUNCE_COUNT      3U       /* 连续 3 次 (60ms) 超限防抖 */
#define SAFETY_FAN_COOLDOWN_MS     180000U  /* 故障锁存后散热风扇延时 3 分钟停机 */

void app_safety_fwdgt_init(void)
{
    rcu_osci_on(RCU_IRC32K);
    while (ERROR == rcu_osci_stab_wait(RCU_IRC32K)) {
    }

    /* IRC32K (~32kHz) / 64 = 500Hz, 重装载 1000 -> 约 2.0s 看门狗超时 */
    fwdgt_config(1000U, FWDGT_PSC_DIV64);
    fwdgt_enable();
}

static void trigger_hw_fault(uint8_t alarm_bit, bool *fan_cooldown_active, TickType_t *cooldown_start_tick)
{
    bsp_dac_set_voltage(0, 0.0f);
    app_dyno_trigger_fault_latch(alarm_bit);
    bsp_io_set_relays(BSP_IO_RELAY_FAN);
    *fan_cooldown_active = true;
    *cooldown_start_tick = xTaskGetTickCount();
}

void app_task_safety_monitor(void *pvParameters)
{
    TickType_t last_wake;
    dyno_ctrl_ctx_t ctx;
    dyno_telemetry_snapshot_t snap;
    rs485_tc_data_t tc_data;

    uint8_t over_torque_cnt  = 0U;
    uint8_t over_speed_cnt   = 0U;
    uint8_t over_current_cnt = 0U;
    uint8_t over_temp_cnt    = 0U;

    bool       fan_cooldown_active = false;
    TickType_t cooldown_start_tick = 0U;
    uint32_t   now_ms;
    uint8_t    i;
    bool       temp_exceeded;

    (void)pvParameters;

    last_wake = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(20));

        /* 1. 喂独立看门狗 */
        fwdgt_counter_reload();

        now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        app_dyno_get_ctrl_ctx(&ctx);
        app_dyno_get_snapshot(&snap);

        /* 2. 硬件急停按钮巡检 */
        if (bsp_io_is_estop_active()) {
            if (!ctx.fault_locked) {
                trigger_hw_fault(DYNO_ALARM_ESTOP, &fan_cooldown_active, &cooldown_start_tick);
            }
            continue;
        }

        /* 3. 故障锁存状态下处理散热风扇延时停机 */
        if (ctx.fault_locked) {
            if (fan_cooldown_active) {
                if ((xTaskGetTickCount() - cooldown_start_tick) >= pdMS_TO_TICKS(SAFETY_FAN_COOLDOWN_MS)) {
                    fan_cooldown_active = false;
                    (void)app_dyno_set_io(ctx.ctrl_source, 0U);
                    bsp_io_set_relays(0U);
                }
            }
            over_torque_cnt  = 0U;
            over_speed_cnt   = 0U;
            over_current_cnt = 0U;
            over_temp_cnt    = 0U;
            continue;
        } else {
            fan_cooldown_active = false;
        }

        /* 4. 活跃状态下的以太网心跳超时监测 */
        if (ctx.mode != DYNO_MODE_IDLE || (ctx.io_mask & DYNO_IO_MAIN_POWER_BIT)) {
            if ((now_ms - ctx.last_eth_hb_ms) > (uint32_t)ctx.safety.hb_timeout_ms) {
                trigger_hw_fault(DYNO_ALARM_HB_TIMEOUT, &fan_cooldown_active, &cooldown_start_tick);
                continue;
            }
        }

        /* 5. 过扭防抖监测 */
        if (fabsf(snap.torque_nm) > ctx.safety.max_torque_nm) {
            if (++over_torque_cnt >= SAFETY_DEBOUNCE_COUNT) {
                trigger_hw_fault(DYNO_ALARM_OVER_TORQUE, &fan_cooldown_active, &cooldown_start_tick);
                continue;
            }
        } else {
            over_torque_cnt = 0U;
        }

        /* 6. 超速防抖监测 */
        if (fabsf(snap.speed_rpm) > ctx.safety.max_speed_rpm) {
            if (++over_speed_cnt >= SAFETY_DEBOUNCE_COUNT) {
                trigger_hw_fault(DYNO_ALARM_OVER_SPEED, &fan_cooldown_active, &cooldown_start_tick);
                continue;
            }
        } else {
            over_speed_cnt = 0U;
        }

        /* 7. 过流防抖监测 */
        if (fabsf(snap.elec_current) > ctx.safety.max_current_a) {
            if (++over_current_cnt >= SAFETY_DEBOUNCE_COUNT) {
                trigger_hw_fault(DYNO_ALARM_OVER_CURRENT, &fan_cooldown_active, &cooldown_start_tick);
                continue;
            }
        } else {
            over_current_cnt = 0U;
        }

        /* 8. 热电偶过温监测 */
        rs485_tc_get_data(&tc_data);
        temp_exceeded = false;
        if (tc_data.is_online) {
            for (i = 0U; i < tc_data.valid_channels && i < TC_MAX_CHANNELS; i++) {
                if (tc_data.temperatures[i] > ctx.safety.max_temp_c) {
                    temp_exceeded = true;
                    break;
                }
            }
        }
        if (temp_exceeded) {
            if (++over_temp_cnt >= SAFETY_DEBOUNCE_COUNT) {
                trigger_hw_fault(DYNO_ALARM_OVER_TEMP, &fan_cooldown_active, &cooldown_start_tick);
                continue;
            }
        } else {
            over_temp_cnt = 0U;
        }
    }
}
