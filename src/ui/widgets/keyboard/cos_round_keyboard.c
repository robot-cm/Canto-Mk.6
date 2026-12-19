/*
 * cos_round_keyboard.c — 圆形屏半圆键盘
 *
 * 适配 240x240 圆屏, 键盘占屏幕下半部分半圆:
 *   - 键区为半圆内嵌矩形(不铺满半圆), 4 行 x 5 列
 *   - 键区**顶部**一个翻页按钮(查看 QWERTY/符号 的多页), 点击循环:
 *     最后一页再点回到第一页, 单页模式(数字)时置灰
 *   - 键区右侧是输入法切换键(英文→符号→数字 循环)
 *   - 控制行提供 ◀/▶ 光标移动, 可移动到已有文本中间再插入或修改
 *   - 支持 EN(两页) / SYM(三页) / NUM(单页) 三种输入法
 *
 * 布局演进: 翻页原为键区左右两侧各一个 18x18 箭头(§_ARROW_L_X/_ARROW_R_X)。
 * 圆屏两侧弧线处可用宽度本就很窄, 两个小箭头既难按又破坏对称; 现合并为
 * 顶部居中的单个按钮, 并附带"第 N/M 页"提示, 状态一目了然。
 */

#include "cos_round_keyboard.h"

#include "cos_theme.h"
#include "cos_font.h"
#include "cos_mem.h"
#include "cos_log.h"

#include <string.h>
#include <stdio.h>

#define COS_LOG_TAG "RoundKB"

/* ── 布局常量(240x240 圆屏, 键盘占下半圆 y=120~240) ──
 *
 * 纵向分配(根容器高 120, 贴底):
 *   y  4.. 20   顶部翻页按钮(高 16, 居中, 水平 64 宽)
 *   y 22..110   键区矩形 148x88 (下移 14px 给顶部按钮让位)
 *
 * 圆屏在该区间仍很宽(根容器 y=4 对应屏幕 y=124, 距圆心仅 4px,
 * 可用宽度约 240), 所以顶部按钮不会被圆弧裁掉。 */
#define _RKB_H      120  /* 键盘总高(下半屏) */
#define _AREA_W     148  /* 键区矩形宽 */
#define _AREA_H     88   /* 键区矩形高 */
#define _AREA_X     46   /* 键区 x=(240-148)/2 */
#define _AREA_Y     22   /* 键区距键盘顶部(原 8, 下移给顶部按钮让位) */
#define _KEY_W      27   /* 字母/数字/符号键宽 */
#define _KEY_H      18   /* 字母/数字/符号键高 */
#define _KEY_GAP    2
#define _ROW_H      (_KEY_H + _KEY_GAP)      /* 字母行行高 20 */
#define _CTRL_Y     66                       /* 第4行(控制/候选) y */
#define _CTRL_H     22                       /* 第4行键高 */

/* 顶部按钮行: 翻页按钮 + 确认键, 两个按钮作为一组水平居中 */
#define _PAGE_BTN_W   64                     /* 翻页按钮宽(含箭头+"1/2"提示) */
#define _PAGE_BTN_H   16                     /* 翻页按钮高 */
#define _OK_BTN_W     28                     /* 确认键宽 */
#define _OK_BTN_H     16                     /* 确认键高 */
#define _TOP_BTN_GAP  4                      /* 两个顶部按钮间距 */
#define _TOP_BTN_W    (_PAGE_BTN_W + _TOP_BTN_GAP + _OK_BTN_W)
#define _PAGE_BTN_X   ((240 - _TOP_BTN_W) / 2)          /* 组水平居中 = 72 */
#define _OK_BTN_X     (_PAGE_BTN_X + _PAGE_BTN_W + _TOP_BTN_GAP)
#define _PAGE_BTN_Y   4                      /* 距根容器顶部 */

/* 输入法切换键: 贴键区右侧外沿(原在右箭头下方, 箭头移除后上移) */
#define _MODE_W      18
#define _MODE_H      20
#define _MODE_X      (_AREA_X + _AREA_W + 6) /* 键区右侧留 6px 间隙 = 200 */
#define _MODE_Y      (_AREA_Y + (_AREA_H - _MODE_H) / 2)   /* 键区垂直居中 = 56 */

