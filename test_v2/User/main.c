/*!
    \file    main.c
    \brief   Dyno Control System Main Entry with 50Hz Synchronous Sampling & Telemetry
    \version 2026-02-05, V3.3.3, firmware for GD32F4xx
*/

/*
    Copyright (c) 2026, GigaDevice Semiconductor Inc.

    Redistribution and use in source and binary forms, with or without modification,
    are permitted provided that the following conditions are met:

    1. Redistributions of source code must retain the above copyright notice, this
       list of conditions and the following disclaimer.
    2. Redistributions in binary form must reproduce the above copyright notice,
       this list of conditions and the following disclaimer in the documentation
       and/or other materials provided with the distribution.
    3. Neither the name of the copyright holder nor the names of its contributors
       may be used to endorse or promote products derived from this software without
       specific prior written permission.

    THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
    AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
    WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
    IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
    INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
    NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
    PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
    WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
    ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
    OF SUCH DAMAGE.
*/

#include "gd32f4xx.h"
#include "systick.h"
#include <stdio.h>
#include "main.h"
#include "gd32f4xx_rcu.h"
#include "usart.h"
#include "bsp_dac.h"
#include "bsp_lan8702.h"
#include "bsp_cs1237.h"
#include "bsp_cs1238.h"
#include "bsp_hlw8112.h"
#include "bsp_jsy_mk1031.h"
#include "bsp_rs485_tc.h"
#include "bsp_timer.h"
#include "bsp_sdram.h"
#include "bsp_io.h"
#include "bsp_flash_cfg.h"
#include "lwip_demo.h"
#include "app_dyno_global.h"
#include "app_dyno_control.h"
#include "app_safety_monitor.h"
#include "app_protocol_binary.h"
#include "app_protocol_modbus.h"
#include "app_ota.h"

#include "FreeRTOS.h"
#include "task.h"

/**
 * @brief  Task_Net: 以太网协议栈维护、接收解析与动态调频推流 (LwIP NO_SYS=1 方案 B)
 */
