/**
  ******************************************************************************
  * @file    app_safety_monitor.h
  * @brief   测功机最高优先级安全巡检与看门狗任务头文件
  ******************************************************************************
  */

#ifndef __APP_SAFETY_MONITOR_H
#define __APP_SAFETY_MONITOR_H

#include "gd32f4xx.h"

#ifdef __cplusplus
extern "C" {
#endif

void app_safety_fwdgt_init(void);
void app_task_safety_monitor(void *pvParameters);

#ifdef __cplusplus
}
#endif

#endif /* __APP_SAFETY_MONITOR_H */
