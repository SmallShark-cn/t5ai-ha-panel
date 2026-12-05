/**
 * @file app_config.h
 * @brief ?????WiFi / Home Assistant ????? / ????
 *        ???????????? 5 ??????????
 */
#ifndef __APP_CONFIG_H__
#define __APP_CONFIG_H__

#define APP_WIFI_SSID       "1402"
#define APP_WIFI_PASS       "19750430"

#define APP_HA_HOST         "192.168.1.100"
#define APP_HA_PORT         8123
#include "app_secrets.h"   /* 本地私密配置，不入库 */

/* PC 端小服务（D:\Tuya\pc_agent\ha_pc_agent.py），负责关机 / DDC 显示器控制 */
#define APP_PC_HOST         "192.168.1.19"
#define APP_PC_PORT         8124
/* 网卡 MAC（WoL 魔术包用）：E8-9C-25-0D-92-44 */
#define APP_PC_MAC0         0xE8
#define APP_PC_MAC1         0x9C
#define APP_PC_MAC2         0x25
#define APP_PC_MAC3         0x0D
#define APP_PC_MAC4         0x92
#define APP_PC_MAC5         0x44

/* 显示器输入源 VCP 0x60 值（按你的显示器实测调整） */
#define MON_INPUT_DP1       7
#define MON_INPUT_HDMI1     17

#define APP_POLL_INTERVAL_MS  3000

#endif /* __APP_CONFIG_H__ */
