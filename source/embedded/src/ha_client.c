/**
 * @file ha_client.c
 * @brief Home Assistant REST 客户端
 *
 * - 数据：POST /api/template 拿精简实体表（HA 模板服务端裁剪，避开 8KB 响应限制）
 * - 控制：POST /api/services/... 由轮询线程统一执行（UI 线程只入队，绝不阻塞 LVGL）
 * - 传输：tal_net 裸 TCP 拼 HTTP/1.1（SDK 自带 http_client 的头部缓冲只有 255+32n，
 *         装不下 190 字节的 Bearer token）
 */
#include "tuya_cloud_types.h"
#include "tal_api.h"
#include "tal_network.h"

#include "app_config.h"
#include "ha_client.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ */
/* 内部状态                                                            */
/* ------------------------------------------------------------------ */
static ha_entity_t  s_entities[HA_MAX_ENTITIES];
static int          s_count = 0;
static MUTEX_HANDLE s_lock = NULL;
static bool         s_last_ok = false;
static uint32_t     s_last_ms = 0;
static char         s_clock[12] = "--:--";
static char         s_date[20] = "";
/* PC 端点：可被 UDP 广播发现动态更新（DHCP 换 IP 也能跟上） */
static char         s_pc_host[24] = APP_PC_HOST;
static int          s_pc_port = APP_PC_PORT;
static bool         s_pc_online = false;
static char         s_pc_audio[HA_AUDIO_NAME_LEN] = "";
static int          s_pc_input = -1;
static int          s_pc_bright = -1;

/* 控制命令队列：UI 线程只写队列，轮询线程负责真正发 HTTP */
#define HA_CMD_QUEUE   12

typedef enum {
    HA_CMD_POWER = 0,
    HA_CMD_BRIGHT,
    HA_CMD_CT,
    HA_CMD_RGB
} ha_cmd_type_t;

typedef struct {
    ha_cmd_type_t type;
    char          entity_id[HA_ID_LEN];
    int           a;
    int           b;
    int           c;
} ha_cmd_t;

static ha_cmd_t s_cmdq[HA_CMD_QUEUE];
static int      s_cmd_head = 0;
static int      s_cmd_tail = 0;

/* HA 模板：输出 id|name|state|bright|ct|ctmin|ctmax|modes~~ 的记录串 */
static const char *HA_TEMPLATE =
    "{% for d in ['light','switch','scene'] %}{% for s in states[d] %}"
    "{{ s.entity_id }}|{{ s.name }}|{{ s.state }}|"
    "{{ s.attributes.brightness or 0 }}|"
    "{{ s.attributes.color_temp_kelvin or 0 }}|"
    "{{ s.attributes.min_color_temp_kelvin or 0 }}|"
    "{{ s.attributes.max_color_temp_kelvin or 0 }}|"
    "{{ (s.attributes.supported_color_modes or [])|join(',') }}~~"
    "{% endfor %}{% endfor %}"
    "~~#TM#{{ now().strftime('%H:%M') }}|{{ now().strftime('%a %d %b') }}";

/* ------------------------------------------------------------------ */
/* 基础设施                                                            */
/* ------------------------------------------------------------------ */
OPERATE_RET ha_client_init(void)
{
    if (s_lock == NULL) {
        if (core_mutex_create_init(&s_lock) != OPRT_OK) {
            PR_ERR("ha: mutex create failed");
            return OPRT_COM_ERROR;
        }
    }
    return OPRT_OK;
}

static void ha_lock(void)
{
    if (s_lock) {
        core_mutex_lock(s_lock);
    }
}

static void ha_unlock(void)
{
    if (s_lock) {
        core_mutex_unlock(s_lock);
    }
}

/* ------------------------------------------------------------------ */
/* 裸 TCP + HTTP/1.1                                                   */
/* ------------------------------------------------------------------ */
#define HA_RECV_TIMEOUT_MS   1500
#define HA_TOTAL_TIMEOUT_MS  6000

