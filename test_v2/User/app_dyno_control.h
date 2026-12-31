/**
  ******************************************************************************
  * @file    app_dyno_control.h
  * @brief   测功机 160Hz 数据驱动闭环与状态机控制头文件
  ******************************************************************************
  */

#ifndef __APP_DYNO_CONTROL_H
#define __APP_DYNO_CONTROL_H

#include "gd32f4xx.h"
#include "app_dyno_global.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DYNO_CTRL_FREQ_HZ     160.0f
#define DYNO_CTRL_DT_SEC      (1.0f / DYNO_CTRL_FREQ_HZ)

/* 通用抗积分饱和 PID 运行态结构体 */
typedef struct {
    float integral;
    float prev_error;
    bool  first_run;
} dyno_pid_state_t;

void  dyno_pid_reset(dyno_pid_state_t *state);
float dyno_pid_compute(dyno_pid_state_t *state, const dyno_pid_config_t *cfg, float error, float dt);

void  app_dyno_control_init(void);
void  app_task_dyno_control(void *pvParameters);
void  app_dyno_set_test_dac_raw(uint16_t raw_value);

/* 兼容占位接口 */
float dyno_pid_calc_stub(uint8_t loop_type, float target, float feedback, float dt);

#ifdef __cplusplus
}
#endif

#endif /* __APP_DYNO_CONTROL_H */
