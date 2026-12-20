/**
 * @file cos_watchface_builtin.c
 * @brief Built-in fallback watchface implementation
 */

#include "cos_watchface_builtin.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <string.h>
#include <strings.h>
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
#include "cos_service_storage.h" /* /sdcard/watchface 图片包读取 */
#include "cos_service_config.h"  /* COS_CONFIG_KEY_WATCHFACE_PACK_STR */
#include "cJSON.h"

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
static void _builtin_double_click_cb(lv_event_t *e);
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
#define BUILTIN_SUB_FONT      13   /* 辅助行小号字体: jbm_13 + 全字库 han_sans_13(避免回退到 22px 中文) */
#define BUILTIN_SUB_Y         36   /* 辅助行相对屏幕中心的垂直偏移 */
#define BUILTIN_SUB_MAX_W     200  /* 辅助行最大宽度(超出走长文本裁剪) */

/* ── 表盘图片轮播 ────────────────────────────────────────────
 * /sdcard/watchface/<pack>/ 为一个图片包,内含 manifest.json 与 1:1 图片。
 * 选中的包名持久化在配置键 watchface_pack 中(由 Wallpaper App 写入)。
 * 双击表盘切换到下一张;SD 卡不可用或无有效图片时不显示背景图,不崩溃。 */
#define WF_PACK_DIR            "/sdcard/watchface"
#define WF_PACK_MANIFEST       "manifest.json"
#define WF_PACK_MAX_IMAGES     32
/* 深睡/冷启动兜底:首帧 on_enter 时 SD/FS/解码器可能尚未就绪,加载失败后
 * 低频重试(每 2 秒一次,最多 5 次);一旦成功立即停止,常态零额外开销。 */
#define WF_LOAD_RETRY_TICKS    2
#define WF_LOAD_RETRY_MAX      5

static lv_obj_t *_wf_bg_img = NULL;
static char **_wf_paths = NULL;      /* 当前包内图片完整路径(堆分配) */
static int _wf_count = 0;
static int _wf_index = 0;
static char _wf_shown_path[COS_FS_PATH_MAX]; /* 当前已显示图片路径(用于释放旧缓存) */
static bool _wf_want_pack = false;   /* 配置中是否选择了图片包 */
static int _wf_retry_ticks = 0;      /* 距下次兜底重试的秒数,0=不重试 */
static int _wf_retry_left = WF_LOAD_RETRY_MAX;

static void _wf_free_pack(void);
static void _wf_show_current(void);
static void _wf_load_pack(void);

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

    /* 背景轮播图:置于最底层,标签之后创建以覆盖其上;初始隐藏 */
    _wf_bg_img = lv_image_create(view);
    lv_obj_remove_flag(_wf_bg_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(_wf_bg_img, 240, 240);
    lv_obj_center(_wf_bg_img);
    lv_image_set_inner_align(_wf_bg_img, LV_IMAGE_ALIGN_CENTER);
    lv_obj_add_flag(_wf_bg_img, LV_OBJ_FLAG_HIDDEN);
    _wf_shown_path[0] = '\0';

    /* 主时间:DD:HH:MM,大号字体,视觉焦点(纯白增强对比) */
    lv_obj_t *time_label = lv_label_create(view);
    lv_label_set_text(time_label, "00:00:00");
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0);
    cos_label_set_font_size(time_label, (cos_font_size_t)BUILTIN_TIME_FONT);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, BUILTIN_TIME_Y);

    /* 辅助行:星期缩写 + 节日,小号字体,纯白增强对比 */
    lv_obj_t *sub_label = lv_label_create(view);
    lv_label_set_long_mode(sub_label, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub_label, BUILTIN_SUB_MAX_W);
    lv_obj_set_style_text_align(sub_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(sub_label, lv_color_hex(0xFFFFFF), 0);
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
    /* 双击表盘:切换到下一张背景图 */
    lv_obj_add_event_cb(home, _builtin_double_click_cb, LV_EVENT_DOUBLE_CLICKED, NULL);
    self->data.builtin.home_gesture_catcher = home;

    /* 加载选中的图片包(SD 卡不可用/未选择时不显示背景) */
    _wf_load_pack();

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

    /* 返回表盘时重新读取图片包选择(可能在 Wallpaper App 中改过) */
    _wf_load_pack();

    cos_msg_list_show();
    /* Keep the control center CLOSED when returning to the watchface, so the
     * 'C' hotkey remains a consistent one-key open (see _builtin_on_enter). */
    cos_control_center_hide();
}