/* ── 键定义: EN 两页 / 数字 / 符号两页 ── */
static const char *const _EN_P0[15] = {"q", "w", "e", "r", "t", "a", "s", "d", "f", "g", "z", "x", "c", "v", "b"};
static const char *const _EN_P1[15] = {"y", "u", "i", "o", "p", "h", "j", "k", "l", "'", "n", "m", "@", ".", "-"};
static const char *const _NUM[14]    = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", ".", "-", "_", "@"};
static const char *const _SYM_P0[15] = {"!", "@", "#", "$", "%", "&", "*", "(", ")", "/", "{", "}", "[", "]", "<"};
static const char *const _SYM_P1[15] = {"?", "+", "=", "-", "_", ";", ":", "'", "\"", ",", ".", "^", "~", "|", "\\"};
/* SYM 第 3 页: 方程/不等式运算专用(math page) */
static const char *const _SYM_P2[15] = {"<", ">", "<=", ">=", "=", "(", ")", "{", "}", "[", "]", "^", "_", "+", "-"};

/* 控制键标记 */
#define _CTRL_LEFT  "@left"
#define _CTRL_RIGHT "@right"
#define _CTRL_BACK  "@back"
#define _CTRL_SPACE "@space"

typedef struct
{
    lv_obj_t *key_area;
    lv_obj_t *page_btn;    /* 顶部合并后的翻页按钮(替代原左右两个箭头) */
    lv_obj_t *page_label;  /* 按钮内文字: 箭头 + "N/M" 页码提示 */
    lv_obj_t *mode_btn;
    lv_obj_t *ta;
    cos_rkb_mode_t mode;
    uint8_t page;
} rkb_t;

/* 前向声明(重建函数早于回调定义) */
static void _rkb_char_cb(lv_event_t *e);
static void _rkb_ctrl_cb(lv_event_t *e);
static void _rkb_update_page_btn(rkb_t *ctx);   /* 定义在 _rkb_rebuild 之后 */

/* ── 工具函数 ── */

static rkb_t *_ctx_from_key(lv_obj_t *key)
{
    if (!key)
        return NULL;
    lv_obj_t *area = lv_obj_get_parent(key);  /* key_area */
    lv_obj_t *root = area ? lv_obj_get_parent(area) : NULL;
    return root ? (rkb_t *)lv_obj_get_user_data(root) : NULL;
}

static const char *_mode_text(cos_rkb_mode_t mode)
{
    switch (mode)
    {
    case COS_RKB_MODE_SYM: return "#";
    case COS_RKB_MODE_NUM: return "1";
    default: return "A";
    }
}

static lv_obj_t *_rkb_make_key_at(lv_obj_t *area, int x, int y, int w, int h,
                                  const char *text, lv_event_cb_t cb, const void *ud,
                                  bool cjk)
{
    lv_obj_t *btn = lv_button_create(area);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2A2F38), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_text_color(btn, lv_color_white(), 0);
    lv_obj_set_user_data(btn, (void *)ud);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    if (cjk)
    {
        /* 中文候选: 20→18→16px 再收小 2, 仍用圆角裁剪收边 */
        cos_label_set_font_size(label, COS_FONT_SIZE_EXTRA_SMALL);
        lv_obj_set_style_clip_corner(btn, true, 0);
    }
    else
    {
        /* 字母/数字/符号: 默认 26px → 22px → 20px 再收小 2
         * 复合符号(如 "<=" ">=")字号再收窄, 避免溢出按键 */
        cos_label_set_font_size(label, (strlen(text) >= 2)
                                        ? COS_FONT_SIZE_EXTRA_SMALL
                                        : COS_FONT_SIZE_SMALL);
    }
    return btn;
}

/* ── 第4行: 控制键 ── */

static void _rkb_make_ctrl_row(rkb_t *ctx)
{
    /* [◀ 24] [▶ 24] [⌫ 26] [空格 32] 居中; 确认键已移到顶部按钮行 */
    /* 总宽 24+24+26+32 + 3*3 间隙 = 115, 键区内左右各留 16px */
    int x = 16;
    _rkb_make_key_at(ctx->key_area, x, _CTRL_Y, 24, _CTRL_H, LV_SYMBOL_LEFT,
                     _rkb_ctrl_cb, _CTRL_LEFT, false);
    _rkb_make_key_at(ctx->key_area, x + 27, _CTRL_Y, 24, _CTRL_H, LV_SYMBOL_RIGHT,
                     _rkb_ctrl_cb, _CTRL_RIGHT, false);
    _rkb_make_key_at(ctx->key_area, x + 54, _CTRL_Y, 26, _CTRL_H, LV_SYMBOL_BACKSPACE,
                     _rkb_ctrl_cb, _CTRL_BACK, false);
    _rkb_make_key_at(ctx->key_area, x + 83, _CTRL_Y, 32, _CTRL_H, "_",
                     _rkb_ctrl_cb, _CTRL_SPACE, false);
}

