/**
  ******************************************************************************
  * @file    app_dyno_global.h
  * @brief   测功机全局实时数据池与控制上下文头文件 (ARMCC V5 兼容)
  ******************************************************************************
  */

#ifndef __APP_DYNO_GLOBAL_H
#define __APP_DYNO_GLOBAL_H

#include "gd32f4xx.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 测功机工作模式定义 (对齐 code_artifact.md 第5.3节) */
typedef enum {
    DYNO_MODE_IDLE         = 0,  /* 待机/停止模式 (DAC输出0V) */
    DYNO_MODE_OPEN_LOOP    = 1,  /* 开环控制 (直接斜坡输出DAC电压) */
    DYNO_MODE_CONST_TORQUE = 2,  /* 恒扭矩闭环控制 (160Hz) */
    DYNO_MODE_CONST_SPEED  = 3,  /* 恒转速闭环控制 (160Hz, 负相关) */
    DYNO_MODE_CONST_PIN    = 4,  /* 恒输入功率串级控制 (10Hz外环 + 160Hz内环) */
    DYNO_MODE_CONST_POUT   = 5   /* 恒输出功率闭环控制 (160Hz, 含失速下限保护) */
} dyno_mode_t;

/* 兼容旧版枚举宏 (供未改造的 Modbus 占位文件编译兼容) */
#define DYNO_MODE_MANUAL       DYNO_MODE_OPEN_LOOP
#define DYNO_MODE_CONST_POWER  DYNO_MODE_CONST_POUT
#define DYNO_MODE_ESTOP        ((dyno_mode_t)0xFF)

/* 控制权来源枚举 (ETH / RS-485 互斥仲裁预留) */
typedef enum {
    CTRL_SRC_ETH   = 0,  /* 以太网主控 (默认) */
    CTRL_SRC_RS485 = 1   /* 本地 RS-485 调试主控 */
} dyno_ctrl_source_t;

/* 电参数类型枚举 */
typedef enum {
    ELEC_TYPE_OFFLINE = 0,
    ELEC_TYPE_AC      = 1,
    ELEC_TYPE_DC      = 2
} dyno_elec_type_t;

/* 报警与故障位掩码 (8-bit, 对齐 code_artifact.md 第5.3节) */
#define DYNO_ALARM_HB_TIMEOUT     (1U << 0)  /* 心跳超时 */
#define DYNO_ALARM_OVER_TORQUE    (1U << 1)  /* 过扭报警 */
#define DYNO_ALARM_OVER_SPEED     (1U << 2)  /* 超速报警 */
#define DYNO_ALARM_OVER_CURRENT   (1U << 3)  /* 过流报警 */
#define DYNO_ALARM_STALL          (1U << 4)  /* 恒Pout失速保护 */
#define DYNO_ALARM_ESTOP          (1U << 5)  /* 硬件/软件急停 */
#define DYNO_ALARM_OVER_TEMP      (1U << 6)  /* 制动器/热电偶超温 */
#define DYNO_ALARM_ELEC_OFFLINE   (1U << 7)  /* 电参模块离线 */

/* I/O 状态位掩码 (io_status) */
#define DYNO_IO_MAIN_POWER_BIT    (1U << 0)  /* Bit0: 工具主电源继电器 */
#define DYNO_IO_FAN_BIT           (1U << 1)  /* Bit1: 散热风扇继电器 */
#define DYNO_IO_CTRL_SRC_BIT      (1U << 7)  /* Bit7: 控制权归属 (0:ETH / 1:485) */

/* PID 环路类型索引 */
#define DYNO_PID_LOOP_TORQUE      0U
#define DYNO_PID_LOOP_SPEED       1U
#define DYNO_PID_LOOP_PIN_OUTER   2U
#define DYNO_PID_LOOP_POUT        3U
#define DYNO_PID_LOOP_COUNT       4U

/* PID 参数结构体 */
typedef struct {
    float kp;
    float ki;
    float kd;
    float out_min;
    float out_max;
    float max_dac_output; /* 兼容字段 */
} dyno_pid_config_t;

/* 安全保护红线配置 */
typedef struct {
    float    max_torque_nm;     /* 过扭红线 (N.m) */
    float    max_speed_rpm;     /* 超速红线 (RPM) */
    float    max_current_a;     /* 过流红线 (A) */
    float    max_temp_c;        /* 过温红线 (℃) */
    float    max_dac_limit;     /* DAC 硬件输出上限 (V) */
    uint16_t hb_timeout_ms;     /* 以太网心跳超时时间 (ms) */
    uint16_t rs485_timeout_ms;  /* RS-485 心跳超时时间 (ms) */
} dyno_safety_cfg_t;

