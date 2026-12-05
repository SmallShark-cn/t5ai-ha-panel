/**
 * @file ui.h
 * @brief LVGL 界面：主页卡片网格 + 详情页（亮度/色温/RGB）+ 设置页
 */
#ifndef __UI_H__
#define __UI_H__

#include <stdbool.h>
#include "tuya_cloud_types.h"

/* 创建界面（在 lv_vendor_init 之后、lv_vendor_start 之前调用） */
OPERATE_RET ui_init(void);

/* 立即息屏（关背光），单击屏幕唤醒 */
void ui_sleep_now(void);
/* 唤醒 */
void ui_wake(void);

/* 更新左上角/右上角状态文字（任意线程调用，界面线程会取走） */
void ui_set_status(const char *text);

#endif /* __UI_H__ */