/* ── 重建键区 ── */

/* 每个模式包含的页数(用于翻页箭头循环) */
static int _rkb_mode_pages(cos_rkb_mode_t mode)
{
    if (mode == COS_RKB_MODE_SYM) return 3; /* 第 3 页为方程/不等式运算页 */
    if (mode == COS_RKB_MODE_NUM) return 1;
    return 2; /* EN 两页 */
}

static void _rkb_rebuild(rkb_t *ctx)
{
    lv_obj_clean(ctx->key_area);
    const char *const *keys = NULL;
    int count = 0;
    int i;

    switch (ctx->mode)
    {
    case COS_RKB_MODE_EN:
        keys = ctx->page ? _EN_P1 : _EN_P0;
        count = 15;
        break;
    case COS_RKB_MODE_SYM:
        if (ctx->page == 1)
            keys = _SYM_P1;
        else if (ctx->page == 2)
            keys = _SYM_P2;
        else
            keys = _SYM_P0;
        count = 15;
        break;
    case COS_RKB_MODE_NUM:
        keys = _NUM;
        count = 14;
        break;
    }

    for (i = 0; i < count; i++)
    {
        _rkb_make_key_at(ctx->key_area,
                         2 + (i % 5) * (_KEY_W + _KEY_GAP),
                         4 + (i / 5) * _ROW_H,
                         _KEY_W, _KEY_H, keys[i], _rkb_char_cb, keys[i], false);
    }

    _rkb_make_ctrl_row(ctx);

    /* 键区内容随页切换, 顶部按钮的"N/M"与可用性要同步刷新 */
    _rkb_update_page_btn(ctx);
}

/* ── 顶部翻页按钮的文案与禁用状态 ──
 *
 * 单页模式(数字)没有任何"其余部分"可看, 按钮置灰; 多页模式显示
 * "▶ N/M" 让用户知道还能翻几页(循环切换时 N 在 1..M 间回绕)。 */
static void _rkb_update_page_btn(rkb_t *ctx)
{
    int npages = _rkb_mode_pages(ctx->mode);

    if (ctx->page_label)
    {
        if (npages > 1)
            lv_label_set_text_fmt(ctx->page_label, "%s %d/%d",
                                  LV_SYMBOL_RIGHT, (int)ctx->page + 1, npages);
        else
            lv_label_set_text_fmt(ctx->page_label, "%s 1/1", LV_SYMBOL_RIGHT);
    }

    if (!ctx->page_btn)
        return;
    if (npages <= 1)
        lv_obj_add_state(ctx->page_btn, LV_STATE_DISABLED);
    else
        lv_obj_remove_state(ctx->page_btn, LV_STATE_DISABLED);
}

/* ── 事件回调 ── */

static void _rkb_char_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    const char *s = lv_obj_get_user_data(btn);
    rkb_t *ctx = _ctx_from_key(btn);
    if (!s || !ctx || !ctx->ta)
        return;

    lv_textarea_add_text(ctx->ta, s);
}

static void _rkb_ctrl_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    const char *tag = lv_obj_get_user_data(btn);
    rkb_t *ctx = _ctx_from_key(btn);
    if (!tag || !ctx)
        return;

    if (strcmp(tag, _CTRL_LEFT) == 0)
    {
        if (ctx->ta)
            lv_textarea_cursor_left(ctx->ta);
    }
    else if (strcmp(tag, _CTRL_RIGHT) == 0)
    {
        if (ctx->ta)
            lv_textarea_cursor_right(ctx->ta);
    }
    else if (strcmp(tag, _CTRL_BACK) == 0)
    {
        if (ctx->ta)
        {
            lv_textarea_delete_char(ctx->ta);
        }
    }
    else if (strcmp(tag, _CTRL_SPACE) == 0)
    {
        if (ctx->ta)
            lv_textarea_add_char(ctx->ta, ' ');
    }
}

