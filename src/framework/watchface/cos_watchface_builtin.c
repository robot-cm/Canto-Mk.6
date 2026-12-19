/**
 * @file cos_watchface_builtin.c
 * @brief Built-in fallback watchface implementation
 */

#include "cos_watchface_builtin.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#define COS_LOG_TAG "WFBuiltin"
#include "cos_log.h"
#include "cos_service_time.h"
#include "cos_theme.h"
#include "cos_mem.h"
#include "cos_watchface_list.h"
#include "cos_msg_list.h"
#include "cos_control_center.h"
#include "cos_swipe_panel.h"  /* cos_swipe_panel_slide_down to open overlay */
#include "cos_chrome_manager.h" /* notify_overlay_opened for right-swipe fallback */
#include "cos_activity.h"
#include "cos_app_list.h"   /* cos_app_list_enter(): open the app list page */
#include "cos_app_header.h" /* cos_app_header_set_back_btn_visible() */
#include "cos_power_off_page.h" /* up-swipe: power-off page (hardware deep sleep) */
#include "cos_service_power_save.h" /* 省电模式:手势/轮播收敛 */
#include "cos_calendar.h"  /* cos_calendar_festival_name(): 节日名称查询 */

/* 表盘字体:主时间用 40px 大号,辅助信息用 16px 小号。均为内置 JBM 等宽字体,
 * 无中文 fallback 需求(星期/节日走英文或 latin 子集)。 */

/* Static Variables ------------------------------------------*/

static void _builtin_on_enter(cos_activity_t *activity);
static void _builtin_on_pause(cos_activity_t *activity);
static void _builtin_on_resume(cos_activity_t *activity);
static void _builtin_on_destroy(cos_activity_t *activity);

/**
 * @brief Activity lifecycle callbacks for built-in watchface
 */
static const cos_activity_lifecycle_t _builtin_lifecycle = {
    .on_enter = _builtin_on_enter,
    .on_pause = _builtin_on_pause,
    .on_resume = _builtin_on_resume,
    .on_destroy = _builtin_on_destroy,
};

/* Function Implementations -----------------------------------*/
static void _builtin_time_update_cb(lv_timer_t *timer);
static void _builtin_view_delete_cb(lv_event_t *e);
static void _builtin_long_pressed_cb(lv_event_t *e);
static void _builtin_pressed_cb(lv_event_t *e);
static void _builtin_released_cb(lv_event_t *e);
static void _builtin_gesture_cb(lv_event_t *e);
static void _builtin_swipe_navigate(lv_coord_t dx, lv_coord_t dy);

/* Press anchor for the home-gesture catcher. We deliberately use
 * LV_EVENT_PRESSED / LV_EVENT_RELEASED (the same press-drag path the swipe
 * panels use) instead of LV_EVENT_GESTURE: this fork's gesture events are not
 * reliably delivered to a full-screen catcher, whereas PRESS/RELEASE always
 * fire on a CLICKABLE object. */
static lv_point_t _catcher_press_pt;

/* ── 表盘显示状态 ────────────────────────────────────────────
 * 布局(信息层级清晰,无标题,仅两项内容):
 *   中央  : 主时间 "DD:HH:MM"(大号字体,视觉焦点)
 *   下方  : 辅助行 "SAT · 节日名"(小号字体,星期缩写 + 节日)
 * 主时间仅在分钟变化时重绘;辅助行仅在日期变化时重绘(节日/星期
 * 一天只变一次)。移除了标题与 100ms 周期轮播文案定时器,
 * 消除持续 CPU 占用。 */

/* 星期缩写(0 = Sunday,与 cos_datetime_t.day_of_week 对齐) */
static const char *const _builtin_wd_names[7] = {
    "SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"
};

/* 上一帧已渲染的时间/日期(用于避免无意义重绘) */
static int _builtin_last_min = -1;
static int _builtin_last_date = -1;

/* 布局坐标:两行整体在圆屏中居中(240×240 圆屏)
 * 主时间略上、辅助行略下,组成视觉整体 */
#define BUILTIN_TIME_FONT     40   /* 主时间大号字体 */
#define BUILTIN_TIME_Y        -12  /* 主时间相对屏幕中心的垂直偏移 */
#define BUILTIN_SUB_FONT      16   /* 辅助行小号字体 */
#define BUILTIN_SUB_Y         36   /* 辅助行相对屏幕中心的垂直偏移 */
#define BUILTIN_SUB_MAX_W     200  /* 辅助行最大宽度(超出走长文本裁剪) */