static void _builtin_on_destroy(cos_activity_t *activity)
{
    COS_LOG_I("Builtin watchface: destroy");
    _wf_free_pack();
    _wf_bg_img = NULL;
}

/* ── 图片包加载与轮播 ──────────────────────────────────────── */

static bool _wf_is_image_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot)
        return false;
    return strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 ||
           strcasecmp(dot, ".jpeg") == 0 || strcasecmp(dot, ".bmp") == 0;
}

static int _wf_path_cmp(const void *a, const void *b)
{
    const char *pa = *(const char *const *)a;
    const char *pb = *(const char *const *)b;
    return strcasecmp(pa, pb);
}

static bool _wf_append_path(char **arr, int *count, const char *dir, const char *name)
{
    if (!arr || !count || *count >= WF_PACK_MAX_IMAGES)
        return false;
    char full[COS_FS_PATH_MAX];
    int n = snprintf(full, sizeof(full), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(full))
        return false;
    if (!cos_storage_is_file(full))
        return false;
    char *dup = cos_strdup(full);
    if (!dup)
        return false;
    arr[*count] = dup;
    (*count)++;
    return true;
}

static void _wf_free_pack(void)
{
    if (_wf_paths)
    {
        for (int i = 0; i < _wf_count; i++)
        {
            if (_wf_paths[i])
                cos_free(_wf_paths[i]);
        }
        cos_free(_wf_paths);
        _wf_paths = NULL;
    }
    _wf_count = 0;
    _wf_index = 0;

    if (_wf_bg_img && lv_obj_is_valid(_wf_bg_img))
    {
        lv_image_set_src(_wf_bg_img, NULL);
        lv_obj_add_flag(_wf_bg_img, LV_OBJ_FLAG_HIDDEN);
    }
    if (_wf_shown_path[0])
    {
        lv_image_cache_drop(_wf_shown_path);
        _wf_shown_path[0] = '\0';
    }
}