static void _rkb_ok_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    lv_obj_t *root = lv_obj_get_parent(btn);
    rkb_t *ctx = root ? (rkb_t *)lv_obj_get_user_data(root) : NULL;
    if (ctx && ctx->ta)
        lv_obj_send_event(ctx->ta, LV_EVENT_READY, NULL);
}

/* 顶部翻页按钮: 往"下一页"走; 到最后一页后继续点击回到第一页(循环)。
 * 单页模式直接忽略(按钮此时已置灰, 这里再兜底一次)。 */
static void _rkb_page_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    lv_obj_t *root = lv_obj_get_parent(btn);
    rkb_t *ctx = root ? (rkb_t *)lv_obj_get_user_data(root) : NULL;
    if (!ctx)
        return;
    int npages = _rkb_mode_pages(ctx->mode);
    if (npages <= 1)
        return;                       /* 只有一页, 无"其余部分"可切换 */
    ctx->page = (uint8_t)(((int)ctx->page + 1) % npages);   /* 末页 → 第一页 */
    _rkb_rebuild(ctx);
}

static void _rkb_mode_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    lv_obj_t *root = lv_obj_get_parent(btn);
    rkb_t *ctx = root ? (rkb_t *)lv_obj_get_user_data(root) : NULL;
    if (!ctx)
        return;
    ctx->mode = (cos_rkb_mode_t)(((int)ctx->mode + 1) % 3);
    ctx->page = 0;

    lv_obj_t *l = lv_obj_get_child(ctx->mode_btn, 0);
    if (l)
        lv_label_set_text(l, _mode_text(ctx->mode));

    _rkb_rebuild(ctx);          /* 内部会刷新顶部按钮的页码/禁用态 */
}

static void _rkb_delete_cb(lv_event_t *e)
{
    lv_obj_t *root = lv_event_get_target(e);
    rkb_t *ctx = (rkb_t *)lv_obj_get_user_data(root);
    if (ctx)
        cos_free(ctx);
}

/* ── 公共 API ── */

