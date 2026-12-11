/**
  ******************************************************************************
  * @file    app_dyno_global.c
  * @brief   测功机全局实时数据池与控制上下文实现 (零锁临界区拷贝, ARMCC V5 兼容)
  ******************************************************************************
  */

#include "app_dyno_global.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

static dyno_telemetry_snapshot_t g_snapshot;
static dyno_ctrl_ctx_t           g_ctrl_ctx;
static dyno_pid_config_t         g_pid_cfgs[DYNO_PID_LOOP_COUNT];
static volatile bool             g_dev_force_50hz = false; /* [TEMP DEV] 后续移除 */

static uint32_t get_now_ms(void)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    }
    return 0U;
}

static uint8_t build_io_status_byte(uint8_t io_mask, dyno_ctrl_source_t src)
{
    uint8_t status = (uint8_t)(io_mask & (DYNO_IO_MAIN_POWER_BIT | DYNO_IO_FAN_BIT));
    if (src == CTRL_SRC_RS485) {
        status |= DYNO_IO_CTRL_SRC_BIT;
    }
    return status;
}

/**
  * @brief  初始化测功机全局数据池
  */
void app_dyno_global_init(void)
{
    uint32_t now_ms = get_now_ms();

    taskENTER_CRITICAL();

    memset(&g_snapshot, 0, sizeof(g_snapshot));
    memset(&g_ctrl_ctx, 0, sizeof(g_ctrl_ctx));

    g_ctrl_ctx.mode               = DYNO_MODE_IDLE;
    g_ctrl_ctx.ctrl_source        = CTRL_SRC_ETH;
    g_ctrl_ctx.target_value       = 0.0f;
    g_ctrl_ctx.ramp_ms            = 200U;
    g_ctrl_ctx.pout_min_speed_rpm = 300.0f;
    g_ctrl_ctx.pin_target_torque  = 0.0f;
    g_ctrl_ctx.fault_locked       = false;
    g_ctrl_ctx.io_mask            = 0U;
    g_ctrl_ctx.last_eth_hb_ms     = now_ms;
    g_ctrl_ctx.last_rs485_hb_ms   = now_ms;
    g_ctrl_ctx.mode_change_seq    = 0U;

    /* 默认安全红线 */
    g_ctrl_ctx.safety.max_torque_nm    = 100.0f;
    g_ctrl_ctx.safety.max_speed_rpm    = 30000.0f;
    g_ctrl_ctx.safety.max_current_a    = 30.0f;
    g_ctrl_ctx.safety.max_temp_c       = 100.0f;
    g_ctrl_ctx.safety.max_dac_limit    = 3.3f;
    g_ctrl_ctx.safety.hb_timeout_ms    = 1500U;
    g_ctrl_ctx.safety.rs485_timeout_ms = 2000U;

    /* 默认 PID 参数: 恒扭矩 */
    g_pid_cfgs[DYNO_PID_LOOP_TORQUE].kp = 0.08f;
    g_pid_cfgs[DYNO_PID_LOOP_TORQUE].ki = 0.50f;
    g_pid_cfgs[DYNO_PID_LOOP_TORQUE].kd = 0.001f;
    g_pid_cfgs[DYNO_PID_LOOP_TORQUE].out_min = 0.0f;
    g_pid_cfgs[DYNO_PID_LOOP_TORQUE].out_max = 3.3f;
    g_pid_cfgs[DYNO_PID_LOOP_TORQUE].max_dac_output = 3.3f;

    /* 默认 PID 参数: 恒转速 (负反馈环由控制任务处理误差极性) */
    g_pid_cfgs[DYNO_PID_LOOP_SPEED].kp = 0.001f;
    g_pid_cfgs[DYNO_PID_LOOP_SPEED].ki = 0.005f;
    g_pid_cfgs[DYNO_PID_LOOP_SPEED].kd = 0.0001f;
    g_pid_cfgs[DYNO_PID_LOOP_SPEED].out_min = 0.0f;
    g_pid_cfgs[DYNO_PID_LOOP_SPEED].out_max = 3.3f;
    g_pid_cfgs[DYNO_PID_LOOP_SPEED].max_dac_output = 3.3f;

    /* 默认 PID 参数: 恒输入功率 10Hz 外环 (输出为目标扭矩 N.m) */
    g_pid_cfgs[DYNO_PID_LOOP_PIN_OUTER].kp = 0.005f;
    g_pid_cfgs[DYNO_PID_LOOP_PIN_OUTER].ki = 0.02f;
    g_pid_cfgs[DYNO_PID_LOOP_PIN_OUTER].kd = 0.0f;
    g_pid_cfgs[DYNO_PID_LOOP_PIN_OUTER].out_min = 0.0f;
    g_pid_cfgs[DYNO_PID_LOOP_PIN_OUTER].out_max = 50.0f;
    g_pid_cfgs[DYNO_PID_LOOP_PIN_OUTER].max_dac_output = 50.0f;

    /* 默认 PID 参数: 恒输出功率 160Hz 环 */
    g_pid_cfgs[DYNO_PID_LOOP_POUT].kp = 0.002f;
    g_pid_cfgs[DYNO_PID_LOOP_POUT].ki = 0.01f;
    g_pid_cfgs[DYNO_PID_LOOP_POUT].kd = 0.0f;
    g_pid_cfgs[DYNO_PID_LOOP_POUT].out_min = 0.0f;
    g_pid_cfgs[DYNO_PID_LOOP_POUT].out_max = 3.3f;
    g_pid_cfgs[DYNO_PID_LOOP_POUT].max_dac_output = 3.3f;

    g_snapshot.timestamp_ms = now_ms;
    g_snapshot.work_mode    = (uint8_t)DYNO_MODE_IDLE;
    g_snapshot.elec_type    = (uint8_t)ELEC_TYPE_OFFLINE;
    g_snapshot.io_status    = build_io_status_byte(g_ctrl_ctx.io_mask, g_ctrl_ctx.ctrl_source);

    taskEXIT_CRITICAL();
}

