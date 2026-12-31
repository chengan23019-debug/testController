/**
  ******************************************************************************
  * @file    app_protocol_binary.h
  * @brief   测功机以太网高频二进制协议头文件 (对齐 code_artifact.md 第5章, ARMCC V5 兼容)
  ******************************************************************************
  */

#ifndef __APP_PROTOCOL_BINARY_H
#define __APP_PROTOCOL_BINARY_H

#include "gd32f4xx.h"
#include "app_dyno_global.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 帧头 0x55AA (小端序字节流: 0xAA, 0x55) */
#define PROTO_BIN_HEADER_BYTE0    0xAAU
#define PROTO_BIN_HEADER_BYTE1    0x55U
#define PROTO_BIN_FRAME_OVERHEAD  8U
#define PROTO_BIN_FW_VERSION      0x0200U  /* V2.0 */

/* 原子指令集 Command IDs (对齐 code_artifact.md 第5.2节) */
#define CMD_HEARTBEAT             0x01U  /* PC -> MCU: 下行心跳 (0B, 不回ACK) */
#define CMD_DATA_REPORT           0x02U  /* MCU -> PC: 实时遥测推流 (48B, 50Hz/2Hz) */
#define CMD_REGISTER              0x03U  /* MCU -> PC: TCP 建连首帧注册 */
#define CMD_SET_CONTROL           0x10U  /* PC -> MCU: 设置控制模式/目标/斜坡/失速下限 */
#define CMD_SET_IO                0x11U  /* PC -> MCU: 按掩码控制继电器 I/O */
#define CMD_SET_PID               0x12U  /* PC -> MCU: 动态下发指定环路 PID 参数 */
#define CMD_SET_SAFETY            0x13U  /* PC -> MCU: 下发安全红线与心跳超时 */
#define CMD_SYS_CTRL              0x14U  /* PC -> MCU: 1=软件急停, 2=清故障锁, 3=扭矩去皮 */
#define CMD_CAL_TORQUE            0x15U  /* PC -> MCU: 扭矩标定 (0=按标准扭矩两点标定, 1=直接设置gain) */
#define CMD_SET_DAC               0x16U  /* PC -> MCU: 设置指定 DAC 通道12位原始码值 (默认 PA4/DAC0_OUT0) */
#define CMD_OTA_BEGIN             0x20U  /* PC -> MCU: 开始以太网 OTA (total_size, crc32) */
#define CMD_OTA_DATA              0x21U  /* PC -> MCU: 固件分片数据 (offset, data[N]) */
#define CMD_OTA_END               0x22U  /* PC -> MCU: 结束 OTA 并校验重启 */
#define CMD_ACK                   0x80U  /* MCU -> PC: 通用指令应答 */

/* CMD_SYS_CTRL 动作枚举 */
#define SYS_CTRL_ESTOP            1U
#define SYS_CTRL_CLEAR_FAULT      2U
#define SYS_CTRL_TARE_TORQUE      3U
#define SYS_CTRL_SET_ELEC_AC      4U
#define SYS_CTRL_SET_ELEC_DC      5U
/* [TEMP DEV] 临时开发调试动作: 强制 50Hz 上报开关 (后续移除) */
#define SYS_CTRL_DEV_FORCE_50HZ_ON   10U
#define SYS_CTRL_DEV_FORCE_50HZ_OFF  11U

/* CMD_ACK 状态码 */
#define PROTO_ACK_OK              0U
#define PROTO_ACK_ERR_PARAM       1U
#define PROTO_ACK_ERR_FAULT_LOCK  2U
#define PROTO_ACK_ERR_CTRL_485    3U
#define PROTO_ACK_ERR_UNKNOWN_CMD 4U

#pragma pack(push, 1)

/* 建连首帧注册载荷 (Cmd 0x03, 15 Bytes) */
typedef struct {
    uint8_t  station_id;
    uint32_t mcu_uid[3];
    uint16_t fw_version;
} proto_register_payload_t;