/* 48 Bytes 严格 4 字节对齐实时遥测快照 (对齐 code_artifact.md 第5.3节) */
#pragma pack(push, 1)
typedef struct {
    uint32_t timestamp_ms;    /* 0~3: 下位机系统毫秒时间戳 */
    uint8_t  work_mode;       /* 4: 工作模式 0~5 */
    uint8_t  alarm_flags;     /* 5: 报警位掩码 */
    uint8_t  elec_type;       /* 6: 0-离线, 1-AC, 2-DC */
    uint8_t  io_status;       /* 7: Bit0=主电源, Bit1=风扇, Bit7=控制权 */
    float    torque_nm;       /* 8~11: 扭矩 (N.m) */
    float    speed_rpm;       /* 12~15: 转速 (RPM) */
    float    mech_power_w;    /* 16~19: 机械功率 (W) */
    float    dac_voltage;     /* 20~23: DAC 控制电压 (V) */
    float    elec_voltage;    /* 24~27: 输入电压 (V) */
    float    elec_current;    /* 28~31: 输入电流 (A) */
    float    elec_power;      /* 32~35: 输入有功功率 (W) */
    float    power_factor;    /* 36~39: 功率因数 */
    float    elec_frequency;  /* 40~43: 交流频率 (Hz) */
    float    efficiency;      /* 44~47: 整机效率 (%) */
} dyno_telemetry_snapshot_t;
#pragma pack(pop)

/* 控制上下文结构体 */
typedef struct {
    dyno_mode_t        mode;
    dyno_ctrl_source_t ctrl_source;
    float              target_value;
    uint16_t           ramp_ms;
    float              pout_min_speed_rpm;  /* 恒Pout最低允许转速 (失速保护) */
    float              pin_target_torque;   /* 恒Pin外环输出的扭矩设定值 */
    bool               fault_locked;        /* 故障锁存标志 */
    uint8_t            io_mask;             /* 继电器输出掩码 (Bit0/Bit1) */
    uint32_t           last_eth_hb_ms;      /* 最近一次以太网心跳/指令时间戳 */
    uint32_t           last_rs485_hb_ms;    /* 最近一次 RS-485 合法帧时间戳 */
    uint32_t           mode_change_seq;     /* 模式切换计数 (供控制环检测切模式清积分) */
    dyno_safety_cfg_t  safety;
} dyno_ctrl_ctx_t;

/* 兼容旧版状态结构体 (供 app_protocol_modbus.c 保持编译通过) */
typedef struct {
    dyno_mode_t mode;
    float       target_value;
    float       torque_nm;
    float       speed_rpm;
    float       mech_power_w;
    float       dac_voltage;
    float       dc_voltage;
    float       dc_current;
    float       dc_power;
    float       elec_voltage;
    float       elec_current;
    float       elec_power;
    float       power_factor;
    float       efficiency;
    float       max_dac_limit;
    uint16_t    alarm_flags;
    uint32_t    timestamp_ms;
} dyno_system_status_t;

/* 初始化全局数据池 */
void app_dyno_global_init(void);

/* 临界区零锁快照读写 API */
void app_dyno_get_snapshot(dyno_telemetry_snapshot_t *out_snap);
void app_dyno_get_ctrl_ctx(dyno_ctrl_ctx_t *out_ctx);
bool app_dyno_is_fault_locked(void);
bool app_dyno_is_active_mode(void);
/* [TEMP DEV] 临时开发调试: 强制待机态也以 50Hz 上报 (后续移除) */
void app_dyno_set_dev_force_50hz(bool enable);
bool app_dyno_get_dev_force_50hz(void);

/* 控制指令写入 API (带 fault_locked 与 ControlSource 检查) */
bool app_dyno_set_control(dyno_ctrl_source_t src, dyno_mode_t mode, float target_value, uint16_t ramp_ms, float min_speed_rpm);
bool app_dyno_set_io(dyno_ctrl_source_t src, uint8_t io_mask);
bool app_dyno_set_pid_config(uint8_t loop_type, float kp, float ki, float kd, float out_min, float out_max);
void app_dyno_get_pid_config(uint8_t loop_type, dyno_pid_config_t *out_pid);
bool app_dyno_set_safety(const dyno_safety_cfg_t *cfg);
void app_dyno_get_safety(dyno_safety_cfg_t *out_cfg);

/* 心跳与安全锁存 API */
void app_dyno_refresh_eth_hb(void);
void app_dyno_refresh_rs485_hb(void);
void app_dyno_trigger_fault_latch(uint8_t alarm_bit);
void app_dyno_clear_fault_latch(void);
void app_dyno_emergency_stop(void);
void app_dyno_set_alarm_bit(uint8_t alarm_bit, bool set);

/* 底层传感器/控制环原子更新 API */
void app_dyno_update_mech(float torque_nm, float speed_rpm, float mech_power_w, float dac_voltage);
void app_dyno_update_elec(uint8_t elec_type, float v, float i, float p, float pf, float freq, float eff);
void app_dyno_set_pin_target_torque(float torque_nm);
float app_dyno_get_pin_target_torque(void);

/* 兼容旧版 API (供已有测试/Modbus占位代码编译兼容) */
dyno_mode_t app_dyno_get_mode(void);
void app_dyno_set_mode(dyno_mode_t mode, float target_value);
void app_dyno_get_status(dyno_system_status_t *out_status);
void app_dyno_update_torque(float torque_nm);
void app_dyno_update_speed(float speed_rpm);
void app_dyno_update_dc(float dc_voltage_v, float dc_current_a);
void app_dyno_update_hlw8112(float elec_v, float elec_i, float elec_p, float pf);
void app_dyno_update_telemetry(float torque_nm, float speed_rpm, float elec_v, float elec_i, float elec_p, float pf);
void app_dyno_update_dac_voltage(float dac_v);

#ifdef __cplusplus
}
#endif

#endif /* __APP_DYNO_GLOBAL_H */