static OPERATE_RET http_do(const char *host, uint16_t port, const char *method,
                           const char *path, const char *body, char *out, size_t out_sz)
{
    static char s_req[1200];
    static char s_rsp[12 * 1024];
    int fd = -1;
    int ret;
    int total = 0;
    int req_len;
    const char *body_start;
    const char *hdr_end;
    int body_needed = 0;
    size_t copy_len;
    TUYA_IP_ADDR_T addr;
    uint32_t t_start;

    fd = tal_net_socket_create(PROTOCOL_TCP);
    if (fd < 0) {
        PR_ERR("ha: socket create failed");
        return OPRT_COM_ERROR;
    }

    addr = tal_net_str2addr(host);
    if (addr == 0) {
        PR_ERR("http: bad ip %s", host);
        tal_net_close(fd);
        return OPRT_INVALID_PARM;
    }
    /* 非阻塞 connect + 短超时：目标机断电时不会把调用线程挂住 */
    {
        int cok = 0;
        TUYA_FD_SET_T wfds;

        tal_net_set_block(fd, FALSE);
        if (tal_net_connect(fd, addr, port) == 0) {
            cok = 1;
        } else {
            tal_net_fd_zero(&wfds);
            tal_net_fd_set(fd, &wfds);
            if (tal_net_select(fd + 1, NULL, &wfds, NULL, 1200) > 0) {
                cok = 1;
            }
        }
        tal_net_set_block(fd, TRUE);
        if (!cok) {
            PR_ERR("http: connect %s:%d timeout", host, port);
            tal_net_close(fd);
            return OPRT_COM_ERROR;
        }
    }

    req_len = snprintf(s_req, sizeof(s_req),
                       "%s %s HTTP/1.1\r\n"
                       "Host: %s:%d\r\n"
                       "Authorization: Bearer " APP_HA_TOKEN "\r\n"
                       "Content-Type: application/json\r\n"
                       "Content-Length: %u\r\n"
                       "Connection: close\r\n"
                       "\r\n",
                       method, path, host, (int)port, (unsigned)(body ? strlen(body) : 0));

    if (tal_net_send(fd, s_req, (uint32_t)req_len) != req_len) {
        PR_ERR("ha: send head failed");
        tal_net_close(fd);
        return OPRT_COM_ERROR;
    }
    if (body && body[0]) {
        int blen = (int)strlen(body);
        if (tal_net_send(fd, body, (uint32_t)blen) != blen) {
            PR_ERR("ha: send body failed");
            tal_net_close(fd);
            return OPRT_COM_ERROR;
        }
    }

    /* 收响应（带 select 超时，避免线程卡死） */
    t_start = tal_system_get_millisecond();
    while (total < (int)sizeof(s_rsp) - 1) {
        TUYA_FD_SET_T rfds;
        int sel;

        if (tal_system_get_millisecond() - t_start > HA_TOTAL_TIMEOUT_MS) {
            PR_ERR("ha: response timeout (%d bytes)", total);
            break;
        }
        tal_net_fd_zero(&rfds);
        tal_net_fd_set(fd, &rfds);
        sel = tal_net_select(fd + 1, &rfds, NULL, NULL, HA_RECV_TIMEOUT_MS);
        if (sel <= 0) {
            break;          /* 超时或没有更多数据 */
        }
        ret = tal_net_recv(fd, s_rsp + total, (uint32_t)(sizeof(s_rsp) - 1 - total));
        if (ret <= 0) {
            break;
        }
        total += ret;
    }
    tal_net_close(fd);
    s_rsp[total] = '\0';

    if (total <= 0) {
        PR_ERR("ha: empty response");
        return OPRT_COM_ERROR;
    }

    hdr_end = strstr(s_rsp, "\r\n\r\n");
    if (!hdr_end) {
        PR_ERR("ha: bad response (no header end)");
        return OPRT_COM_ERROR;
    }
    body_start = hdr_end + 4;

    {
        const char *sp = strchr(s_rsp, ' ');
        int code = sp ? atoi(sp + 1) : 0;
        if (code != 200) {
            PR_ERR("ha: http code %d for %s, body=%.120s", code, path, body_start);
            return OPRT_COM_ERROR;
        }
    }

    {
        const char *cl = strstr(s_rsp, "Content-Length:");
        if (!cl) {
            cl = strstr(s_rsp, "content-length:");
        }
        if (cl) {
            body_needed = atoi(cl + 15);
        }
    }

    copy_len = (size_t)(total - (int)(body_start - s_rsp));
    if (body_needed > 0 && (size_t)body_needed < copy_len) {
        copy_len = (size_t)body_needed;
    }
    if (out && out_sz) {
        if (copy_len > out_sz - 1) {
            copy_len = out_sz - 1;
        }
        memcpy(out, body_start, copy_len);
        out[copy_len] = '\0';
    }
    return OPRT_OK;
}