/* 控制指令载荷 (Cmd 0x10, 11 Bytes) */
typedef struct {
    uint8_t  work_mode;
    float    target_value;
    uint16_t ramp_ms;
    float    min_speed_rpm;
} proto_set_control_payload_t;

/* I/O 控制载荷 (Cmd 0x11, 1 Byte) */
typedef struct {
    uint8_t  io_mask;
} proto_set_io_payload_t;

/* PID 参数下发载荷 (Cmd 0x12, 21 Bytes) */
typedef struct {
    uint8_t  loop_type;
    float    kp;
    float    ki;
    float    kd;
    float    out_min;
    float    out_max;
} proto_set_pid_payload_t;

/* 安全红线配置载荷 (Cmd 0x13, 22 Bytes) */
typedef struct {
    float    max_torque_nm;
    float    max_speed_rpm;
    float    max_current_a;
    float    max_temp_c;
    float    max_dac_limit;
    uint16_t hb_timeout_ms;
} proto_set_safety_payload_t;

/* 系统动作载荷 (Cmd 0x14, 1 Byte) */
typedef struct {
    uint8_t  action;
} proto_sys_ctrl_payload_t;

/* 扭矩标定载荷 (Cmd 0x15, 5 Bytes) */
typedef struct {
    uint8_t  cal_mode;  /* 0: value为标准扭矩(N.m), 下位机按当前mV与零点自动算gain; 1: value直接为torque_gain(N.m/mV) */
    float    value;
} proto_cal_torque_payload_t;

/* DAC 12位原始码值设置载荷 (Cmd 0x16, 3 Bytes) */
typedef struct {
    uint8_t  channel;    /* 0: DAC0_OUT0 (PA4), 1: DAC0_OUT1 (PA5) */
    uint16_t raw_value;  /* 12 位原始寄存器值 (0 ~ 4095) */
} proto_set_dac_payload_t;

/* OTA 开始载荷 (Cmd 0x20, 8 Bytes) */
typedef struct {
    uint32_t total_size;
    uint32_t crc32;
} proto_ota_begin_payload_t;

/* 通用应答载荷 (Cmd 0x80, 3 Bytes) */
typedef struct {
    uint8_t  reply_cmd_id;
    uint8_t  reply_seq;
    uint8_t  status_code;
} proto_ack_payload_t;

#pragma pack(pop)

/* CRC-16/Modbus 计算 */
uint16_t proto_bin_calc_crc16(const uint8_t *buffer, uint32_t length);

/* 组包接口 */
uint32_t proto_bin_pack_frame(uint8_t cmd_id, uint8_t seq, const void *payload, uint16_t payload_len, uint8_t *tx_buf, uint32_t max_len);
uint32_t proto_bin_pack_telemetry(uint8_t seq, const dyno_telemetry_snapshot_t *snap, uint8_t *tx_buf, uint32_t max_len);
uint32_t proto_bin_pack_register(uint8_t seq, uint8_t *tx_buf, uint32_t max_len);
uint32_t proto_bin_pack_ack(uint8_t seq, uint8_t reply_cmd, uint8_t reply_seq, uint8_t status_code, uint8_t *tx_buf, uint32_t max_len);

/* 接收流解析状态机 (小端序: 0xAA 0x55 LenL LenH Cmd Seq Payload CRC_L CRC_H) */
typedef struct {
    uint8_t  state;
    uint8_t  cmd_id;
    uint8_t  seq;
    uint16_t rx_len;
    uint16_t rx_cnt;
    uint16_t rx_crc;
    uint8_t  payload_buf[544];
} proto_bin_parser_t;

void proto_bin_parser_init(proto_bin_parser_t *parser);
bool proto_bin_parse_byte(proto_bin_parser_t *parser, uint8_t byte);
void proto_bin_process_frame(uint8_t cmd_id, uint8_t seq, const uint8_t *payload, uint16_t len, uint8_t *ack_buf, uint32_t *ack_len);

#ifdef __cplusplus
}
#endif

#endif /* __APP_PROTOCOL_BINARY_H */
