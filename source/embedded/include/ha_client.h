/**
 * @file ha_client.h
 * @brief Home Assistant REST 客户端：拉取实体状态、调用服务
 */
#ifndef __HA_CLIENT_H__
#define __HA_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>
#include "tuya_cloud_types.h"

#define HA_MAX_ENTITIES   48
#define HA_NAME_LEN       40
#define HA_ID_LEN         64

typedef enum {
    HA_KIND_LIGHT = 0,
    HA_KIND_SWITCH,
    HA_KIND_SCENE,
    HA_KIND_MAX
} ha_kind_t;

typedef struct {
    char     entity_id[HA_ID_LEN];   /* light.xxx */
    char     name[HA_NAME_LEN];      /* 友好名 */
    ha_kind_t kind;                  /* 灯 / 开关 / 场景 */
    bool     on;                     /* 当前状态 */
    bool     available;              /* 是否在线（state != unavailable/unknown） */
    bool     support_ct;             /* 是否支持色温 */
    bool     support_rgb;            /* 是否支持 RGB */
    uint8_t  brightness;             /* 0~255 */
    uint16_t ct_kelvin;              /* 当前色温 K，0 表示未知 */
    uint16_t ct_min;                 /* 最小色温 K */
    uint16_t ct_max;                 /* 最大色温 K */
} ha_entity_t;

/* 初始化（创建互斥锁），返回 OPRT_OK 表示成功 */
OPERATE_RET ha_client_init(void);

/* 同步一次：GET 实体列表，成功返回 OPRT_OK */
OPERATE_RET ha_client_sync(void);

/* 取出并执行排队的控制命令（由轮询线程调用） */
void ha_client_process_commands(void);

/* 在互斥锁保护下拷贝一份实体快照，返回实体数量 */
int ha_client_snapshot(ha_entity_t *out, int max);

/* 从 HA 取到的当前时间（HH:MM）与日期（DD Mon），失败时为 "--:--" */
void ha_client_get_clock(char *out, size_t n);
void ha_client_get_date(char *out, size_t n);

/* 供 UI 使用的只读计数 */
int ha_client_count(void);

/* 音频输出设备（最多 8 个） */
#define HA_AUDIO_MAX 8
#define HA_AUDIO_NAME_LEN 28
typedef struct {
    int  index;
    bool is_default;
    char name[HA_AUDIO_NAME_LEN];
} ha_audio_t;

/* PC 控制：c=shutdown/abort/monoff/monon/input/bright/lock，v=-1 表示不带参数 */
OPERATE_RET pc_cmd(const char *c, int v);
OPERATE_RET pc_status(int *input, int *bright);
void pc_wake(void);
/* 广播发现：更新/读取 PC 地址 */
void pc_set_endpoint(const char *host, int port);
void pc_get_endpoint(char *host, size_t n, int *port);
/* 由轮询线程周期调用；UI 通过 pc_get_cached 读缓存，避免在 LVGL 线程里发网络请求 */
OPERATE_RET pc_refresh_status(void);
/* UI 线程用：只入队，不阻塞（轮询线程执行） */
void pc_cmd_async(const char *c, int v);
void pc_wake_async(void);
void pc_process_commands(void);
/* 唤醒后立刻刷一次 PC 状态（避免显示旧值） */
void pc_request_refresh(void);
/* 通知客户端"PC 已进入睡眠"：暂停密集轮询，避免把电脑唤醒 */
void pc_notify_sleep(void);
int  pc_poll_interval(void);

/* 音频输出：请求/释放列表刷新（由轮询线程执行），UI 只读缓存 */
void pc_audio_request(void);
void pc_audio_release(void);
void pc_audio_poll(void);
int  pc_audio_get(ha_audio_t *out, int max);
const char *pc_audio_current(void);
bool pc_take_refresh_request(void);
void pc_get_cached(bool *online, int *input, int *bright);

/* 调用服务：开关 / 亮度 / 色温 / RGB */
OPERATE_RET ha_set_power(const char *entity_id, bool on);
OPERATE_RET ha_set_brightness(const char *entity_id, uint8_t brightness);
OPERATE_RET ha_set_ct(const char *entity_id, uint16_t kelvin);
OPERATE_RET ha_set_rgb(const char *entity_id, uint8_t r, uint8_t g, uint8_t b);

/* 最近一次同步是否成功、以及耗时，用于状态栏 */
bool ha_client_last_ok(void);
uint32_t ha_client_last_ms(void);

#endif /* __HA_CLIENT_H__ */