cos_watchface_instance_t *cos_watchface_builtin_create(void)
{
    cos_watchface_instance_t *instance = cos_malloc(sizeof(cos_watchface_instance_t));
    if (!instance)
    {
        COS_LOG_E("Failed to allocate builtin watchface instance");
        return NULL;
    }

    memset(instance, 0, sizeof(*instance));
    instance->type = COS_WATCHFACE_TYPE_BUILTIN;
    snprintf(instance->id, sizeof(instance->id), "%s", COS_WATCHFACE_BUILTIN_FALLBACK_ID);
    instance->lifecycle = &_builtin_lifecycle;

    instance->activity = cos_activity_create_root(&_builtin_lifecycle);
    if (!instance->activity)
    {
        COS_LOG_E("Failed to create activity for builtin watchface");
        cos_free(instance);
        return NULL;
    }

    cos_activity_set_type(instance->activity, COS_ACTIVITY_TYPE_WATCHFACE);
    cos_activity_set_user_data(instance->activity, instance);

    COS_LOG_I("Created builtin watchface instance");
    return instance;
}

static void _builtin_on_enter(cos_activity_t *activity)
{
    COS_LOG_I("Builtin watchface: enter");

    /* Watch face is time-only mode: restore the header back-button master
     * switch so subsequent non-app pages can show it again. */
    cos_app_header_set_back_btn_visible(true);

    cos_watchface_instance_t *self = cos_activity_get_user_data(activity);

    // View is auto-created by framework (cos_activity_create_root + controller_init/replace_root)
    lv_obj_t *view = cos_activity_get_view(activity);
    if (!view)
    {
        COS_LOG_E("Builtin watchface: view is NULL!");
        return;
    }

    /* 主时间:DD:HH:MM,大号字体,视觉焦点 */
    lv_obj_t *time_label = lv_label_create(view);
    lv_label_set_text(time_label, "00:00:00");
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0);
    cos_label_set_font_size(time_label, (cos_font_size_t)BUILTIN_TIME_FONT);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, BUILTIN_TIME_Y);

    /* 辅助行:星期缩写 + 节日,小号字体,低对比度 */
    lv_obj_t *sub_label = lv_label_create(view);
    lv_label_set_long_mode(sub_label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub_label, BUILTIN_SUB_MAX_W);
    lv_obj_set_style_text_align(sub_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(sub_label, lv_color_hex(0xC0C6D5), 0); /* C_ON_SURFACE_VARIANT */
    cos_label_set_font_size(sub_label, (cos_font_size_t)BUILTIN_SUB_FONT);
    lv_obj_align(sub_label, LV_ALIGN_CENTER, 0, BUILTIN_SUB_Y);
    lv_label_set_text(sub_label, "--");

    self->data.builtin.time_label = time_label;
    self->data.builtin.sub_label = sub_label;

    /* 时间更新定时器:1000ms 周期,回调内部按分钟/日期去抖,无意义时不重绘 */
    _builtin_last_min = -1;
    _builtin_last_date = -1;
    self->data.builtin.time_update_timer = lv_timer_create(_builtin_time_update_cb, 1000, self);

    if (self->data.builtin.time_update_timer)
    {
        lv_obj_add_event_cb(view, _builtin_view_delete_cb, LV_EVENT_DELETE, self->data.builtin.time_update_timer);
        lv_timer_ready(self->data.builtin.time_update_timer);
        _builtin_time_update_cb(self->data.builtin.time_update_timer);
    }

    /* Home gesture catcher: a full-screen, transparent, CLICKABLE layer placed
     * on top of the watchface's labels. This is the object that actually
     * receives LEFT / RIGHT / UP gestures and LONG_PRESSED.
     *
     * WHY this is required: the watchface view itself (and its label children)
     * are NOT clickable, so LVGL has no gesture target when the user presses
     * the bare watchface — the gesture event is never generated and every
     * swipe is silently dropped. Making the view clickable would also make it
     * eat taps meant for overlays, so instead we use a dedicated catcher that
     * lives BELOW the overlay-layer strips (control center / msg / cards).
     * Edge swipes still reach those strips; the catcher handles the large
     * central area where the watchface is visible. */
    lv_obj_t *home = lv_obj_create(view);
    lv_obj_remove_style_all(home);
    lv_obj_set_size(home, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(home, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(home, 0, 0);
    lv_obj_add_flag(home, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(home, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(home, _builtin_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(home, _builtin_released_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(home, _builtin_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);
    /* Gesture callback: LVGL now reliably delivers LV_EVENT_GESTURE to the
     * pressed object (indev_gesture sends it to the act_obj), so swipes work
     * even when the RELEASED point lands on a different object (e.g. the
     * left-edge touch strip at the end of a left swipe). */
    lv_obj_add_event_cb(home, _builtin_gesture_cb, LV_EVENT_GESTURE, NULL);
    self->data.builtin.home_gesture_catcher = home;

    cos_msg_list_show();
    /* Control center starts CLOSED by default so the 'C' hotkey (and the
     * home right-swipe) is a genuine "one-key open". Previously it was
     * auto-shown on enter, so the first 'C' press only closed it and felt
     * like "no response". */
    cos_control_center_hide();
}

static void _builtin_on_pause(cos_activity_t *activity)
{
    COS_LOG_I("Builtin watchface: pause");

    cos_watchface_instance_t *self = cos_activity_get_user_data(activity);

    if (self->data.builtin.time_update_timer)
    {
        lv_timer_pause(self->data.builtin.time_update_timer);
    }

    cos_control_center_hide();
    cos_msg_list_hide();
}

static void _builtin_on_resume(cos_activity_t *activity)
{
    COS_LOG_I("Builtin watchface: resume");

    cos_watchface_instance_t *self = cos_activity_get_user_data(activity);

    if (self->data.builtin.time_update_timer)
    {
        lv_timer_resume(self->data.builtin.time_update_timer);
    }

    cos_msg_list_show();
    /* Keep the control center CLOSED when returning to the watchface, so the
     * 'C' hotkey remains a consistent one-key open (see _builtin_on_enter). */
    cos_control_center_hide();
}

static void _builtin_on_destroy(cos_activity_t *activity)
{
    COS_LOG_I("Builtin watchface: destroy");
}

static void _builtin_time_update_cb(lv_timer_t *timer)
{
    cos_watchface_instance_t *self = lv_timer_get_user_data(timer);
    if (!self)
    {
        return;
    }

    lv_obj_t *time_label = self->data.builtin.time_label;
    lv_obj_t *sub_label = self->data.builtin.sub_label;
    if (!time_label || !lv_obj_is_valid(time_label))
    {
        return;
    }

    cos_datetime_t now = cos_time_get();

    /* 主时间仅在分钟变化时重绘(DD:HH:MM,分钟是最高频变化单位) */
    int min = now.hour * 60 + now.min;
    if (min != _builtin_last_min)
    {
        _builtin_last_min = min;
        char buf[32];
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", now.day, now.hour, now.min);
        lv_label_set_text(time_label, buf);
    }

    /* 辅助行仅在日期变化时重绘(星期 + 节日一天只变一次) */
    int date = (int)now.year * 10000 + (int)now.month * 100 + (int)now.day;
    if (date != _builtin_last_date && sub_label && lv_obj_is_valid(sub_label))
    {
        _builtin_last_date = date;

        const char *wd = (now.day_of_week < 7) ? _builtin_wd_names[now.day_of_week] : "";
        char fest[96];
        bool has_fest = cos_calendar_festival_name((int)now.year, (int)now.month,
                                                   (int)now.day, fest, sizeof(fest));

        char buf[128];
        if (has_fest && fest[0] != '\0')
        {
            snprintf(buf, sizeof(buf), "%s  ·  %s", wd, fest);
        }
        else
        {
            snprintf(buf, sizeof(buf), "%s", wd);
        }
        lv_label_set_text(sub_label, buf);
    }
}

static void _builtin_view_delete_cb(lv_event_t *e)
{
    lv_timer_t *timer = lv_event_get_user_data(e);
    if (timer)
    {
        lv_timer_delete(timer);
    }
}

static void _builtin_long_pressed_cb(lv_event_t *e)
{
    LV_UNUSED(e);

    /* A long press must be STATIONARY.
     *
     * LVGL raises LV_EVENT_LONG_PRESSED purely on elapsed press time
     * (LV_INDEV_DEF_LONG_PRESS_TIME, 400 ms by default) and does NOT cancel it
     * when the finger travels. Without the movement check below, ANY deliberate
     * swipe across the 240 px screen that takes longer than 400 ms opened the
     * watchface list mid-gesture. The watchface list then became the current
     * activity and swallowed the rest of the gesture, which produced exactly
     * these intermittent symptoms:
     *   - slow right-swipe never opened the control center (the list ate it);
     *   - slow left-swipe landed on the watchface list instead of the app list,
     *     and that page does not exit on a right-swipe -> "can't get out";
     *   - fast swipes (< 400 ms) worked, so the failure looked random.
     * Requiring the finger to still be within a small radius of the press point
     * keeps the real long-press (press and hold to change watchface) working
     * while making swipes immune. */
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    lv_coord_t dx = p.x - _catcher_press_pt.x;
    lv_coord_t dy = p.y - _catcher_press_pt.y;
    if (LV_ABS(dx) > 15 || LV_ABS(dy) > 15)
    {
        COS_LOG_D("home catcher long-press IGNORED (moved dx=%d dy=%d -> this is a swipe)",
                  dx, dy);
        return;
    }

    /* 省电模式:不允许长按切换表盘(只能停留在当前主界面) */
    if (cos_power_save_is_active())
    {
        COS_LOG_D("home catcher long-press IGNORED (power save active)");
        return;
    }

    COS_LOG_D("home catcher long-press accepted (dx=%d dy=%d) -> watchface list", dx, dy);
    cos_watchface_list_enter();
}

static void _builtin_swipe_navigate(lv_coord_t dx, lv_coord_t dy)
{
    /* Ignore sub-threshold movement (a tap, not a swipe). */
    if (LV_ABS(dx) < 30 && LV_ABS(dy) < 30)
        return;

    /* 省电模式:允许左滑打开 App 列表(不再拦截);右滑仍可打开 Control
     * Center(可在其中关闭省电开关);上滑关机 / 下滑通知继续忽略。 */
    if (cos_power_save_is_active() && !((LV_ABS(dx) > LV_ABS(dy)) && (dx < 0)))
    {
        if (LV_ABS(dx) > LV_ABS(dy) && dx > 0)
        {
            cos_control_center_t *cc = cos_control_center_get_instance();
            if (cc && cc->swipe_panel)
                cos_swipe_panel_slide_down(cc->swipe_panel);
        }
        return;
    }

    if (LV_ABS(dx) > LV_ABS(dy))
    {
        if (dx < 0)
        {
            /* Left-swipe opens the app-list page. */
            cos_app_list_enter();
        }
        else
        {
            /* Right-swipe opens the control center (panel slides in from the
             * LEFT edge, Redmi-Watch style). */
            cos_control_center_t *cc = cos_control_center_get_instance();
            if (cc && cc->swipe_panel)
                cos_swipe_panel_slide_down(cc->swipe_panel);
        }
    }
    else
    {
        /* Vertical swipes on the home screen:
         * - down-swipe opens the notifications drop-down (the same swipe
         *   panel the top-edge strip uses), so the gesture works both on
         *   the edge strip and in the central area.
         * - up-swipe opens the power-off page (tap the power icon to
         *   enter hardware deep sleep; 5 taps on screen power it on). */
        if (dy > 0)
        {
            cos_msg_list_t *ml = cos_msg_list_get_instance();
            if (ml && ml->swipe_panel)
                cos_swipe_panel_slide_down(ml->swipe_panel);
        }
        else if (dy < 0)
        {
            cos_power_off_page_open();
        }
    }
}

static void _builtin_pressed_cb(lv_event_t *e)
{
    lv_indev_get_point(lv_indev_active(), &_catcher_press_pt);
}

static void _builtin_gesture_cb(lv_event_t *e)
{
    /* Only the watch face (root activity) owns the home swipe navigation.
     * On app pages the App Manager / activity framework handle gestures. */
    if (cos_activity_get_current() != cos_activity_get_root())
        return;
    lv_indev_t *indev = lv_event_get_indev(e);
    if (!indev)
        return;
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir == LV_DIR_LEFT || dir == LV_DIR_RIGHT)
    {
        _builtin_swipe_navigate((dir == LV_DIR_LEFT) ? -240 : 240, 0);
    }
}

static void _builtin_released_cb(lv_event_t *e)
{
    lv_point_t p;
    lv_indev_get_point(lv_indev_active(), &p);
    lv_coord_t dx = p.x - _catcher_press_pt.x;
    lv_coord_t dy = p.y - _catcher_press_pt.y;
    COS_LOG_D("home catcher release: dx=%d dy=%d (right-swipe->control center, left-swipe->app list)",
              dx, dy);
    _builtin_swipe_navigate(dx, dy);
}

void cos_watchface_builtin_test_swipe(lv_coord_t dx, lv_coord_t dy)
{
    _builtin_swipe_navigate(dx, dy);
}