static OPERATE_RET ha_http(const char *method, const char *path, const char *body,
                           char *out, size_t out_sz)
{
    return http_do(APP_HA_HOST, APP_HA_PORT, method, path, body, out, out_sz);
}

/* ------------------------------------------------------------------ */
/* 实体解析                                                            */
/* ------------------------------------------------------------------ */
static bool str_has(const char *haystack, const char *needle)
{
    return strstr(haystack, needle) != NULL;
}

static void parse_entity(const char *rec, ha_entity_t *e)
{
    const char *p = rec;
    char  field[8][80];
    int   fi = 0;

    memset(e, 0, sizeof(*e));
    memset(field, 0, sizeof(field));

    while (fi < 8) {
        const char *sep = strchr(p, '|');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        if (len >= sizeof(field[0])) {
            len = sizeof(field[0]) - 1;
        }
        memcpy(field[fi], p, len);
        field[fi][len] = '\0';
        fi++;
        if (!sep) {
            break;
        }
        p = sep + 1;
    }
    if (fi < 8) {
        return;
    }

    strncpy(e->entity_id, field[0], sizeof(e->entity_id) - 1);
    strncpy(e->name, field[1], sizeof(e->name) - 1);
    if (e->name[0] == '\0') {
        strncpy(e->name, field[0], sizeof(e->name) - 1);
    }

    if (strncmp(e->entity_id, "light.", 6) == 0) {
        e->kind = HA_KIND_LIGHT;
    } else if (strncmp(e->entity_id, "switch.", 7) == 0) {
        e->kind = HA_KIND_SWITCH;
    } else if (strncmp(e->entity_id, "scene.", 6) == 0) {
        e->kind = HA_KIND_SCENE;
    } else {
        e->entity_id[0] = '\0';   /* 非实体记录（如时间标记）直接丢弃 */
        return;
    }

    e->available = (strcmp(field[2], "unavailable") != 0) && (strcmp(field[2], "unknown") != 0);
    e->on = (strcmp(field[2], "on") == 0);

    e->brightness = (uint8_t)atoi(field[3]);
    e->ct_kelvin = (uint16_t)atoi(field[4]);
    e->ct_min = (uint16_t)atoi(field[5]);
    e->ct_max = (uint16_t)atoi(field[6]);
    if (e->ct_min < 1000) {
        e->ct_min = 2700;
    }
    if (e->ct_max < 1000) {
        e->ct_max = 6500;
    }

    e->support_ct = str_has(field[7], "color_temp");
    e->support_rgb = str_has(field[7], "rgb") || str_has(field[7], "hs") || str_has(field[7], "xy");
}

OPERATE_RET ha_client_sync(void)
{
    static char req_body[800];
    static char resp[8 * 1024];
    static ha_entity_t parsed[HA_MAX_ENTITIES];
    int  parsed_count = 0;
    const char *p;
    uint32_t t0 = tal_system_get_millisecond();
    const char *path = "/api/template";

    snprintf(req_body, sizeof(req_body), "{\"template\":\"%s\"}", HA_TEMPLATE);

    if (ha_http("POST", path, req_body, resp, sizeof(resp)) != OPRT_OK) {
        ha_lock();
        s_last_ok = false;
        ha_unlock();
        return OPRT_COM_ERROR;
    }

    p = resp;
    while (*p && parsed_count < HA_MAX_ENTITIES) {
        const char *end = strstr(p, "~~");
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char rec[224];
        if (len > 0 && len < sizeof(rec)) {
            memcpy(rec, p, len);
            rec[len] = '\0';
            parse_entity(rec, &parsed[parsed_count]);
            if (parsed[parsed_count].entity_id[0]) {
                parsed_count++;
            }
        }
        if (!end) {
            break;
        }
        p = end + 2;
    }

    /* 时间标记：#TM#HH:MM|DD Mon */
    {
        const char *tm = strstr(resp, "#TM#");
        if (tm) {
            const char *p2 = tm + 4;
            const char *sep = strchr(p2, '|');
            if (sep) {
                size_t n = (size_t)(sep - p2);
                if (n >= sizeof(s_clock)) {
                    n = sizeof(s_clock) - 1;
                }
                memcpy(s_clock, p2, n);
                s_clock[n] = '\0';
                {
                    size_t m = strlen(sep + 1);
                    if (m >= sizeof(s_date)) {
                        m = sizeof(s_date) - 1;
                    }
                    memcpy(s_date, sep + 1, m);
                    s_date[m] = '\0';
                }
            }
        }
    }

    ha_lock();
    memcpy(s_entities, parsed, sizeof(ha_entity_t) * parsed_count);
    s_count = parsed_count;
    s_last_ok = true;
    s_last_ms = tal_system_get_millisecond() - t0;
    ha_unlock();

    PR_NOTICE("ha: synced %d entities, clock=%s %s", parsed_count, s_clock, s_date);
    return OPRT_OK;
}

