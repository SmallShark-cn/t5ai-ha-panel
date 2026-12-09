/**
 * @file ui.c
 * @brief LVGL v9 界面（320x480 竖屏，GT1151 触摸）—— Apple Home 风格
 *
 * 交互：
 *   卡片      : 点一下 = 开关电源（带按压缩放反馈）
 *               长按 380ms = 打开详情
 *   详情页    : 底部卡片上滑弹出（overshoot 回弹），背景黑色遮罩；
 *               点遮罩 / 点 X / 下滑手势 = 收起
 *   页签切换  : 内容淡入
 *
 * 踩坑记录（务必保留）：
 *   1) 事件回调禁止用 LV_EVENT_ALL —— 会把 DRAW_* 送进回调，
 *      回调里改控件文本 → 无限重绘 → 界面线程卡死。
 *      滑条必须分别注册 VALUE_CHANGED / RELEASED / PRESS_LOST。
 *   2) 详情页控件全部单层绝对坐标，不要 flex、不要可滚动容器。
 */
#include "tuya_cloud_types.h"
#include "tal_api.h"
#include "lvgl.h"
#include "lv_port_disp.h"
#include "tal_kv.h"
#include "tkl_gpio.h"

#include "app_config.h"
#include "ha_client.h"
#include "ui.h"

#include <string.h>
#include <stdio.h>

/* 由 lv_font_conv 生成的中文字体 */
extern const lv_font_t cjk_16;
extern const lv_font_t cjk_22;
/* 由脚本生成的背景图 */
extern const lv_image_dsc_t bg_image;

/* 卡片按压缩放反馈开关（0=关闭，若发现卡顿改 0） */
#define CARD_SCALE_FEEDBACK 1

/* ------------------------------------------------------------------ */
/* 布局与配色                                                          */
/* ------------------------------------------------------------------ */
#define SCR_W        320
#define SCR_H        480
#define HEADER_H     36
#define TABBAR_H     72
#define CONTENT_H    (SCR_H - HEADER_H - TABBAR_H)

#define SHEET_TOP    40          /* 详情卡片弹出后的顶部 y */

#define COL_BG        0x0E1116
#define COL_CARD      0x1B2128
#define COL_CARD_ON   0x14351F
#define COL_PANEL     0x1A222B
#define COL_SHEET     0x121820
#define COL_TEXT      0xE6EDF3
#define COL_DIM       0x8B949E
#define COL_ACCENT    0x2FA8FF
#define COL_ON        0x3FB950
#define COL_BTN       0x21262D

#define CARD_W        148
#define CARD_H        92

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */
typedef enum {
    TAB_HOME = 0,         /* 灯 + 插座 + 场景 + PC + 显示器，全部一页 */
    TAB_SETTINGS,
    TAB_MAX
} ui_tab_t;

typedef struct {
    lv_obj_t *card;
    lv_obj_t *name;
    lv_obj_t *state;
    lv_obj_t *pwr;
} card_widget_t;

static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_status_lbl = NULL;
static lv_obj_t *s_content = NULL;
static lv_obj_t *s_tab_btn[TAB_MAX];

static card_widget_t s_cards[HA_MAX_ENTITIES];
static int  s_card_ent[HA_MAX_ENTITIES];
static int  s_card_n = 0;
static int  s_lp_idx = -1;            /* 刚触发长按的卡片，抑制随后的 CLICKED */
static ui_tab_t s_tab = TAB_HOME;

/* ---------------- 排版（拖动排序）+ 编辑模式 ---------------- */
#define KV_KEY_ORDER     "ord1"
#define SLOT_MAX         (HA_MAX_ENTITIES + 2)
#define EDIT_COLS        2
#define CARD_GAP         8

static bool s_edit_mode = false;
static lv_obj_t *s_edit_btn = NULL;
static lv_obj_t *s_edit_lbl = NULL;
static int  s_slots[SLOT_MAX];          /* >=0 实体下标；-1=PC；-2=Monitor */
static char s_slot_tok[SLOT_MAX][HA_ID_LEN];
static int  s_slot_n = 0;
static lv_obj_t *s_home_cards[SLOT_MAX];
static char s_order[SLOT_MAX][HA_ID_LEN];
static int  s_order_n = 0;
static lv_point_t s_drag_last;
static lv_obj_t *s_drag_obj = NULL;

static lv_obj_t *s_dim = NULL;        /* 遮罩 */
static lv_obj_t *s_detail = NULL;     /* 底部卡片 */
static lv_obj_t *s_closing = NULL;    /* 正在收起的卡片 */
static lv_obj_t *s_closing_dim = NULL;
static int  s_detail_idx = -1;

static ha_entity_t s_snap[HA_MAX_ENTITIES];
static int  s_snap_n = 0;

static char s_status_buf[64] = "Booting...";
static bool s_visible[HA_MAX_ENTITIES];
static bool s_visibility_init = false;

/* Setup 页隐藏的设备名单（按 entity_id 存，实体顺序变化也不影响） */
#define HIDDEN_MAX      16
#define KV_KEY_HIDDEN   "hide1"
static char s_hidden[HIDDEN_MAX][HA_ID_LEN];
static int  s_hidden_n = 0;
static bool s_hidden_loaded = false;

static bool hidden_has(const char *id)
{
    int i;
    for (i = 0; i < s_hidden_n; i++) {
        if (strcmp(s_hidden[i], id) == 0) {
            return true;
        }
    }
    return false;
}

static void hidden_add(const char *id)
{
    if (s_hidden_n < HIDDEN_MAX && !hidden_has(id)) {
        strncpy(s_hidden[s_hidden_n], id, HA_ID_LEN - 1);
        s_hidden[s_hidden_n][HA_ID_LEN - 1] = '\0';
        s_hidden_n++;
    }
}

static void hidden_sync_from_visible(void)
{
    int i;

    s_hidden_n = 0;
    for (i = 0; i < s_snap_n && s_hidden_n < HIDDEN_MAX; i++) {
        if (!s_visible[i]) {
            hidden_add(s_snap[i].entity_id);
        }
    }
}

static void order_save(void)
{
    char buf[SLOT_MAX * HA_ID_LEN + 8];
    size_t o = 0;
    int i;

    buf[0] = '\0';
    for (i = 0; i < s_slot_n; i++) {
        int n = snprintf(buf + o, sizeof(buf) - o, "%s;", s_slot_tok[i]);
        if (n <= 0 || (size_t)n >= sizeof(buf) - o) {
            break;
        }
        o += (size_t)n;
    }
    if (tal_kv_set(KV_KEY_ORDER, (const uint8_t *)buf, strlen(buf) + 1) != 0) {
        PR_WARN("ui: save order failed");
    } else {
        PR_NOTICE("ui: order saved (%d)", s_slot_n);
    }
}

static void order_load(void)
{
    uint8_t *buf = NULL;
    size_t len = 0;

    s_order_n = 0;
    if (tal_kv_get(KV_KEY_ORDER, &buf, &len) != 0 || buf == NULL || len == 0) {
        return;
    }
    {
        char *p2 = (char *)buf;
        char *tok = strtok(p2, ";");
        while (tok && s_order_n < SLOT_MAX) {
            strncpy(s_order[s_order_n], tok, HA_ID_LEN - 1);
            s_order[s_order_n][HA_ID_LEN - 1] = '\0';
            s_order_n++;
            tok = strtok(NULL, ";");
        }
    }
    PR_NOTICE("ui: order loaded (%d)", s_order_n);
}

static void hidden_save(void)
{
    char buf[HIDDEN_MAX * HA_ID_LEN + 8];
    size_t o = 0;
    int i;

    buf[0] = '\0';
    for (i = 0; i < s_hidden_n; i++) {
        int n = snprintf(buf + o, sizeof(buf) - o, "%s;", s_hidden[i]);
        if (n <= 0 || (size_t)n >= sizeof(buf) - o) {
            break;
        }
        o += (size_t)n;
    }
    if (tal_kv_set(KV_KEY_HIDDEN, (const uint8_t *)buf, strlen(buf) + 1) != 0) {
        PR_WARN("ui: save hidden list failed");
    } else {
        PR_NOTICE("ui: hidden list saved (%d)", s_hidden_n);
    }
}

static void hidden_load(void)
{
    uint8_t *buf = NULL;
    size_t len = 0;

    s_hidden_n = 0;
    if (tal_kv_get(KV_KEY_HIDDEN, &buf, &len) != 0 || buf == NULL || len == 0) {
        s_hidden_loaded = false;
        return;
    }
    {
        char *p = (char *)buf;
        char *tok = strtok(p, ";");
        while (tok && s_hidden_n < HIDDEN_MAX) {
            strncpy(s_hidden[s_hidden_n], tok, HA_ID_LEN - 1);
            s_hidden[s_hidden_n][HA_ID_LEN - 1] = '\0';
            s_hidden_n++;
            tok = strtok(NULL, ";");
        }
    }
    s_hidden_loaded = true;
    PR_NOTICE("ui: hidden list loaded (%d)", s_hidden_n);
}

/* 乐观状态：本地先翻转，等 HA 真正回报前不闪回（4 秒兜底） */
#define OPT_HOLD_MS 4000
typedef struct {
    bool     has_power;
    bool     power;
    bool     has_bright;
    uint8_t  bright;
    bool     has_ct;
    uint16_t ct;
    uint32_t until;
} ui_opt_t;
static ui_opt_t s_opt[HA_MAX_ENTITIES];

/* 详情页控件 */
static lv_obj_t *d_title = NULL;
static lv_obj_t *d_power = NULL;
static lv_obj_t *d_power_lbl = NULL;
static lv_obj_t *d_bright_slider = NULL;
static lv_obj_t *d_bright_val = NULL;
static lv_obj_t *d_ct_slider = NULL;
static lv_obj_t *d_ct_val = NULL;
static bool s_slider_busy = false;
static bool s_sheet_anim = false;

/* ---------------- 睡眠 / 息屏 ---------------- */
static bool     s_sleep = false;
static lv_obj_t *s_wake_layer = NULL;
static bool     s_auto_sleep = false;      /* 自动息屏开关 */
static uint32_t s_auto_sleep_ms = 30000;   /* 默认 30s */
static uint32_t s_last_activity = 0;
static lv_obj_t *s_tmo_btn_lbl = NULL;     /* 设置页里显示超时的标签 */
static lv_obj_t *s_auto_sw = NULL;
static lv_obj_t *s_clock_lbl = NULL;

/* PC page：两张卡片（PC / Monitor）+ 长按详情 */
static lv_obj_t *s_pc_card = NULL;
static lv_obj_t *s_pc_state = NULL;
static lv_obj_t *s_pc_bar = NULL;
static lv_obj_t *s_mon_card = NULL;
static lv_obj_t *s_mon_state = NULL;
static lv_obj_t *s_mon_bar = NULL;

static uint32_t  s_pc_off_until = 0;      /* 关机倒计时截止时间，0=无 */
static bool      s_mon_on = true;         /* 本地假定的显示器开关状态 */
static bool      s_pc_lp_skip = false;    /* 长按后抑制随后的 CLICKED */
static bool      s_mon_lp_skip = false;
static int       s_detail_kind = 0;       /* 0=实体 1=PC 2=Monitor 3=Audio */