void app_dyno_get_snapshot(dyno_telemetry_snapshot_t *out_snap)
{
    uint32_t now_ms;
    if (out_snap == NULL) {
        return;
    }

    now_ms = get_now_ms();
    taskENTER_CRITICAL();
    g_snapshot.timestamp_ms = now_ms;
    memcpy(out_snap, &g_snapshot, sizeof(dyno_telemetry_snapshot_t));
    taskEXIT_CRITICAL();
}

void app_dyno_get_ctrl_ctx(dyno_ctrl_ctx_t *out_ctx)
{
    if (out_ctx == NULL) {
        return;
    }

    taskENTER_CRITICAL();
    memcpy(out_ctx, &g_ctrl_ctx, sizeof(dyno_ctrl_ctx_t));
    taskEXIT_CRITICAL();
}

bool app_dyno_is_fault_locked(void)
{
    bool locked;
    taskENTER_CRITICAL();
    locked = g_ctrl_ctx.fault_locked;
    taskEXIT_CRITICAL();
    return locked;
}

bool app_dyno_is_active_mode(void)
{
    bool active;
    taskENTER_CRITICAL();
    active = (g_ctrl_ctx.mode != DYNO_MODE_IDLE);
    taskEXIT_CRITICAL();
    return active;
}

void app_dyno_set_dev_force_50hz(bool enable)
{
    g_dev_force_50hz = enable;
}

bool app_dyno_get_dev_force_50hz(void)
{
    return g_dev_force_50hz;
}

bool app_dyno_set_control(dyno_ctrl_source_t src, dyno_mode_t mode, float target_value, uint16_t ramp_ms, float min_speed_rpm)
{
    bool ok = false;

    if (mode > DYNO_MODE_CONST_POUT) {
        return false;
    }

    taskENTER_CRITICAL();
    if (g_ctrl_ctx.ctrl_source == src) {
        if (!g_ctrl_ctx.fault_locked || mode == DYNO_MODE_IDLE) {
            if (g_ctrl_ctx.mode != mode) {
                g_ctrl_ctx.mode_change_seq++;
            }
            g_ctrl_ctx.mode         = mode;
            g_ctrl_ctx.target_value = (mode == DYNO_MODE_IDLE) ? 0.0f : target_value;
            g_ctrl_ctx.ramp_ms      = ramp_ms;
            if (mode == DYNO_MODE_CONST_POUT && min_speed_rpm > 0.0f) {
                g_ctrl_ctx.pout_min_speed_rpm = min_speed_rpm;
            }
            if (mode == DYNO_MODE_IDLE) {
                g_ctrl_ctx.pin_target_torque = 0.0f;
            }
            g_snapshot.work_mode = (uint8_t)mode;
            ok = true;
        }
    }
    taskEXIT_CRITICAL();

    return ok;
}