int ha_client_snapshot(ha_entity_t *out, int max)
{
    int n;

    if (!out || max <= 0) {
        return 0;
    }
    ha_lock();
    n = s_count < max ? s_count : max;
    memcpy(out, s_entities, sizeof(ha_entity_t) * n);
    ha_unlock();
    return n;
}

void ha_client_get_clock(char *out, size_t n)
{
    if (!out || n == 0) {
        return;
    }
    ha_lock();
    strncpy(out, s_clock, n - 1);
    out[n - 1] = '\0';
    ha_unlock();
}

void ha_client_get_date(char *out, size_t n)
{
    if (!out || n == 0) {
        return;
    }
    ha_lock();
    strncpy(out, s_date, n - 1);
    out[n - 1] = '\0';
    ha_unlock();
}

int ha_client_count(void)
{
    int n;
    ha_lock();
    n = s_count;
    ha_unlock();
    return n;
}

bool ha_client_last_ok(void)
{
    bool v;
    ha_lock();
    v = s_last_ok;
    ha_unlock();
    return v;
}

uint32_t ha_client_last_ms(void)
{
    uint32_t v;
    ha_lock();
    v = s_last_ms;
    ha_unlock();
    return v;
}

/* ------------------------------------------------------------------ */
/* PC 控制（经 PC 端 ha_pc_agent.py）                                  */
/* ------------------------------------------------------------------ */
OPERATE_RET pc_cmd(const char *c, int v)
{
    static char rsp[512];
    char path[96];

    if (v >= 0) {
        snprintf(path, sizeof(path), "/cmd?c=%s&v=%d", c, v);
    } else {
        snprintf(path, sizeof(path), "/cmd?c=%s", c);
    }
    if (http_do(s_pc_host, s_pc_port, "GET", path, NULL, rsp, sizeof(rsp)) != OPRT_OK) {
        PR_ERR("pc: cmd %s failed", c);
        return OPRT_COM_ERROR;
    }
    PR_NOTICE("pc: cmd %s -> %.80s", path, rsp);
    return OPRT_OK;
}

OPERATE_RET pc_status(int *input, int *bright)
{
    static char rsp[512];
    const char *p;

    if (http_do(s_pc_host, s_pc_port, "GET", "/status", NULL, rsp, sizeof(rsp)) != OPRT_OK) {
        return OPRT_COM_ERROR;
    }
    if (bright) {
        p = strstr(rsp, "\"brightness\":");
        *bright = p ? atoi(p + 13) : -1;
    }
    if (input) {
        p = strstr(rsp, "\"input\":");
        *input = p ? atoi(p + 8) : -1;
    }
    {
        const char *a = strstr(rsp, "\"audio\":");
        ha_lock();
        if (a) {
            const char *q1 = strchr(a + 8, '\"');
            const char *q2 = q1 ? strchr(q1 + 1, '\"') : NULL;
            if (q1 && q2 && (q2 - q1 - 1) > 0 &&
                (size_t)(q2 - q1 - 1) < sizeof(s_pc_audio)) {
                memcpy(s_pc_audio, q1 + 1, (size_t)(q2 - q1 - 1));
                s_pc_audio[q2 - q1 - 1] = '\0';
            }
        }
        ha_unlock();
    }
    return OPRT_OK;
}

static volatile bool s_pc_need_refresh = false;
/* PC 睡眠/关机后不要继续发请求，否则网卡的"模式匹配唤醒"会把电脑叫醒 */
static volatile bool s_pc_suspect_sleep = false;
static uint32_t      s_pc_sleep_ts = 0;

