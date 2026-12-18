/**
  ******************************************************************************
  * @file    bsp_flash_cfg.h
  * @brief   片内 Flash 双备份配置持久化驱动头文件
  ******************************************************************************
  */

#ifndef __BSP_FLASH_CFG_H
#define __BSP_FLASH_CFG_H

#include "gd32f4xx.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* GD32F470ZGT6 (1MB Flash) 末尾双扇区作为 A/B 备份区 */
#define FLASH_CFG_SLOT_A_ADDR      0x080C0000U
#define FLASH_CFG_SLOT_A_SECTOR    CTL_SECTOR_NUMBER_10

#define FLASH_CFG_SLOT_B_ADDR      0x080E0000U
#define FLASH_CFG_SLOT_B_SECTOR    CTL_SECTOR_NUMBER_11

#define FLASH_CFG_MAGIC            0x44594E4FU  /* "DYNO" */
#define FLASH_CFG_VERSION          0x0100U

#pragma pack(push, 4)
typedef struct {
    uint32_t magic;
    uint32_t seq;               /* 递增序号，用于区分 A/B 新旧 */
    uint16_t version;
    uint8_t  station_id;        /* 硬件台位号 (1~50) */
    uint8_t  rs485_slave_id;    /* Modbus RTU 站号 (1~247) */
    uint8_t  server_ip[4];      /* 上位机中心服务器 IP */
    uint16_t server_port;       /* 上位机中心服务器端口 */
    uint8_t  elec_mode;         /* JSY-MK-1031 交直流模式 (1=AC, 2=DC, 0=默认AC) */
    uint8_t  reserved;
    float    torque_zero_mv;    /* 扭矩传感器零点去皮 (mV) */
    float    torque_gain;       /* 扭矩标定斜率 (N.m / mV) */
    float    dac_gain;          /* DAC 校准增益 */
    float    dac_offset;        /* DAC 校准偏置 (V) */
    uint32_t crc32;             /* IEEE 802.3 CRC32 (不含本字段) */
} dyno_persist_cfg_t;
#pragma pack(pop)

void bsp_flash_cfg_init(void);
const dyno_persist_cfg_t *bsp_flash_cfg_get(void);
bool bsp_flash_cfg_update(const dyno_persist_cfg_t *new_cfg, bool save_to_flash);
bool bsp_flash_cfg_save(void);
void bsp_flash_cfg_reset_defaults(void);

#ifdef __cplusplus
}
#endif

#endif /* __BSP_FLASH_CFG_H */
