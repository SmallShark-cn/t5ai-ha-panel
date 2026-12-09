/**
 * @file tuya_app_main.c
 * @brief Home Assistant 闁硅矇鍐ㄧ厬闂傚牄鍨哄姗€鏁嶅鎭慒i + HTTP 闁瑰嘲顦ぐ鍥┾偓鍦仒缂?+ LVGL 闁伙絽鐭傚? */
#include "tal_api.h"
#include "tkl_output.h"
#include "board_com_api.h"

#include "lvgl.h"
#include "lv_vendor.h"

#include "netmgr.h"
#include "netconn_wifi.h"
#include "tal_wifi.h"

#include "app_config.h"
#include "ha_client.h"
#include "ui.h"

#include <string.h>

// selftest removed   /* 涓存椂鑷锛氬紑鏈虹敤褰撳墠浜害瀵逛竴鐩忓凡寮€鐨勭伅鍙戜竴娆?turn_on锛岄獙璇佹湇鍔¤皟鐢ㄩ摼璺?*/
#include <stdio.h>

static THREAD_HANDLE s_ha_thread = NULL;
static volatile bool s_net_up = false;
static char s_ip_str[24] = "-";

/* ------------------------------------------------------------------ */
/* 闂佺偓宕橀惌楣冩偐閼哥鍋撴担鍛婄閻犲鍠涚槐妾攅tmgr 濞存粌顑勫▎銏㈢棯鐠恒劉鏌ら梺鎻掔焷缁愬洭鏁?                                 */
/* ------------------------------------------------------------------ */
static int link_status_cb(void *data)
{
    netmgr_status_e st = *((netmgr_status_e *)data);

    if (st == NETMGR_LINK_UP) {
        NW_IP_S ip_info;
        memset(&ip_info, 0, sizeof(ip_info));
        s_net_up = true;
        if (tal_wifi_get_ip(WF_STATION, &ip_info) == OPRT_OK) {
            strncpy(s_ip_str, ip_info.ip, sizeof(s_ip_str) - 1);
        }
        PR_NOTICE("net: link up, ip=%s", s_ip_str);
        ui_set_status(s_ip_str);
    } else if (st == NETMGR_LINK_DOWN) {
        s_net_up = false;
        PR_WARN("net: link down");
        ui_set_status("WiFi down");
    }
    return OPRT_OK;
}

/* ------------------------------------------------------------------ */
/* HA 閺夌儐鍠涢妤冪棯鐠恒劉鏌?                                                        */
/* ------------------------------------------------------------------ */
#define PC_DISCOVER_PORT 8125

static void pc_discover_thread(void *arg)
{
    int fd;
    int one = 1;

    (void)arg;
    tal_system_sleep(2000);

    fd = tal_net_socket_create(PROTOCOL_UDP);
    if (fd < 0) {
        PR_ERR("disc: socket failed");
        return;
    }
    tal_net_setsockopt(fd, 0xfff, 0x0020, &one, sizeof(one));
    if (tal_net_bind(fd, 0, PC_DISCOVER_PORT) != 0) {
        PR_ERR("disc: bind %d failed", PC_DISCOVER_PORT);
        tal_net_close(fd);
        return;
    }
    PR_NOTICE("disc: listening udp/%d", PC_DISCOVER_PORT);

    /* 用 socket 自身的接收超时，避免 select 传 NULL 的兼容问题 */
    tal_net_set_timeout(fd, 2000, TRANS_RECV);

    for (;;) {
        char buf[96];
        TUYA_IP_ADDR_T from = 0;
        uint16_t from_port = 0;
        int n = tal_net_recvfrom(fd, buf, sizeof(buf) - 1, &from, &from_port);

        if (n > 0) {
            char *p1;
            char *p2;
            buf[n] = '\0';
            if (strncmp(buf, "HAPC|", 5) == 0) {
                p1 = buf + 5;
                p2 = strchr(p1, '|');
                if (p2) {
                    int port;
                    *p2 = '\0';
                    port = atoi(p2 + 1);
                    if (port <= 0) {
                        port = APP_PC_PORT;
                    }
                    pc_set_endpoint(p1, port);
                }
            }
        }
    }
}