/* 由 UDP 广播发现线程调用：更新 PC 地址（DHCP 变了也能自动跟上） */
void pc_set_endpoint(const char *host, int port)
{
    if (!host || !host[0]) {
        return;
    }
    if (strcmp(s_pc_host, host) != 0 || s_pc_port != port) {
        ha_lock();
        strncpy(s_pc_host, host, sizeof(s_pc_host) - 1);
        s_pc_host[sizeof(s_pc_host) - 1] = '\0';
        s_pc_port = port;
        ha_unlock();
        PR_NOTICE("pc: endpoint -> %s:%d", host, port);
        s_pc_need_refresh = true;
    }
}

void pc_get_endpoint(char *host, size_t n, int *port)
{
    ha_lock();
    if (host && n) {
        strncpy(host, s_pc_host, n - 1);
        host[n - 1] = '\0';
    }
    if (port) {
        *port = s_pc_port;
    }
    ha_unlock();
}

void pc_notify_sleep(void)
{
    s_pc_suspect_sleep = true;
    s_pc_sleep_ts = tal_system_get_millisecond();
    PR_NOTICE("pc: suspend detected, polling paused 60s");
}

/* 根据 PC 状态给出建议轮询间隔（毫秒） */
int pc_poll_interval(void)
{
    if (s_pc_suspect_sleep) {
        if (tal_system_get_millisecond() - s_pc_sleep_ts < 60000) {
            return 60000;
        }
    }
    if (!s_pc_online) {
        return 30000;
    }
    return 5000;
}

void pc_request_refresh(void)
{
    s_pc_need_refresh = true;
}

bool pc_take_refresh_request(void)
{
    if (s_pc_need_refresh) {
        s_pc_need_refresh = false;
        return true;
    }
    return false;
}

OPERATE_RET pc_refresh_status(void)
{
    int in = -1;
    int br = -1;
    static int s_fail = 0;
    OPERATE_RET rt = pc_status(&in, &br);
    static bool last_online = false;

    if ((rt == OPRT_OK) != last_online) {
        last_online = (rt == OPRT_OK);
        if (last_online) {
            PR_NOTICE("pc: agent online (input=%d bright=%d)", in, br);
        } else {
            PR_WARN("pc: agent offline");
        }
    }

    if (rt == OPRT_OK) {
        s_fail = 0;
        s_pc_suspect_sleep = false;
    } else if (s_fail < 10) {
        s_fail++;
    }

    ha_lock();
    /* 连续 3 次失败（约 15 秒）才判定离线，避免睡眠/抖动导致状态乱跳 */
    s_pc_online = (rt == OPRT_OK) || (s_fail < 3 && s_pc_online);
    if (rt == OPRT_OK) {
        s_pc_input = in;
        s_pc_bright = br;
    }
    ha_unlock();
    return rt;
}

/* ---------------- 音频输出设备 ---------------- */
static ha_audio_t s_audio_list[HA_AUDIO_MAX];
static int        s_audio_n = 0;
static volatile bool s_audio_want = false;
static uint32_t   s_audio_last = 0;

void pc_audio_request(void)
{
    s_audio_want = true;
}

void pc_audio_release(void)
{
    s_audio_want = false;
}

static void pc_audio_fetch(void)
{
    static char rsp[640];
    ha_audio_t tmp[HA_AUDIO_MAX];
    int n = 0;
    char *line;

    if (http_do(s_pc_host, s_pc_port, "GET", "/audio", NULL, rsp, sizeof(rsp)) != OPRT_OK) {
        return;
    }
    memset(tmp, 0, sizeof(tmp));
    line = strtok(rsp, "\r\n");
    while (line && n < HA_AUDIO_MAX) {
        if (strncmp(line, "AU|", 3) == 0 && strncmp(line, "AU|END", 6) != 0) {
            int idx = -1;
            int def = 0;
            char name[HA_AUDIO_NAME_LEN * 2] = "";

            if (sscanf(line + 3, "%d|%d|%63[^\n]", &idx, &def, name) >= 3) {
                tmp[n].index = idx;
                tmp[n].is_default = (def != 0);
                strncpy(tmp[n].name, name, HA_AUDIO_NAME_LEN - 1);
                n++;
            }
        }
        line = strtok(NULL, "\r\n");
    }

    ha_lock();
    memcpy(s_audio_list, tmp, sizeof(tmp));
    s_audio_n = n;
    ha_unlock();
}