/* 显示器详情页控件 */
static lv_obj_t *d_mon_slider = NULL;
static lv_obj_t *d_mon_val = NULL;
static lv_obj_t *d_mon_cur = NULL;
static lv_obj_t *d_audio_cur = NULL;      /* PC 详情页里的当前音频设备文字 */
static lv_obj_t *d_audio_row[HA_AUDIO_MAX];
static lv_obj_t *d_audio_lbl[HA_AUDIO_MAX];
static int       d_audio_row_idx[HA_AUDIO_MAX];
static int       d_audio_row_n = 0;
static int       s_audio_sel = -1;        /* 本地先选中的音频设备 index */
static uint32_t  s_audio_sel_until = 0;
static int       s_input_sel = -1;        /* 本地先选中的显示器输入源 */
static uint32_t  s_input_sel_until = 0;
static lv_obj_t *d_btn_dp1 = NULL;
static lv_obj_t *d_btn_hdmi1 = NULL;
static int       s_mon_bright = -1;       /* 乐观亮度 */
static uint32_t  s_mon_bright_until = 0;
static lv_obj_t *s_indev_rt = NULL;
static bool      s_led_on = false;       /* 板载 LED（GPIO1，高电平点亮） */
static lv_obj_t *s_led_sw = NULL;
#define KV_KEY_LED     "led1"
#define BOARD_LED_PIN  TUYA_GPIO_NUM_1      /* 触摸读取定时器，睡眠时降频 */

#define KV_KEY_SLEEP   "slp1"
typedef struct {
    uint8_t  auto_sleep;
    uint8_t  rsv[3];
    uint32_t timeout_ms;
} sleep_cfg_t;   /* 卡片弹出动画进行中，暂停状态刷新以免额外重绘 */

/* ------------------------------------------------------------------ */
/* 前置声明                                                            */
/* ------------------------------------------------------------------ */
static void card_press_cb(lv_event_t *e);
static void card_release_cb(lv_event_t *e);
static void card_toggle_cb(lv_event_t *e);
static void card_long_cb(lv_event_t *e);
static void content_rebuild(void);
static void detail_open(int ent_idx);
static void slide_in_ready(lv_anim_t *a);

static void pc_cards_refresh(void);
static void detail_pc_open(void);
static void detail_mon_open(void);
static void detail_audio_open(void);
static void detail_audio_refresh(void);
static void detail_pc_refresh(void);
static void detail_mon_refresh(void);
static lv_obj_t *detail_shell(const char *title, int kind);
static void detail_close_cb(lv_event_t *e);
static void detail_power_cb(lv_event_t *e);
static void bright_slider_cb(lv_event_t *e);
static void ct_slider_cb(lv_event_t *e);
static void rgb_btn_cb(lv_event_t *e);
static void detail_refresh(void);

/* ------------------------------------------------------------------ */
/* 工具                                                                */
/* ------------------------------------------------------------------ */
static bool is_ascii(const char *s)
{
    for (; *s; s++) {
        if ((unsigned char)*s > 0x7E) {
            return false;
        }
    }
    return true;
}

static const lv_font_t *name_font(const char *s, bool big)
{
    if (!is_ascii(s)) {
        return big ? &cjk_22 : &cjk_16;
    }
    return big ? &lv_font_montserrat_20 : &lv_font_montserrat_12;
}

static const char *display_name(const ha_entity_t *e)
{
    return e->name[0] ? e->name : e->entity_id;
}

static void panel_style(lv_obj_t *obj, uint32_t color, lv_opa_t opa)
{
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, opa, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 12, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

/* 动画执行函数（签名必须是 void(*)(void*, int32_t)） */
#if CARD_SCALE_FEEDBACK
static void scale_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_transform_scale((lv_obj_t *)obj, (int32_t)v, 0);
}
#endif


#if 0
static void opa_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}
#endif


/* 全屏对象移动很贵：把 y 位置量化到若干档，减少全屏重绘次数 */
static void slide_anim_cb(void *obj, int32_t v)
{
    const int32_t step = SCR_H / 12;
    lv_obj_t *o = (lv_obj_t *)obj;

    if (step > 0) {
        v = (v / step) * step;
    }
    if (v < 0) {
        v = 0;
    }
    if (v > SCR_H) {
        v = SCR_H;
    }
    lv_obj_set_y(o, v);
}

static void obj_opa_anim_cb(void *obj, int32_t v)
{
    lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0);
}

static void anim_to(lv_obj_t *obj, lv_anim_exec_xcb_t cb, int32_t from, int32_t to,
                    uint32_t dur, lv_anim_path_cb_t path, lv_anim_ready_cb_t ready)
{
    lv_anim_t a;

    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_duration(&a, dur);
    lv_anim_set_path_cb(&a, path ? path : lv_anim_path_ease_out);
    if (ready) {
        lv_anim_set_ready_cb(&a, ready);
    }
    lv_anim_start(&a);
}