bool app_dyno_set_io(dyno_ctrl_source_t src, uint8_t io_mask)
{
    bool ok = false;

    taskENTER_CRITICAL();
    if (g_ctrl_ctx.ctrl_source == src) {
        /* 故障锁存期间禁止开启工具主电源 (Bit0) */
        if (g_ctrl_ctx.fault_locked && (io_mask & DYNO_IO_MAIN_POWER_BIT)) {
            ok = false;
        } else {
            g_ctrl_ctx.io_mask = (uint8_t)(io_mask & (DYNO_IO_MAIN_POWER_BIT | DYNO_IO_FAN_BIT));
            g_snapshot.io_status = build_io_status_byte(g_ctrl_ctx.io_mask, g_ctrl_ctx.ctrl_source);
            ok = true;
        }
    }
    taskEXIT_CRITICAL();

    return ok;
}

bool app_dyno_set_pid_config(uint8_t loop_type, float kp, float ki, float kd, float out_min, float out_max)
{
    if (loop_type >= DYNO_PID_LOOP_COUNT) {
        return false;
    }

    taskENTER_CRITICAL();
    g_pid_cfgs[loop_type].kp      = kp;
    g_pid_cfgs[loop_type].ki      = ki;
    g_pid_cfgs[loop_type].kd      = kd;
    g_pid_cfgs[loop_type].out_min = out_min;
    g_pid_cfgs[loop_type].out_max = out_max;
    g_pid_cfgs[loop_type].max_dac_output = out_max;
    taskEXIT_CRITICAL();

    return true;
}

void app_dyno_get_pid_config(uint8_t loop_type, dyno_pid_config_t *out_pid)
{
    uint8_t idx;
    if (out_pid == NULL) {
        return;
    }

    idx = (loop_type < DYNO_PID_LOOP_COUNT) ? loop_type : 0U;
    taskENTER_CRITICAL();
    memcpy(out_pid, &g_pid_cfgs[idx], sizeof(dyno_pid_config_t));
    taskEXIT_CRITICAL();
}

bool app_dyno_set_safety(const dyno_safety_cfg_t *cfg)
{
    if (cfg == NULL) {
        return false;
    }

    taskENTER_CRITICAL();
    if (cfg->max_torque_nm > 0.0f) {
        g_ctrl_ctx.safety.max_torque_nm = cfg->max_torque_nm;
    }
    if (cfg->max_speed_rpm > 0.0f) {
        g_ctrl_ctx.safety.max_speed_rpm = cfg->max_speed_rpm;
    }
    if (cfg->max_current_a > 0.0f) {
        g_ctrl_ctx.safety.max_current_a = cfg->max_current_a;
    }
    if (cfg->max_temp_c > 0.0f) {
        g_ctrl_ctx.safety.max_temp_c = cfg->max_temp_c;
    }
    if (cfg->max_dac_limit > 0.0f && cfg->max_dac_limit <= 3.3f) {
        g_ctrl_ctx.safety.max_dac_limit = cfg->max_dac_limit;
    }
    if (cfg->hb_timeout_ms >= 200U) {
        g_ctrl_ctx.safety.hb_timeout_ms = cfg->hb_timeout_ms;
    }
    if (cfg->rs485_timeout_ms >= 500U) {
        g_ctrl_ctx.safety.rs485_timeout_ms = cfg->rs485_timeout_ms;
    }
    taskEXIT_CRITICAL();

    return true;
}

void app_dyno_get_safety(dyno_safety_cfg_t *out_cfg)
{
    if (out_cfg == NULL) {
        return;
    }

    taskENTER_CRITICAL();
    memcpy(out_cfg, &g_ctrl_ctx.safety, sizeof(dyno_safety_cfg_t));
    taskEXIT_CRITICAL();
}