lv_obj_t *cos_round_keyboard_create(lv_obj_t *parent)
{
    rkb_t *ctx = cos_malloc_zeroed(sizeof(rkb_t));
    if (!ctx)
        return NULL;
    ctx->mode = COS_RKB_MODE_EN;

    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, 240, _RKB_H);
    lv_obj_align(root, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_set_user_data(root, ctx);
    lv_obj_add_event_cb(root, _rkb_delete_cb, LV_EVENT_DELETE, NULL);

    /* 键区矩形: 深灰, 半圆内嵌 */
    ctx->key_area = lv_obj_create(root);
    lv_obj_set_size(ctx->key_area, _AREA_W, _AREA_H);
    lv_obj_set_pos(ctx->key_area, _AREA_X, _AREA_Y);
    lv_obj_remove_flag(ctx->key_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(ctx->key_area, lv_color_hex(0x191D24), 0);
    lv_obj_set_style_radius(ctx->key_area, 14, 0);
    lv_obj_set_style_border_width(ctx->key_area, 0, 0);
    lv_obj_set_style_pad_all(ctx->key_area, 0, 0);

    /* 顶部翻页按钮: 键区正上方居中, 单个按钮循环切换键盘其余部分 */
    ctx->page_btn = lv_button_create(root);
    lv_obj_set_pos(ctx->page_btn, _PAGE_BTN_X, _PAGE_BTN_Y);
    lv_obj_set_size(ctx->page_btn, _PAGE_BTN_W, _PAGE_BTN_H);
    lv_obj_set_style_bg_color(ctx->page_btn, lv_color_hex(0x2A2F38), 0);
    lv_obj_set_style_radius(ctx->page_btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(ctx->page_btn, 0, 0);
    lv_obj_set_style_pad_all(ctx->page_btn, 0, 0);
    lv_obj_set_style_text_color(ctx->page_btn, lv_color_white(), 0);
    lv_obj_add_event_cb(ctx->page_btn, _rkb_page_cb, LV_EVENT_CLICKED, NULL);
    ctx->page_label = lv_label_create(ctx->page_btn);
    lv_label_set_text(ctx->page_label, LV_SYMBOL_RIGHT);
    cos_label_set_font_size(ctx->page_label, COS_FONT_SIZE_EXTRA_SMALL);
    lv_obj_center(ctx->page_label);

    /* 确认键: 与翻页按钮同高、并排放在其右侧, 两者整体居中 */
    lv_obj_t *ok_btn = lv_button_create(root);
    lv_obj_set_pos(ok_btn, _OK_BTN_X, _PAGE_BTN_Y);
    lv_obj_set_size(ok_btn, _OK_BTN_W, _OK_BTN_H);
    lv_obj_set_style_bg_color(ok_btn, lv_color_hex(0x2A2F38), 0);
    lv_obj_set_style_radius(ok_btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(ok_btn, 0, 0);
    lv_obj_set_style_pad_all(ok_btn, 0, 0);
    lv_obj_set_style_text_color(ok_btn, lv_color_white(), 0);
    lv_obj_add_event_cb(ok_btn, _rkb_ok_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ok_label = lv_label_create(ok_btn);
    lv_label_set_text(ok_label, LV_SYMBOL_OK);
    cos_label_set_font_size(ok_label, COS_FONT_SIZE_EXTRA_SMALL);
    lv_obj_center(ok_label);

    /* 输入法切换键: 贴键区右侧(原在右箭头下方) */
    ctx->mode_btn = lv_button_create(root);
    lv_obj_set_pos(ctx->mode_btn, _MODE_X, _MODE_Y);
    lv_obj_set_size(ctx->mode_btn, _MODE_W, _MODE_H);
    lv_obj_set_style_bg_color(ctx->mode_btn, lv_color_hex(0x2A2F38), 0);
    lv_obj_set_style_radius(ctx->mode_btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(ctx->mode_btn, 0, 0);
    lv_obj_set_style_pad_all(ctx->mode_btn, 0, 0);
    lv_obj_set_style_text_color(ctx->mode_btn, lv_color_white(), 0);
    lv_obj_set_style_clip_corner(ctx->mode_btn, true, 0);
    lv_obj_add_event_cb(ctx->mode_btn, _rkb_mode_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *m_label = lv_label_create(ctx->mode_btn);
    lv_label_set_text(m_label, "A");
    cos_label_set_font_size(m_label, COS_FONT_SIZE_EXTRA_SMALL);
    lv_obj_center(m_label);

    _rkb_rebuild(ctx);          /* 内部会刷新顶部按钮的页码/禁用态 */
    return root;
}

void cos_round_keyboard_set_textarea(lv_obj_t *kb, lv_obj_t *ta)
{
    rkb_t *ctx = kb ? (rkb_t *)lv_obj_get_user_data(kb) : NULL;
    if (!ctx)
        return;
    ctx->ta = ta;
    /* 绑定即聚焦: textarea 的 LV_PART_CURSOR 只在 FOCUSED 下显示,
     * 这样所有使用共用键盘的输入框都能立即看到光标。 */
    if (ta && lv_obj_is_valid(ta))
        lv_obj_add_state(ta, LV_STATE_FOCUSED);
}

void cos_round_keyboard_set_mode(lv_obj_t *kb, cos_rkb_mode_t mode)
{
    rkb_t *ctx = kb ? (rkb_t *)lv_obj_get_user_data(kb) : NULL;
    if (!ctx || mode > COS_RKB_MODE_NUM)
        return;
    ctx->mode = mode;
    ctx->page = 0;
    lv_obj_t *l = lv_obj_get_child(ctx->mode_btn, 0);
    if (l)
        lv_label_set_text(l, _mode_text(mode));
    _rkb_rebuild(ctx);          /* 内部会刷新顶部按钮的页码/禁用态 */
}

cos_rkb_mode_t cos_round_keyboard_get_mode(lv_obj_t *kb)
{
    rkb_t *ctx = kb ? (rkb_t *)lv_obj_get_user_data(kb) : NULL;
    return ctx ? ctx->mode : COS_RKB_MODE_EN;
}

void cos_round_keyboard_send_key(lv_obj_t *kb, const char *key)
{
    rkb_t *ctx = kb ? (rkb_t *)lv_obj_get_user_data(kb) : NULL;
    if (!ctx || !key || !ctx->ta)
        return;
    if (strcmp(key, "@left") == 0)
        lv_textarea_cursor_left(ctx->ta);
    else if (strcmp(key, "@right") == 0)
        lv_textarea_cursor_right(ctx->ta);
    else if (strcmp(key, "@back") == 0)
        lv_textarea_delete_char(ctx->ta);
    else if (strcmp(key, "@space") == 0)
        lv_textarea_add_char(ctx->ta, ' ');
    else
        lv_textarea_add_text(ctx->ta, key);
}
