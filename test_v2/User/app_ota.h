/**
  ******************************************************************************
  * @file    app_ota.h
  * @brief   以太网 OTA 固件升级模块头文件 (GD32F470ZGT6, 1MB Flash)
  *
  * Flash 分区规划:
  *   0x08000000 ~ 0x08007FFF (32 KB,  Sector 0~1)  : Bootloader
  *   0x08008000 ~ 0x0800BFFF (16 KB,  Sector 2)    : OTA 元数据标志区
  *   0x0800C000 ~ 0x0800FFFF (16 KB,  Sector 3)    : 保留
  *   0x08010000 ~ 0x0807FFFF (448 KB, Sector 4~7)  : Application 主程序
  *   0x08080000 ~ 0x080BFFFF (256 KB, Sector 8~9)  : OTA 固件暂存区
  *   0x080C0000 ~ 0x080FFFFF (256 KB, Sector 10~11): 配置 A/B 双备份区
  ******************************************************************************
  */

#ifndef __APP_OTA_H
#define __APP_OTA_H

#include "gd32f4xx.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_BOOT_ADDR              0x08000000U
#define OTA_META_ADDR              0x08008000U
#define OTA_META_SECTOR            CTL_SECTOR_NUMBER_2

#define OTA_APP_ADDR               0x08010000U
#define OTA_APP_MAX_SIZE           (448U * 1024U)

#define OTA_STAGING_ADDR           0x08080000U
#define OTA_STAGING_SECTOR_0       CTL_SECTOR_NUMBER_8
#define OTA_STAGING_SECTOR_1       CTL_SECTOR_NUMBER_9
#define OTA_STAGING_MAX_SIZE       (256U * 1024U)

#define OTA_META_MAGIC             0x4F544131U  /* "OTA1" */
#define OTA_STATE_NONE             0U
#define OTA_STATE_PENDING          1U
#define OTA_STATE_DONE             2U

#pragma pack(push, 4)
typedef struct {
    uint32_t magic;
    uint32_t state;
    uint32_t fw_size;
    uint32_t fw_crc32;
    uint32_t meta_crc32;
} ota_meta_t;
#pragma pack(pop)

void app_ota_init(void);
bool app_ota_begin(uint32_t total_size, uint32_t crc32);
bool app_ota_write_chunk(uint32_t offset, const uint8_t *data, uint16_t len);
bool app_ota_end(void);
void app_ota_poll_reboot(void);

#ifdef __cplusplus
}
#endif

#endif /* __APP_OTA_H */