void app_dyno_refresh_eth_hb(void)
{
    uint32_t now_ms = get_now_ms();
    taskENTER_CRITICAL();
    g_ctrl_ctx.last_eth_hb_ms = now_ms;
    g_snapshot.alarm_flags &= (uint8_t)(~DYNO_ALARM_HB_TIMEOUT);
    taskEXIT_CRITICAL();
}

void app_dyno_refresh_rs485_hb(void)
{
    uint32_t now_ms = get_now_ms();
    taskENTER_CRITICAL();
    g_ctrl_ctx.last_rs485_hb_ms = now_ms;
    taskEXIT_CRITICAL();
}

void app_dyno_trigger_fault_latch(uint8_t alarm_bit)
{
    taskENTER_CRITICAL();
    g_ctrl_ctx.fault_locked       = true;
    g_ctrl_ctx.mode               = DYNO_MODE_IDLE;
    g_ctrl_ctx.target_value       = 0.0f;
    g_ctrl_ctx.pin_target_torque  = 0.0f;
    g_ctrl_ctx.mode_change_seq++;
    /* 立即切断工具主电源, 保持散热风扇开启防止制动器积热 */
    g_ctrl_ctx.io_mask &= (uint8_t)(~DYNO_IO_MAIN_POWER_BIT);
    g_ctrl_ctx.io_mask |= DYNO_IO_FAN_BIT;

    g_snapshot.work_mode    = (uint8_t)DYNO_MODE_IDLE;
    g_snapshot.dac_voltage  = 0.0f;
    g_snapshot.alarm_flags |= alarm_bit;
    g_snapshot.io_status    = build_io_status_byte(g_ctrl_ctx.io_mask, g_ctrl_ctx.ctrl_source);
    taskEXIT_CRITICAL();
}

void app_dyno_clear_fault_latch(void)
{
    uint32_t now_ms = get_now_ms();
    taskENTER_CRITICAL();
    g_ctrl_ctx.fault_locked     = false;
    g_ctrl_ctx.last_eth_hb_ms   = now_ms;
    g_ctrl_ctx.last_rs485_hb_ms = now_ms;
    g_snapshot.alarm_flags      = 0U;
    taskEXIT_CRITICAL();
}

void app_dyno_emergency_stop(void)
{
    app_dyno_trigger_fault_latch(DYNO_ALARM_ESTOP);
}

void app_dyno_set_alarm_bit(uint8_t alarm_bit, bool set)
{
    taskENTER_CRITICAL();
    if (set) {
        g_snapshot.alarm_flags |= alarm_bit;
    } else {
        g_snapshot.alarm_flags &= (uint8_t)(~alarm_bit);
    }
    taskEXIT_CRITICAL();
}

void app_dyno_update_mech(float torque_nm, float speed_rpm, float mech_power_w, float dac_voltage)
{
    taskENTER_CRITICAL();
    g_snapshot.torque_nm    = torque_nm;
    g_snapshot.speed_rpm    = speed_rpm;
    g_snapshot.mech_power_w = mech_power_w;
    g_snapshot.dac_voltage  = dac_voltage;
    taskEXIT_CRITICAL();
}

void app_dyno_update_elec(uint8_t elec_type, float v, float i, float p, float pf, float freq, float eff)
{
    taskENTER_CRITICAL();
    g_snapshot.elec_type      = elec_type;
    g_snapshot.elec_voltage   = v;
    g_snapshot.elec_current   = i;
    g_snapshot.elec_power     = p;
    g_snapshot.power_factor   = pf;
    g_snapshot.elec_frequency = freq;
    g_snapshot.efficiency     = eff;
    if (elec_type == (uint8_t)ELEC_TYPE_OFFLINE) {
        g_snapshot.alarm_flags |= DYNO_ALARM_ELEC_OFFLINE;
    } else {
        g_snapshot.alarm_flags &= (uint8_t)(~DYNO_ALARM_ELEC_OFFLINE);
    }
    taskEXIT_CRITICAL();
}

void app_dyno_set_pin_target_torque(float torque_nm)
{
    taskENTER_CRITICAL();
    g_ctrl_ctx.pin_target_torque = torque_nm;
    taskEXIT_CRITICAL();
}

float app_dyno_get_pin_target_torque(void)
{
    float val;
    taskENTER_CRITICAL();
    val = g_ctrl_ctx.pin_target_torque;
    taskEXIT_CRITICAL();
    return val;
}

