/**
  ******************************************************************************
  * @file    Bootloader/main.c
  * @brief   GD32F470 以太网 OTA Bootloader (ARMCC V5 兼容)
  *
  * Flash 分区:
  *   0x08000000 ~ 0x08007FFF (32 KB,  Sector 0~1)  : Bootloader (本程序)
  *   0x08008000 ~ 0x0800BFFF (16 KB,  Sector 2)    : OTA 元数据标志区
  *   0x08010000 ~ 0x0807FFFF (448 KB, Sector 4~7)  : Application 主程序
  *   0x08080000 ~ 0x080BFFFF (256 KB, Sector 8~9)  : OTA 固件暂存区
  ******************************************************************************
  */

#include "gd32f4xx.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define OTA_META_ADDR           0x08008000U
#define OTA_META_SECTOR         CTL_SECTOR_NUMBER_2

#define OTA_APP_ADDR            0x08010000U
#define OTA_APP_MAX_SIZE        (448U * 1024U)

#define OTA_STAGING_ADDR        0x08080000U
#define OTA_STAGING_MAX_SIZE    (256U * 1024U)

#define OTA_META_MAGIC          0x4F544131U  /* "OTA1" */
#define OTA_STATE_NONE          0U
#define OTA_STATE_PENDING       1U
#define OTA_STATE_DONE          2U

#pragma pack(push, 4)
typedef struct {
    uint32_t magic;
    uint32_t state;
    uint32_t fw_size;
    uint32_t fw_crc32;
    uint32_t meta_crc32;
} ota_meta_t;
#pragma pack(pop)

typedef void (*pFunction)(void);

static void boot_led_init(void)
{
    rcu_periph_clock_enable(RCU_GPIOD);
    gpio_mode_set(GPIOD, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, GPIO_PIN_7);
    gpio_output_options_set(GPIOD, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, GPIO_PIN_7);
    gpio_bit_set(GPIOD, GPIO_PIN_7);
}

static void boot_delay(volatile uint32_t cnt)
{
    while (cnt--) {
        __NOP();
    }
}

static uint32_t boot_calc_crc32(const uint8_t *data, uint32_t len)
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

static bool boot_read_meta(ota_meta_t *out_meta)
{
    const ota_meta_t *p = (const ota_meta_t *)OTA_META_ADDR;
    uint32_t expected_crc;

    if (p->magic != OTA_META_MAGIC) {
        return false;
    }

    expected_crc = boot_calc_crc32((const uint8_t *)p, sizeof(ota_meta_t) - sizeof(uint32_t));
    if (expected_crc != p->meta_crc32) {
        return false;
    }

    memcpy(out_meta, p, sizeof(ota_meta_t));
    return true;
}

static bool boot_write_meta(uint32_t state, uint32_t fw_size, uint32_t fw_crc32)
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
    meta.meta_crc32 = boot_calc_crc32((const uint8_t *)&meta, sizeof(ota_meta_t) - sizeof(uint32_t));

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

static bool boot_erase_app_sectors(uint32_t fw_size)
{
    static const uint32_t app_sectors[4] = {
        CTL_SECTOR_NUMBER_4, /* 0x08010000 ~ 0x0801FFFF: 64 KB */
        CTL_SECTOR_NUMBER_5, /* 0x08020000 ~ 0x0803FFFF: 128 KB */
        CTL_SECTOR_NUMBER_6, /* 0x08040000 ~ 0x0805FFFF: 128 KB */
        CTL_SECTOR_NUMBER_7  /* 0x08060000 ~ 0x0807FFFF: 128 KB */
    };
    static const uint32_t sector_end_offsets[4] = {
        64U * 1024U,
        192U * 1024U,
        320U * 1024U,
        448U * 1024U
    };
    fmc_state_enum fmc_state;
    uint32_t i;

    fmc_unlock();
    fmc_flag_clear(FMC_FLAG_END | FMC_FLAG_OPERR | FMC_FLAG_WPERR | FMC_FLAG_PGMERR | FMC_FLAG_PGSERR);

    for (i = 0U; i < 4U; i++) {
        gpio_bit_toggle(GPIOD, GPIO_PIN_7);
        fmc_state = fmc_sector_erase(app_sectors[i]);
        if (fmc_state != FMC_READY) {
            fmc_lock();
            return false;
        }
        if (fw_size <= sector_end_offsets[i]) {
            break;
        }
    }

    fmc_lock();
    return true;
}

