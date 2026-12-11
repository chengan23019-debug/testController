/**
  ******************************************************************************
  * @file    bsp_io.c
  * @brief   测功机数字量 I/O 驱动实现 (ARMCC V5 兼容)
  ******************************************************************************
  */

#include "bsp_io.h"
#include "bsp_flash_cfg.h"

static uint8_t sg_relay_state = 0U;

void bsp_io_init(void)
{
#ifdef DYNO_IO_ENABLE_HW_PINS
    rcu_periph_clock_enable(BSP_RELAY_PWR_RCU);
    gpio_mode_set(BSP_RELAY_PWR_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, BSP_RELAY_PWR_PIN);
    gpio_output_options_set(BSP_RELAY_PWR_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, BSP_RELAY_PWR_PIN);

#ifdef BSP_RELAY_FAN_PORT
    rcu_periph_clock_enable(BSP_RELAY_FAN_RCU);
    gpio_mode_set(BSP_RELAY_FAN_PORT, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, BSP_RELAY_FAN_PIN);
    gpio_output_options_set(BSP_RELAY_FAN_PORT, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, BSP_RELAY_FAN_PIN);
#endif

#ifdef BSP_ESTOP_IN_PORT
    rcu_periph_clock_enable(BSP_ESTOP_IN_RCU);
    gpio_mode_set(BSP_ESTOP_IN_PORT, GPIO_MODE_INPUT, GPIO_PUPD_PULLUP, BSP_ESTOP_IN_PIN);
#endif
#endif
    bsp_io_set_relays(0U);
}

void bsp_io_set_relays(uint8_t io_mask)
{
    sg_relay_state = (uint8_t)(io_mask & (BSP_IO_RELAY_MAIN_POWER | BSP_IO_RELAY_FAN));

#ifdef DYNO_IO_ENABLE_HW_PINS
    if (sg_relay_state & BSP_IO_RELAY_MAIN_POWER) {
        gpio_bit_set(BSP_RELAY_PWR_PORT, BSP_RELAY_PWR_PIN);
    } else {
        gpio_bit_reset(BSP_RELAY_PWR_PORT, BSP_RELAY_PWR_PIN);
    }

#ifdef BSP_RELAY_FAN_PORT
    if (sg_relay_state & BSP_IO_RELAY_FAN) {
        gpio_bit_set(BSP_RELAY_FAN_PORT, BSP_RELAY_FAN_PIN);
    } else {
        gpio_bit_reset(BSP_RELAY_FAN_PORT, BSP_RELAY_FAN_PIN);
    }
#endif
#endif
}

uint8_t bsp_io_get_relays(void)
{
    return sg_relay_state;
}

bool bsp_io_is_estop_active(void)
{
#if defined(DYNO_IO_ENABLE_HW_PINS) && defined(BSP_ESTOP_IN_PORT)
    return (gpio_input_bit_get(BSP_ESTOP_IN_PORT, BSP_ESTOP_IN_PIN) == BSP_ESTOP_ACTIVE_LEVEL);
#else
    return false;
#endif
}

uint8_t bsp_io_get_station_id(void)
{
    const dyno_persist_cfg_t *cfg = bsp_flash_cfg_get();
    return cfg->station_id;
}

void bsp_io_get_mcu_uid(uint32_t uid[3])
{
    if (uid == NULL) {
        return;
    }
    uid[0] = *(const volatile uint32_t *)(GD32_MCU_UID_BASE_ADDR + 0x00U);
    uid[1] = *(const volatile uint32_t *)(GD32_MCU_UID_BASE_ADDR + 0x04U);
    uid[2] = *(const volatile uint32_t *)(GD32_MCU_UID_BASE_ADDR + 0x08U);
}
