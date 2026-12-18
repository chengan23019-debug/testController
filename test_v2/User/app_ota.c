/**
  ******************************************************************************
  * @file    app_ota.c
  * @brief   以太网 OTA 固件升级模块实现 (ARMCC V5 兼容)
  ******************************************************************************
  */

#include "app_ota.h"
#include "app_dyno_global.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

typedef struct {
    bool     active;
    uint32_t total_size;
    uint32_t expected_crc32;
    uint32_t received;
    bool     reboot_pending;
    uint32_t reboot_tick;
} ota_ctx_t;

static ota_ctx_t sg_ota;

static uint32_t ota_calc_crc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    uint32_t i;
    uint8_t j;

    for (i = 0U; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (j = 0U; j < 8U; j++) {
            if (crc & 1U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

static bool ota_write_meta(uint32_t state, uint32_t fw_size, uint32_t fw_crc32)
{
    ota_meta_t meta;
    fmc_state_enum fmc_state;
    const uint32_t *src = (const uint32_t *)&meta;
    uint32_t words = sizeof(ota_meta_t) / 4U;
    uint32_t i;

    memset(&meta, 0, sizeof(meta));
    meta.magic      = OTA_META_MAGIC;
    meta.state      = state;
    meta.fw_size    = fw_size;
    meta.fw_crc32   = fw_crc32;
    meta.meta_crc32 = ota_calc_crc32((const uint8_t *)&meta, sizeof(ota_meta_t) - sizeof(uint32_t));

    fmc_unlock();
    fmc_flag_clear(FMC_FLAG_END | FMC_FLAG_OPERR | FMC_FLAG_WPERR | FMC_FLAG_PGMERR | FMC_FLAG_PGSERR);

    fmc_state = fmc_sector_erase(OTA_META_SECTOR);
    if (fmc_state != FMC_READY) {
        fmc_lock();
        return false;
    }

    for (i = 0U; i < words; i++) {
        fmc_state = fmc_word_program(OTA_META_ADDR + (i * 4U), src[i]);
        if (fmc_state != FMC_READY) {
            fmc_lock();
            return false;
        }
    }

    fmc_lock();
    return true;
}

void app_ota_init(void)
{
    memset(&sg_ota, 0, sizeof(sg_ota));
}

bool app_ota_begin(uint32_t total_size, uint32_t crc32)
{
    fmc_state_enum fmc_state;

    /* 仅允许在待机卸荷模式下升级，防止运行中擦写 Flash 引发安全风险 */
    if (app_dyno_is_active_mode()) {
        return false;
    }

    if (total_size == 0U || total_size > OTA_STAGING_MAX_SIZE) {
        return false;
    }

    sg_ota.active         = false;
    sg_ota.total_size     = 0U;
    sg_ota.expected_crc32 = 0U;
    sg_ota.received       = 0U;
    sg_ota.reboot_pending = false;

    fmc_unlock();
    fmc_flag_clear(FMC_FLAG_END | FMC_FLAG_OPERR | FMC_FLAG_WPERR | FMC_FLAG_PGMERR | FMC_FLAG_PGSERR);

    fwdgt_counter_reload();
    fmc_state = fmc_sector_erase(OTA_STAGING_SECTOR_0);
    fwdgt_counter_reload();
    if (fmc_state != FMC_READY) {
        fmc_lock();
        return false;
    }

    if (total_size > (128U * 1024U)) {
        fmc_state = fmc_sector_erase(OTA_STAGING_SECTOR_1);
        fwdgt_counter_reload();
        if (fmc_state != FMC_READY) {
            fmc_lock();
            return false;
        }
    }

    fmc_lock();

    sg_ota.active         = true;
    sg_ota.total_size     = total_size;
    sg_ota.expected_crc32 = crc32;
    sg_ota.received       = 0U;

    return true;
}

bool app_ota_write_chunk(uint32_t offset, const uint8_t *data, uint16_t len)
{
    uint32_t i;
    uint32_t word_val;
    uint32_t remain;
    fmc_state_enum fmc_state;

    if (!sg_ota.active || data == NULL || len == 0U) {
        return false;
    }
    if (app_dyno_is_active_mode()) {
        sg_ota.active = false;
        return false;
    }
    if (offset != sg_ota.received || (offset + (uint32_t)len) > sg_ota.total_size) {
        return false;
    }
    if ((offset & 0x03U) != 0U) {
        return false;
    }

    fmc_unlock();
    fmc_flag_clear(FMC_FLAG_END | FMC_FLAG_OPERR | FMC_FLAG_WPERR | FMC_FLAG_PGMERR | FMC_FLAG_PGSERR);

    i = 0U;
    while (i < (uint32_t)len) {
        remain = (uint32_t)len - i;
        word_val = 0xFFFFFFFFU;
        if (remain >= 4U) {
            memcpy(&word_val, &data[i], 4U);
        } else {
            memcpy(&word_val, &data[i], remain);
        }

        fmc_state = fmc_word_program(OTA_STAGING_ADDR + offset + i, word_val);
        if (fmc_state != FMC_READY) {
            fmc_lock();
            return false;
        }
        i += 4U;
    }

    fmc_lock();
    sg_ota.received += (uint32_t)len;
    return true;
}

bool app_ota_end(void)
{
    uint32_t actual_crc;

    if (!sg_ota.active || sg_ota.received != sg_ota.total_size) {
        return false;
    }

    actual_crc = ota_calc_crc32((const uint8_t *)OTA_STAGING_ADDR, sg_ota.total_size);
    if (actual_crc != sg_ota.expected_crc32) {
        sg_ota.active = false;
        return false;
    }

    if (!ota_write_meta(OTA_STATE_PENDING, sg_ota.total_size, sg_ota.expected_crc32)) {
        sg_ota.active = false;
        return false;
    }

    sg_ota.active         = false;
    sg_ota.reboot_pending = true;
    sg_ota.reboot_tick    = xTaskGetTickCount();
    return true;
}

void app_ota_poll_reboot(void)
{
    if (sg_ota.reboot_pending) {
        if ((xTaskGetTickCount() - sg_ota.reboot_tick) >= pdMS_TO_TICKS(150)) {
            NVIC_SystemReset();
        }
    }
}