void pc_audio_poll(void)
{
    uint32_t now;

    if (!s_audio_want) {
        return;
    }
    now = tal_system_get_millisecond();
    if (now - s_audio_last < 4000) {
        return;
    }
    s_audio_last = now;
    pc_audio_fetch();
}

int pc_audio_get(ha_audio_t *out, int max)
{
    int n;

    ha_lock();
    n = (s_audio_n < max) ? s_audio_n : max;
    memcpy(out, s_audio_list, sizeof(ha_audio_t) * (size_t)n);
    ha_unlock();
    return n;
}

const char *pc_audio_current(void)
{
    return s_pc_audio;
}

void pc_get_cached(bool *online, int *input, int *bright)
{
    ha_lock();
    if (online) {
        *online = s_pc_online;
    }
    if (input) {
        *input = s_pc_input;
    }
    if (bright) {
        *bright = s_pc_bright;
    }
    ha_unlock();
}

/* ---------------- PC 命令队列 ---------------- */
#define PC_Q_SIZE 8
typedef struct {
    char c[12];
    int  v;
} pc_task_t;

static pc_task_t s_pcq[PC_Q_SIZE];
static int s_pc_qh = 0;
static int s_pc_qt = 0;

void pc_cmd_async(const char *c, int v)
{
    ha_lock();
    {
        int next = (s_pc_qt + 1) % PC_Q_SIZE;
        if (next != s_pc_qh) {
            memset(&s_pcq[s_pc_qt], 0, sizeof(s_pcq[0]));
            strncpy(s_pcq[s_pc_qt].c, c, sizeof(s_pcq[0].c) - 1);
            s_pcq[s_pc_qt].v = v;
            s_pc_qt = next;
        } else {
            PR_WARN("pc: queue full, drop %s", c);
        }
    }
    ha_unlock();
}

void pc_wake_async(void)
{
    pc_cmd_async("__wake", -1);
}

/* 由轮询线程调用：真正发请求 */
void pc_process_commands(void)
{
    for (;;) {
        pc_task_t t;
        bool got = false;

        ha_lock();
        if (s_pc_qh != s_pc_qt) {
            t = s_pcq[s_pc_qh];
            s_pc_qh = (s_pc_qh + 1) % PC_Q_SIZE;
            got = true;
        }
        ha_unlock();

        if (!got) {
            break;
        }
        if (strcmp(t.c, "__wake") == 0) {
            pc_wake();
        } else {
            (void)pc_cmd(t.c, t.v);
        }
    }
}

/* WoL：6×0xFF + 16×MAC，UDP 广播到 9 端口 */
void pc_wake(void)
{
    uint8_t pkt[102];
    static const uint8_t mac[6] = {
        APP_PC_MAC0, APP_PC_MAC1, APP_PC_MAC2, APP_PC_MAC3, APP_PC_MAC4, APP_PC_MAC5
    };
    int fd;
    int one = 1;
    int i;

    memset(pkt, 0xFF, 6);
    for (i = 0; i < 16; i++) {
        memcpy(pkt + 6 + i * 6, mac, 6);
    }

    fd = tal_net_socket_create(PROTOCOL_UDP);
    if (fd < 0) {
        PR_ERR("wol: socket failed");
        return;
    }
    /* SOL_SOCKET=0xfff, SO_BROADCAST=0x0020（lwIP 常量，直接透传给 setsockopt） */
    tal_net_setsockopt(fd, 0xfff, 0x0020, &one, sizeof(one));

    for (i = 0; i < 3; i++) {
        tal_net_send_to(fd, pkt, sizeof(pkt), tal_net_str2addr("192.168.1.255"), 9);
        tal_net_send_to(fd, pkt, sizeof(pkt), tal_net_str2addr("255.255.255.255"), 9);
    }
    tal_net_close(fd);
    PR_NOTICE("pc: wake packet sent");
}

/* ------------------------------------------------------------------ */
/* 服务调用（入队，由轮询线程执行）                                     */
/* ------------------------------------------------------------------ */
static void ha_cmd_push(const ha_cmd_t *cmd)
{
    ha_lock();
    {
        int next = (s_cmd_tail + 1) % HA_CMD_QUEUE;
        if (next != s_cmd_head) {
            s_cmdq[s_cmd_tail] = *cmd;
            s_cmd_tail = next;
        } else {
            PR_WARN("ha: cmd queue full, drop %d", cmd->type);
        }
    }
    ha_unlock();
}