/* ------------------------------------------------------------------ */
/* 详情页视觉件                                                        */
/* ------------------------------------------------------------------ */
static lv_obj_t *mk_panel(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);

    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(COL_PANEL), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_90, 0);
    lv_obj_set_style_radius(o, 18, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(0x2B3138), 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static lv_obj_t *mk_grad_slider(lv_obj_t *parent, int x, int y, int w,
                                uint32_t c_from, uint32_t c_to)
{
    lv_obj_t *sl = lv_slider_create(parent);

    lv_obj_set_pos(sl, x, y);
    lv_obj_set_size(sl, w, 24);

    lv_obj_set_style_bg_color(sl, lv_color_hex(c_from), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(sl, lv_color_hex(c_to), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(sl, LV_GRAD_DIR_HOR, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 12, LV_PART_MAIN);
    lv_obj_set_style_border_width(sl, 0, LV_PART_MAIN);

    lv_obj_set_style_bg_opa(sl, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_border_width(sl, 0, LV_PART_INDICATOR);

    lv_obj_set_style_bg_color(sl, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sl, 3, LV_PART_KNOB);

    return sl;
}

/* ------------------------------------------------------------------ */
/* 乐观状态                                                            */
/* ------------------------------------------------------------------ */
static void opt_apply(void)
{
    uint32_t now = tal_system_get_millisecond();
    int i;

    for (i = 0; i < s_snap_n; i++) {
        if (s_opt[i].until == 0 || now > s_opt[i].until) {
            if (s_opt[i].until != 0) {
                memset(&s_opt[i], 0, sizeof(s_opt[i]));
            }
            continue;
        }
        if (s_opt[i].has_power) {
            s_snap[i].on = s_opt[i].power;
        }
        if (s_opt[i].has_bright) {
            s_snap[i].brightness = s_opt[i].bright;
        }
        if (s_opt[i].has_ct) {
            s_snap[i].ct_kelvin = s_opt[i].ct;
        }
    }
}

static void opt_set_power(int idx, bool on)
{
    if (idx < 0 || idx >= HA_MAX_ENTITIES) {
        return;
    }
    s_opt[idx].has_power = true;
    s_opt[idx].power = on;
    s_opt[idx].until = tal_system_get_millisecond() + OPT_HOLD_MS;
}

/* ------------------------------------------------------------------ */
/* 睡眠 / 息屏                                                         */
/* ------------------------------------------------------------------ */
/* ---------------- 板载 LED ---------------- */
static void led_apply(bool on)
{
    s_led_on = on;
    tkl_gpio_write(BOARD_LED_PIN, on ? TUYA_GPIO_LEVEL_HIGH : TUYA_GPIO_LEVEL_LOW);
}

static void led_cfg_save(void)
{
    uint8_t v = s_led_on ? 1 : 0;
    tal_kv_set(KV_KEY_LED, &v, 1);
}

static void led_cfg_load(void)
{
    uint8_t *buf = NULL;
    size_t len = 0;

    s_led_on = false;   /* 默认关：太亮 */
    if (tal_kv_get(KV_KEY_LED, &buf, &len) == 0 && buf && len >= 1) {
        s_led_on = (buf[0] != 0);
    }
    led_apply(s_led_on);
}

/* 开机闪 3 下，方便确认是哪颗灯受控 */
static void led_identify(void)
{
    int i;
    for (i = 0; i < 3; i++) {
        tkl_gpio_write(BOARD_LED_PIN, TUYA_GPIO_LEVEL_HIGH);
        tal_system_sleep(120);
        tkl_gpio_write(BOARD_LED_PIN, TUYA_GPIO_LEVEL_LOW);
        tal_system_sleep(160);
    }
}

static void led_sw_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);

    PR_NOTICE("ui: board led %d", on);
    led_apply(on);
    led_cfg_save();
}

static void sleep_cfg_save(void)
{
    sleep_cfg_t c;

    memset(&c, 0, sizeof(c));
    c.auto_sleep = s_auto_sleep ? 1 : 0;
    c.timeout_ms = s_auto_sleep_ms;
    if (tal_kv_set(KV_KEY_SLEEP, (const uint8_t *)&c, sizeof(c)) != 0) {
        PR_WARN("ui: save sleep cfg failed");
    }
}

static void sleep_cfg_load(void)
{
    uint8_t *buf = NULL;
    size_t len = 0;

    if (tal_kv_get(KV_KEY_SLEEP, &buf, &len) == 0 && buf && len >= sizeof(sleep_cfg_t)) {
        sleep_cfg_t c;
        memcpy(&c, buf, sizeof(c));
        s_auto_sleep = (c.auto_sleep != 0);
        if (c.timeout_ms >= 5000 && c.timeout_ms <= 3600000) {
            s_auto_sleep_ms = c.timeout_ms;
        }
        PR_NOTICE("ui: sleep cfg loaded auto=%d tmo=%u", s_auto_sleep, (unsigned)s_auto_sleep_ms);
    }
}

static void wake_layer_event_cb(lv_event_t *e);
static void sleep_enter(void);

static void wake_layer_event_cb(lv_event_t *e)
{
    (void)e;
    ui_wake();
}

static void sleep_enter(void)
{
    if (s_sleep) {
        return;
    }
    s_sleep = true;
    s_last_activity = tal_system_get_millisecond();

    /* 全屏透明层：吞掉第一次触摸，避免睡醒时误触控件 */
    if (!s_wake_layer) {
        s_wake_layer = lv_obj_create(lv_screen_active());
        lv_obj_set_size(s_wake_layer, 320, 480);
        lv_obj_set_pos(s_wake_layer, 0, 0);
        lv_obj_set_style_bg_opa(s_wake_layer, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(s_wake_layer, 0, 0);
        lv_obj_set_style_radius(s_wake_layer, 0, 0);
        lv_obj_remove_flag(s_wake_layer, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_wake_layer, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_wake_layer, wake_layer_event_cb, LV_EVENT_PRESSED, NULL);
    }

    /* 关背光 + 停掉刷屏（不再往屏上打数据） */
    disp_set_backlight(lv_display_get_default(), 0);
    disp_disable_update(lv_display_get_default());

    /* 触摸读取从 30ms 降到 120ms，省 I2C/CPU */
    if (s_indev_rt) {
        lv_timer_set_period((lv_timer_t *)s_indev_rt, 120);
    }
    PR_NOTICE("ui: screen sleep");
}

void ui_sleep_now(void)
{
    sleep_enter();
}

void ui_wake(void)
{
    if (!s_sleep) {
        return;
    }
    s_sleep = false;
    s_last_activity = tal_system_get_millisecond();

    if (s_wake_layer) {
        lv_obj_delete(s_wake_layer);
        s_wake_layer = NULL;
    }
    if (s_indev_rt) {
        lv_timer_set_period((lv_timer_t *)s_indev_rt, 30);
    }
    disp_enable_update(lv_display_get_default());
    disp_set_backlight(lv_display_get_default(), 100);
    pc_request_refresh();          /* 唤醒后立刻刷新 PC / 显示器状态 */

    /* RGB 屏没有显存：停刷期间画面会丢，唤醒后必须整屏重绘一次，
       否则静态内容（设备名等）会留白 —— LVGL 只会重绘"变化过"的区域。 */
    lv_obj_invalidate(lv_screen_active());
    if (s_wake_layer == NULL) {
        lv_refr_now(NULL);
    }
    PR_NOTICE("ui: screen wake");
}

/* 任何触摸都算活动 */
static void activity_event_cb(lv_event_t *e)
{
    (void)e;
    s_last_activity = tal_system_get_millisecond();
}

/* ------------------------------------------------------------------ */
/* 卡片                                                                */
/* ------------------------------------------------------------------ */
static void update_card(int card_idx)
{
    card_widget_t *w;
    const ha_entity_t *e;
    bool on;

    if (card_idx < 0 || card_idx >= s_card_n) {
        return;
    }
    w = &s_cards[card_idx];
    e = &s_snap[s_card_ent[card_idx]];
    on = e->on && e->available;

    if (w->name) {
        const char *nm = display_name(e);
        if (strcmp(lv_label_get_text(w->name), nm) != 0) {
            lv_label_set_text(w->name, nm);
            lv_obj_set_style_text_font(w->name, name_font(nm, false), 0);
        }
    }
    if (w->state) {
        const char *st = !e->available ? "offline" : (on ? "ON" : "OFF");
        if (strcmp(lv_label_get_text(w->state), st) != 0) {
            lv_label_set_text(w->state, st);
        }
        lv_obj_set_style_text_color(w->state,
                                    lv_color_hex(!e->available ? COL_DIM : (on ? COL_ON : COL_DIM)), 0);
    }
    if (w->card) {
        lv_obj_set_style_bg_color(w->card, lv_color_hex(on ? COL_CARD_ON : COL_CARD), 0);
        lv_obj_set_style_bg_opa(w->card, LV_OPA_90, 0);
        lv_obj_set_style_border_color(w->card, lv_color_hex(on ? COL_ON : 0x2B3138), 0);
    }
    if (w->pwr) {
        /* 开：亮绿；关：暗灰；离线：几乎不可见 */
        lv_obj_set_style_bg_color(w->pwr,
                                  lv_color_hex(!e->available ? 0x232A32 : (on ? COL_ON : 0x2B3138)), 0);
    }
}

static void card_press_cb(lv_event_t *e)
{
    s_lp_idx = -1;

    lv_obj_t *card = lv_event_get_current_target(e);

#if CARD_SCALE_FEEDBACK
    anim_to(card, scale_anim_cb, 256, 238, 90, lv_anim_path_ease_out, NULL);
#else
    /* 低成本按压反馈：底色变亮一点，不触发全对象缩放/图层 */
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
#endif
}

static void card_release_cb(lv_event_t *e)
{
    lv_obj_t *card = lv_event_get_current_target(e);

#if CARD_SCALE_FEEDBACK
    anim_to(card, scale_anim_cb, 238, 256, 130, lv_anim_path_overshoot, NULL);
#else
    lv_obj_set_style_bg_opa(card, LV_OPA_90, 0);
#endif
}

static void card_toggle_cb(lv_event_t *e)
{
    int card_idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (s_edit_mode) {
        return;
    }
    int ent_idx;
    const ha_entity_t *it;
    bool target;

    /* 长按已处理，别再触发一次开关 */
    if (s_lp_idx == card_idx) {
        s_lp_idx = -1;
        return;
    }
    if (card_idx < 0 || card_idx >= s_card_n) {
        return;
    }
    ent_idx = s_card_ent[card_idx];
    if (ent_idx < 0 || ent_idx >= s_snap_n) {
        return;
    }
    it = &s_snap[ent_idx];
    target = !(it->on && it->available);
    PR_NOTICE("ui: tap toggle %s -> %d", it->entity_id, target);
    ha_set_power(it->entity_id, target);
    opt_set_power(ent_idx, target);
    s_snap[ent_idx].on = target;
    update_card(card_idx);
}

static void card_long_cb(lv_event_t *e)
{
    int card_idx = (int)(intptr_t)lv_event_get_user_data(e);

    if (s_edit_mode) {
        return;
    }
    int ent_idx;

    if (card_idx < 0 || card_idx >= s_card_n) {
        return;
    }
    ent_idx = s_card_ent[card_idx];
    if (ent_idx < 0 || ent_idx >= s_snap_n) {
        return;
    }
    s_lp_idx = card_idx;
    PR_NOTICE("ui: long press %s -> detail", s_snap[ent_idx].entity_id);
    detail_open(ent_idx);
}

static void card_build(int card_idx, int ent_idx, lv_obj_t *parent)
{
    card_widget_t *w = &s_cards[card_idx];
    lv_obj_t *card;
    lv_obj_t *name;
    lv_obj_t *state;
    lv_obj_t *dot;

    (void)ent_idx;

    card = lv_obj_create(parent);
    lv_obj_set_size(card, CARD_W, CARD_H);
    panel_style(card, COL_CARD, LV_OPA_90);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2B3138), 0);
    lv_obj_set_style_pad_left(card, 17, 0);    /* 给左侧竖条让位 */
    lv_obj_set_style_pad_right(card, 6, 0);
    lv_obj_set_style_pad_top(card, 8, 0);
    lv_obj_set_style_pad_bottom(card, 6, 0);

    name = lv_label_create(card);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_height(name, 32);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(name, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(name, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(name, "-");
    lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 0);

    state = lv_label_create(card);
    lv_obj_set_style_text_font(state, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(state, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(state, "OFF");
    lv_obj_align(state, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    /* 左侧竖向状态条：开=亮绿，关=暗灰。纯装饰，不抢点击焦点 */
    dot = lv_obj_create(card);
    lv_obj_set_size(dot, 4, 52);
    lv_obj_set_style_radius(dot, 2, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(0x2B3138), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, -13, 0);

    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, card_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(card, card_release_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(card, card_release_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(card, card_toggle_cb, LV_EVENT_CLICKED, (void *)(intptr_t)card_idx);
    lv_obj_add_event_cb(card, card_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)card_idx);

    w->card = card;
    w->name = name;
    w->state = state;
    w->pwr = dot;
}

/* ------------------------------------------------------------------ */
/* 设置页                                                             */
/* ------------------------------------------------------------------ */
static void visible_switch_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);

    if (idx < 0 || idx >= s_snap_n) {
        return;
    }
    s_visible[idx] = on;
    hidden_sync_from_visible();
    hidden_save();
    s_hidden_loaded = true;
}

static void sleep_btn_cb(lv_event_t *e)
{
    (void)e;
    ui_sleep_now();
}

static void auto_sw_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    s_auto_sleep = lv_obj_has_state(sw, LV_STATE_CHECKED);
    s_last_activity = tal_system_get_millisecond();
    sleep_cfg_save();
    PR_NOTICE("ui: auto sleep %d", s_auto_sleep);
}

static void tmo_btn_cb(lv_event_t *e)
{
    static const uint32_t steps[] = {15000, 30000, 60000, 120000, 300000};
    int i;

    (void)e;
    for (i = 0; i < (int)(sizeof(steps) / sizeof(steps[0])); i++) {
        if (s_auto_sleep_ms == steps[i]) {
            break;
        }
    }
    s_auto_sleep_ms = steps[(i + 1) % (int)(sizeof(steps) / sizeof(steps[0]))];
    s_last_activity = tal_system_get_millisecond();
    if (s_tmo_btn_lbl) {
        char b[16];
        if (s_auto_sleep_ms >= 60000) {
            snprintf(b, sizeof(b), "%umin", (unsigned)(s_auto_sleep_ms / 60000));
        } else {
            snprintf(b, sizeof(b), "%us", (unsigned)(s_auto_sleep_ms / 1000));
        }
        lv_label_set_text(s_tmo_btn_lbl, b);
    }
    sleep_cfg_save();
}


static bool pc_online_cached(void)
{
    bool o = false;
    pc_get_cached(&o, NULL, NULL);
    return o;
}

static int pc_bright_cached(void)
{
    int b = -1;
    pc_get_cached(NULL, NULL, &b);
    return b;
}

static int pc_input_cached(void)
{
    int i = -1;
    pc_get_cached(NULL, &i, NULL);
    return i;
}

/* ---------------- 卡片（和 Devices 同一套视觉 + 同一套按压动画） ---------------- */
static void pc_card_press_cb(lv_event_t *e)
{
    s_pc_lp_skip = false;
    s_mon_lp_skip = false;

    lv_obj_t *card = lv_event_get_current_target(e);

#if CARD_SCALE_FEEDBACK
    anim_to(card, scale_anim_cb, 256, 238, 90, lv_anim_path_ease_out, NULL);
#else
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
#endif
}

static void pc_card_release_cb(lv_event_t *e)
{
    lv_obj_t *card = lv_event_get_current_target(e);

#if CARD_SCALE_FEEDBACK
    anim_to(card, scale_anim_cb, 238, 256, 130, lv_anim_path_overshoot, NULL);
#else
    lv_obj_set_style_bg_opa(card, LV_OPA_90, 0);
#endif
}

static lv_obj_t *pc_card_create(lv_obj_t *parent, const char *title,
                                lv_event_cb_t tap_cb, lv_event_cb_t lp_cb,
                                lv_obj_t **state_out, lv_obj_t **bar_out)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_t *name;
    lv_obj_t *state;
    lv_obj_t *bar;

    lv_obj_set_size(card, CARD_W, CARD_H);
    panel_style(card, COL_CARD, LV_OPA_90);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x2B3138), 0);
    lv_obj_set_style_pad_left(card, 17, 0);
    lv_obj_set_style_pad_right(card, 6, 0);
    lv_obj_set_style_pad_top(card, 8, 0);
    lv_obj_set_style_pad_bottom(card, 6, 0);

    name = lv_label_create(card);
    lv_obj_set_width(name, lv_pct(100));
    lv_obj_set_height(name, 32);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(name, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(name, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(name, title);
    lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 0);

    state = lv_label_create(card);
    lv_obj_set_style_text_font(state, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(state, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(state, "--");
    lv_obj_align(state, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    bar = lv_obj_create(card);
    lv_obj_set_size(bar, 4, 52);
    lv_obj_set_style_radius(bar, 2, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x2B3138), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(bar, LV_ALIGN_LEFT_MID, -13, 0);

    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, pc_card_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(card, pc_card_release_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(card, pc_card_release_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(card, tap_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(card, lp_cb, LV_EVENT_LONG_PRESSED, NULL);

    if (state_out) {
        *state_out = state;
    }
    if (bar_out) {
        *bar_out = bar;
    }
    return card;
}

/* PC 卡：点击 = 关机(带倒计时)/唤醒/取消；长按 = 详情 */
static void pc_card_tap_cb(lv_event_t *e)
{
    (void)e;
    if (s_edit_mode) {
        return;
    }
    /* 长按已处理过这次触摸，忽略随之而来的 CLICKED */
    if (s_pc_lp_skip) {
        return;
    }
    if (s_pc_off_until) {
        PR_NOTICE("ui: shutdown cancelled (tap)");
        pc_cmd_async("abort", -1);
        s_pc_off_until = 0;
        pc_cards_refresh();              /* 先切 UI：立刻恢复 ON */
        return;
    }
    if (pc_online_cached()) {
        PR_NOTICE("ui: shutdown requested (5s)");
        pc_cmd_async("shutdown", 5);
        s_pc_off_until = tal_system_get_millisecond() + 5000;
        pc_cards_refresh();              /* 先切 UI：立刻变黄显示倒计时 */
    } else {
        PR_NOTICE("ui: wake requested");
        pc_wake_async();
    }
}

static void pc_card_lp_cb(lv_event_t *e)
{
    (void)e;
    if (s_edit_mode) {
        return;
    }
    s_pc_lp_skip = true;
    detail_pc_open();
}

/* 显示器卡：点击 = 开/关；长按 = 详情 */
static void mon_card_tap_cb(lv_event_t *e)
{
    (void)e;
    if (s_edit_mode) {
        return;
    }
    if (s_mon_lp_skip) {
        return;
    }
    if (!pc_online_cached()) {
        return;                 /* PC 关机时无法控制显示器 */
    }
    s_mon_on = !s_mon_on;
    pc_cards_refresh();                     /* 先切 UI，再发命令 */
    pc_cmd_async(s_mon_on ? "monon" : "monoff", -1);
    PR_NOTICE("ui: monitor -> %d", s_mon_on);
}

static void mon_card_lp_cb(lv_event_t *e)
{
    (void)e;
    if (s_edit_mode) {
        return;
    }
    s_mon_lp_skip = true;
    detail_mon_open();
}

/* ---------------- 卡片状态刷新 ---------------- */
static void pc_cards_refresh(void)
{
    bool online = pc_online_cached();
    uint32_t now = tal_system_get_millisecond();
    char buf[16];

    if (s_pc_off_until && now >= s_pc_off_until) {
        s_pc_off_until = 0;
    }

    if (s_pc_state && s_pc_card) {
        const char *txt;
        uint32_t bar_c;
        uint32_t bg_c;
        uint32_t brd_c;

        if (s_pc_off_until) {
            uint32_t left = (s_pc_off_until - now + 999) / 1000;
            snprintf(buf, sizeof(buf), "%us", (unsigned)left);
            txt = buf;
            bar_c = 0xD29922;
            bg_c = 0x3A2E14;
            brd_c = 0xD29922;
        } else if (online) {
            txt = "ON";
            bar_c = COL_ON;
            bg_c = COL_CARD_ON;
            brd_c = COL_ON;
        } else {
            txt = "OFF";
            bar_c = 0x2B3138;
            bg_c = COL_CARD;
            brd_c = 0x2B3138;
        }
        if (strcmp(lv_label_get_text(s_pc_state), txt) != 0) {
            lv_label_set_text(s_pc_state, txt);
            lv_obj_invalidate(s_pc_card);
        }
        lv_obj_set_style_text_color(s_pc_state, lv_color_hex(s_pc_off_until ? 0xD29922 : (online ? COL_ON : COL_DIM)), 0);
        lv_obj_set_style_bg_color(s_pc_card, lv_color_hex(bg_c), 0);
        lv_obj_set_style_border_color(s_pc_card, lv_color_hex(brd_c), 0);
        if (s_pc_bar) {
            lv_obj_set_style_bg_color(s_pc_bar, lv_color_hex(bar_c), 0);
        }
    }

    if (s_mon_state && s_mon_card) {
        const char *txt;
        bool on = online && s_mon_on;

        txt = !online ? "OFF" : (s_mon_on ? "ON" : "OFF");
        if (strcmp(lv_label_get_text(s_mon_state), txt) != 0) {
            lv_label_set_text(s_mon_state, txt);
        }
        lv_obj_set_style_text_color(s_mon_state, lv_color_hex(on ? COL_ON : COL_DIM), 0);
        lv_obj_set_style_bg_color(s_mon_card, lv_color_hex(on ? COL_CARD_ON : COL_CARD), 0);
        lv_obj_set_style_border_color(s_mon_card, lv_color_hex(on ? COL_ON : 0x2B3138), 0);
        if (s_mon_bar) {
            lv_obj_set_style_bg_color(s_mon_bar, lv_color_hex(on ? COL_ON : 0x2B3138), 0);
        }
    }
}

/* ---------------- 详情页外壳 ---------------- */
static lv_obj_t *detail_shell(const char *title_text, int kind)
{
    lv_obj_t *title;
    lv_obj_t *close_btn;
    lv_obj_t *lbl;

    if (s_closing) {
        lv_anim_delete(s_closing, NULL);
        lv_obj_delete(s_closing);
        s_closing = NULL;
    }
    if (s_detail) {
        lv_obj_delete(s_detail);
        s_detail = NULL;
    }

    s_detail_kind = kind;
    s_detail_idx = -1;

    s_detail = lv_obj_create(s_scr);
    lv_obj_set_size(s_detail, SCR_W, SCR_H);
    lv_obj_set_pos(s_detail, 0, SCR_H);
    lv_obj_set_style_bg_color(s_detail, lv_color_hex(COL_SHEET), 0);
    lv_obj_set_style_bg_opa(s_detail, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_detail, 0, 0);
    lv_obj_set_style_border_width(s_detail, 0, 0);
    lv_obj_set_style_pad_all(s_detail, 0, 0);
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_SCROLLABLE);

    title = lv_label_create(s_detail);
    lv_obj_set_width(title, SCR_W - 76);
    lv_obj_set_height(title, 34);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(title, title_text);
    lv_obj_set_pos(title, 16, 10);

    close_btn = lv_button_create(s_detail);
    lv_obj_set_size(close_btn, 34, 34);
    lv_obj_set_pos(close_btn, SCR_W - 46, 6);
    lv_obj_set_style_radius(close_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(close_btn, lv_color_hex(COL_BTN), 0);
    lv_obj_add_event_cb(close_btn, detail_close_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(close_btn);
    lv_label_set_text(lbl, "X");
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(lbl);

    s_sheet_anim = true;
    anim_to(s_detail, slide_anim_cb, SCR_H, 0, 240, lv_anim_path_ease_out, slide_in_ready);
    return s_detail;
}

/* 通用大按钮（详情页里用，绝对坐标） */
static lv_obj_t *detail_button(lv_obj_t *parent, const char *text, int x, int y,
                               int w, int h, uint32_t bg, lv_event_cb_t cb, lv_obj_t **lbl_out)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_t *l;

    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(l);
    if (lbl_out) {
        *lbl_out = l;
    }
    return b;
}

/* ---------------- PC 详情 ---------------- */
static void dp_shutdown_cb(lv_event_t *e)
{
    (void)e;
    detail_close_cb(NULL);
    pc_cmd_async("shutdown", 5);
    s_pc_off_until = tal_system_get_millisecond() + 5000;
    PR_NOTICE("ui: shutdown from detail (5s)");
}

static void dp_lock_cb(lv_event_t *e) { (void)e; pc_cmd_async("lock", -1); }
static void dp_sleep_cb(lv_event_t *e)
{
    (void)e;
    pc_cmd_async("sleep", -1);
    pc_notify_sleep();          /* 暂停轮询，避免把 PC 唤醒 */
}
static void dp_wake_cb(lv_event_t *e) { (void)e; pc_wake_async(); }

static void dp_audio_cb(lv_event_t *e)
{
    (void)e;
    detail_audio_open();
}

static void detail_pc_open(void)
{
    lv_obj_t *p = detail_shell("PC", 1);

    detail_button(p, "SHUTDOWN (5s)", 12, 56, SCR_W - 24, 54, 0x8B2B2B, dp_shutdown_cb, NULL);
    detail_button(p, "SLEEP PC", 12, 118, SCR_W - 24, 54, 0x2A3F5F, dp_sleep_cb, NULL);
    detail_button(p, "LOCK PC", 12, 180, SCR_W - 24, 54, COL_BTN, dp_lock_cb, NULL);
    detail_button(p, "WAKE (WoL)", 12, 242, SCR_W - 24, 54, 0x1F4F2F, dp_wake_cb, NULL);

    detail_button(p, "AUDIO OUT", 12, 304, SCR_W - 24, 50, 0x3A2E5F, dp_audio_cb, NULL);

    d_audio_cur = lv_label_create(p);
    lv_obj_set_width(d_audio_cur, SCR_W - 24);
    lv_obj_set_style_text_font(d_audio_cur, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(d_audio_cur, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(d_audio_cur, "-");
    lv_obj_set_pos(d_audio_cur, 12, 362);
}

static void detail_pc_refresh(void)
{
    const char *cur = pc_audio_current();

    if (d_audio_cur && cur && cur[0]) {
        if (strcmp(lv_label_get_text(d_audio_cur), cur) != 0) {
            lv_label_set_text(d_audio_cur, cur);
            lv_obj_set_style_text_color(d_audio_cur, lv_color_hex(COL_ACCENT), 0);
            lv_obj_invalidate(d_audio_cur);
        }
    }
}

/* ---------------- 音频输出详情 ---------------- */
static void da_row_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    PR_NOTICE("ui: audio -> %d", idx);
    /* 乐观更新：先把 UI 切过去，再让后台发命令 */
    s_audio_sel = idx;
    s_audio_sel_until = tal_system_get_millisecond() + 6000;
    detail_audio_refresh();
    pc_cmd_async("audio", idx);
    pc_audio_request();          /* 让轮询线程尽快刷新列表 */
}

static void detail_audio_open(void)
{
    lv_obj_t *p = detail_shell("Audio out", 3);
    int i;
    int n;
    ha_audio_t list[HA_AUDIO_MAX];

    n = pc_audio_get(list, HA_AUDIO_MAX);
    d_audio_row_n = n;

    for (i = 0; i < HA_AUDIO_MAX; i++) {
        lv_obj_t *row = lv_button_create(p);
        lv_obj_t *lbl;

        lv_obj_set_pos(row, 12, 56 + i * 46);
        lv_obj_set_size(row, SCR_W - 24, 42);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(COL_BTN), 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_add_event_cb(row, da_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lbl = lv_label_create(row);
        lv_obj_set_width(lbl, SCR_W - 60);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_label_set_text(lbl, "");
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 4, 0);

        d_audio_row[i] = row;
        d_audio_lbl[i] = lbl;
        d_audio_row_idx[i] = -1;
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }
    detail_audio_refresh();
    pc_audio_request();
}

static void detail_audio_refresh(void)
{
    ha_audio_t list[HA_AUDIO_MAX];
    int n = pc_audio_get(list, HA_AUDIO_MAX);
    int i;

    /* 服务端已经切过去了，就结束本地覆盖 */
    if (s_audio_sel >= 0) {
        for (i = 0; i < n; i++) {
            if (list[i].is_default && list[i].index == s_audio_sel) {
                s_audio_sel = -1;
                break;
            }
        }
    }

    for (i = 0; i < HA_AUDIO_MAX; i++) {
        lv_obj_t *row = d_audio_row[i];
        if (!row) {
            continue;
        }
        if (i >= n) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
        d_audio_row_idx[i] = list[i].index;
        if (strcmp(lv_label_get_text(d_audio_lbl[i]), list[i].name) != 0) {
            lv_label_set_text(d_audio_lbl[i], list[i].name);
            lv_obj_invalidate(row);
        }
        {
            bool local = (s_audio_sel >= 0 &&
                          tal_system_get_millisecond() < s_audio_sel_until);
            /* 本地刚点过时，只认本地选择：旧设备的高亮立刻消失 */
            bool sel = local ? (list[i].index == s_audio_sel) : list[i].is_default;
            lv_obj_set_style_bg_color(row, lv_color_hex(sel ? COL_CARD_ON : COL_BTN), 0);
            lv_obj_set_style_border_width(row, 1, 0);
            lv_obj_set_style_border_color(row, lv_color_hex(sel ? COL_ON : 0x2B3138), 0);
            lv_obj_set_style_text_color(d_audio_lbl[i],
                                        lv_color_hex(sel ? COL_ON : COL_TEXT), 0);
        }
    }
}

/* ---------------- 显示器详情 ---------------- */
static void dm_bright_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int v = lv_slider_get_value(d_mon_slider);
    char buf[16];

    snprintf(buf, sizeof(buf), "%d%%", v);
    if (d_mon_val) {
        lv_label_set_text(d_mon_val, buf);
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_slider_busy = false;
        s_mon_bright = v;
        s_mon_bright_until = tal_system_get_millisecond() + 5000;
        PR_NOTICE("ui: monitor brightness -> %d", v);
        pc_cmd_async("bright", v);
    } else {
        s_slider_busy = true;
    }
}

static void dm_monoff_cb(lv_event_t *e)
{
    (void)e;
    s_mon_on = false;
    pc_cmd_async("monoff", -1);
}

static void dm_monon_cb(lv_event_t *e)
{
    (void)e;
    s_mon_on = true;
    pc_cmd_async("monon", -1);
}

static void dm_dp1_cb(lv_event_t *e)
{
    (void)e;
    s_input_sel = MON_INPUT_DP1;
    s_input_sel_until = tal_system_get_millisecond() + 6000;
    detail_mon_refresh();                 /* 先切 UI */
    pc_cmd_async("input", MON_INPUT_DP1);
}

static void dm_hdmi1_cb(lv_event_t *e)
{
    (void)e;
    s_input_sel = MON_INPUT_HDMI1;
    s_input_sel_until = tal_system_get_millisecond() + 6000;
    detail_mon_refresh();                 /* 先切 UI */
    pc_cmd_async("input", MON_INPUT_HDMI1);
}

static void detail_mon_open(void)
{
    lv_obj_t *p = detail_shell("Monitor", 2);
    lv_obj_t *lbl;

    lbl = lv_label_create(p);
    lv_label_set_text(lbl, "BRIGHTNESS");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_DIM), 0);
    lv_obj_set_pos(lbl, 16, 56);

    d_mon_val = lv_label_create(p);
    lv_label_set_text(d_mon_val, "-");
    lv_obj_set_style_text_font(d_mon_val, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(d_mon_val, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_pos(d_mon_val, SCR_W - 90, 50);

    d_mon_slider = lv_slider_create(p);
    lv_obj_set_pos(d_mon_slider, 16, 84);
    lv_obj_set_size(d_mon_slider, SCR_W - 32, 24);
    lv_slider_set_range(d_mon_slider, 0, 100);
    lv_obj_add_event_cb(d_mon_slider, dm_bright_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(d_mon_slider, dm_bright_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(d_mon_slider, dm_bright_cb, LV_EVENT_PRESS_LOST, NULL);

    detail_button(p, "MON OFF", 12, 124, 144, 52, COL_BTN, dm_monoff_cb, NULL);
    detail_button(p, "MON ON", 164, 124, 144, 52, COL_BTN, dm_monon_cb, NULL);

    lbl = lv_label_create(p);
    lv_label_set_text(lbl, "INPUT");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_DIM), 0);
    lv_obj_set_pos(lbl, 16, 192);

    d_mon_cur = lv_label_create(p);
    lv_label_set_text(d_mon_cur, "-");
    lv_obj_set_style_text_font(d_mon_cur, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(d_mon_cur, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_pos(d_mon_cur, SCR_W - 110, 192);

    d_btn_dp1 = detail_button(p, "DP1", 12, 216, 144, 52, 0x1F3A5F, dm_dp1_cb, NULL);
    d_btn_hdmi1 = detail_button(p, "HDMI1", 164, 216, 144, 52, 0x1F3A5F, dm_hdmi1_cb, NULL);
}

static void detail_mon_refresh(void)
{
    uint32_t now = tal_system_get_millisecond();
    int br = (now < s_mon_bright_until) ? s_mon_bright : pc_bright_cached();
    int in = pc_input_cached();
    char buf[24];

    if (d_mon_slider && !s_slider_busy && br >= 0 && br <= 100) {
        if (lv_slider_get_value(d_mon_slider) != br) {
            lv_slider_set_value(d_mon_slider, br, LV_ANIM_OFF);
        }
        snprintf(buf, sizeof(buf), "%d%%", br);
        if (d_mon_val && strcmp(lv_label_get_text(d_mon_val), buf) != 0) {
            lv_label_set_text(d_mon_val, buf);
        }
    }
    if (d_mon_cur) {
        snprintf(buf, sizeof(buf), "input %d", in);
        if (strcmp(lv_label_get_text(d_mon_cur), buf) != 0) {
            lv_label_set_text(d_mon_cur, buf);
        }
    }
    if (s_input_sel >= 0 && tal_system_get_millisecond() < s_input_sel_until) {
        in = s_input_sel;                 /* 本地刚点过，先按本地的显示 */
    } else {
        s_input_sel = -1;
    }
    if (d_btn_dp1 && d_btn_hdmi1) {
        lv_obj_set_style_bg_color(d_btn_dp1, lv_color_hex(in == MON_INPUT_DP1 ? COL_ACCENT : 0x1F3A5F), 0);
        lv_obj_set_style_bg_color(d_btn_hdmi1, lv_color_hex(in == MON_INPUT_HDMI1 ? COL_ACCENT : 0x1F3A5F), 0);
    }
}

static void settings_add_row_head(const char *title, const char *btn_text,
                                  lv_event_cb_t btn_cb, lv_obj_t **lbl_out,
                                  bool add_switch, bool sw_checked)
{
    lv_obj_t *row = lv_obj_create(s_content);
    lv_obj_t *lbl;

    lv_obj_set_size(row, SCR_W - 24, 44);
    panel_style(row, COL_PANEL, LV_OPA_90);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_pad_all(row, 6, 0);

    lbl = lv_label_create(row);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    if (add_switch) {
        lv_obj_t *sw = lv_switch_create(row);
        lv_obj_set_size(sw, 44, 24);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
        if (sw_checked) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
        s_auto_sw = sw;
        lv_obj_add_event_cb(sw, auto_sw_cb, LV_EVENT_VALUE_CHANGED, NULL);
    } else if (btn_cb) {
        lv_obj_t *btn = lv_button_create(row);
        lv_obj_set_size(btn, 72, 30);
        lv_obj_align(btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
        lv_obj_add_event_cb(btn, btn_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t *bl = lv_label_create(btn);
        lv_label_set_text(bl, btn_text);
        lv_obj_set_style_text_font(bl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(bl, lv_color_hex(COL_ACCENT), 0);
        lv_obj_center(bl);
        if (lbl_out) {
            *lbl_out = bl;
        }
    }
}

static void settings_build(lv_obj_t *parent)
{
    int i;
    lv_obj_t *info;
    char buf[96];
    char tmo[16];

    snprintf(buf, sizeof(buf), "HA %s:%d  dev %d", "192.168.1.100", 8123, s_snap_n);
    info = lv_label_create(parent);
    lv_label_set_text(info, buf);
    lv_obj_set_style_text_font(info, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(info, lv_color_hex(COL_DIM), 0);
    lv_obj_set_width(info, SCR_W - 24);

    /* --- 睡眠设置 --- */
    settings_add_row_head("Sleep screen now", "SLEEP", sleep_btn_cb, NULL, false, false);
    settings_add_row_head("Auto sleep", NULL, NULL, NULL, true, s_auto_sleep);

    /* 板载 LED 开关 */
    {
        lv_obj_t *row = lv_obj_create(s_content);
        lv_obj_t *lbl;
        lv_obj_t *sw;

        lv_obj_set_size(row, SCR_W - 24, 44);
        panel_style(row, COL_PANEL, LV_OPA_90);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_pad_all(row, 6, 0);

        lbl = lv_label_create(row);
        lv_label_set_text(lbl, "Onboard LED");
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        sw = lv_switch_create(row);
        lv_obj_set_size(sw, 44, 24);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
        if (s_led_on) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
        s_led_sw = sw;
        lv_obj_add_event_cb(sw, led_sw_cb, LV_EVENT_VALUE_CHANGED, NULL);
    }

    if (s_auto_sleep_ms >= 60000) {
        snprintf(tmo, sizeof(tmo), "%umin", (unsigned)(s_auto_sleep_ms / 60000));
    } else {
        snprintf(tmo, sizeof(tmo), "%us", (unsigned)(s_auto_sleep_ms / 1000));
    }
    s_tmo_btn_lbl = NULL;
    settings_add_row_head("Sleep after", tmo, tmo_btn_cb, &s_tmo_btn_lbl, false, false);

    for (i = 0; i < s_snap_n; i++) {
        lv_obj_t *row;
        lv_obj_t *lbl;
        lv_obj_t *sw;

        row = lv_obj_create(parent);
        lv_obj_set_size(row, SCR_W - 24, 40);
        panel_style(row, COL_CARD, LV_OPA_90);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 6, 0);

        lbl = lv_label_create(row);
        lv_label_set_text(lbl, display_name(&s_snap[i]));
        lv_obj_set_style_text_font(lbl, name_font(display_name(&s_snap[i]), false), 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        sw = lv_switch_create(row);
        lv_obj_set_size(sw, 44, 24);
        lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
        if (s_visible[i]) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        }
        lv_obj_add_event_cb(sw, visible_switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
    }
}

/* ------------------------------------------------------------------ */
/* 内容刷新                                                            */
/* ------------------------------------------------------------------ */
static bool tab_match(const ha_entity_t *e)
{
    switch (s_tab) {
    case TAB_HOME:
        return (e->kind == HA_KIND_LIGHT) || (e->kind == HA_KIND_SWITCH) ||
               (e->kind == HA_KIND_SCENE);
    default:
        return false;
    }
}

/* ---------------- 编辑模式：网格布局 + 拖动排序 ---------------- */
static void home_relayout(void)
{
    int i;

    if (!s_content || !s_edit_mode) {
        return;
    }
    lv_obj_set_layout(s_content, LV_LAYOUT_NONE);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);
    for (i = 0; i < s_slot_n && i < SLOT_MAX; i++) {
        lv_obj_t *c = s_home_cards[i];
        if (!c) {
            continue;
        }
        lv_obj_set_pos(c, 8 + (i % EDIT_COLS) * (CARD_W + CARD_GAP),
                       8 + (i / EDIT_COLS) * (CARD_H + CARD_GAP));
    }
}

static void home_drop(lv_obj_t *card)
{
    int i;
    int idx = -1;
    int drop;
    int col;
    int row;

    for (i = 0; i < s_slot_n; i++) {
        if (s_home_cards[i] == card) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return;
    }
    col = (lv_obj_get_x(card) - 8 + (CARD_W + CARD_GAP) / 2) / (CARD_W + CARD_GAP);
    row = (lv_obj_get_y(card) - 8 + (CARD_H + CARD_GAP) / 2) / (CARD_H + CARD_GAP);
    if (col < 0) {
        col = 0;
    }
    if (col > EDIT_COLS - 1) {
        col = EDIT_COLS - 1;
    }
    if (row < 0) {
        row = 0;
    }
    drop = row * EDIT_COLS + col;
    if (drop > s_slot_n - 1) {
        drop = s_slot_n - 1;
    }

    if (drop != idx) {
        int slot = s_slots[idx];
        char tok[HA_ID_LEN];
        lv_obj_t *moved = s_home_cards[idx];

        memcpy(tok, s_slot_tok[idx], sizeof(tok));
        if (drop > idx) {
            for (i = idx; i < drop; i++) {
                s_slots[i] = s_slots[i + 1];
                memcpy(s_slot_tok[i], s_slot_tok[i + 1], HA_ID_LEN);
                s_home_cards[i] = s_home_cards[i + 1];
            }
        } else {
            for (i = idx; i > drop; i--) {
                s_slots[i] = s_slots[i - 1];
                memcpy(s_slot_tok[i], s_slot_tok[i - 1], HA_ID_LEN);
                s_home_cards[i] = s_home_cards[i - 1];
            }
        }
        s_slots[drop] = slot;
        memcpy(s_slot_tok[drop], tok, sizeof(tok));
        s_home_cards[drop] = moved;
        order_save();
    }
    home_relayout();
}

static void home_drag_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *card = lv_event_get_current_target(e);
    lv_indev_t *ind;
    lv_point_t p;

    if (!s_edit_mode) {
        return;
    }
    ind = lv_indev_active();
    if (!ind) {
        return;
    }
    lv_indev_get_point(ind, &p);

    if (code == LV_EVENT_PRESSED) {
        s_drag_obj = card;
        s_drag_last = p;
        lv_obj_move_foreground(card);
        /* 拖动期间禁止容器滚动，否则手势会被父级吃掉 */
        lv_obj_remove_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);
    } else if (code == LV_EVENT_PRESSING) {
        if (s_drag_obj == card) {
            int nx = lv_obj_get_x(card) + (p.x - s_drag_last.x);
            int ny = lv_obj_get_y(card) + (p.y - s_drag_last.y);
            int max_x = 8 + (EDIT_COLS - 1) * (CARD_W + CARD_GAP);

            if (nx < 8) {
                nx = 8;
            }
            if (nx > max_x) {
                nx = max_x;
            }
            if (ny < 8) {
                ny = 8;
            }
            lv_obj_set_pos(card, nx, ny);
            s_drag_last = p;
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_drag_obj == card) {
            s_drag_obj = NULL;
            lv_obj_add_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_scroll_dir(s_content, LV_DIR_VER);
            lv_obj_update_layout(s_content);
            home_drop(card);
        }
    }
}

static void edit_toggle_cb(lv_event_t *e)
{
    (void)e;
    s_edit_mode = !s_edit_mode;
    PR_NOTICE("ui: edit mode %d", s_edit_mode);
    if (s_edit_lbl) {
        lv_label_set_text(s_edit_lbl, s_edit_mode ? "DONE" : "EDIT");
    }
    content_rebuild();
}

static void content_rebuild(void)
{
    int i;

    if (!s_content) {
        return;
    }
    lv_obj_clean(s_content);
    s_card_n = 0;
    memset(s_cards, 0, sizeof(s_cards));

    if (s_tab == TAB_SETTINGS) {
        s_slot_n = 0;
        settings_build(s_content);
        return;
    }

    /* 1) 候选：可见实体 + PC + Monitor */
    {
        int cand[SLOT_MAX];
        char cand_tok[SLOT_MAX][HA_ID_LEN];
        int cand_n = 0;

        for (i = 0; i < s_snap_n && cand_n < SLOT_MAX - 2; i++) {
            if (!tab_match(&s_snap[i]) || !s_visible[i]) {
                continue;
            }
            cand[cand_n] = i;
            strncpy(cand_tok[cand_n], s_snap[i].entity_id, HA_ID_LEN - 1);
            cand_tok[cand_n][HA_ID_LEN - 1] = '\0';
            cand_n++;
        }
        cand[cand_n] = -1;
        strcpy(cand_tok[cand_n], "PC");
        cand_n++;
        cand[cand_n] = -2;
        strcpy(cand_tok[cand_n], "MON");
        cand_n++;

        /* 2) 按持久化顺序排序 */
        if (s_order_n > 0) {
            int used[SLOT_MAX] = {0};
            int oi;

            s_slot_n = 0;
            for (oi = 0; oi < s_order_n; oi++) {
                for (i = 0; i < cand_n; i++) {
                    if (!used[i] && strcmp(cand_tok[i], s_order[oi]) == 0) {
                        s_slots[s_slot_n] = cand[i];
                        memcpy(s_slot_tok[s_slot_n], cand_tok[i], HA_ID_LEN);
                        s_slot_n++;
                        used[i] = 1;
                        break;
                    }
                }
            }
            for (i = 0; i < cand_n; i++) {
                if (!used[i]) {
                    s_slots[s_slot_n] = cand[i];
                    memcpy(s_slot_tok[s_slot_n], cand_tok[i], HA_ID_LEN);
                    s_slot_n++;
                }
            }
        } else {
            for (i = 0; i < cand_n; i++) {
                s_slots[i] = cand[i];
                memcpy(s_slot_tok[i], cand_tok[i], HA_ID_LEN);
            }
            s_slot_n = cand_n;
        }
    }

    /* 3) 编辑模式用绝对网格，平时用 flex 自动排列 */
    if (s_edit_mode) {
        lv_obj_set_layout(s_content, LV_LAYOUT_NONE);
    } else {
        lv_obj_set_layout(s_content, LV_LAYOUT_FLEX);
        lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_ROW_WRAP);
    }

    /* 4) 创建卡片 */
    {
        int n;
        for (n = 0; n < s_slot_n; n++) {
            lv_obj_t *card = NULL;
            int ent = s_slots[n];

            if (ent >= 0) {
                card_build(s_card_n, ent, s_content);
                s_card_ent[s_card_n] = ent;
                update_card(s_card_n);
                card = s_cards[s_card_n].card;
                s_card_n++;
            } else if (ent == -1) {
                card = pc_card_create(s_content, "PC", pc_card_tap_cb, pc_card_lp_cb,
                                      &s_pc_state, &s_pc_bar);
                s_pc_card = card;
            } else {
                card = pc_card_create(s_content, "Monitor", mon_card_tap_cb, mon_card_lp_cb,
                                      &s_mon_state, &s_mon_bar);
                s_mon_card = card;
            }
            s_home_cards[n] = card;
            if (card) {
                lv_obj_add_event_cb(card, home_drag_cb, LV_EVENT_PRESSED, NULL);
                lv_obj_add_event_cb(card, home_drag_cb, LV_EVENT_PRESSING, NULL);
                lv_obj_add_event_cb(card, home_drag_cb, LV_EVENT_RELEASED, NULL);
                lv_obj_add_event_cb(card, home_drag_cb, LV_EVENT_PRESS_LOST, NULL);
            }
        }
    }

    if (s_edit_mode) {
        home_relayout();
    }
}

static void tab_style_update(void)
{
    int i;
    for (i = 0; i < TAB_MAX; i++) {
        if (!s_tab_btn[i]) {
            continue;
        }
        lv_obj_set_style_bg_color(s_tab_btn[i],
                                  lv_color_hex(i == (int)s_tab ? COL_ACCENT : COL_BTN), 0);
        lv_obj_set_style_bg_opa(s_tab_btn[i], i == (int)s_tab ? LV_OPA_COVER : LV_OPA_70, 0);
    }
}

static void content_fade_in(void)
{
    if (!s_content) {
        return;
    }
    lv_obj_set_style_opa(s_content, LV_OPA_TRANSP, 0);
    anim_to(s_content, obj_opa_anim_cb, 0, (int32_t)LV_OPA_COVER, 180,
            lv_anim_path_ease_out, NULL);
}

static void tab_click_cb(lv_event_t *e)
{
    int t = (int)(intptr_t)lv_event_get_user_data(e);
    if (t < 0 || t >= TAB_MAX) {
        return;
    }
    s_tab = (ui_tab_t)t;
    tab_style_update();
    content_rebuild();
    content_fade_in();
}

/* ------------------------------------------------------------------ */
/* 详情页                                                             */
/* ------------------------------------------------------------------ */
static void detail_refresh(void)
{
    const ha_entity_t *e;
    char buf[32];

    if (s_detail_idx < 0 || s_detail_idx >= s_snap_n) {
        return;
    }
    e = &s_snap[s_detail_idx];

    if (d_title) {
        const char *nm = display_name(e);
        if (strcmp(lv_label_get_text(d_title), nm) != 0) {
            lv_label_set_text(d_title, nm);
            lv_obj_set_style_text_font(d_title, name_font(nm, true), 0);
        }
    }
    if (d_power) {
        lv_obj_set_style_bg_color(d_power, lv_color_hex(e->on ? COL_CARD_ON : COL_PANEL), 0);
        lv_obj_set_style_border_color(d_power, lv_color_hex(e->on ? COL_ON : 0x2B3138), 0);
    }
    if (d_power_lbl) {
        lv_label_set_text(d_power_lbl, e->on ? "ON" : "OFF");
        lv_obj_set_style_text_color(d_power_lbl, lv_color_hex(e->on ? 0xFFFFFF : 0x9AA5B1), 0);
    }
    if (d_bright_slider && !s_slider_busy) {
        lv_slider_set_value(d_bright_slider, e->brightness, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "%d%%", e->brightness * 100 / 255);
        if (d_bright_val) {
            lv_label_set_text(d_bright_val, buf);
        }
    }
    if (d_ct_slider && !s_slider_busy && e->support_ct) {
        int v = e->ct_kelvin ? e->ct_kelvin : e->ct_min;
        lv_slider_set_value(d_ct_slider, v, LV_ANIM_OFF);
        snprintf(buf, sizeof(buf), "%dK", v);
        if (d_ct_val) {
            lv_label_set_text(d_ct_val, buf);
        }
    }
}

static void slide_in_ready(lv_anim_t *a)
{
    (void)a;
    s_sheet_anim = false;
    if (s_detail) {
        lv_obj_set_y(s_detail, 0);
    }
}

static void sheet_out_ready(lv_anim_t *a)
{
    lv_obj_t *o = (lv_obj_t *)a->var;

    if (s_closing == o) {
        s_closing = NULL;
    }
    lv_obj_delete(o);

    /* 必须复位，否则界面刷新会永久停摆（倒计时/状态都不再更新） */
    s_sheet_anim = false;
}

static void dim_out_ready(lv_anim_t *a)
{
    lv_obj_t *o = (lv_obj_t *)a->var;

    if (s_closing_dim == o) {
        s_closing_dim = NULL;
    }
    lv_obj_delete(o);
    s_sheet_anim = false;
}

static void detail_close_cb(lv_event_t *e)
{
    lv_obj_t *sheet = s_detail;
    lv_obj_t *dim = s_dim;

    (void)e;
    if (!sheet) {
        return;
    }

    /* 先摘引用，避免定时器继续刷新已失效控件 */
    s_detail = NULL;
    s_dim = NULL;
    s_detail_idx = -1;
    d_title = NULL;
    d_power = NULL;
    d_power_lbl = NULL;
    d_bright_slider = NULL;
    d_bright_val = NULL;
    d_ct_slider = NULL;
    d_ct_val = NULL;

    s_sheet_anim = true;
    s_closing = sheet;
    anim_to(sheet, slide_anim_cb, 0, SCR_H, 200, lv_anim_path_ease_in, sheet_out_ready);

    if (dim) {
        lv_obj_delete(dim);
    }
    (void)dim_out_ready;
}

static void detail_power_cb(lv_event_t *e)
{
    ha_entity_t *it;
    bool target;

    (void)e;
    if (s_detail_idx < 0 || s_detail_idx >= s_snap_n) {
        return;
    }
    it = &s_snap[s_detail_idx];
    target = !it->on;
    PR_NOTICE("ui: detail toggle %s -> %d", it->entity_id, target);
    ha_set_power(it->entity_id, target);
    opt_set_power(s_detail_idx, target);
    it->on = target;
    detail_refresh();
}

static void bright_slider_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int v = lv_slider_get_value(d_bright_slider);
    char buf[16];

    snprintf(buf, sizeof(buf), "%d%%", v * 100 / 255);
    if (d_bright_val) {
        lv_label_set_text(d_bright_val, buf);
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_slider_busy = false;
        if (s_detail_idx >= 0 && s_detail_idx < s_snap_n) {
            PR_NOTICE("ui: set brightness %s = %d", s_snap[s_detail_idx].entity_id, v);
            ha_set_brightness(s_snap[s_detail_idx].entity_id, (uint8_t)v);
            s_snap[s_detail_idx].brightness = (uint8_t)v;
            s_opt[s_detail_idx].has_bright = true;
            s_opt[s_detail_idx].bright = (uint8_t)v;
            s_opt[s_detail_idx].until = tal_system_get_millisecond() + OPT_HOLD_MS;
        }
    } else {
        s_slider_busy = true;
    }
}

static void ct_slider_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int v = lv_slider_get_value(d_ct_slider);
    char buf[16];

    snprintf(buf, sizeof(buf), "%dK", v);
    if (d_ct_val) {
        lv_label_set_text(d_ct_val, buf);
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_slider_busy = false;
        if (s_detail_idx >= 0 && s_detail_idx < s_snap_n) {
            PR_NOTICE("ui: set ct %s = %d", s_snap[s_detail_idx].entity_id, v);
            ha_set_ct(s_snap[s_detail_idx].entity_id, (uint16_t)v);
            s_snap[s_detail_idx].ct_kelvin = (uint16_t)v;
            s_opt[s_detail_idx].has_ct = true;
            s_opt[s_detail_idx].ct = (uint16_t)v;
            s_opt[s_detail_idx].until = tal_system_get_millisecond() + OPT_HOLD_MS;
        }
    } else {
        s_slider_busy = true;
    }
}

static void rgb_btn_cb(lv_event_t *e)
{
    uint32_t rgb = (uint32_t)(uintptr_t)lv_event_get_user_data(e);

    if (s_detail_idx < 0 || s_detail_idx >= s_snap_n) {
        return;
    }
    PR_NOTICE("ui: set rgb %s = %06x", s_snap[s_detail_idx].entity_id, (unsigned)rgb);
    ha_set_rgb(s_snap[s_detail_idx].entity_id,
               (uint8_t)((rgb >> 16) & 0xFF),
               (uint8_t)((rgb >> 8) & 0xFF),
               (uint8_t)(rgb & 0xFF));
}

static void detail_open(int ent_idx)
{
    const ha_entity_t *e;
    lv_obj_t *title;
    lv_obj_t *close_btn;
    lv_obj_t *lbl;
    int y = 132;

    if (ent_idx < 0 || ent_idx >= s_snap_n) {
        return;
    }
    e = &s_snap[ent_idx];
    if (!e->available) {
        PR_NOTICE("ui: %s offline, detail skipped", e->entity_id);
        return;
    }

    if (s_closing) {
        lv_anim_delete(s_closing, NULL);
        lv_obj_delete(s_closing);
        s_closing = NULL;
    }
    if (s_detail) {
        lv_obj_delete(s_detail);
        s_detail = NULL;
    }

    s_detail_idx = ent_idx;
    s_slider_busy = false;
    d_bright_slider = NULL;
    d_ct_slider = NULL;
    d_bright_val = NULL;
    d_ct_val = NULL;
    d_title = NULL;
    d_power = NULL;
    d_power_lbl = NULL;

    /* 全屏容器（单层绝对坐标；不要 flex / 不要可滚动容器） */
    s_detail = lv_obj_create(s_scr);
    lv_obj_set_size(s_detail, SCR_W, SCR_H);
    lv_obj_set_pos(s_detail, 0, SCR_H);          /* 先放到屏幕下方外 */
    lv_obj_set_style_bg_color(s_detail, lv_color_hex(COL_SHEET), 0);
    lv_obj_set_style_bg_opa(s_detail, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_detail, 0, 0);
    lv_obj_set_style_border_width(s_detail, 0, 0);
    lv_obj_set_style_pad_all(s_detail, 0, 0);
    lv_obj_remove_flag(s_detail, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题 */
    title = lv_label_create(s_detail);
    lv_obj_set_width(title, SCR_W - 76);
    lv_obj_set_height(title, 34);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(title, name_font(display_name(e), true), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(title, display_name(e));
    lv_obj_set_pos(title, 16, 10);
    d_title = title;

    /* 关闭 */
    close_btn = lv_button_create(s_detail);
    lv_obj_set_size(close_btn, 34, 34);
    lv_obj_set_pos(close_btn, SCR_W - 46, 6);
    lv_obj_set_style_radius(close_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(close_btn, lv_color_hex(COL_BTN), 0);
    lv_obj_add_event_cb(close_btn, detail_close_cb, LV_EVENT_CLICKED, NULL);
    lbl = lv_label_create(close_btn);
    lv_label_set_text(lbl, "X");
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(lbl);

    /* 电源卡片 */
    d_power = lv_button_create(s_detail);
    lv_obj_set_size(d_power, SCR_W - 20, 72);
    lv_obj_set_pos(d_power, 10, 52);
    lv_obj_set_style_radius(d_power, 18, 0);
    lv_obj_set_style_bg_color(d_power, lv_color_hex(e->on ? COL_CARD_ON : COL_PANEL), 0);
    lv_obj_set_style_bg_opa(d_power, LV_OPA_90, 0);
    lv_obj_set_style_border_width(d_power, 1, 0);
    lv_obj_set_style_border_color(d_power, lv_color_hex(e->on ? COL_ON : 0x2B3138), 0);
    lv_obj_set_style_shadow_width(d_power, 0, 0);
    lv_obj_add_event_cb(d_power, detail_power_cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(d_power);
    lv_label_set_text(lbl, "POWER");
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xB9C4CE), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 12);

    d_power_lbl = lv_label_create(d_power);
    lv_label_set_text(d_power_lbl, e->on ? "ON" : "OFF");
    lv_obj_set_style_text_font(d_power_lbl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(d_power_lbl, lv_color_hex(e->on ? 0xFFFFFF : 0x9AA5B1), 0);
    lv_obj_align(d_power_lbl, LV_ALIGN_TOP_MID, 0, 30);

    /* 亮度 */
    if (e->kind == HA_KIND_LIGHT) {
        mk_panel(s_detail, 10, y, SCR_W - 20, 92);

        lbl = lv_label_create(s_detail);
        lv_label_set_text(lbl, "BRIGHTNESS");
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_DIM), 0);
        lv_obj_set_pos(lbl, 26, y + 11);

        d_bright_val = lv_label_create(s_detail);
        lv_label_set_text(d_bright_val, "-");
        lv_obj_set_style_text_font(d_bright_val, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(d_bright_val, lv_color_hex(COL_ACCENT), 0);
        lv_obj_set_pos(d_bright_val, SCR_W - 100, y + 5);

        d_bright_slider = mk_grad_slider(s_detail, 26, y + 48, SCR_W - 52, 0x2A2F36, 0xFFE0B2);
        lv_slider_set_range(d_bright_slider, 1, 255);
        lv_obj_add_event_cb(d_bright_slider, bright_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
        lv_obj_add_event_cb(d_bright_slider, bright_slider_cb, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(d_bright_slider, bright_slider_cb, LV_EVENT_PRESS_LOST, NULL);
        y += 92 + 8;

        /* 色温 */
        if (e->support_ct) {
            mk_panel(s_detail, 10, y, SCR_W - 20, 92);

            lbl = lv_label_create(s_detail);
            lv_label_set_text(lbl, "COLOR TEMP");
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
            lv_obj_set_style_text_color(lbl, lv_color_hex(COL_DIM), 0);
            lv_obj_set_pos(lbl, 26, y + 11);

            d_ct_val = lv_label_create(s_detail);
            lv_label_set_text(d_ct_val, "-");
            lv_obj_set_style_text_font(d_ct_val, &lv_font_montserrat_20, 0);
            lv_obj_set_style_text_color(d_ct_val, lv_color_hex(COL_ACCENT), 0);
            lv_obj_set_pos(d_ct_val, SCR_W - 100, y + 5);

            d_ct_slider = mk_grad_slider(s_detail, 26, y + 48, SCR_W - 52, 0xFFB46B, 0xBFD9FF);
            lv_slider_set_range(d_ct_slider, e->ct_min, e->ct_max);
            lv_obj_add_event_cb(d_ct_slider, ct_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
            lv_obj_add_event_cb(d_ct_slider, ct_slider_cb, LV_EVENT_RELEASED, NULL);
            lv_obj_add_event_cb(d_ct_slider, ct_slider_cb, LV_EVENT_PRESS_LOST, NULL);
            y += 92 + 8;
        }
    }

    /* 颜色预设 */
    if (e->support_rgb) {
        static const uint32_t presets[6] = {0xFF3B30, 0xFF9500, 0xFFD60A, 0x30D158, 0x0A84FF, 0xB055F5};
        int i;

        mk_panel(s_detail, 10, y, SCR_W - 20, 92);

        lbl = lv_label_create(s_detail);
        lv_label_set_text(lbl, "COLOR PRESET");
        lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(COL_DIM), 0);
        lv_obj_set_pos(lbl, 26, y + 11);

        for (i = 0; i < 6; i++) {
            lv_obj_t *b = lv_button_create(s_detail);
            lv_obj_set_size(b, 38, 38);
            lv_obj_set_pos(b, 26 + i * 45, y + 42);
            lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(presets[i]), 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_add_event_cb(b, rgb_btn_cb, LV_EVENT_CLICKED, (void *)(intptr_t)presets[i]);
        }
    }

    detail_refresh();

    /* 自下而上滑入（位置量化，减少全屏重绘次数） */
    s_sheet_anim = true;
    anim_to(s_detail, slide_anim_cb, SCR_H, 0, 260, lv_anim_path_ease_out, slide_in_ready);

    PR_NOTICE("ui: detail open %s", e->entity_id);
}

/* ------------------------------------------------------------------ */
/* 定时刷新（LVGL 线程内）                                             */
/* ------------------------------------------------------------------ */
static void ui_tick(lv_timer_t *t)
{
    int i;
    int card;
    static uint32_t last_hb = 0;

    (void)t;

    if (tal_system_get_millisecond() - last_hb > 5000) {
        last_hb = tal_system_get_millisecond();
        PR_NOTICE("ui: hb detail=%d cards=%d heap=%d psram=%d", s_detail ? 1 : 0, s_card_n,
                  (int)tal_system_get_free_heap_size(), (int)tal_psram_get_free_heap_size());
    }

    /* 睡眠中：只保留唤醒逻辑，不做任何刷新（省电、省 CPU） */
    if (s_sleep) {
        return;
    }

    /* 自动息屏 */
    if (s_auto_sleep &&
        (tal_system_get_millisecond() - s_last_activity > s_auto_sleep_ms)) {
        sleep_enter();
        return;
    }

    if (s_status_lbl && strcmp(lv_label_get_text(s_status_lbl), s_status_buf) != 0) {
        lv_label_set_text(s_status_lbl, s_status_buf);
    }
    if (s_clock_lbl) {
        char t[12];
        ha_client_get_clock(t, sizeof(t));
        if (strcmp(lv_label_get_text(s_clock_lbl), t) != 0) {
            lv_label_set_text(s_clock_lbl, t);
        }
        lv_obj_set_style_text_color(s_clock_lbl,
                                    lv_color_hex(ha_client_last_ok() ? COL_TEXT : COL_DIM), 0);
    }

    s_snap_n = ha_client_snapshot(s_snap, HA_MAX_ENTITIES);
    opt_apply();

    if (s_snap_n > 0) {
        if (!s_visibility_init) {
            /* 首次（KV 里没有隐藏名单）：默认只显示在线设备 */
            if (!s_hidden_loaded) {
                for (i = 0; i < s_snap_n; i++) {
                    s_visible[i] = s_snap[i].available;
                }
            } else {
                for (i = 0; i < s_snap_n; i++) {
                    s_visible[i] = !hidden_has(s_snap[i].entity_id);
                }
            }
            s_visibility_init = true;
            content_rebuild();
        } else if (s_hidden_loaded) {
            /* 有保存过名单：按名单校正，新出现的设备默认可见 */
            for (i = 0; i < s_snap_n; i++) {
                s_visible[i] = !hidden_has(s_snap[i].entity_id);
            }
        }
    }

    if (s_sheet_anim) {
        return;
    }
    if (s_detail) {
        if (s_detail_kind == 1) {
            detail_pc_refresh();
        } else if (s_detail_kind == 2) {
            detail_mon_refresh();
        } else if (s_detail_kind == 3) {
            detail_audio_refresh();
        } else if (s_detail_idx >= 0) {
            detail_refresh();
        }
        return;
    }
    if (s_tab == TAB_SETTINGS) {
        return;
    }
    if (s_tab == TAB_HOME) {
        pc_cards_refresh();
    }

    {
        int expect = 0;
        for (i = 0; i < s_snap_n; i++) {
            if (tab_match(&s_snap[i]) && s_visible[i]) {
                expect++;
            }
        }
        if (expect != s_card_n) {
            content_rebuild();
            return;
        }
    }

    card = 0;
    for (i = 0; i < s_snap_n && card < s_card_n; i++) {
        if (!tab_match(&s_snap[i]) || !s_visible[i]) {
            continue;
        }
        update_card(card);
        card++;
    }

    /* 诊断日志：每 5 秒打印一次卡片对应的实体真实状态 */
    {
        static uint32_t last_dbg = 0;
        if (tal_system_get_millisecond() - last_dbg > 5000) {
            last_dbg = tal_system_get_millisecond();
            for (i = 0; i < s_card_n && i < 3; i++) {
                int ei = s_card_ent[i];
                PR_NOTICE("dbg card%d idx=%d %s on=%d avail=%d",
                          i, ei, s_snap[ei].entity_id, s_snap[ei].on, s_snap[ei].available);
            }
            PR_NOTICE("dbg snap_n=%d card_n=%d opt0.until=%u now=%u",
                      s_snap_n, s_card_n, (unsigned)s_opt[0].until,
                      (unsigned)tal_system_get_millisecond());
        }
    }
}

/* ------------------------------------------------------------------ */
/* 初始化                                                              */
/* ------------------------------------------------------------------ */
static lv_obj_t *make_tab_btn(lv_obj_t *parent, const char *text, int idx, int x)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_t *lbl;

    lv_obj_set_size(btn, 74, 52);
    lv_obj_set_pos(btn, x, 12);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, tab_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);

    lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(lbl);
    return btn;
}

OPERATE_RET ui_init(void)
{
    lv_obj_t *bg;
    lv_obj_t *header;
    lv_obj_t *title;
    lv_obj_t *tabbar;
    int i;

    for (i = 0; i < HA_MAX_ENTITIES; i++) {
        s_visible[i] = true;
    }

    s_scr = lv_screen_active();
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 背景图 */
    bg = lv_image_create(s_scr);
    lv_image_set_src(bg, &bg_image);
    lv_obj_set_pos(bg, 0, 0);
    lv_obj_remove_flag(bg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(bg, LV_OBJ_FLAG_CLICKABLE);

    /* 顶栏 */
    header = lv_obj_create(s_scr);
    lv_obj_set_size(header, SCR_W, HEADER_H);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_bg_color(header, lv_color_hex(0x10151B), 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_80, 0);
    lv_obj_set_style_radius(header, 0, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 4, 0);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    title = lv_label_create(header);
    lv_label_set_text(title, "HA Panel");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 4, 0);

    s_clock_lbl = lv_label_create(header);
    lv_label_set_text(s_clock_lbl, "--:--");
    lv_obj_set_style_text_font(s_clock_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_clock_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(s_clock_lbl, LV_ALIGN_CENTER, 26, 0);

    s_edit_btn = lv_button_create(header);
    lv_obj_set_size(s_edit_btn, 58, 26);
    lv_obj_align(s_edit_btn, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_set_style_radius(s_edit_btn, 8, 0);
    lv_obj_set_style_bg_color(s_edit_btn, lv_color_hex(COL_BTN), 0);
    lv_obj_set_style_shadow_width(s_edit_btn, 0, 0);
    lv_obj_add_event_cb(s_edit_btn, edit_toggle_cb, LV_EVENT_CLICKED, NULL);
    s_edit_lbl = lv_label_create(s_edit_btn);
    lv_label_set_text(s_edit_lbl, "EDIT");
    lv_obj_set_style_text_font(s_edit_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_edit_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(s_edit_lbl);

    /* 状态不单独显示，用时钟颜色表达（绿=在线，灰=离线） */
    s_status_lbl = NULL;

    /* 内容区 */
    s_content = lv_obj_create(s_scr);
    lv_obj_set_size(s_content, SCR_W, CONTENT_H);
    lv_obj_set_pos(s_content, 0, HEADER_H);
    lv_obj_set_scroll_dir(s_content, LV_DIR_VER);   /* 只纵向滚动，禁止左右滑 */
    lv_obj_set_style_bg_opa(s_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 8, 0);
    lv_obj_set_style_pad_row(s_content, 8, 0);
    lv_obj_set_style_pad_column(s_content, 8, 0);
    lv_obj_set_flex_flow(s_content, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_add_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);

    /* 底部导航（背景透明） */
    tabbar = lv_obj_create(s_scr);
    lv_obj_set_size(tabbar, SCR_W, TABBAR_H);
    lv_obj_set_pos(tabbar, 0, SCR_H - TABBAR_H);
    lv_obj_set_style_bg_opa(tabbar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(tabbar, 0, 0);
    lv_obj_set_style_border_width(tabbar, 0, 0);
    lv_obj_set_style_pad_all(tabbar, 0, 0);
    lv_obj_remove_flag(tabbar, LV_OBJ_FLAG_SCROLLABLE);

    s_tab_btn[TAB_HOME] = make_tab_btn(tabbar, "Home", TAB_HOME, 52);
    s_tab_btn[TAB_SETTINGS] = make_tab_btn(tabbar, "Setup", TAB_SETTINGS, 194);

    tab_style_update();
    content_rebuild();

    /* 找到 pointer 类型的 indev，记住它的读取定时器（睡眠时降频用） */
    {
        lv_indev_t *ind = lv_indev_get_next(NULL);
        while (ind) {
            if (lv_indev_get_type(ind) == LV_INDEV_TYPE_POINTER) {
                s_indev_rt = (lv_obj_t *)lv_indev_get_read_timer(ind);
                break;
            }
            ind = lv_indev_get_next(ind);
        }
    }

    led_identify();
    led_cfg_load();
    hidden_load();
    order_load();
    sleep_cfg_load();

    lv_obj_add_event_cb(s_scr, activity_event_cb, LV_EVENT_PRESSED, NULL);
    s_last_activity = tal_system_get_millisecond();

    lv_timer_create(ui_tick, 500, NULL);
    PR_NOTICE("ui: init done (%dx%d) build=2025-12-05-C", SCR_W, SCR_H);
    return OPRT_OK;
}

void ui_set_status(const char *text)
{
    if (!text) {
        return;
    }
    strncpy(s_status_buf, text, sizeof(s_status_buf) - 1);
    s_status_buf[sizeof(s_status_buf) - 1] = '\0';
}