static void ha_poll_thread(void *arg)
{
    uint32_t last_sync = 0;

    (void)arg;
    PR_NOTICE("ha: poll thread start");

    for (;;) {
        if (!s_net_up) {
            ui_set_status("WiFi...");
            tal_system_sleep(500);
            continue;
        }

        /* 先执行排队中的控制命令（点击响应 <=200ms） */
        ha_client_process_commands();
        pc_process_commands();
        pc_audio_poll();

        /* 再按周期拉状态 */
        if (tal_system_get_millisecond() - last_sync >= APP_POLL_INTERVAL_MS) {
            if (ha_client_sync() == OPRT_OK) {
                ui_set_status("HA online");
            } else {
                ui_set_status("HA retry...");
            }
            last_sync = tal_system_get_millisecond();
        }

        /* PC 状态（亮度/输入源）每 5 秒刷一次；PC 关机时这里会失败，属正常 */
        {
            static uint32_t last_pc = 0;
            if (pc_take_refresh_request() ||
                tal_system_get_millisecond() - last_pc >= (uint32_t)pc_poll_interval()) {
                (void)pc_refresh_status();
                last_pc = tal_system_get_millisecond();
            }
        }

        tal_system_sleep(200);
    }
}

/* ------------------------------------------------------------------ */
/* 閹煎瓨姊婚弫銈夊礂閵夈儱缍?                                                           */
/* ------------------------------------------------------------------ */
static void user_main(void)
{
    THREAD_CFG_T cfg;
    netconn_wifi_info_t wifi_info;

    tal_log_init(TAL_LOG_LEVEL_DEBUG, 2048, (TAL_LOG_OUTPUT_CB)tkl_log_output);
    PR_NOTICE("=== HA Panel boot ===");
    PR_NOTICE("project=%s version=%s", PROJECT_NAME, PROJECT_VERSION);

    board_register_hardware();

    tal_kv_init(&(tal_kv_cfg_t){
        .seed = "vmlkasdh93dlvlcy",
        .key = "dflfuap134ddlduq",
    });
    tal_sw_timer_init();
    tal_workq_init();
    tal_event_subscribe(EVENT_LINK_STATUS_CHG, "ha_panel", link_status_cb, SUBSCRIBE_TYPE_NORMAL);

    /* WiFi闁挎稒鐭锔剧磼?netmgr 缂佺媴绱曢幃濠囨晬閸絽娈伴柛鏂诲姂閸ｅ憡娼婚悜鍥╃ */
    netmgr_init(NETCONN_WIFI);
    memset(&wifi_info, 0, sizeof(wifi_info));
    strncpy(wifi_info.ssid, APP_WIFI_SSID, sizeof(wifi_info.ssid) - 1);
    strncpy(wifi_info.pswd, APP_WIFI_PASS, sizeof(wifi_info.pswd) - 1);
    netmgr_conn_set(NETCONN_WIFI, NETCONN_CMD_SSID_PSWD, &wifi_info);
    PR_NOTICE("wifi: connecting to %s ...", APP_WIFI_SSID);

    ha_client_init();

    /* 閻忕偛绻愮粻?+ 闁伙絽鐭傚?*/
    lv_vendor_init(DISPLAY_NAME);
    lv_vendor_disp_lock();
    ui_init();
    lv_vendor_disp_unlock();
    lv_vendor_start(5, 1024 * 12);
    PR_NOTICE("ui: started");

    /* HA 閺夌儐鍠涢妤冪棯鐠恒劉鏌?*/
    {
        static THREAD_HANDLE disc_thread = NULL;
        THREAD_CFG_T dcfg;

        memset(&dcfg, 0, sizeof(dcfg));
        dcfg.stackDepth = 1024 * 4;
        dcfg.priority = THREAD_PRIO_3;
        dcfg.thrdname = "pc_disc";
        tal_thread_create_and_start(&disc_thread, NULL, NULL, pc_discover_thread, NULL, &dcfg);
    }

    memset(&cfg, 0, sizeof(cfg));
    cfg.stackDepth = 1024 * 10;
    cfg.priority = THREAD_PRIO_2;
    cfg.thrdname = "ha_poll";
    tal_thread_create_and_start(&s_ha_thread, NULL, NULL, ha_poll_thread, NULL, &cfg);
}

/**
 * @brief main
 */
#if OPERATING_SYSTEM == SYSTEM_LINUX
void main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    user_main();
    while (1) {
        tal_system_sleep(500);
    }
}
#else

static THREAD_HANDLE ty_app_thread = NULL;

static void tuya_app_thread(void *arg)
{
    (void)arg;
    user_main();

    tal_thread_delete(ty_app_thread);
    ty_app_thread = NULL;
}

void tuya_app_main(void)
{
    THREAD_CFG_T thrd_param = {0};
    thrd_param.stackDepth = 1024 * 8;
    thrd_param.priority = THREAD_PRIO_1;
    thrd_param.thrdname = "tuya_app_main";

    tal_thread_create_and_start(&ty_app_thread, NULL, NULL, tuya_app_thread, NULL, &thrd_param);
}
#endif