static void _wf_show_current(void)
{
    if (!_wf_bg_img || !lv_obj_is_valid(_wf_bg_img) || _wf_count <= 0)
        return;
    if (_wf_index < 0 || _wf_index >= _wf_count)
        _wf_index = 0;

    const char *path = _wf_paths[_wf_index];
    lv_image_header_t hdr;
    if (!path || lv_image_decoder_get_info(path, &hdr) != LV_RESULT_OK ||
        hdr.w == 0 || hdr.h == 0)
    {
        lv_image_set_src(_wf_bg_img, NULL);
        lv_obj_add_flag(_wf_bg_img, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    /* 先切换图像(释放旧图引用),再 drop 上一张的解码缓存,避免多张图叠加占用内存 */
    char old_shown[COS_FS_PATH_MAX];
    snprintf(old_shown, sizeof(old_shown), "%s", _wf_shown_path);

    lv_image_set_src(_wf_bg_img, path);
    if (old_shown[0] && strcmp(old_shown, path) != 0)
        lv_image_cache_drop(old_shown);
    lv_image_set_inner_align(_wf_bg_img, LV_IMAGE_ALIGN_CENTER);

    /* 1:1 图片铺满 240x240 圆屏(cover),等比缩放 */
    int32_t sx = (240 * 256) / (int32_t)hdr.w;
    int32_t sy = (240 * 256) / (int32_t)hdr.h;
    int32_t s = (sx > sy) ? sx : sy;
    if (s < 1)
        s = 1;
    if (s > 1024)
        s = 1024;
    lv_image_set_scale(_wf_bg_img, (uint32_t)s);
    lv_obj_remove_flag(_wf_bg_img, LV_OBJ_FLAG_HIDDEN);

    COS_LOG_D("carousel: show %d/%d %s", _wf_index + 1, _wf_count, path);
    snprintf(_wf_shown_path, sizeof(_wf_shown_path), "%s", path);
}

static void _wf_load_pack(void)
{
    _wf_free_pack();
    _wf_want_pack = false;

    if (!_wf_bg_img || !lv_obj_is_valid(_wf_bg_img))
        goto done;

    /* SD 卡不可用 / 未选择图片包: 不展示背景,保持纯文字表盘 */
    char *sel = cos_config_get_string(COS_CONFIG_KEY_WATCHFACE_PACK_STR, "");
    if (!sel || sel[0] == '\0')
    {
        COS_LOG_D("carousel: no pack selected (sdcard unavailable or empty config)");
        if (sel)
            cos_free(sel);
        goto done;
    }
    _wf_want_pack = true;
    COS_LOG_I("carousel: load pack '%s'", sel);

    char pack_dir[COS_FS_PATH_MAX];
    int pn = snprintf(pack_dir, sizeof(pack_dir), "%s/%s", WF_PACK_DIR, sel);
    cos_free(sel);
    if (pn <= 0 || (size_t)pn >= sizeof(pack_dir) || !cos_storage_is_dir(pack_dir))
    {
        /* 冷启动早期 SD 可能尚未就绪:保留 want,交给兜底重试 */
        COS_LOG_W("carousel: pack dir not ready: %s", pack_dir);
        goto done;
    }

    _wf_paths = (char **)cos_malloc_zeroed(sizeof(char *) * WF_PACK_MAX_IMAGES);
    if (!_wf_paths)
        goto done;

    /* 1) manifest.json 中的 images 数组(按清单顺序) */
    char mpath[COS_FS_PATH_MAX];
    snprintf(mpath, sizeof(mpath), "%s/%s", pack_dir, WF_PACK_MANIFEST);
    char *raw = cos_storage_read_file_immediate(mpath);
    if (raw)
    {
        cJSON *root = cJSON_Parse(raw);
        cos_free(raw);
        if (root)
        {
            cJSON *imgs = cJSON_GetObjectItemCaseSensitive(root, "images");
            if (imgs && cJSON_IsArray(imgs))
            {
                cJSON *it;
                cJSON_ArrayForEach(it, imgs)
                {
                    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0])
                        _wf_append_path(_wf_paths, &_wf_count, pack_dir, it->valuestring);
                }
            }
            cJSON_Delete(root);
        }
    }

    /* 2) manifest 缺省/为空时,回退扫描目录内的图片文件(按文件名排序) */
    if (_wf_count == 0)
    {
        cos_dir_t d = cos_storage_dir_open(pack_dir);
        if (d)
        {
            char name[COS_FS_NAME_MAX];
            while (cos_storage_dir_read(d, name, sizeof(name)) == COS_OK)
            {
                if (!name[0] || name[0] == '.' || !_wf_is_image_name(name))
                    continue;
                _wf_append_path(_wf_paths, &_wf_count, pack_dir, name);
                if (_wf_count >= WF_PACK_MAX_IMAGES)
                    break;
            }
            cos_storage_dir_close(d);
        }
        if (_wf_count > 1)
            qsort(_wf_paths, (size_t)_wf_count, sizeof(char *), _wf_path_cmp);
    }

    if (_wf_count == 0)
    {
        COS_LOG_W("carousel: pack dir readable but no images yet: %s", pack_dir);
        cos_free(_wf_paths);
        _wf_paths = NULL;
        goto done;
    }

    _wf_index = 0;
    _wf_show_current();
    COS_LOG_I("carousel: %d image(s) ready", _wf_count);

done:
    /* 冷启动兜底:尚未显示背景时安排有限次低频重试,每次重新读配置。
     * 覆盖两种时序:(1) 配置在冷启动早期尚未可读;(2) SD/解码器未就绪。
     * 成功显示后立即清零停止;未选包也最多重试 5 次(约 10s),之后永久停止。 */
    if (_wf_count == 0 && _wf_retry_left > 0)
    {
        _wf_retry_ticks = WF_LOAD_RETRY_TICKS;
        COS_LOG_W("carousel: no background, schedule retry (%d left, want=%d)",
                  _wf_retry_left, _wf_want_pack);
    }
    else
    {
        _wf_retry_ticks = 0;
        _wf_retry_left = WF_LOAD_RETRY_MAX;
    }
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

    /* 深睡/冷启动兜底:首帧加载失败时,每秒递减,到点重试一次,
     * 成功后 _wf_load_pack 会清零 ticks 并停止重试(常态无额外开销) */
    if (_wf_retry_ticks > 0)
    {
        _wf_retry_ticks--;
        if (_wf_retry_ticks == 0 && _wf_retry_left > 0)
        {
            _wf_retry_left--;
            _wf_load_pack();
        }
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

static void _builtin_double_click_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    /* 双击表盘:切换到下一张背景图(仅当图片包内有多张图时) */
    if (_wf_count <= 1)
        return;
    _wf_index = (_wf_index + 1) % _wf_count;
    _wf_show_current();
}

void cos_watchface_builtin_test_swipe(lv_coord_t dx, lv_coord_t dy)
{
    _builtin_swipe_navigate(dx, dy);
}