static bool ha_cmd_pop(ha_cmd_t *cmd)
{
    bool ok = false;
    ha_lock();
    if (s_cmd_head != s_cmd_tail) {
        *cmd = s_cmdq[s_cmd_head];
        s_cmd_head = (s_cmd_head + 1) % HA_CMD_QUEUE;
        ok = true;
    }
    ha_unlock();
    return ok;
}

static OPERATE_RET ha_call_service(const char *domain, const char *service, const char *body)
{
    char path[96];
    snprintf(path, sizeof(path), "/api/services/%s/%s", domain, service);
    if (ha_http("POST", path, body, NULL, 0) != OPRT_OK) {
        PR_ERR("ha: service %s.%s failed", domain, service);
        return OPRT_COM_ERROR;
    }
    PR_NOTICE("ha: service %s.%s ok", domain, service);
    return OPRT_OK;
}

static const char *entity_domain(const char *entity_id)
{
    const char *dot = strchr(entity_id, '.');
    static char domain[16];
    size_t len = dot ? (size_t)(dot - entity_id) : 0;

    if (len == 0 || len >= sizeof(domain)) {
        return NULL;
    }
    memcpy(domain, entity_id, len);
    domain[len] = '\0';
    return domain;
}

static void ha_do_command(const ha_cmd_t *cmd)
{
    const char *domain = entity_domain(cmd->entity_id);
    char body[192];

    if (!domain) {
        return;
    }

    switch (cmd->type) {
    case HA_CMD_POWER:
        snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", cmd->entity_id);
        if (strcmp(domain, "scene") == 0) {
            ha_call_service("scene", "turn_on", body);
        } else {
            ha_call_service(domain, cmd->a ? "turn_on" : "turn_off", body);
        }
        break;
    case HA_CMD_BRIGHT:
        if (cmd->a <= 0) {
            snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", cmd->entity_id);
            ha_call_service("light", "turn_off", body);
        } else {
            snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",\"brightness\":%d}", cmd->entity_id, cmd->a);
            ha_call_service("light", "turn_on", body);
        }
        break;
    case HA_CMD_CT:
        snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",\"color_temp_kelvin\":%d}",
                 cmd->entity_id, cmd->a);
        ha_call_service("light", "turn_on", body);
        break;
    case HA_CMD_RGB:
        snprintf(body, sizeof(body), "{\"entity_id\":\"%s\",\"rgb_color\":[%d,%d,%d]}",
                 cmd->entity_id, cmd->a, cmd->b, cmd->c);
        ha_call_service("light", "turn_on", body);
        break;
    default:
        break;
    }
}

void ha_client_process_commands(void)
{
    ha_cmd_t cmd;

    while (ha_cmd_pop(&cmd)) {
        ha_do_command(&cmd);
    }
}

OPERATE_RET ha_set_power(const char *entity_id, bool on)
{
    ha_cmd_t cmd;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = HA_CMD_POWER;
    cmd.a = on ? 1 : 0;
    strncpy(cmd.entity_id, entity_id, sizeof(cmd.entity_id) - 1);
    ha_cmd_push(&cmd);
    return OPRT_OK;
}

OPERATE_RET ha_set_brightness(const char *entity_id, uint8_t brightness)
{
    ha_cmd_t cmd;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = HA_CMD_BRIGHT;
    cmd.a = brightness;
    strncpy(cmd.entity_id, entity_id, sizeof(cmd.entity_id) - 1);
    ha_cmd_push(&cmd);
    return OPRT_OK;
}

OPERATE_RET ha_set_ct(const char *entity_id, uint16_t kelvin)
{
    ha_cmd_t cmd;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = HA_CMD_CT;
    cmd.a = kelvin;
    strncpy(cmd.entity_id, entity_id, sizeof(cmd.entity_id) - 1);
    ha_cmd_push(&cmd);
    return OPRT_OK;
}

OPERATE_RET ha_set_rgb(const char *entity_id, uint8_t r, uint8_t g, uint8_t b)
{
    ha_cmd_t cmd;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = HA_CMD_RGB;
    cmd.a = r;
    cmd.b = g;
    cmd.c = b;
    strncpy(cmd.entity_id, entity_id, sizeof(cmd.entity_id) - 1);
    ha_cmd_push(&cmd);
    return OPRT_OK;
}