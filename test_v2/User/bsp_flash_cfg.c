/**
  ******************************************************************************
  * @file    bsp_flash_cfg.c
  * @brief   片内 Flash 双备份配置持久化实现 (ARMCC V5 兼容)
  ******************************************************************************
  */

#include "bsp_flash_cfg.h"
#include "tcp_client_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>

static dyno_persist_cfg_t sg_active_cfg;
static uint8_t sg_active_slot = 0U; /* 0: none/A next, 1: A active, 2: B active */

static uint32_t calc_crc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFU;
    uint32_t i;
    uint8_t j;

    for (i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (j = 0; j < 8; j++) {
            if (crc & 1U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

static bool is_slot_valid(uint32_t addr, dyno_persist_cfg_t *out_cfg)
{
    const dyno_persist_cfg_t *p = (const dyno_persist_cfg_t *)addr;
    uint32_t expected_crc;

    if (p->magic != FLASH_CFG_MAGIC || p->version != FLASH_CFG_VERSION) {
        return false;
    }

    expected_crc = calc_crc32((const uint8_t *)p, sizeof(dyno_persist_cfg_t) - sizeof(uint32_t));
    if (expected_crc != p->crc32) {
        return false;
    }

    if (out_cfg != NULL) {
        memcpy(out_cfg, p, sizeof(dyno_persist_cfg_t));
    }
    return true;
}

static void load_default_cfg(dyno_persist_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(dyno_persist_cfg_t));
    cfg->magic          = FLASH_CFG_MAGIC;
    cfg->seq            = 0U;
    cfg->version        = FLASH_CFG_VERSION;
    cfg->station_id     = 1U;
    cfg->rs485_slave_id = 1U;
    cfg->server_ip[0]   = TCP_CLIENT_DEFAULT_SERVER_IP0;
    cfg->server_ip[1]   = TCP_CLIENT_DEFAULT_SERVER_IP1;
    cfg->server_ip[2]   = TCP_CLIENT_DEFAULT_SERVER_IP2;
    cfg->server_ip[3]   = TCP_CLIENT_DEFAULT_SERVER_IP3;
    cfg->server_port    = TCP_CLIENT_DEFAULT_SERVER_PORT;
    cfg->elec_mode      = 1U;   /* 默认交流模式 (ELEC_TYPE_AC) */
    cfg->reserved       = 0U;
    cfg->torque_zero_mv = 0.0f;
    cfg->torque_gain    = 1.0f;
    cfg->dac_gain       = 1.0f;
    cfg->dac_offset     = 0.0f;
    cfg->crc32          = calc_crc32((const uint8_t *)cfg, sizeof(dyno_persist_cfg_t) - sizeof(uint32_t));
}

static bool write_slot(uint32_t addr, uint32_t sector, const dyno_persist_cfg_t *cfg)
{
    fmc_state_enum state;
    uint32_t words;
    uint32_t i;
    const uint32_t *src = (const uint32_t *)cfg;

    words = sizeof(dyno_persist_cfg_t) / 4U;

    fmc_unlock();
    fmc_flag_clear(FMC_FLAG_END | FMC_FLAG_OPERR | FMC_FLAG_WPERR | FMC_FLAG_PGMERR | FMC_FLAG_PGSERR);

    fwdgt_counter_reload();
    state = fmc_sector_erase(sector);
    fwdgt_counter_reload();
    if (state != FMC_READY) {
        fmc_lock();
        return false;
    }

    for (i = 0; i < words; i++) {
        state = fmc_word_program(addr + (i * 4U), src[i]);
        if (state != FMC_READY) {
            fmc_lock();
            return false;
        }
    }

    fmc_lock();
    return is_slot_valid(addr, NULL);
}

void bsp_flash_cfg_init(void)
{
    dyno_persist_cfg_t cfg_a;
    dyno_persist_cfg_t cfg_b;
    bool valid_a;
    bool valid_b;

    valid_a = is_slot_valid(FLASH_CFG_SLOT_A_ADDR, &cfg_a);
    valid_b = is_slot_valid(FLASH_CFG_SLOT_B_ADDR, &cfg_b);

    if (valid_a && valid_b) {
        if (cfg_a.seq >= cfg_b.seq) {
            memcpy(&sg_active_cfg, &cfg_a, sizeof(dyno_persist_cfg_t));
            sg_active_slot = 1U;
        } else {
            memcpy(&sg_active_cfg, &cfg_b, sizeof(dyno_persist_cfg_t));
            sg_active_slot = 2U;
        }
    } else if (valid_a) {
        memcpy(&sg_active_cfg, &cfg_a, sizeof(dyno_persist_cfg_t));
        sg_active_slot = 1U;
    } else if (valid_b) {
        memcpy(&sg_active_cfg, &cfg_b, sizeof(dyno_persist_cfg_t));
        sg_active_slot = 2U;
    } else {
        load_default_cfg(&sg_active_cfg);
        sg_active_slot = 0U;
    }
}

const dyno_persist_cfg_t *bsp_flash_cfg_get(void)
{
    return &sg_active_cfg;
}

bool bsp_flash_cfg_update(const dyno_persist_cfg_t *new_cfg, bool save_to_flash)
{
    if (new_cfg == NULL) {
        return false;
    }

    memcpy(&sg_active_cfg, new_cfg, sizeof(dyno_persist_cfg_t));
    sg_active_cfg.magic   = FLASH_CFG_MAGIC;
    sg_active_cfg.version = FLASH_CFG_VERSION;

    if (save_to_flash) {
        return bsp_flash_cfg_save();
    }
    return true;
}

bool bsp_flash_cfg_save(void)
{
    uint32_t target_addr;
    uint32_t target_sector;
    uint8_t  next_slot;
    bool ok;

    sg_active_cfg.seq++;
    sg_active_cfg.crc32 = calc_crc32((const uint8_t *)&sg_active_cfg,
                                     sizeof(dyno_persist_cfg_t) - sizeof(uint32_t));

    if (sg_active_slot == 1U) {
        target_addr   = FLASH_CFG_SLOT_B_ADDR;
        target_sector = FLASH_CFG_SLOT_B_SECTOR;
        next_slot     = 2U;
    } else {
        target_addr   = FLASH_CFG_SLOT_A_ADDR;
        target_sector = FLASH_CFG_SLOT_A_SECTOR;
        next_slot     = 1U;
    }

    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        vTaskSuspendAll();
        ok = write_slot(target_addr, target_sector, &sg_active_cfg);
        (void)xTaskResumeAll();
    } else {
        ok = write_slot(target_addr, target_sector, &sg_active_cfg);
    }

    if (ok) {
        sg_active_slot = next_slot;
    }
    return ok;
}

void bsp_flash_cfg_reset_defaults(void)
{
    load_default_cfg(&sg_active_cfg);
    (void)bsp_flash_cfg_save();
}