static bool boot_copy_staging_to_app(uint32_t fw_size)
{
    uint32_t offset = 0U;
    uint32_t word_val;
    uint32_t remain;
    const uint8_t *src = (const uint8_t *)OTA_STAGING_ADDR;
    fmc_state_enum fmc_state;

    if (!boot_erase_app_sectors(fw_size)) {
        return false;
    }

    fmc_unlock();
    fmc_flag_clear(FMC_FLAG_END | FMC_FLAG_OPERR | FMC_FLAG_WPERR | FMC_FLAG_PGMERR | FMC_FLAG_PGSERR);

    while (offset < fw_size) {
        remain = fw_size - offset;
        word_val = 0xFFFFFFFFU;
        if (remain >= 4U) {
            memcpy(&word_val, &src[offset], 4U);
        } else {
            memcpy(&word_val, &src[offset], remain);
        }

        fmc_state = fmc_word_program(OTA_APP_ADDR + offset, word_val);
        if (fmc_state != FMC_READY) {
            fmc_lock();
            return false;
        }
        offset += 4U;
        if ((offset & 0x3FFFU) == 0U) {
            gpio_bit_toggle(GPIOD, GPIO_PIN_7);
        }
    }

    fmc_lock();
    return true;
}

static void boot_jump_to_app(void)
{
    uint32_t app_sp;
    uint32_t app_reset_addr;
    pFunction jump_to_app;
    uint32_t i;

    app_sp = *(volatile uint32_t *)OTA_APP_ADDR;
    if (app_sp < 0x20000000U || app_sp > 0x20070000U) {
        return;
    }

    app_reset_addr = *(volatile uint32_t *)(OTA_APP_ADDR + 4U);
    jump_to_app = (pFunction)app_reset_addr;

    __disable_irq();
    SysTick->CTRL = 0U;
    SysTick->LOAD = 0U;
    SysTick->VAL  = 0U;

    for (i = 0U; i < 8U; i++) {
        NVIC->ICER[i] = 0xFFFFFFFFU;
        NVIC->ICPR[i] = 0xFFFFFFFFU;
    }

    SCB->VTOR = OTA_APP_ADDR;
    __set_MSP(app_sp);
    __enable_irq();

    jump_to_app();
}

int main(void)
{
    ota_meta_t meta;
    uint32_t crc;

    boot_led_init();

    if (boot_read_meta(&meta) && meta.state == OTA_STATE_PENDING) {
        if (meta.fw_size > 0U && meta.fw_size <= OTA_STAGING_MAX_SIZE) {
            crc = boot_calc_crc32((const uint8_t *)OTA_STAGING_ADDR, meta.fw_size);
            if (crc == meta.fw_crc32) {
                if (boot_copy_staging_to_app(meta.fw_size)) {
                    crc = boot_calc_crc32((const uint8_t *)OTA_APP_ADDR, meta.fw_size);
                    if (crc == meta.fw_crc32) {
                        (void)boot_write_meta(OTA_STATE_DONE, meta.fw_size, meta.fw_crc32);
                    }
                }
            }
        }
    }

    boot_jump_to_app();

    /* 若 App 无效，快闪 LED 告警 */
    for (;;) {
        gpio_bit_toggle(GPIOD, GPIO_PIN_7);
        boot_delay(1500000U);
    }
}