static void app_task_network(void *pvParameters)
{
    extern struct netif g_netif;
    uint32_t last_link_ticks = 0;
    uint32_t last_telemetry_ticks = 0;
    uint32_t report_interval_ms;
    uint8_t link_status = 0;

    (void)pvParameters;

    for (;;) {
        /* 1. 非阻塞 LwIP 网络报文收发、内部定时器与客户端指数退避自动重连 */
        lwip_demo_poll();

        /* 2. 动态调频遥测推流: 运行态(或[TEMP DEV]强制50Hz) 50Hz (20ms) / 待机态 2Hz (500ms) */
        report_interval_ms = (app_dyno_is_active_mode() || app_dyno_get_dev_force_50hz()) ? 20U : 500U;
        if ((sys_now() - last_telemetry_ticks) >= report_interval_ms) {
            last_telemetry_ticks = sys_now();
            if (tcp_client_is_connected()) {
                tcp_client_send_telemetry();
            }
        }

        /* 3. 非阻塞网络链路状态与 TCP Client 诊断日志 (每 3000ms) */
        if ((sys_now() - last_link_ticks) >= 3000U) {
            lan8720_diag_t eth_diag;
            last_link_ticks = sys_now();
            link_status = netif_is_link_up(&g_netif) ? 1U : 0U;
            bsp_lan8702_get_diag(&eth_diag);
            printf("[NetTask] Link:%s | TCP:%s | IP:%d.%d.%d.%d | Sent:%u | sndbuf:%u txDrop:%u rxAge:%ums disc:%u | dma:0x%08lX rxDrop:%u rbuRec:%u txErr:%u smiErr:%u\r\n",
                   link_status ? "UP" : "DOWN",
                   tcp_client_get_state_str(),
                   (uint8_t)(g_netif.ip_addr.addr),
                   (uint8_t)(g_netif.ip_addr.addr >> 8),
                   (uint8_t)(g_netif.ip_addr.addr >> 16),
                   (uint8_t)(g_netif.ip_addr.addr >> 24),
                   (unsigned int)tcp_client_get_sent_count(),
                   (unsigned int)tcp_client_get_sndbuf(),
                   (unsigned int)tcp_client_get_tx_drop_count(),
                   (unsigned int)tcp_client_get_last_rx_age_ms(),
                   (unsigned int)tcp_client_get_disconnect_count(),
                   (unsigned long)ENET_DMA_STAT,
                   (unsigned int)eth_diag.rx_drop_cnt,
                   (unsigned int)eth_diag.rx_rbu_recover_cnt,
                   (unsigned int)eth_diag.tx_err_cnt,
                   (unsigned int)eth_diag.smi_err_cnt);
        }

        /* 4. 自适应 FreeRTOS 任务调度 */
        app_ota_poll_reboot();
        if (tcp_client_is_burst_mode()) {
            vTaskDelay(pdMS_TO_TICKS(1));
        } else {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
}

/**
 * @brief  系统运行心跳指示任务
 */
static void app_task_led(void *pvParameters)
{
    (void)pvParameters;

    rcu_periph_clock_enable(RCU_GPIOD);
    gpio_mode_set(GPIOD, GPIO_MODE_OUTPUT, GPIO_PUPD_NONE, GPIO_PIN_7); // PD7-LED2
    gpio_output_options_set(GPIOD, GPIO_OTYPE_PP, GPIO_OSPEED_50MHZ, GPIO_PIN_7);

    for (;;) {
        gpio_bit_toggle(GPIOD, GPIO_PIN_7);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/*!
    \brief    main function
    \param[in]  none
    \param[out] none
    \retval     none
*/
int main(void)
{
    nvic_vector_table_set(NVIC_VECTTAB_FLASH, OTA_APP_ADDR - 0x08000000U);
    nvic_priority_group_set(NVIC_PRIGROUP_PRE4_SUB0);
    systick_config();
    usart_debug_init(115200);

    printf("\r\n=== GD32F470 Dynamometer Control System Initializing ===\r\n");

    /* 0. Load Flash Persistent Configuration & Initialize Safety I/O */
    app_ota_init();
    bsp_flash_cfg_init();
    bsp_io_init();

    /* 1. Initialize On-Board W9825G6KH-6I SDRAM (32MB) via EXMC */
    bsp_sdram_init();
    bsp_sdram_test();

    /* 2. Initialize CS1237 24-bit ADC (Torque, 640Hz + EXTI5 -> 160Hz Control) */
    cs1237_init();

    /* 3. Initialize CS1238 Dual-Channel 24-bit ADC (保留驱动代码，当前分支暂不启用) */
    // cs1238_init();
    // printf("CS1238 DC ADC Initialized (CLK: PF8, DOUT: PF9, SPEED: 640Hz, Isolated Clock)\r\n");

    /* 4. Initialize HLW8112 AC Metering Peripheral (保留驱动代码，当前分支暂不启用) */
    // hlw8112_init();
    // printf("HLW8112 AC Metering Initialized (CS: PB5, SCLK: PB6, SDI: PB7, SDO: PB8, EN: PB9)\r\n");

    /* 4.1 Initialize JSY-MK-1031 AC/DC Metering Module (USART1: PD5-TX, PD6-RX, 19200 8-N-1) */
    bsp_jsy_mk1031_init(JSY_MK1031_DEFAULT_BAUD);

    /* 4.2 Initialize Shanhexing Thermocouple RS485 Module (保留驱动代码，当前 PCB TX/RX 反接暂不启用) */
    // bsp_rs485_tc_init(RS485_TC_DEFAULT_BAUD);

    /* 5. Initialize Speed Measurement Hardware Timer (TIMER1: PA15-IN1/CH0, PA3-IN2/CH3) */
    bsp_timer_init();
    printf("Speed Timer Input Capture Initialized (IN1: PA15/CH0, IN2: PA3/CH3, HW Digital Filter Enabled)\r\n");

    /* 6. Initialize LAN8702/LAN8720 Ethernet Driver */
    if (LAN8702_OK == bsp_lan8702_init()) {
        printf("LAN8702 Ethernet Module Driver Ready!\r\n");
    } else {
        printf("LAN8702 Ethernet Module Driver Initialization Failed!\r\n");
    }

    /* 7. Initialize Dynamometer Global Data Center & LwIP TCP Stack */
    app_dyno_global_init();
    lwip_demo_init();
    printf("Dynamometer Global Data Center & LwIP Initialized (Station ID: %u)\r\n",
           (unsigned int)bsp_io_get_station_id());

    /* 8. Enable Independent Watchdog (FWDGT ~2.0s) before starting tasks */
    app_safety_fwdgt_init();

    printf("Creating FreeRTOS Application Tasks...\r\n");

    /* Task_SafetyMonitor (Highest App Priority 6, 50Hz) */
    xTaskCreate(app_task_safety_monitor, "SafetyTask", 512, NULL, 6, NULL);

    /* Task_Control (Priority 5, 160Hz CS1237 DRDY Event-Driven) */
    xTaskCreate(app_task_dyno_control, "ControlTask", 1024, NULL, 5, NULL);

    /* Task_Net (Priority 4, LwIP NO_SYS=1 Raw API: RX + 50Hz/2Hz TX) */
    xTaskCreate(app_task_network, "NetworkTask", 1024, NULL, 4, NULL);

    /* Task_ElecSensor (Priority 3, 10Hz JSY-MK-1031 @ 19200bps + Pin Outer Loop) */
    jsy_mk1031_create_task(3);

    /* Shanhexing Thermocouple RS485 Polling Task (保留任务代码，当前 PCB TX/RX 反接暂不启用) */
    // rs485_tc_create_test_task(3);

    /* LED Heartbeat Task (Priority 2, Stack 256) */
    xTaskCreate(app_task_led, "LEDTask", 256, NULL, 2, NULL);

    printf("Starting FreeRTOS Scheduler...\r\n");

    /* Start Scheduler */
    vTaskStartScheduler();

    /* Infinite loop fallback if scheduler fails */
    while(1) {
    }
}