/* ==================== 兼容旧版 API ==================== */

dyno_mode_t app_dyno_get_mode(void)
{
    dyno_mode_t m;
    taskENTER_CRITICAL();
    m = g_ctrl_ctx.mode;
    taskEXIT_CRITICAL();
    return m;
}

void app_dyno_set_mode(dyno_mode_t mode, float target_value)
{
    if (mode == DYNO_MODE_ESTOP) {
        app_dyno_emergency_stop();
        return;
    }
    (void)app_dyno_set_control(CTRL_SRC_ETH, mode, target_value, 200U, 0.0f);
}

void app_dyno_get_status(dyno_system_status_t *out_status)
{
    dyno_telemetry_snapshot_t snap;
    dyno_ctrl_ctx_t ctx;

    if (out_status == NULL) {
        return;
    }

    app_dyno_get_snapshot(&snap);
    app_dyno_get_ctrl_ctx(&ctx);

    memset(out_status, 0, sizeof(dyno_system_status_t));
    out_status->mode          = ctx.mode;
    out_status->target_value  = ctx.target_value;
    out_status->torque_nm     = snap.torque_nm;
    out_status->speed_rpm     = snap.speed_rpm;
    out_status->mech_power_w  = snap.mech_power_w;
    out_status->dac_voltage   = snap.dac_voltage;
    out_status->elec_voltage  = snap.elec_voltage;
    out_status->elec_current  = snap.elec_current;
    out_status->elec_power    = snap.elec_power;
    out_status->power_factor  = snap.power_factor;
    out_status->efficiency    = snap.efficiency;
    out_status->max_dac_limit = ctx.safety.max_dac_limit;
    out_status->alarm_flags   = (uint16_t)snap.alarm_flags;
    out_status->timestamp_ms  = snap.timestamp_ms;
}

void app_dyno_update_torque(float torque_nm)
{
    float mech_p;
    taskENTER_CRITICAL();
    g_snapshot.torque_nm = torque_nm;
    if (g_snapshot.speed_rpm > 0.1f || g_snapshot.speed_rpm < -0.1f) {
        mech_p = (torque_nm * g_snapshot.speed_rpm) / 9.549297f;
    } else {
        mech_p = 0.0f;
    }
    g_snapshot.mech_power_w = mech_p;
    taskEXIT_CRITICAL();
}

void app_dyno_update_speed(float speed_rpm)
{
    float mech_p;
    taskENTER_CRITICAL();
    g_snapshot.speed_rpm = speed_rpm;
    if (speed_rpm > 0.1f || speed_rpm < -0.1f) {
        mech_p = (g_snapshot.torque_nm * speed_rpm) / 9.549297f;
    } else {
        mech_p = 0.0f;
    }
    g_snapshot.mech_power_w = mech_p;
    taskEXIT_CRITICAL();
}

void app_dyno_update_dc(float dc_voltage_v, float dc_current_a)
{
    (void)dc_voltage_v;
    (void)dc_current_a;
}

void app_dyno_update_hlw8112(float elec_v, float elec_i, float elec_p, float pf)
{
    app_dyno_update_elec((uint8_t)ELEC_TYPE_AC, elec_v, elec_i, elec_p, pf, 50.0f, 0.0f);
}

void app_dyno_update_telemetry(float torque_nm, float speed_rpm, float elec_v, float elec_i, float elec_p, float pf)
{
    float mech_p = (speed_rpm > 0.1f || speed_rpm < -0.1f) ? ((torque_nm * speed_rpm) / 9.549297f) : 0.0f;
    float eff = (elec_p > 1.0f && mech_p > 0.0f) ? ((mech_p / elec_p) * 100.0f) : 0.0f;
    if (eff > 100.0f) {
        eff = 100.0f;
    }
    app_dyno_update_mech(torque_nm, speed_rpm, mech_p, g_snapshot.dac_voltage);
    app_dyno_update_elec((uint8_t)ELEC_TYPE_AC, elec_v, elec_i, elec_p, pf, 50.0f, eff);
}

void app_dyno_update_dac_voltage(float dac_v)
{
    taskENTER_CRITICAL();
    g_snapshot.dac_voltage = dac_v;
    taskEXIT_CRITICAL();
}
