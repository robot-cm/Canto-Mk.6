/**
 * @file cos_video.c
 * @brief Video - native C clip viewer, Album-style UI plus a floating bar
 *        that is either a progress/seek bar or a playback-rate slider.
 *
 * UI (240x240 round, mirrors Album's viewer):
 *   name label                 (0,24) scrolling
 *   video frame                centred, drawn 1:1 (pre-encoded <=240 px)
 *   prev / next arrows         left/right mid
 *   floating bar  <-- NEW      bottom-mid, just above the action capsule
 *   action capsule             delete | file manager | star
 *   counter                    bottom-left
 *
 * The floating bar has two modes, toggled by a double tap on the frame
 * (Album used that gesture for the 1:1 zoom, which video does not need):
 *
 *   PROGRESS  drag = seek           right-hand text = "0:12/0:43"
 *   RATE      drag = 0.2x .. 4.0x   right-hand text = "1.50x"
 *
 * Frames are pre-encoded by scripts/video_optimize.py (10 fps, RGB565, long
 * edge <= 240 px), so playback costs one SD read per frame and never decodes
 * anything on the device. See cos_video_player.h for the package format.
 */

#include "cos_video.h"

/* ------------------------------------------------------------------ */
/* Build-time switches (must come before the includes that test them)  */
/* ------------------------------------------------------------------ */

/* 帧率预测日志开关。置 1 时播放器统计每帧实际 CPU 耗时(微秒),
 * 播放约 6 秒后输出一条日志,预测当前分辨率下还能撑多高帧率。
 * 纯诊断用,发布固件请置 0。也可由 port/esp32s3/main/CMakeLists.txt 的
 * COS_VIDEO_FPS_PROFILE 通过 -D 传入。 */
/* 与 cos_video_player.c 共用同一个诊断开关(由 CMake 传入)。
 * 默认必须与 cos_video_player.c 一致为 0:这里的 _profile_record() 会引用
 * cos_video_player.c 里同样受该宏保护的 g_clip_expand_us,两边默认值不同
 * (一方 1 一方 0)时会出现"引用方编译进去、定义方被裁掉"的 undefined
 * reference。 */
#ifndef COS_VIDEO_FPS_PROFILE
#define COS_VIDEO_FPS_PROFILE  0
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cos_log.h"
#include "cos_config.h"
#include "cos_mem.h"
#include "cos_activity.h"
#include "cos_service_storage.h"
#include "cos_storage_paths.h"
#include "cos_font.h"
#include "cos_theme.h"
#include "cos_icon.h"
#include "cos_service_pm.h"
#include "ui/system/cos_round_clip.h"
#include "lvgl.h"

#include "cos_video_player.h"

#if COS_VIDEO_FPS_PROFILE
extern uint32_t g_clip_expand_us;   /* 定义在 cos_video_player.c */
#endif

#if COS_VIDEO_FPS_PROFILE
#ifdef COS_PLATFORM_ESP32
#include "esp_timer.h"               /* esp_timer_get_time(): us 精度 */
#endif
#endif

#define COS_LOG_TAG "Video"

/* ------------------------------------------------------------------ */
/* Config                                                             */
/* ------------------------------------------------------------------ */

#define VIDEO_ROOT         "/sdcard/videos"
#define VIDEO_HIST_DIR     "/sdcard/history/video/"
#define VIDEO_HIST_FILE    "/sdcard/history/video/history.txt"
#define VIDEO_STARS_FILE   "/sdcard/history/video/stars.txt"

#define VIDEO_MAX          256           /* viewer list cap (== FM_MAX_CHILD) */

/* Frames are pre-encoded to <= 240 px per side (CLIP_MAX_SIDE) and drawn 1:1,
 * so there is no fit box here: scripts/video_optimize.py already produced the
 * final size. A 240x240 frame is centred and clipped by the round view. */

/* Bottom stack, measured from the bottom edge of the 240px circle:
 *
 *   capsule   y 180..224  (44 px tall, was 56: shrunk to free vertical room)
 *   rate bar  y 158..172  (14 px, right side carries the "1.50x" label)
 *   prog bar  y 140..154  (14 px, right side carries "0:12/0:43")
 *
 * Both bars are 14 px tall so the knob (10 px) has 2 px of slack and each bar
 * is still a comfortable touch target. They are separate widgets with their
 * own value label, which removes the mode switch entirely: the progress bar
 * is always a progress bar and the rate bar is always a rate bar.
 *
 *   x: 8 .. 148 (bar body)   152 .. 196 (value label)
 */
/* Geometry fitted to the 240px circle: every corner of both bars and of the
 * capsule is inside the circle (verified analytically), so nothing gets
 * clipped away at the rounded edges. */
#define BAR_W              128          /* bar body width                  */
#define BAR_H              14           /* touch height (knob is 10)       */
#define BAR_TRACK_H        4
#define BAR_KNOB_SZ        10
#define BAR_X              16           /* left edge inside the circle     */
#define BAR_VAL_X          148          /* value label left edge           */
#define BAR_VAL_W          48
#define BAR_PROG_Y         137          /* top edge, progress bar          */
#define BAR_RATE_Y         153          /* top edge, rate bar              */
#define CAPSULE_W          132
#define CAPSULE_H          40
#define CAPSULE_Y          (240 - 20 - CAPSULE_H)  /* = 180 */

/* Video frame band: below the name label (ends y42), above the progress bar
 * (starts y137). 46..135 = 90 px, which fits a 240x134 frame scaled to width
 * (134 * 238/240 = 133 px tall would not fit, so the frame is centred and
 * cropped by the round view -- CLIP frames are pre-scaled to 240x134 and the
 * image is drawn with CONTAIN). */
#define VIDEO_Y            46
#define VIDEO_H            89

/* Rate ladder 0.2x .. 4.0x, kept in permille so the low end still has
 * usable slider resolution. */
#define RATE_MIN_MILLI     200
#define RATE_MAX_MILLI     4000
#define RATE_DEF_MILLI     1000

/* Distance before a press becomes a drag (only used for the pressed
 * highlight). The tap/double-tap window itself is LVGL's own click streak:
 * lv_indev compares against indev->long_press_time (400 ms default) and
 * scroll_limit (10 px) -- see _frame_event_cb. */
#define VIDEO_DRAG_PX       16

/* Gestures that start this soon after the app resumes are ignored: waking the
 * display is a double tap, and that touch is also delivered to the app. */
#define WAKE_GRACE_MS       1200

/* File manager (single-folder window, same behaviour as Album / Texthub). */
#define FM_MAX_CHILD       256
#define FM_MAX_VISIBLE     2048
#define FM_OVERSCAN        2
#define FM_ROW_H           32

#define FM_HDR_Y           8
#define FM_BTN_SZ          24
#define FM_HDR_GAP         6
#define FM_PATH_W          144
#define FM_PATH_H          18
#define FM_MARQ_STEP       1
#define FM_MARQ_MS         40

#define VIDEO_NAME_W       132

#define _UI_BG        0x111319   /* C_SURFACE */
#define _UI_BTN_BG    0x191C21   /* C_SURFACE_CONTAINER_LOW */
#define _UI_CAPSULE   0x282A30   /* C_SURFACE_CONTAINER_HIGH */
#define _UI_PANEL     0x1D2025   /* C_SURFACE_CONTAINER */
#define _UI_TEXT      0xDFE2EA   /* C_ON_SURFACE */
#define _UI_DIM       0xC0C6D5   /* C_ON_SURFACE_VARIANT */
#define _UI_ACCENT    0xAAC7FF   /* C_PRIMARY */
#define _UI_STAR_ON   0xFFC83D
#define _UI_STAR_OFF  0x4A4D55
#define _UI_TRACK     0x32353A   /* C_SURFACE_CONTAINER_HIGHEST */

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

static cos_activity_t *s_act;
static lv_obj_t *s_root, *s_canvas, *s_gesture, *s_name, *s_counter, *s_msg;
static lv_obj_t *s_prev_btn, *s_next_btn, *s_capsule;
static lv_obj_t *s_trash_btn, *s_fm_btn, *s_star_btn;

/* Two independent bars instead of one that changed meaning:
 *   progress bar -> always seek, right label "0:12/0:43"
 *   rate bar     -> always 0.2x..4.0x, right label "1.50x"
 * Removing the mode switch also removes the double-tap-to-switch gesture,
 * which was the most fragile part of the old UI. */
static lv_obj_t *s_pbar, *s_pbar_track, *s_pbar_fill, *s_pbar_knob, *s_pbar_val;
static lv_obj_t *s_rbar, *s_rbar_track, *s_rbar_fill, *s_rbar_knob, *s_rbar_val;
static bool      s_bar_drag;        /* a bar is being scrubbed right now */
static int       s_rate_milli = RATE_DEF_MILLI;

/* playback */
static clip_player_t *s_player;
static clip_info_t    s_info;
static int            s_frame;
static bool           s_playing;
static lv_timer_t    *s_play_timer;
static lv_timer_t    *s_load_timer;     /* segment loader (runs while paused) */
static uint32_t       s_resume_tick;    /* lv_tick at enter/resume (wake grace) */
static bool           s_screen_off;     /* display went dark: paused by us */

#if COS_VIDEO_FPS_PROFILE
/* 帧耗时统计(微秒)。lv_tick_get() 只有毫秒精度,单帧耗时不到 1ms 会全测成 0,
 * 所以这里用 esp_timer_get_time()。 */
#define PROFILE_WINDOW    60            /* 采样窗口帧数(约 6 秒 @10fps) */
static uint32_t s_prof_sum;             /* 窗口内 total 累计(us) */
static uint32_t s_prof_dec_sum;         /* 窗口内 clip_tick(SD 预取)累计 */
static uint32_t s_prof_set_sum;         /* 窗口内 _render_frame 累计(us) */
static uint32_t s_prof_exp_sum;         /* 其中纯 4bpp->RGB565 展开累计(us) */
static uint32_t s_prof_max;             /* 窗口内单帧 total 峰值(us) */
static int      s_prof_n;               /* 窗口内已采样帧数 */
static bool     s_prof_reported;        /* 每个 clip 只报一次 */
#endif

/* viewer list: sibling videos in the same folder */
static char (*s_paths)[COS_FS_PATH_MAX];
static int   s_count;
static int   s_index;
static bool  s_restore_miss;

/* history / anchor */
static char s_hist_vid[COS_FS_PATH_MAX];
static char s_fm_anchor[COS_FS_PATH_MAX];

/* file manager */
typedef enum
{
    FM_ENT_FILE = 0,        /* a clip package, name is "<name>.mp4"      */
    FM_ENT_DIR,             /* a real sub-folder                         */
    FM_ENT_PARENT           /* synthetic ".." row, shown unless at root  */
} _fm_kind_t;

typedef struct
{
    char       name[COS_FS_NAME_MAX];
    _fm_kind_t kind;
} _fm_entry_t;

#define FM_IS_DIR(e)  ((e)->kind != FM_ENT_FILE)

static bool         s_fm_open;
static lv_obj_t    *s_fm_mask, *s_fm_panel, *s_fm_title, *s_fm_list;
static lv_obj_t    *s_fm_up_btn, *s_fm_up_lbl;
static lv_obj_t    *s_fm_path_hack;
static lv_obj_t    *s_fm_empty;
static lv_obj_t    *s_fm_pos_btn, *s_fm_pos_img;
static _fm_entry_t *s_fm_items;
static int          s_fm_item_count;
static int          s_fm_cap;
static lv_obj_t    *s_fm_cont;
static int          s_fm_win_first = -1, s_fm_win_last = -1;
static char         s_fm_dir[COS_FS_PATH_MAX];
static lv_timer_t  *s_fm_marq;
static int          s_fm_marq_x;
static int32_t      s_fm_marq_seg;
static bool         s_fm_marq_on;

/* stars overlay */
static bool       s_stars_open;
static lv_obj_t  *s_stars_mask, *s_stars_panel, *s_stars_list;
static lv_obj_t  *s_stars_fab_btn, *s_stars_fab_img;
static char     **s_stars_paths;
static bool      *s_stars_active;
static int        s_stars_count;
static lv_obj_t **s_stars_star_img;

/* icons compiled into the firmware */
extern const lv_image_dsc_t cos_icon_fm;
extern const lv_image_dsc_t cos_icon_delete;
extern const lv_image_dsc_t cos_icon_star;
extern const lv_image_dsc_t cos_icon_position;

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static const char *_base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool _is_video_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot[1] == '\0') return false;
    const char *e = dot + 1;
    return (strcasecmp(e, "mp4") == 0) || (strcasecmp(e, "mov") == 0) ||
           (strcasecmp(e, "mkv") == 0) || (strcasecmp(e, "avi") == 0) ||
           (strcasecmp(e, "webm") == 0) || (strcasecmp(e, "m4v") == 0);
}

/* Join dir + name, tolerating a trailing '/' on dir. */
static void _join(char *out, size_t sz, const char *dir, const char *name)
{
    size_t dl = strlen(dir);
    snprintf(out, sz, "%s%s%s", dir,
             (dl > 0 && dir[dl - 1] == '/') ? "" : "/", name);
}

/* ------------------------------------------------------------------ */
/* History: line 1 = last video, line 2 = FM anchor, line 3 = FM folder */
/* ------------------------------------------------------------------ */

static void _history_flush(void)
{
    char buf[COS_FS_PATH_MAX * 3 + 16];
    int n = snprintf(buf, sizeof(buf), "%s\n%s\n%s\n",
                     s_hist_vid, s_fm_anchor, s_fm_dir);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    cos_storage_mkdir_recursive(VIDEO_HIST_DIR);
    cos_storage_write_file(VIDEO_HIST_FILE, buf, strlen(buf));
}

static void _write_history(const char *path)
{
    if (!path || !path[0]) return;
    strncpy(s_hist_vid, path, sizeof(s_hist_vid) - 1);
    s_hist_vid[sizeof(s_hist_vid) - 1] = '\0';
    _history_flush();
}

static void _write_fm_anchor(const char *path)
{
    if (!path || !path[0]) return;
    strncpy(s_fm_anchor, path, sizeof(s_fm_anchor) - 1);
    s_fm_anchor[sizeof(s_fm_anchor) - 1] = '\0';
    _history_flush();
}

static size_t _trim_line(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == ' ')) {
        s[--len] = '\0';
    }
    return len;
}

static bool _hist_line_valid(const char *s)
{
    return s && s[0] && strlen(s) < COS_FS_PATH_MAX &&
           strncmp(s, VIDEO_ROOT, strlen(VIDEO_ROOT)) == 0 &&
           cos_storage_is_file(s);
}

static bool _read_history(char *out, size_t out_size)
{
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    if (!cos_storage_is_file(VIDEO_HIST_FILE)) return false;

    char *content = cos_storage_read_file(VIDEO_HIST_FILE);
    if (!content) return false;

    char *nl = strchr(content, '\n');
    if (nl) *nl = '\0';
    _trim_line(content);
    bool valid = (strlen(content) < out_size && _hist_line_valid(content));
    if (valid) {
        strncpy(out, content, out_size - 1);
        out[out_size - 1] = '\0';
    }

    if (nl && nl[1] != '\0') {
        char *l2 = nl + 1;
        char *nl2 = strchr(l2, '\n');
        if (nl2) *nl2 = '\0';
        _trim_line(l2);
        if (_hist_line_valid(l2)) {
            strncpy(s_fm_anchor, l2, sizeof(s_fm_anchor) - 1);
            s_fm_anchor[sizeof(s_fm_anchor) - 1] = '\0';
        }
        if (nl2 && nl2[1] != '\0') {
            char *l3 = nl2 + 1;
            char *nl3 = strchr(l3, '\n');
            if (nl3) *nl3 = '\0';
            size_t l3len = _trim_line(l3);
            size_t rl = strlen(VIDEO_ROOT);
            if (l3len > 0 && strncmp(l3, VIDEO_ROOT, rl) == 0 &&
                (l3[rl] == '\0' || l3[rl] == '/') &&
                cos_storage_is_dir(l3)) {
                strncpy(s_fm_dir, l3, sizeof(s_fm_dir) - 1);
                s_fm_dir[sizeof(s_fm_dir) - 1] = '\0';
            }
        }
    }
    cos_free(content);
    return valid;
}

/* ------------------------------------------------------------------ */
/* Viewer list: flat scan of ONE directory                            */
/* ------------------------------------------------------------------ */

static int _cmp_path(const void *a, const void *b)
{
    return strcasecmp(_base((const char *)a), _base((const char *)b));
}

static void _free_paths(void)
{
    if (s_paths) {
        cos_free(s_paths);
        s_paths = NULL;
    }
    s_count = 0;
    s_index = 0;
}

/* A "video" on the card is now a clip package only: there is no source file.
 * The package name IS the video name, so everywhere else it is represented by
 * the synthetic path "<dir>/<name>.mp4" (kept so _base(), the title, history
 * and stars all keep working unchanged). clip_probe() maps it back to
 * "<dir>/.clip/<name>". */
static void _synth_path(char *out, size_t sz, const char *dir,
                        const char *name)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(out, sz, "%s/%s.mp4", dir, name);
#pragma GCC diagnostic pop
}

/* Enumerate the clip packages inside <dir>/.clip, ascending by name.
 * Fills `out` (NULL = only count) and returns the count, capped at `max`. */
static int _scan_clip_dir(const char *dir, char (*out)[COS_FS_PATH_MAX],
                          int max)
{
    char clips[COS_FS_PATH_MAX];
    _join(clips, sizeof(clips), dir, ".clip");
    if (!cos_storage_is_dir(clips)) return 0;

    cos_dir_t d = cos_storage_dir_open(clips);
    if (!d) return 0;

    int n = 0;
    char name[COS_FS_NAME_MAX];
    cos_fs_type_t t;
    while (cos_storage_dir_read_ex(d, name, sizeof(name), &t) == COS_OK) {
        if (name[0] == '\0' || name[0] == '.') continue;
        if (t == COS_FS_TYPE_FILE) continue;       /* only <name>/ folders */

        /* the folder must contain a usable package (meta + index) */
        char probe[COS_FS_PATH_MAX];
        _synth_path(probe, sizeof(probe), dir, name);
        clip_info_t info;
        if (!clip_probe(probe, &info)) continue;

        if (out && n < max) {
            strncpy(out[n], probe, COS_FS_PATH_MAX - 1);
            out[n][COS_FS_PATH_MAX - 1] = '\0';
        }
        n++;
    }
    cos_storage_dir_close(d);

    if (n > max) n = max;
    if (out && n > 1) qsort(out, (size_t)n, COS_FS_PATH_MAX, _cmp_path);
    return n;
}

static int _load_dir_videos(const char *dir)
{
    _free_paths();
    if (!cos_storage_is_dir(dir)) return 0;

    s_paths = (char (*)[COS_FS_PATH_MAX])cos_malloc(VIDEO_MAX * COS_FS_PATH_MAX);
    if (!s_paths) return 0;

    s_count = _scan_clip_dir(dir, s_paths, VIDEO_MAX);
    if (s_count <= 0) {
        cos_free(s_paths);
        s_paths = NULL;
    }
    return s_count;
}

/* ------------------------------------------------------------------ */
/* Playback                                                           */
/* ------------------------------------------------------------------ */

static void _show_counter(void);
static void _update_bar(void);
static void _play_start(void);
static void _play_stop(void);

/* Frame interval for the current rate: native interval / rate. */
static uint32_t _tick_ms(void)
{
    uint32_t base = clip_frame_ms(s_player);
    uint32_t ms = (uint32_t)(((uint64_t)base * 1000u) / (uint32_t)s_rate_milli);
    if (ms < 5) ms = 5;                  /* never spin the UI task       */
    if (ms > 2000) ms = 2000;            /* 0.2x of a 10fps clip = 500ms */
    return ms;
}

static void _apply_timer_rate(void)
{
    if (s_play_timer) lv_timer_set_period(s_play_timer, _tick_ms());
}

/* Decode the current frame into the player's RGB565 buffer and hand it to the
 * image widget. clip_get_frame() returns the cached descriptor when the frame
 * has not changed, so this is cheap to call redundantly. */
static void _render_frame(void)
{
    if (!s_player || !s_canvas) return;
    const lv_image_dsc_t *dsc = clip_get_frame(s_player, s_frame);
    if (dsc) lv_image_set_src(s_canvas, dsc);
    _show_counter();
    _update_bar();
}

/* Loader tick. This is what actually ADVANCES loading: clip_tick() reads the
 * next chunk of the wanted segment and prefetches the following one.
 *
 * An earlier version only called clip_ready() here (a pure query), so the very
 * first segment never finished loading unless _play_tick happened to run the
 * one code path that called clip_tick() -- the result was a frozen first frame
 * with an otherwise healthy player. Runs while paused too, so a paused seek
 * still lands. */
static void _load_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_player || !s_canvas) return;

    /* Follow the display state. activity on_pause only fires on activity
     * switches, NOT when the screen blanks, so without this the loader and
     * the play timer keep reading the SD card behind a dark screen. */
    cos_pm_state_t pm = cos_pm_get_state();
    if (pm != COS_PM_DISPLAY_ON) {
        if (s_playing) _play_stop();
        s_screen_off = true;
        return;                          /* no SD traffic while dark */
    }
    if (s_screen_off) {
        s_screen_off = false;
        s_resume_tick = lv_tick_get();   /* re-arm the wake grace window */
        /* resume only if the clip was not finished: a finished video waits
         * for the user to seek or tap, it does not restart on wake */
        int total = clip_frame_count(s_player);
        if (total > 0 && s_frame < total - 1) _play_start();
    }

    /* Advance the loader toward the frame we WANT to show. While playing that
     * is s_frame + 1 (the play timer only commits s_frame once its segment is
     * resident), so passing plain s_frame here would keep re-targeting the
     * old segment and the two timers would fight forever -- which is exactly
     * how playback froze on the first frame. */
    int want = s_frame;
    if (s_playing) {
        int total = clip_frame_count(s_player);
        if (total > 0) {
            want = s_frame + 1;
            if (want >= total) want = 0;
        }
    }

    /* Advance the prefetch, but only while there is actually work to do.
     * clip_tick() reports whether the resident slot changed; a no-op call
     * returns immediately. Reading on EVERY loader tick regardless of demand
     * is what kept the card busy (and the UI task blocked) for 11.5 ms per
     * frame even though playback only consumes 16 KB per 100 ms. */
    bool was_ready = clip_ready(s_player);
    if (clip_tick(s_player, want) || (!was_ready && clip_ready(s_player))) {
        _render_frame();                 /* a new segment became drawable */
    }
}

#if COS_VIDEO_FPS_PROFILE
/* 累计一次推进的耗时并输出帧率预测。
 *
 * 计时单位是微秒,不是毫秒:一帧的解码+换源在 240x134 下远不到 1ms,
 * 用 lv_tick_get()(ms 精度)测出来永远是 0,日志就成了 "avg 0ms => 0 fps"。
 *
 * 三段分别统计,才看得出瓶颈在哪:
 *   decode : clip_get_frame() 把 4bpp 展开成 RGB565 + clip_tick() 预取
 *   set_src: lv_image_set_src() 换源(仅登记,真正绘制在 LVGL 刷新里)
 *   total  : 整个 _play_tick 的耗时
 * 预测帧率用 total —— 那才是播放一帧占用的 CPU 时间;LVGL 自己的渲染
 * (flush)另有 cos_prof 统计,不在这里重复。 */
static void _profile_record(uint32_t total_us, uint32_t decode_us,
                            uint32_t setsrc_us)
{
    s_prof_sum     += total_us;
    s_prof_dec_sum += decode_us;
    s_prof_set_sum += setsrc_us;
    s_prof_exp_sum += g_clip_expand_us;
    if (total_us > s_prof_max) s_prof_max = total_us;
    s_prof_n++;

    if (s_prof_n >= PROFILE_WINDOW && !s_prof_reported) {
        uint32_t avg     = s_prof_sum / s_prof_n;
        uint32_t avg_dec = s_prof_dec_sum / s_prof_n;   /* clip_tick: SD 预取 */
        uint32_t avg_set = s_prof_set_sum / s_prof_n;   /* 展开 + set_src    */
        uint32_t avg_exp = s_prof_exp_sum / s_prof_n;   /* 其中纯展开部分    */
        /* 峰值留 1.5x 余量,避免偶发慢帧把帧率打满 */
        uint32_t budget  = (s_prof_max * 3) / 2;
        if (budget < avg) budget = avg;
        /* 每帧 CPU 时间 -> 理论上限帧率 */
        uint32_t fps = budget ? (1000000u / budget) : 0;

        /* 当前一帧占用的 CPU 时间 vs 帧间隔预算,得到占用率 */
        uint32_t tick_us = _tick_ms() * 1000u;
        uint32_t busy_pct = tick_us ? (uint32_t)((uint64_t)avg * 100u / tick_us)
                                    : 0;
        /* 三段拆开,直接指出瓶颈:SD 读 / 像素展开 / LVGL 换源 */
        COS_LOG_I("Video: fps profile %ux%u | avg %uus = sd %uus + expand "
                  "%uus + set_src %uus | max %uus => spin limit ~%u fps | "
                  "now %ums/frame, CPU %u%%",
                  clip_frame_w(s_player), clip_frame_h(s_player),
                  (unsigned)avg,
                  (unsigned)avg_dec,
                  (unsigned)avg_exp,
                  (unsigned)(avg_set > avg_exp ? avg_set - avg_exp : 0),
                  (unsigned)s_prof_max, (unsigned)fps,
                  (unsigned)_tick_ms(), (unsigned)busy_pct);
        s_prof_reported = true;
        s_prof_sum = 0;
        s_prof_dec_sum = 0;
        s_prof_set_sum = 0;
        s_prof_exp_sum = 0;
        s_prof_max = 0;
        s_prof_n = 0;
    }
}

static void _profile_reset(void)
{
    s_prof_sum = 0;
    s_prof_dec_sum = 0;
    s_prof_set_sum = 0;
    s_prof_exp_sum = 0;
    s_prof_max = 0;
    s_prof_n = 0;
    s_prof_reported = false;
}
#endif

static void _play_tick(lv_timer_t *t)
{
    (void)t;
    if (!s_playing || !s_player) return;
    if (s_bar_drag) return;              /* hold position while scrubbing */

    int total = clip_frame_count(s_player);
    if (total <= 0) return;

    /* Stop at the last frame instead of looping. Restarting a finished clip
     * is surprising (the user walked away, came back to a playing video with
     * no idea where it started) and it also keeps the screen held on. Release
     * the screen-on request here so the device falls back to the normal
     * blanking timer and waits for a touch, exactly as asked. */
    int next = s_frame + 1;
    if (next >= total) {
        _play_stop();
        COS_LOG_I("Video: playback finished at frame %d/%d", s_frame + 1,
                  total);
        return;
    }
    if (!clip_seek(s_player, next)) {
        clip_tick(s_player, next);
        lv_obj_invalidate(s_canvas);
        return;                          /* still loading: keep this frame */
    }

#if COS_VIDEO_FPS_PROFILE
    int64_t t0 = esp_timer_get_time();   /* us：lv_tick_get() 精度不够 */
#endif

    s_frame = next;

#if COS_VIDEO_FPS_PROFILE
    /* 这里不再调用 clip_tick():预取是 loader 定时器(_load_tick)的职责。
     * 每帧在这里再触发一次,等于把同一段数据重复拉取,实测 sd 段占了
     * 单帧耗时的 65%(11.5 ms)。播放路径只负责"推进帧 + 出图"。 */
    int64_t t1 = esp_timer_get_time();
#endif

    _render_frame();

#if COS_VIDEO_FPS_PROFILE
    int64_t t2 = esp_timer_get_time();
    _profile_record((uint32_t)(t2 - t0), (uint32_t)(t1 - t0),
                    (uint32_t)(t2 - t1));
#endif
}

static void _play_start(void)
{
    if (!s_player || clip_frame_count(s_player) <= 0) return;
    s_playing = true;
    /* watching a video IS user activity: hold the screen on while playing */
    cos_pm_set_keep_screen_on(true);
    if (!s_play_timer) {
        s_play_timer = lv_timer_create(_play_tick, _tick_ms(), NULL);
    } else {
        lv_timer_resume(s_play_timer);
        _apply_timer_rate();
    }
    if (!s_load_timer) {
        s_load_timer = lv_timer_create(_load_tick, CLIP_LOAD_TICK_MS, NULL);
    } else {
        lv_timer_resume(s_load_timer);
    }
}

static void _play_stop(void)
{
    if (!s_playing) return;              /* keep_screen_on is ref-counted */
    s_playing = false;
    cos_pm_set_keep_screen_on(false);
    if (s_play_timer) lv_timer_pause(s_play_timer);
    /* the loader keeps running: a paused seek still needs to fetch */
}

static void _seek_frame(int idx)
{
    int total = clip_frame_count(s_player);
    if (!s_player || total <= 0) return;
    if (idx < 0) idx = 0;
    if (idx >= total) idx = total - 1;

    s_frame = idx;
    /* If the target segment is not resident, clip_seek starts the fetch and
     * the loader tick paints it when it arrives. */
    clip_seek(s_player, s_frame);
    clip_tick(s_player, s_frame);
    _render_frame();
}

/* ------------------------------------------------------------------ */
/* Floating bar: progress (seek) <-> rate                             */
/* ------------------------------------------------------------------ */

static void _show_counter(void)
{
    if (!s_counter) return;
    if (s_count > 0) {
        lv_label_set_text_fmt(s_counter, "%d/%d", s_index + 1, s_count);
    } else {
        lv_label_set_text(s_counter, "");
    }
}

static void _fmt_time(char *out, size_t sz, uint32_t ms)
{
    uint32_t s = ms / 1000u;
    snprintf(out, sz, "%u:%02u", (unsigned)(s / 60u), (unsigned)(s % 60u));
}

/* Repaint both bars from state. Knob position here and the one the drag
 * handler writes use the same units, so scrubbed and played positions agree
 * to the pixel. */
static void _update_bar(void)
{
    const int32_t span = BAR_W - BAR_KNOB_SZ;
    int32_t t;

    /* progress bar: seek position + elapsed/total */
    if (s_pbar && s_pbar_fill && s_pbar_knob) {
        int total = clip_frame_count(s_player);
        t = 0;
        if (total > 1) {
            t = (int32_t)(((int64_t)s_frame * span) / (int64_t)(total - 1));
        }
        if (t < 0) t = 0;
        if (t > span) t = span;
        lv_obj_set_width(s_pbar_fill, t + BAR_KNOB_SZ / 2);
        lv_obj_set_x(s_pbar_knob, t);
    }
    if (s_pbar_val) {
        char cur[8], dur[8];
        _fmt_time(cur, sizeof(cur),
                  (uint32_t)s_frame * clip_frame_ms(s_player));
        _fmt_time(dur, sizeof(dur), clip_duration_ms(s_player));
        lv_label_set_text_fmt(s_pbar_val, "%s/%s", cur, dur);
    }

    /* rate bar: always the playback rate */
    if (s_rbar && s_rbar_fill && s_rbar_knob) {
        t = (int32_t)(((int64_t)(s_rate_milli - RATE_MIN_MILLI) * span) /
                      (int64_t)(RATE_MAX_MILLI - RATE_MIN_MILLI));
        if (t < 0) t = 0;
        if (t > span) t = span;
        lv_obj_set_width(s_rbar_fill, t + BAR_KNOB_SZ / 2);
        lv_obj_set_x(s_rbar_knob, t);
    }
    if (s_rbar_val) {
        /* LV_USE_FLOAT=0 disables %f in lv_vsnprintf: a float format prints
         * "x" with no digits. Format permille by hand:
         * 1000 -> "1.00x", 2500 -> "2.50x", 200 -> "0.20x". */
        uint32_t whole = (uint32_t)s_rate_milli / 1000u;
        uint32_t frac  = (uint32_t)s_rate_milli % 1000u / 10u;
        lv_label_set_text_fmt(s_rbar_val, "%lu.%02lux",
                              (unsigned long)whole, (unsigned long)frac);
    }
}

/* Progress bar scrubbing: touch x (bar-local, knob-centre units) -> frame. */
static void _pbar_from_point(int32_t x)
{
    const int32_t span = BAR_W - BAR_KNOB_SZ;
    if (span <= 0) return;
    if (x < 0) x = 0;
    if (x > span) x = span;

    int total = clip_frame_count(s_player);
    if (total <= 0) return;
    int idx = (int)(((int64_t)x * (int64_t)(total - 1)) / span);
    _seek_frame(idx);
}

/* Rate bar scrubbing: touch x -> permille rate, applied immediately. */
static void _rbar_from_point(int32_t x)
{
    const int32_t span = BAR_W - BAR_KNOB_SZ;
    if (span <= 0) return;
    if (x < 0) x = 0;
    if (x > span) x = span;

    s_rate_milli = (int)(((int64_t)(RATE_MAX_MILLI - RATE_MIN_MILLI) * x) / span)
                   + RATE_MIN_MILLI;
    _apply_timer_rate();
    _update_bar();
}

static void _pbar_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t area;
    lv_obj_get_coords(s_pbar, &area);
    /* the knob only travels over BAR_W - KNOB, so subtract half a knob to
     * keep the knob centred under the finger */
    int32_t lx = p.x - area.x1 - BAR_KNOB_SZ / 2;

    if (code == LV_EVENT_PRESSED) {
        s_bar_drag = true;
        _pbar_from_point(lx);
    } else if (code == LV_EVENT_PRESSING) {
        if (s_bar_drag) _pbar_from_point(lx);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_bar_drag) {
            _pbar_from_point(lx);
            s_bar_drag = false;
            /* seeking while paused resumes playback */
            if (s_player && !s_playing) _play_start();
        }
    }
}

static void _rbar_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t area;
    lv_obj_get_coords(s_rbar, &area);
    int32_t lx = p.x - area.x1 - BAR_KNOB_SZ / 2;

    if (code == LV_EVENT_PRESSED) {
        s_bar_drag = true;
        _rbar_from_point(lx);
    } else if (code == LV_EVENT_PRESSING) {
        if (s_bar_drag) _rbar_from_point(lx);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_bar_drag) {
            _rbar_from_point(lx);
            s_bar_drag = false;
        }
    }
}

/* Kept for the double-tap handler: with two permanent bars there is no mode
 * to switch any more, so a double tap simply nudges the rate back to 1.00x.
 * That keeps the gesture useful without resurrecting the fragile mode state. */
static void _bar_toggle_mode(void)
{
    if (s_rate_milli == RATE_DEF_MILLI) return;
    s_rate_milli = RATE_DEF_MILLI;
    _apply_timer_rate();
    _update_bar();
    COS_LOG_I("Video: rate reset to 1.00x");
}

/* ------------------------------------------------------------------ */
/* Frame gestures: tap = play/pause, double tap = switch bar mode     */
/* ------------------------------------------------------------------ */

static int      s_press_x, s_press_y;
static bool     s_dragging;

/* Frame gestures.
 *
 * Uses LVGL's OWN click recognition instead of a hand-rolled timer:
 *   LV_EVENT_SHORT_CLICKED  -> play / pause
 *   LV_EVENT_DOUBLE_CLICKED -> swap the bar between progress and rate
 *
 * lv_indev decides these for us (indev_proc_short_click): a click streak
 * resets on a time gap or a move beyond scroll_limit, and the event is the
 * same one every widget in the framework gets. The previous version compared
 * timestamps against its own window and could not fire at all when the two
 * presses were delivered far enough apart -- which is exactly the "double tap
 * rarely works" symptom.
 *
 * A plain tap only reaches SHORT_CLICKED after the streak resolves, and
 * DOUBLE_CLICKED is sent for the second click, so the single-tap action never
 * runs for the first half of a double tap. No undo, no flicker. */
static void _frame_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_SHORT_CLICKED) {
        if (!s_player) return;
        if (s_playing) {
            _play_stop();
        } else {
            /* tapping at the very end replays from the start instead of doing
             * nothing (the clip no longer loops on its own) */
            int total = clip_frame_count(s_player);
            if (total > 0 && s_frame >= total - 1) _seek_frame(0);
            _play_start();
        }
        COS_LOG_I("Video: tap -> %s", s_playing ? "play" : "pause");
        return;
    }
    if (code == LV_EVENT_DOUBLE_CLICKED) {
        _bar_toggle_mode();
        return;
    }

    /* Drag tracking: once the finger travels far enough the press is no
     * longer a tap, so LVGL will not report SHORT_CLICKED anyway; the flag is
     * just used to keep the pressed highlight from confusing the user. */
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        s_press_x = p.x;
        s_press_y = p.y;
        s_dragging = false;
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_dragging) {
            int adx = p.x - s_press_x;
            int ady = p.y - s_press_y;
            if ((int)lv_sqrt32((uint32_t)(adx * adx + ady * ady)) >
                VIDEO_DRAG_PX) {
                s_dragging = true;
            }
        }
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_dragging = false;
    }
}

/* ------------------------------------------------------------------ */
/* Open a video (also switches the sibling list to its folder)        */
/* ------------------------------------------------------------------ */

static void _show_current(void);
static void _show_empty(void);
static void _show_msg(const char *txt);

static bool _open_video_path(const char *path)
{
    if (!path || !path[0]) return false;

    char dir[COS_FS_PATH_MAX];
    const char *slash = strrchr(path, '/');
    if (!slash) return false;
    size_t dl = (size_t)(slash - path);
    if (dl == 0 || dl >= sizeof(dir)) return false;
    memcpy(dir, path, dl);
    dir[dl] = '\0';

    if (_load_dir_videos(dir) <= 0) return false;

    s_restore_miss = false;
    bool found = false;
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_paths[i], path) == 0) {
            s_index = i;
            found = true;
            break;
        }
    }
    /* list truncated at VIDEO_MAX: fall back to the basename (unique in a
     * folder) so a far-down file still opens */
    if (!found) {
        const char *want = _base(path);
        for (int i = 0; i < s_count; i++) {
            if (strcasecmp(_base(s_paths[i]), want) == 0) {
                s_index = i;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        s_index = 0;
        s_restore_miss = true;           /* show #1 but keep the old history */
    }

    _show_current();
    return true;
}

static void _teardown_player(void)
{
    _play_stop();
    if (s_play_timer) {
        lv_timer_delete(s_play_timer);
        s_play_timer = NULL;
    }
    /* the loader runs independently of playback (paused seeks) */
    if (s_load_timer) {
        lv_timer_delete(s_load_timer);
        s_load_timer = NULL;
    }
    s_dragging = false;
    if (s_player) {
        clip_close(s_player);
        s_player = NULL;
    }
    s_frame = 0;
}

static void _show_msg(const char *txt)
{
    if (!s_msg) return;
    lv_label_set_text(s_msg, txt);
    lv_obj_remove_flag(s_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_msg);
}

static void _show_current(void)
{
    if (s_count <= 0) {
        _show_empty();
        return;
    }
    if (s_index < 0) s_index = 0;
    if (s_index >= s_count) s_index = s_count - 1;

    _teardown_player();
    if (s_msg) lv_obj_add_flag(s_msg, LV_OBJ_FLAG_HIDDEN);

    const char *path = s_paths[s_index];
    if (s_name) lv_label_set_text(s_name, _base(path));
    _show_counter();

    s_player = clip_open(path, &s_info);
    if (!s_player || clip_frame_count(s_player) <= 0) {
        if (s_canvas) lv_obj_invalidate(s_canvas);
        _update_bar();
        _show_msg("NO CLIP\nrun video_optimize.py");
        return;
    }

    s_frame = 0;
    /* First frame's segment is loaded incrementally by the loader timer; the
     * loader also runs while "playing" starts, so playback begins as soon as
     * the segment is resident. */
    clip_seek(s_player, 0);
    _render_frame();
    _play_start();

#if COS_VIDEO_FPS_PROFILE
    _profile_reset();
#endif

    if (s_restore_miss) s_restore_miss = false;
    else _write_history(path);
}

static void _show_empty(void)
{
    _teardown_player();
    if (s_canvas) lv_obj_invalidate(s_canvas);
    if (s_name) lv_label_set_text(s_name, "");
    _show_counter();
    _update_bar();
    _show_msg("NO VIDEOS");
}

/* ------------------------------------------------------------------ */
/* File manager (single-folder window)                                */
/* ------------------------------------------------------------------ */

static bool _parent_of(const char *path, char *out, size_t sz)
{
    if (!path || !path[0]) return false;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;

    const char *slash = NULL;
    for (int i = (int)len - 1; i >= 0; i--) {
        if (path[i] == '/') { slash = path + i; break; }
    }
    if (!slash) return false;
    size_t pl = (size_t)(slash - path);
    if (pl >= sz) return false;
    if (pl == 0) pl = 1;
    memcpy(out, path, pl);
    out[pl] = '\0';
    return true;
}

static int _fm_cmp(const void *a, const void *b)
{
    const _fm_entry_t *ea = (const _fm_entry_t *)a;
    const _fm_entry_t *eb = (const _fm_entry_t *)b;
    /* ".." always first, then folders, then files */
    if (ea->kind != eb->kind) return (int)ea->kind - (int)eb->kind;
    return strcasecmp(ea->name, eb->name);
}

static void _fm_items_free(void)
{
    if (s_fm_items) {
        cos_free(s_fm_items);
        s_fm_items = NULL;
    }
    s_fm_item_count = 0;
    s_fm_cap = 0;
}

static bool _fm_items_reserve(int need)
{
    if (need <= s_fm_cap) return true;
    if (need <= 0) return true;
    if (need > FM_MAX_VISIBLE) need = FM_MAX_VISIBLE;

    _fm_entry_t *p = (_fm_entry_t *)cos_realloc(s_fm_items,
                                               (size_t)need * sizeof(_fm_entry_t));
    if (!p) {
        COS_LOG_E("Video: items grow FAIL need=%d", need);
        return false;
    }
    s_fm_items = p;
    s_fm_cap = need;
    return true;
}

/* List one folder for the FM.
 *
 * The card holds no video files at all: every video is a folder under .clip/.
 * So a folder's contents are
 *   - the clip packages inside <dir>/.clip   (shown as "<name>.mp4")
 *   - its real sub-folders                   (drill down)
 * and .clip itself is never shown (it is the storage, not the model).
 * Listing the raw folder as well would show nothing but ".clip", which is
 * exactly how the FM ended up empty. */
static int _fm_read_dir(const char *dir)
{
    _fm_items_free();
    if (!dir || !dir[0]) return 0;

    int cnt = 0;

    /* 1) clip packages inside <dir>/.clip. Scan into a heap scratch buffer:
     * VIDEO_MAX * COS_FS_PATH_MAX is far too big for the UI task stack. */
    char (*found)[COS_FS_PATH_MAX] =
        (char (*)[COS_FS_PATH_MAX])cos_malloc(VIDEO_MAX * COS_FS_PATH_MAX);
    int nclip = found ? _scan_clip_dir(dir, found, VIDEO_MAX) : 0;
    for (int i = 0; i < nclip; i++) {
        const char *bn = _base(found[i]);
        if (!_fm_items_reserve(cnt + 1)) break;
        _fm_entry_t *e = &s_fm_items[cnt];
        strncpy(e->name, bn, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->kind = FM_ENT_FILE;
        cnt++;
    }
    cos_free(found);

    /* 2) real sub-folders (never leave VIDEO_ROOT) */
    cos_dir_t d = cos_storage_dir_open(dir);
    if (d) {
        size_t dl = strlen(dir);
        bool slash_tail = (dl > 0 && dir[dl - 1] == '/');
        char name[COS_FS_NAME_MAX];
        cos_fs_type_t t;
        while (cos_storage_dir_read_ex(d, name, sizeof(name), &t) == COS_OK) {
            if (name[0] == '\0' || name[0] == '.') continue;  /* . .. .clip */
            char full[COS_FS_PATH_MAX];
            size_t nl = strlen(name);
            if (dl + nl + 2 > sizeof(full)) continue;
            memcpy(full, dir, dl);
            if (!slash_tail) full[dl] = '/';
            strcpy(full + dl + (slash_tail ? 0 : 1), name);

            bool is_dir = (t == COS_FS_TYPE_DIR) || cos_storage_is_dir(full);
            if (!is_dir) continue;               /* loose files are ignored */

            if (!_fm_items_reserve(cnt + 1)) break;
            _fm_entry_t *e = &s_fm_items[cnt];
            strncpy(e->name, name, sizeof(e->name) - 1);
            e->name[sizeof(e->name) - 1] = '\0';
            e->kind = FM_ENT_DIR;
            cnt++;
        }
        cos_storage_dir_close(d);
    }

    if (cnt > FM_MAX_CHILD) cnt = FM_MAX_CHILD;

    /* 3) synthetic ".." row, exactly like a desktop file manager. Sorting puts
     * it first (FM_ENT_PARENT == 0), and it is only present off the root so
     * the top level cannot be escaped. */
    if (strcmp(dir, VIDEO_ROOT) != 0 && cnt < FM_MAX_CHILD &&
        _fm_items_reserve(cnt + 1)) {
        _fm_entry_t *e = &s_fm_items[cnt];
        strncpy(e->name, "..", sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->kind = FM_ENT_PARENT;
        cnt++;
    }

    if (cnt > 1) qsort(s_fm_items, (size_t)cnt, sizeof(_fm_entry_t), _fm_cmp);
    s_fm_item_count = cnt;
    return cnt;
}

static void _fm_marq_stop(void)
{
    if (s_fm_marq) {
        lv_timer_delete(s_fm_marq);
        s_fm_marq = NULL;
    }
    s_fm_marq_on = false;
    s_fm_marq_x = 0;
    s_fm_marq_seg = 0;
}

static void _fm_marq_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fm_title || !s_fm_marq_on) return;
    s_fm_marq_x -= FM_MARQ_STEP;
    if (s_fm_marq_x <= -s_fm_marq_seg) s_fm_marq_x += s_fm_marq_seg;
    lv_obj_set_x(s_fm_title, s_fm_marq_x);
}

/* Rough pixel width of a 13px line (ASCII 7px, everything else full width). */
static int32_t _text_px(const char *s)
{
    int32_t w = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if (*p < 0x80) { w += 7; p++; continue; }
        int extra = ((*p & 0xE0) == 0xC0) ? 1
                  : ((*p & 0xF0) == 0xE0) ? 2
                  : ((*p & 0xF8) == 0xF0) ? 3 : 0;
        w += 13;
        p++;
        for (int i = 0; i < extra && *p; i++) p++;
    }
    return w;
}

static void _fm_set_path(const char *path)
{
    if (!s_fm_title) return;
    const char *txt = (path && path[0]) ? path : VIDEO_ROOT;
    lv_label_set_text(s_fm_title, txt);

    _fm_marq_stop();
    lv_obj_set_x(s_fm_title, 0);
    lv_obj_set_width(s_fm_title, FM_PATH_W);
    lv_obj_update_layout(s_fm_title);

    int32_t est = _text_px(txt);
    int32_t need = lv_obj_get_width(s_fm_title);
    if (need < est) need = est;
    if (need <= FM_PATH_W) return;

    lv_obj_set_width(s_fm_title, need);
    s_fm_marq_seg = need + 24;
    s_fm_marq_x = 0;
    s_fm_marq_on = true;
    s_fm_marq = lv_timer_create(_fm_marq_cb, FM_MARQ_MS, NULL);
}

static void _fm_open_row_cb(lv_event_t *e);
static void _fm_up_cb(lv_event_t *e);
static void _fm_make_row(int i);
static void _fm_update_window(bool force);
static void _fm_list_scroll_cb(lv_event_t *e);
static void _fm_rebuild(void);
static void _fm_nav(const char *dir);
static void _fm_empty_update(void);
static void _fm_close(void);

static void _fm_update_window(bool force)
{
    if (!s_fm_list || !s_fm_cont) return;

    if (s_fm_item_count <= 0) {
        lv_obj_clean(s_fm_cont);
        lv_obj_set_size(s_fm_cont, 196, 1);
        s_fm_win_first = s_fm_win_last = -1;
        return;
    }

    int32_t sy = lv_obj_get_scroll_y(s_fm_list);
    int32_t h = lv_obj_get_height(s_fm_list);
    if (h <= 0) h = 158;

    int first = (int)(sy / FM_ROW_H) - FM_OVERSCAN;
    if (first < 0) first = 0;
    int last = (int)((sy + h) / FM_ROW_H) + FM_OVERSCAN;
    if (last > s_fm_item_count - 1) last = s_fm_item_count - 1;
    if (!force && first == s_fm_win_first && last == s_fm_win_last) return;

    s_fm_win_first = first;
    s_fm_win_last = last;
    lv_obj_clean(s_fm_cont);
    for (int i = first; i <= last; i++) _fm_make_row(i);
}

static void _fm_list_scroll_cb(lv_event_t *e)
{
    (void)e;
    _fm_update_window(false);
}

static void _fm_make_row(int i)
{
    _fm_entry_t *e = &s_fm_items[i];

    lv_obj_t *row = lv_button_create(s_fm_cont);
    lv_obj_remove_style_all(row);
    /* fixed width: a freshly created container has no layout yet, and a
     * zero/negative width would make the row invisible */
    lv_obj_set_size(row, 196, FM_ROW_H);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(row, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(row, i % 2 ? 10 : 0, 0);
    lv_obj_set_style_bg_opa(row, 40, LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, SHAPE_SM, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_pos(row, 0, i * FM_ROW_H);

    lv_obj_t *ic = lv_label_create(row);
    lv_obj_set_style_text_font(ic, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(ic, lv_color_hex(FM_IS_DIR(e) ? _UI_ACCENT
                                                           : _UI_DIM), 0);
    lv_label_set_text(ic, e->kind == FM_ENT_PARENT ? RI_ARROW_UP_S_LINE
                           : FM_IS_DIR(e) ? RI_FOLDER_3_LINE : RI_PLAY_FILL);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ic, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(row);
    /* file names may be CJK: use the font ladder that has glyphs, never
     * plain montserrat (which renders CJK as boxes) */
    cos_label_set_font_size(lbl, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(lbl, lv_color_hex(FM_IS_DIR(e) ? _UI_ACCENT
                                                           : _UI_TEXT), 0);
    lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    lv_obj_set_width(lbl, FM_IS_DIR(e) ? 128 : 148);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, FM_IS_DIR(e) ? 26 : 22, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(lbl, e->name);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_SCROLLABLE);

    /* Open button: the ONLY thing that triggers an action.
     *
     * The row itself is deliberately inert. A full-width tap target meant to
     * open a file was easy to hit by accident while scrolling, and it made
     * "scroll the list" and "open something" the same gesture. A 30x32 target
     * on the right edge is unambiguous and leaves the rest of the row for
     * dragging. */
    lv_obj_t *open = lv_button_create(row);
    lv_obj_remove_style_all(open);
    lv_obj_set_size(open, 30, FM_ROW_H);
    lv_obj_align(open, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_clear_flag(open, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(open, 0, 0);
    lv_obj_set_style_bg_color(open, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(open, 45, LV_STATE_PRESSED);
    lv_obj_set_style_radius(open, SHAPE_SM, 0);
    lv_obj_add_event_cb(open, _fm_open_row_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)i);

    lv_obj_t *arr = lv_label_create(open);
    lv_obj_set_style_text_font(arr, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(arr, lv_color_hex(FM_IS_DIR(e) ? _UI_ACCENT
                                                              : _UI_DIM), 0);
    lv_label_set_text(arr, FM_IS_DIR(e) ? RI_ARROW_RIGHT_S_LINE
                                        : RI_PLAY_FILL);
    lv_obj_center(arr);
    lv_obj_remove_flag(arr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(arr, LV_OBJ_FLAG_SCROLLABLE);

    /* the name/icon stay non-interactive so a drag lands on the list */
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
}

static void _fm_empty_update(void)
{
    if (s_fm_empty) {
        lv_obj_delete(s_fm_empty);
        s_fm_empty = NULL;
    }
    if (!s_fm_panel || s_fm_item_count > 0) return;

    s_fm_empty = lv_label_create(s_fm_panel);
    cos_label_set_font_size(s_fm_empty, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_fm_empty, lv_color_hex(_UI_DIM), 0);
    lv_obj_align(s_fm_empty, LV_ALIGN_TOP_MID, 0, 100);
    lv_label_set_text(s_fm_empty, "EMPTY FOLDER");
    lv_obj_remove_flag(s_fm_empty, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_fm_empty, LV_OBJ_FLAG_SCROLLABLE);
}

static void _fm_rebuild(void)
{
    if (!s_fm_open || !s_fm_list) return;

    if (!s_fm_cont) {
        s_fm_cont = lv_obj_create(s_fm_list);
        lv_obj_remove_style_all(s_fm_cont);
        lv_obj_clear_flag(s_fm_cont, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(s_fm_cont, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_pos(s_fm_cont, 0, 0);
        lv_obj_add_event_cb(s_fm_list, _fm_list_scroll_cb, LV_EVENT_SCROLL, NULL);
    }
    lv_obj_set_size(s_fm_cont, 196,
                    s_fm_item_count > 0 ? s_fm_item_count * FM_ROW_H : 1);
    lv_obj_clean(s_fm_cont);
    s_fm_win_first = s_fm_win_last = -1;

    /* no parent above the root: dim the button to show it is a dead end */
    if (s_fm_up_lbl) {
        lv_obj_set_style_text_color(s_fm_up_lbl,
            lv_color_hex(strcmp(s_fm_dir, VIDEO_ROOT) == 0 ? 0x3A3D45
                                                           : _UI_TEXT), 0);
    }

    _fm_empty_update();
    _fm_update_window(true);
}

static void _fm_nav(const char *dir)
{
    if (!dir || !dir[0]) return;
    strncpy(s_fm_dir, dir, sizeof(s_fm_dir) - 1);
    s_fm_dir[sizeof(s_fm_dir) - 1] = '\0';

    _fm_read_dir(s_fm_dir);
    _fm_rebuild();
    if (s_fm_list) lv_obj_scroll_to_y(s_fm_list, 0, LV_ANIM_OFF);
    _fm_update_window(true);
    _fm_set_path(s_fm_dir);
    _history_flush();                    /* remember where the FM was left */
}

static void _fm_up_cb(lv_event_t *e)
{
    (void)e;
    if (strcmp(s_fm_dir, VIDEO_ROOT) == 0) return;
    char parent[COS_FS_PATH_MAX];
    if (!_parent_of(s_fm_dir, parent, sizeof(parent))) return;
    size_t rl = strlen(VIDEO_ROOT);
    if (strncmp(parent, VIDEO_ROOT, rl) != 0) return;
    if (parent[rl] != '\0' && parent[rl] != '/') return;
    _fm_nav(parent);
}

/* Right-arrow / play button on a row: the only path to an action. */
static void _fm_open_row_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_fm_item_count) return;

    _fm_entry_t *ent = &s_fm_items[i];

    if (ent->kind == FM_ENT_PARENT) {
        _fm_up_cb(e);                    /* shares the header-up behaviour */
        return;
    }

    char path[COS_FS_PATH_MAX];
    _join(path, sizeof(path), s_fm_dir, ent->name);

    if (ent->kind == FM_ENT_DIR) {
        _fm_nav(path);
        return;
    }

    _write_fm_anchor(path);              /* next FM open returns here */
    _fm_close();
    _open_video_path(path);
}

static void _fm_close_cb(lv_event_t *e)
{
    (void)e;
    _fm_close();
}

/* Jump to the folder of the video being watched and centre it in the list. */
static void _fm_pos_cb(lv_event_t *e)
{
    (void)e;
    if (s_count <= 0 || !s_paths) return;

    char dirbuf[COS_FS_PATH_MAX];
    const char *cur = s_paths[s_index];
    const char *slash = strrchr(cur, '/');
    if (!slash) return;
    size_t dl = (size_t)(slash - cur);
    if (dl == 0 || dl >= sizeof(dirbuf)) return;
    memcpy(dirbuf, cur, dl);
    dirbuf[dl] = '\0';

    size_t rl = strlen(VIDEO_ROOT);
    if (strncmp(dirbuf, VIDEO_ROOT, rl) != 0) return;
    if (strcmp(dirbuf, s_fm_dir) != 0) _fm_nav(dirbuf);

    const char *want = _base(cur);
    for (int i = 0; i < s_fm_item_count; i++) {
        if (s_fm_items[i].kind == FM_ENT_FILE &&
            strcmp(s_fm_items[i].name, want) == 0) {
            int32_t y = i * FM_ROW_H - (158 - FM_ROW_H) / 2;
            if (y < 0) y = 0;
            lv_obj_scroll_to_y(s_fm_list, y, LV_ANIM_OFF);
            _fm_update_window(true);
            return;
        }
    }
}

static void _fm_close(void)
{
    if (!s_fm_open) return;
    s_fm_open = false;

    _fm_marq_stop();
    _fm_items_free();

    s_fm_cont = NULL;                    /* deleted with the mask */
    s_fm_empty = NULL;
    s_fm_win_first = s_fm_win_last = -1;

    if (s_fm_mask) { lv_obj_delete(s_fm_mask); s_fm_mask = NULL; }
    s_fm_panel = NULL;
    s_fm_list = NULL;
    s_fm_title = NULL;
    s_fm_path_hack = NULL;
    s_fm_up_btn = NULL;
    s_fm_up_lbl = NULL;
    s_fm_pos_btn = NULL;
    s_fm_pos_img = NULL;
}

static void _fm_open(void);

static void _fm_open_cb(lv_event_t *e)
{
    (void)e;
    _fm_open();
}

static void _fm_open(void)
{
    if (s_fm_open) return;
    s_fm_open = true;

    /* start folder: remembered folder, else the anchor's folder, else root */
    char start[COS_FS_PATH_MAX];
    start[0] = '\0';
    size_t rl = strlen(VIDEO_ROOT);
    if (s_fm_dir[0] && cos_storage_is_dir(s_fm_dir) &&
        strncmp(s_fm_dir, VIDEO_ROOT, rl) == 0 && s_fm_dir[rl] <= '/') {
        strncpy(start, s_fm_dir, sizeof(start) - 1);
    } else if (s_fm_anchor[0]) {
        const char *slash = strrchr(s_fm_anchor, '/');
        if (slash) {
            size_t dl = (size_t)(slash - s_fm_anchor);
            if (dl > 0 && dl < sizeof(start)) {
                memcpy(start, s_fm_anchor, dl);
                start[dl] = '\0';
                if (!cos_storage_is_dir(start)) start[0] = '\0';
            }
        }
    }
    if (!start[0]) strncpy(start, VIDEO_ROOT, sizeof(start) - 1);
    start[sizeof(start) - 1] = '\0';
    COS_LOG_I("Video: fm open %s", start);

    s_fm_mask = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_fm_mask);
    lv_obj_set_size(s_fm_mask, 240, 240);
    lv_obj_set_pos(s_fm_mask, 0, 0);
    lv_obj_set_style_bg_color(s_fm_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_fm_mask, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_fm_mask, 0, 0);
    lv_obj_clear_flag(s_fm_mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_fm_mask, _fm_close_cb, LV_EVENT_CLICKED, NULL);

    s_fm_panel = lv_obj_create(s_fm_mask);
    lv_obj_remove_style_all(s_fm_panel);
    lv_obj_set_size(s_fm_panel, 212, 216);
    lv_obj_set_pos(s_fm_panel, 14, 12);
    lv_obj_set_style_bg_opa(s_fm_panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(s_fm_panel, 0, 0);
    lv_obj_set_style_border_width(s_fm_panel, 0, 0);
    lv_obj_clear_flag(s_fm_panel, LV_OBJ_FLAG_SCROLLABLE);

    s_fm_up_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_up_btn);
    lv_obj_set_size(s_fm_up_btn, FM_BTN_SZ, FM_BTN_SZ);
    lv_obj_set_pos(s_fm_up_btn, 4, FM_HDR_Y);
    lv_obj_set_style_bg_color(s_fm_up_btn, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(s_fm_up_btn, 18, 0);
    lv_obj_set_style_bg_opa(s_fm_up_btn, 70, LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_fm_up_btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(s_fm_up_btn, 0, 0);
    lv_obj_set_style_pad_all(s_fm_up_btn, 0, 0);
    lv_obj_add_event_cb(s_fm_up_btn, _fm_up_cb, LV_EVENT_CLICKED, NULL);
    s_fm_up_lbl = lv_label_create(s_fm_up_btn);
    lv_obj_set_style_text_font(s_fm_up_lbl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(s_fm_up_lbl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(s_fm_up_lbl, RI_ARROW_UP_S_LINE);
    lv_obj_center(s_fm_up_lbl);
    lv_obj_remove_flag(s_fm_up_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_fm_up_lbl, LV_OBJ_FLAG_SCROLLABLE);

    /* path host: fixed width, does not clip its child, so the label can be
     * wider than the box and be panned by the marquee timer */
    s_fm_path_hack = lv_obj_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_path_hack);
    lv_obj_set_size(s_fm_path_hack, FM_PATH_W, FM_PATH_H);
    lv_obj_set_pos(s_fm_path_hack, 4 + FM_BTN_SZ + FM_HDR_GAP, FM_HDR_Y + 3);
    lv_obj_set_style_bg_opa(s_fm_path_hack, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_fm_path_hack, 0, 0);
    lv_obj_set_style_pad_all(s_fm_path_hack, 0, 0);
    lv_obj_clear_flag(s_fm_path_hack, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_fm_path_hack, LV_OBJ_FLAG_CLICKABLE);

    s_fm_title = lv_label_create(s_fm_path_hack);
    cos_label_set_font_size(s_fm_title, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_fm_title, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_opa(s_fm_title, LV_OPA_COVER, 0);
    lv_obj_set_width(s_fm_title, FM_PATH_W);
    lv_obj_set_pos(s_fm_title, 0, 0);
    lv_label_set_long_mode(s_fm_title, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_align(s_fm_title, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(s_fm_title, start);
    lv_obj_remove_flag(s_fm_title, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_fm_title, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *close = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(close);
    lv_obj_set_size(close, FM_BTN_SZ, FM_BTN_SZ);
    lv_obj_set_pos(close, 212 - 4 - FM_BTN_SZ, FM_HDR_Y);
    lv_obj_set_style_bg_color(close, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(close, 18, 0);
    lv_obj_set_style_bg_opa(close, 70, LV_STATE_PRESSED);
    lv_obj_set_style_radius(close, SHAPE_SM, 0);
    lv_obj_set_style_border_width(close, 0, 0);
    lv_obj_set_style_pad_all(close, 0, 0);
    lv_obj_add_event_cb(close, _fm_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(close);
    lv_obj_set_style_text_font(cl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(cl, RI_CLOSE_FILL);
    lv_obj_center(cl);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_SCROLLABLE);

    s_fm_list = lv_obj_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_list);
    lv_obj_set_size(s_fm_list, 200, 158);
    lv_obj_set_pos(s_fm_list, 6, 40);
    lv_obj_set_style_radius(s_fm_list, SHAPE_MD, 0);
    lv_obj_set_style_pad_all(s_fm_list, 0, 0);
    lv_obj_set_style_border_width(s_fm_list, 0, 0);
    lv_obj_add_flag(s_fm_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_fm_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_fm_list, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(s_fm_list, LV_SCROLL_SNAP_NONE);
    lv_obj_set_style_bg_color(s_fm_list, lv_color_hex(_UI_DIM), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_fm_list, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_fm_list, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_bottom(s_fm_list, 36, 0);   /* room for the FAB */

    s_fm_cont = NULL;
    s_fm_win_first = s_fm_win_last = -1;

    s_fm_pos_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_pos_btn);
    lv_obj_set_size(s_fm_pos_btn, 40, 30);
    lv_obj_set_pos(s_fm_pos_btn, 86, 172);
    lv_obj_set_style_bg_color(s_fm_pos_btn, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(s_fm_pos_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_fm_pos_btn, SHAPE_FULL, 0);
    lv_obj_set_style_border_width(s_fm_pos_btn, 0, 0);
    lv_obj_add_event_cb(s_fm_pos_btn, _fm_pos_cb, LV_EVENT_CLICKED, NULL);
    s_fm_pos_img = lv_image_create(s_fm_pos_btn);
    lv_image_set_src(s_fm_pos_img, &cos_icon_position);
    lv_obj_center(s_fm_pos_img);
    lv_obj_remove_flag(s_fm_pos_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_fm_pos_img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_img_recolor_opa(s_fm_pos_img, LV_OPA_COVER, 0);
    lv_obj_set_style_img_recolor(s_fm_pos_img, lv_color_hex(_UI_TEXT), 0);

    _fm_nav(start);
}

/* ------------------------------------------------------------------ */
/* Stars (favorites) overlay — same model as Album's                  */
/* ------------------------------------------------------------------ */

static void _stars_free_data(void)
{
    for (int i = 0; i < s_stars_count; i++) {
        if (s_stars_paths) cos_free(s_stars_paths[i]);
    }
    cos_free(s_stars_paths);    s_stars_paths = NULL;
    cos_free(s_stars_active);   s_stars_active = NULL;
    cos_free(s_stars_star_img); s_stars_star_img = NULL;
    s_stars_count = 0;
}

/* Rewrite stars.txt keeping only the still-active entries. */
static void _stars_write_file(void)
{
    cos_storage_mkdir_recursive(VIDEO_HIST_DIR);
    size_t cap = 16;
    for (int i = 0; i < s_stars_count; i++) {
        if (s_stars_active[i]) cap += strlen(s_stars_paths[i]) + 2;
    }
    char *buf = (char *)cos_malloc(cap);
    if (!buf) return;
    size_t n = 0;
    for (int i = 0; i < s_stars_count; i++) {
        if (!s_stars_active[i]) continue;
        n += (size_t)snprintf(buf + n, cap - n, "%s\n", s_stars_paths[i]);
    }
    buf[n] = '\0';
    cos_storage_write_file(VIDEO_STARS_FILE, buf, n);
    cos_free(buf);
}

static bool _stars_contains(const char *buf, const char *path)
{
    size_t plen = strlen(path);
    for (const char *p = buf; *p; ) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == ' ' ||
                         p[l - 1] == '\t')) l--;
        if (l == plen && strncmp(p, path, plen) == 0) return true;
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static void _stars_append(const char *path)
{
    if (!path || !*path) return;
    cos_storage_mkdir_recursive(VIDEO_HIST_DIR);

    char *buf = NULL;
    size_t len = 0;
    if (cos_storage_is_file(VIDEO_STARS_FILE)) {
        buf = cos_storage_read_file(VIDEO_STARS_FILE);
        if (buf) {
            if (_stars_contains(buf, path)) { cos_free(buf); return; }
            len = strlen(buf);
        }
    }

    size_t add = strlen(path) + 1;
    char *out = (char *)cos_malloc(len + add + 1);
    if (!out) { cos_free(buf); return; }

    size_t n = 0;
    if (buf) {
        n = len;
        memcpy(out, buf, len);
        if (n > 0 && out[n - 1] != '\n') out[n++] = '\n';
    }
    memcpy(out + n, path, strlen(path));
    n += strlen(path);
    out[n++] = '\n';
    out[n] = '\0';

    cos_storage_write_file(VIDEO_STARS_FILE, out, n);
    cos_free(out);
    cos_free(buf);
}

/* Drop one path (the video was deleted). */
static void _stars_forget(const char *path)
{
    if (!path || !*path) return;
    if (!cos_storage_is_file(VIDEO_STARS_FILE)) return;

    char *buf = cos_storage_read_file(VIDEO_STARS_FILE);
    if (!buf) return;

    size_t cap = strlen(buf) + 1;
    char *out = (char *)cos_malloc(cap);
    if (!out) { cos_free(buf); return; }

    size_t plen = strlen(path);
    size_t n = 0;
    for (char *p = buf; *p; ) {
        char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' ||
                           p[len - 1] == '\t')) len--;
        if (len > 0 && !(len == plen && strncmp(p, path, plen) == 0)) {
            memcpy(out + n, p, len);
            n += len;
            out[n++] = '\n';
        }
        if (!nl) break;
        p = nl + 1;
    }
    out[n] = '\0';
    cos_storage_write_file(VIDEO_STARS_FILE, out, n);
    cos_free(out);
    cos_free(buf);
}

/* Load stars.txt; entries whose file vanished are dropped. */
static void _stars_load(void)
{
    _stars_free_data();
    if (!cos_storage_is_file(VIDEO_STARS_FILE)) return;
    char *buf = cos_storage_read_file(VIDEO_STARS_FILE);
    if (!buf) return;

    int cnt = 0;
    for (char *p = buf; *p; ) {
        char *nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' ||
                           p[len - 1] == '\t')) len--;
        if (len > 0) cnt++;
        if (!nl) break;
        p = nl + 1;
    }
    if (cnt == 0) { cos_free(buf); return; }

    char **paths = (char **)cos_malloc((size_t)cnt * sizeof(char *));
    bool  *act   = (bool  *)cos_malloc((size_t)cnt * sizeof(bool));
    if (!paths || !act) {
        cos_free(paths); cos_free(act); cos_free(buf);
        return;
    }

    int i = 0;
    for (char *p = buf; *p && i < cnt; ) {
        char *nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' ||
                           p[len - 1] == '\t')) len--;
        if (len > 0) {
            char *s = (char *)cos_malloc((size_t)len + 1);
            if (s) {
                memcpy(s, p, (size_t)len);
                s[len] = '\0';
                if (cos_storage_is_file(s)) {
                    paths[i] = s;
                    act[i] = true;
                    i++;
                } else {
                    cos_free(s);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    cos_free(buf);
    s_stars_paths = paths;
    s_stars_active = act;
    s_stars_count = i;
}

static void _stars_close(void);

static void _stars_set_star(int i, bool active)
{
    if (!s_stars_star_img || !s_stars_star_img[i]) return;
    lv_obj_set_style_img_recolor(s_stars_star_img[i],
        lv_color_hex(active ? _UI_STAR_ON : _UI_STAR_OFF), 0);
    lv_obj_set_style_img_recolor_opa(s_stars_star_img[i], LV_OPA_COVER, 0);
}

static void _stars_star_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_stop_bubbling(e);
    if (i < 0 || i >= s_stars_count) return;
    s_stars_active[i] = !s_stars_active[i];
    _stars_write_file();
    _stars_set_star(i, s_stars_active[i]);
}

static void _stars_arrow_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_stop_bubbling(e);
    if (i < 0 || i >= s_stars_count) return;

    char path[COS_FS_PATH_MAX];
    strncpy(path, s_stars_paths[i], sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';
    _write_fm_anchor(path);
    if (_open_video_path(path)) {
        _stars_close();
    } else {
        COS_LOG_W("Video: stars open fail %s", path);
    }
}

static void _stars_rebuild(void)
{
    if (!s_stars_open || !s_stars_list) return;
    lv_obj_clean(s_stars_list);

    cos_free(s_stars_star_img);          /* rows (and stars) are gone now */
    s_stars_star_img = NULL;

    if (s_stars_count == 0) {
        lv_obj_t *msg = lv_label_create(s_stars_list);
        cos_label_set_font_size(msg, COS_FONT_SIZE_MICRO);
        lv_obj_set_style_text_color(msg, lv_color_hex(_UI_DIM), 0);
        lv_obj_align(msg, LV_ALIGN_TOP_MID, 0, 14);
        lv_label_set_text(msg, "NO STARS YET");
        lv_obj_remove_flag(msg, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(msg, LV_OBJ_FLAG_SCROLLABLE);
        return;
    }

    s_stars_star_img = (lv_obj_t **)cos_malloc((size_t)s_stars_count *
                                               sizeof(lv_obj_t *));
    if (!s_stars_star_img) return;
    for (int i = 0; i < s_stars_count; i++) s_stars_star_img[i] = NULL;

    for (int i = 0; i < s_stars_count; i++) {
        lv_obj_t *row = lv_button_create(s_stars_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 196, FM_ROW_H);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(row, lv_color_hex(_UI_TEXT), 0);
        lv_obj_set_style_bg_opa(row, i % 2 ? 12 : 0, 0);
        lv_obj_set_style_radius(row, SHAPE_SM, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_pos(row, 2, i * FM_ROW_H);

        lv_obj_t *lbl = lv_label_create(row);
        cos_label_set_font_size(lbl, COS_FONT_SIZE_MICRO);
        lv_obj_set_style_text_color(lbl, lv_color_hex(_UI_TEXT), 0);
        lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
        lv_obj_set_width(lbl, 104);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 8, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_CLIP);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_LEFT, 0);
        lv_label_set_text(lbl, _base(s_stars_paths[i]));
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *starbtn = lv_button_create(row);
        lv_obj_remove_style_all(starbtn);
        lv_obj_set_size(starbtn, 34, FM_ROW_H);
        lv_obj_align(starbtn, LV_ALIGN_RIGHT_MID, -40, 0);
        lv_obj_clear_flag(starbtn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(starbtn, 0, 0);
        lv_obj_set_style_bg_opa(starbtn, 60, LV_STATE_PRESSED);
        lv_obj_set_style_radius(starbtn, SHAPE_SM, 0);
        lv_obj_add_event_cb(starbtn, _stars_star_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        lv_obj_t *star = lv_image_create(starbtn);
        lv_image_set_src(star, &cos_icon_star);
        lv_obj_center(star);
        lv_obj_remove_flag(star, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(star, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_img_recolor_opa(star, LV_OPA_COVER, 0);
        s_stars_star_img[i] = star;
        _stars_set_star(i, s_stars_active[i]);

        lv_obj_t *arrbtn = lv_button_create(row);
        lv_obj_remove_style_all(arrbtn);
        lv_obj_set_size(arrbtn, 34, FM_ROW_H);
        lv_obj_align(arrbtn, LV_ALIGN_RIGHT_MID, -2, 0);
        lv_obj_clear_flag(arrbtn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(arrbtn, 0, 0);
        lv_obj_set_style_bg_opa(arrbtn, 60, LV_STATE_PRESSED);
        lv_obj_set_style_radius(arrbtn, SHAPE_SM, 0);
        lv_obj_add_event_cb(arrbtn, _stars_arrow_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        lv_obj_t *arr = lv_label_create(arrbtn);
        lv_obj_set_style_text_font(arr, &COS_FONT_ICON, 0);
        lv_obj_set_style_text_color(arr, lv_color_hex(_UI_DIM), 0);
        lv_label_set_text(arr, RI_ARROW_RIGHT_S_LINE);
        lv_obj_center(arr);
        lv_obj_remove_flag(arr, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(arr, LV_OBJ_FLAG_SCROLLABLE);
    }
}

static void _stars_close_cb(lv_event_t *e) { (void)e; _stars_close(); }

static void _stars_close(void)
{
    if (!s_stars_open) return;
    s_stars_open = false;
    if (s_stars_mask) { lv_obj_delete(s_stars_mask); s_stars_mask = NULL; }
    s_stars_panel = NULL;
    s_stars_list = NULL;
    s_stars_fab_btn = NULL;
    s_stars_fab_img = NULL;
    _stars_free_data();
}

/* Bottom FAB in the stars panel: favorite the video being watched. */
static void _stars_fab_cb(lv_event_t *e)
{
    (void)e;
    if (s_count <= 0) return;
    _stars_append(s_paths[s_index]);
    _stars_load();
    _stars_rebuild();
    COS_LOG_I("Video: starred %s", s_paths[s_index]);
}

static void _stars_open(void)
{
    if (s_stars_open) return;
    s_stars_open = true;
    COS_LOG_I("Video: stars open");

    s_stars_mask = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_stars_mask);
    lv_obj_set_size(s_stars_mask, 240, 240);
    lv_obj_set_pos(s_stars_mask, 0, 0);
    lv_obj_set_style_bg_color(s_stars_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_stars_mask, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_stars_mask, 0, 0);
    lv_obj_clear_flag(s_stars_mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_stars_mask, _stars_close_cb, LV_EVENT_CLICKED, NULL);

    s_stars_panel = lv_obj_create(s_stars_mask);
    lv_obj_remove_style_all(s_stars_panel);
    lv_obj_set_size(s_stars_panel, 212, 198);
    lv_obj_set_pos(s_stars_panel, 14, 30);
    lv_obj_set_style_bg_opa(s_stars_panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(s_stars_panel, 0, 0);
    lv_obj_set_style_border_width(s_stars_panel, 0, 0);
    lv_obj_clear_flag(s_stars_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(s_stars_panel);
    cos_label_set_font_size(hdr, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(hdr, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_size(hdr, 140, 18);
    lv_obj_set_pos(hdr, 14, 10);
    lv_label_set_long_mode(hdr, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(hdr, "Stars");
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *close = lv_button_create(s_stars_panel);
    lv_obj_remove_style_all(close);
    lv_obj_set_size(close, 26, 22);
    lv_obj_set_pos(close, 176, 8);
    lv_obj_set_style_bg_color(close, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(close, 18, 0);
    lv_obj_set_style_radius(close, SHAPE_SM, 0);
    lv_obj_add_event_cb(close, _stars_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(close);
    lv_obj_set_style_text_font(cl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(cl, RI_CLOSE_FILL);
    lv_obj_center(cl);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_SCROLLABLE);

    s_stars_list = lv_obj_create(s_stars_panel);
    lv_obj_remove_style_all(s_stars_list);
    lv_obj_set_size(s_stars_list, 200, 148);
    lv_obj_set_pos(s_stars_list, 6, 38);
    lv_obj_set_style_radius(s_stars_list, SHAPE_MD, 0);
    lv_obj_set_style_pad_all(s_stars_list, 0, 0);
    lv_obj_set_style_border_width(s_stars_list, 0, 0);
    lv_obj_add_flag(s_stars_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_stars_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_stars_list, LV_DIR_VER);
    lv_obj_set_scroll_snap_y(s_stars_list, LV_SCROLL_SNAP_NONE);
    lv_obj_set_style_bg_color(s_stars_list, lv_color_hex(_UI_DIM), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_stars_list, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_stars_list, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_pad_bottom(s_stars_list, 36, 0);

    s_stars_fab_btn = lv_button_create(s_stars_panel);
    lv_obj_remove_style_all(s_stars_fab_btn);
    lv_obj_set_size(s_stars_fab_btn, 40, 30);
    lv_obj_set_pos(s_stars_fab_btn, 86, 160);
    lv_obj_set_style_bg_color(s_stars_fab_btn, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(s_stars_fab_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_stars_fab_btn, SHAPE_FULL, 0);
    lv_obj_set_style_border_width(s_stars_fab_btn, 0, 0);
    lv_obj_add_event_cb(s_stars_fab_btn, _stars_fab_cb, LV_EVENT_CLICKED, NULL);
    s_stars_fab_img = lv_image_create(s_stars_fab_btn);
    lv_image_set_src(s_stars_fab_img, &cos_icon_star);
    lv_obj_center(s_stars_fab_img);
    lv_obj_remove_flag(s_stars_fab_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_stars_fab_img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_img_recolor_opa(s_stars_fab_img, LV_OPA_COVER, 0);
    lv_obj_set_style_img_recolor(s_stars_fab_img, lv_color_hex(_UI_STAR_ON), 0);

    _stars_load();
    _stars_rebuild();
}

static void _star_btn_cb(lv_event_t *e) { (void)e; _stars_open(); }

/* ------------------------------------------------------------------ */
/* Nav / capsule actions                                              */
/* ------------------------------------------------------------------ */

static void _prev_cb(lv_event_t *e)
{
    (void)e;
    if (s_count <= 0) return;
    s_index = (s_index + s_count - 1) % s_count;
    _show_current();
}

static void _next_cb(lv_event_t *e)
{
    (void)e;
    if (s_count <= 0) return;
    s_index = (s_index + 1) % s_count;
    _show_current();
}

static void _trash_cb(lv_event_t *e)
{
    (void)e;
    if (s_count <= 0) return;

    const char *path = s_paths[s_index];
    COS_LOG_I("Video: delete %s", path);

    /* Only the .clip package exists on the card (the source video is never
     * copied), so deleting the package IS the delete. Recompute the path
     * instead of trusting clip_info, which may belong to another clip. */
    clip_info_t victim;
    if (clip_probe(path, &victim) && cos_storage_is_dir(victim.clip_dir)) {
        cos_storage_rm_recursive(victim.clip_dir);
    }
    _stars_forget(path);

    for (int i = s_index; i < s_count - 1; i++) {
        memcpy(s_paths[i], s_paths[i + 1], COS_FS_PATH_MAX);
    }
    s_count--;
    if (s_count <= 0) {
        s_index = 0;
        _show_empty();
        return;
    }
    if (s_index >= s_count) s_index = s_count - 1;
    _show_current();
}

/* ------------------------------------------------------------------ */
/* UI construction                                                    */
/* ------------------------------------------------------------------ */

static lv_obj_t *_make_btn(lv_obj_t *parent, int w, int h, uint32_t bg,
                           lv_align_t align, int x, int y,
                           lv_event_cb_t cb, const char *icon)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_70, 0);
    lv_obj_set_style_radius(btn, SHAPE_MD, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_align(btn, align, x, y);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(lbl, icon);
    lv_obj_center(lbl);
    return btn;
}

static lv_obj_t *_make_img_btn(lv_obj_t *parent, int w, int h, uint32_t bg,
                               lv_align_t align, int x, int y,
                               lv_event_cb_t cb, const lv_image_dsc_t *img)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, SHAPE_MD, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_align(btn, align, x, y);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *icon = lv_image_create(btn);
    lv_image_set_src(icon, img);
    lv_obj_center(icon);
    return btn;
}

/* The floating bar: a slim pill above the capsule. It is one touch target;
 * the knob/fill are redrawn from state on every frame. */
/* Build one bar (container + track + fill + knob) at an absolute y.
 * Returns the container; the caller keeps track/fill/knob via out params. */
static lv_obj_t *_make_bar(lv_obj_t *parent, int y,
                           lv_obj_t **track, lv_obj_t **fill,
                           lv_obj_t **knob, lv_event_cb_t cb,
                           uint32_t fill_color)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, BAR_W, BAR_H);
    lv_obj_set_pos(bar, BAR_X, y);
    lv_obj_set_style_bg_color(bar, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bar, BAR_H / 2, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_PRESS_LOST, NULL);

    /* track: the unfilled remainder, inset so the knob has room to travel */
    *track = lv_obj_create(bar);
    lv_obj_remove_style_all(*track);
    lv_obj_set_size(*track, BAR_W - BAR_KNOB_SZ, BAR_TRACK_H);
    lv_obj_set_pos(*track, BAR_KNOB_SZ / 2, (BAR_H - BAR_TRACK_H) / 2);
    lv_obj_set_style_bg_color(*track, lv_color_hex(_UI_TRACK), 0);
    lv_obj_set_style_bg_opa(*track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*track, BAR_TRACK_H / 2, 0);
    lv_obj_set_style_border_width(*track, 0, 0);
    lv_obj_clear_flag(*track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(*track, LV_OBJ_FLAG_CLICKABLE);

    /* fill: drawn on top of the track, width set from the current value */
    *fill = lv_obj_create(bar);
    lv_obj_remove_style_all(*fill);
    lv_obj_set_size(*fill, 0, BAR_TRACK_H);
    lv_obj_set_pos(*fill, BAR_KNOB_SZ / 2, (BAR_H - BAR_TRACK_H) / 2);
    lv_obj_set_style_bg_color(*fill, lv_color_hex(fill_color), 0);
    lv_obj_set_style_bg_opa(*fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*fill, BAR_TRACK_H / 2, 0);
    lv_obj_set_style_border_width(*fill, 0, 0);
    lv_obj_clear_flag(*fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(*fill, LV_OBJ_FLAG_CLICKABLE);

    /* knob */
    *knob = lv_obj_create(bar);
    lv_obj_remove_style_all(*knob);
    lv_obj_set_size(*knob, BAR_KNOB_SZ, BAR_KNOB_SZ);
    lv_obj_set_pos(*knob, 0, (BAR_H - BAR_KNOB_SZ) / 2);
    lv_obj_set_style_bg_color(*knob, lv_color_hex(fill_color), 0);
    lv_obj_set_style_bg_opa(*knob, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(*knob, 0, 0);
    lv_obj_clear_flag(*knob, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(*knob, LV_OBJ_FLAG_CLICKABLE);

    return bar;
}

/* Build a bar's value label at x=BAR_VAL_X, vertically centred on its bar. */
static lv_obj_t *_make_bar_label(lv_obj_t *parent, int y, int h)
{
    lv_obj_t *lbl = lv_label_create(parent);
    cos_label_set_font_size(lbl, COS_FONT_SIZE_TINY);
    lv_obj_set_style_text_color(lbl, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    lv_obj_set_width(lbl, BAR_VAL_W);
    lv_obj_set_pos(lbl, BAR_VAL_X, y + (h - 12) / 2);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_SCROLLABLE);
    return lbl;
}

/* Two permanent bars, stacked above the action capsule:
 *   progress (blue) with "0:12/0:43" on the right
 *   rate     (amber) with "1.50x"     on the right
 * Having both visible at once removes the old mode switch entirely. */
static void _build_bar(lv_obj_t *parent)
{
    _make_bar(parent, BAR_PROG_Y, &s_pbar_track, &s_pbar_fill,
              &s_pbar_knob, _pbar_event_cb, _UI_ACCENT);
    s_pbar = lv_obj_get_parent(s_pbar_track);
    s_pbar_val = _make_bar_label(parent, BAR_PROG_Y, BAR_H);

    _make_bar(parent, BAR_RATE_Y, &s_rbar_track, &s_rbar_fill,
              &s_rbar_knob, _rbar_event_cb, _UI_STAR_ON);
    s_rbar = lv_obj_get_parent(s_rbar_track);
    s_rbar_val = _make_bar_label(parent, BAR_RATE_Y, BAR_H);
}

static void _build_ui(cos_activity_t *act)
{
    s_root = cos_activity_get_view(act);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(_UI_BG), 0);
    cos_round_clip(s_root);

    /* scrolling file name */
    s_name = lv_label_create(s_root);
    lv_obj_set_width(s_name, VIDEO_NAME_W);
    lv_label_set_long_mode(s_name, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(s_name, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_text_font(s_name, &lv_font_montserrat_14, 0);
    lv_obj_align(s_name, LV_ALIGN_TOP_MID, 0, 24);

    /* Video frame: an lv_image fed by clip_get_frame(), plus a transparent
     * lv_button on top that is the actual gesture target.
     *
     * Using the image itself for taps was unreliable: lv_image sizes itself to
     * the bitmap (a 240x134 frame in a 238x90 CONTAIN box), its hit-test
     * depends on pixels, and a src=NULL frame has no area at all. A dedicated
     * transparent button with a fixed size sidesteps every one of those. */
    s_canvas = lv_image_create(s_root);
    lv_image_set_scale(s_canvas, LV_SCALE_NONE);
    lv_obj_set_size(s_canvas, 238, VIDEO_H);
    lv_obj_set_pos(s_canvas, 1, VIDEO_Y);
    lv_image_set_inner_align(s_canvas, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);

    /* gesture layer: same box, transparent, receives every tap */
    s_gesture = lv_button_create(s_root);
    lv_obj_remove_style_all(s_gesture);
    lv_obj_set_size(s_gesture, 238, VIDEO_H);
    lv_obj_set_pos(s_gesture, 1, VIDEO_Y);
    lv_obj_set_style_bg_opa(s_gesture, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(s_gesture, LV_OPA_20, LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_gesture, 0, 0);
    lv_obj_set_style_border_width(s_gesture, 0, 0);
    lv_obj_set_style_pad_all(s_gesture, 0, 0);
    lv_obj_clear_flag(s_gesture, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_gesture, LV_OBJ_FLAG_CLICKABLE);
    /* LVGL's own click recognition drives the taps: SHORT_CLICKED is the
     * single tap, DOUBLE_CLICKED the second one of a pair. See _frame_event_cb. */
    lv_obj_add_event_cb(s_gesture, _frame_event_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(s_gesture, _frame_event_cb, LV_EVENT_DOUBLE_CLICKED, NULL);
    lv_obj_add_event_cb(s_gesture, _frame_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_gesture, _frame_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_gesture, _frame_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_gesture, _frame_event_cb, LV_EVENT_PRESS_LOST, NULL);

    /* left / right arrows */
    s_prev_btn = _make_btn(s_root, 30, 56, _UI_BTN_BG, LV_ALIGN_LEFT_MID, 2, 0,
                           _prev_cb, RI_ARROW_LEFT_S_LINE);
    s_next_btn = _make_btn(s_root, 30, 56, _UI_BTN_BG, LV_ALIGN_RIGHT_MID, -2, 0,
                           _next_cb, RI_ARROW_RIGHT_S_LINE);

    /* floating progress / rate bar, above the capsule */
    _build_bar(s_root);

    /* bottom action capsule: delete + file manager + stars.
     * Shrunk from 156x56 to 140x44: the two bars above it need the vertical
     * room, and the round panel clips the capsule's lower corners anyway. */
    s_capsule = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_capsule);
    lv_obj_set_size(s_capsule, CAPSULE_W, CAPSULE_H);
    lv_obj_set_style_bg_color(s_capsule, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(s_capsule, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_capsule, CAPSULE_H / 2, 0);
    lv_obj_set_style_border_width(s_capsule, 0, 0);
    lv_obj_set_pos(s_capsule, (240 - CAPSULE_W) / 2, CAPSULE_Y);
    lv_obj_clear_flag(s_capsule, LV_OBJ_FLAG_SCROLLABLE);

    s_trash_btn = _make_img_btn(s_capsule, 38, CAPSULE_H - 8, _UI_CAPSULE,
                                LV_ALIGN_LEFT_MID, 6, 0,
                                _trash_cb, &cos_icon_delete);
    s_fm_btn = _make_img_btn(s_capsule, 38, CAPSULE_H - 8, _UI_CAPSULE,
                             LV_ALIGN_CENTER, 0, 0,
                             _fm_open_cb, &cos_icon_fm);
    s_star_btn = _make_img_btn(s_capsule, 38, CAPSULE_H - 8, _UI_CAPSULE,
                               LV_ALIGN_RIGHT_MID, -6, 0,
                               _star_btn_cb, &cos_icon_star);

    /* counter */
    s_counter = lv_label_create(s_root);
    lv_obj_set_style_text_color(s_counter, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_font(s_counter, &lv_font_montserrat_12, 0);
    lv_obj_align(s_counter, LV_ALIGN_BOTTOM_LEFT, 8, -16);

    /* message */
    s_msg = lv_label_create(s_root);
    lv_obj_set_style_text_color(s_msg, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_font(s_msg, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_align(s_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_msg, 180);
    lv_obj_align(s_msg, LV_ALIGN_TOP_MID, 0, 120);
    lv_obj_add_flag(s_msg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_msg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_msg, LV_OBJ_FLAG_SCROLLABLE);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

/* Right-swipe unwinds the top overlay first; with everything closed it
 * falls through to the system (exits the app).
 *
 * Waking the display is itself a double tap, and that tap is delivered to the
 * app as a normal press/drag/release. A lazy swipe right after waking the
 * screen therefore looked exactly like "swipe right to exit" and dropped the
 * user out of the app. Any gesture that starts within WAKE_GRACE_MS of the
 * display coming back is swallowed here: the user's intent was to wake the
 * screen, not to navigate. */
static bool _swipe_back_cb(cos_activity_t *self, lv_dir_t dir)
{
    (void)self;
    (void)dir;

    if (s_resume_tick && (lv_tick_get() - s_resume_tick) < WAKE_GRACE_MS) {
        COS_LOG_I("Video: swipe ignored (%u ms after resume)",
                  (unsigned)(lv_tick_get() - s_resume_tick));
        return true;                     /* consumed: do not exit */
    }

    if (s_stars_open) { _stars_close(); return true; }
    if (s_fm_open)    { _fm_close();    return true; }
    return false;
}

static void _on_enter(cos_activity_t *act)
{
    s_act = act;
    s_resume_tick = lv_tick_get();
    cos_activity_set_swipe_back_handler(act, _swipe_back_cb);
    _build_ui(act);

    char hist[COS_FS_PATH_MAX];
    if (_read_history(hist, sizeof(hist)) && _is_video_ext(_base(hist))) {
        if (!_open_video_path(hist)) {
            _show_empty();
            _fm_open();
        }
    } else {
        _show_empty();
        _fm_open();
    }
}

/* Leaving the app (or being paused) must stop the timer: it reads the SD on
 * every tick and would keep the UI task busy behind another screen. */
static void _on_pause(cos_activity_t *act)
{
    (void)act;
    _play_stop();
    s_dragging = false;
}

static void _on_resume(cos_activity_t *act)
{
    (void)act;
    /* start the wake-grace window: the touch that woke the display also
     * reaches this app as a press/drag/release */
    s_resume_tick = lv_tick_get();
    /* a finished clip stays finished on resume */
    int total = s_player ? clip_frame_count(s_player) : 0;
    if (s_player && total > 0 && s_frame < total - 1) _play_start();
}

static void _on_destroy(cos_activity_t *act)
{
    (void)act;
    _teardown_player();
    _stars_close();
    if (s_fm_open) _fm_close();
    _free_paths();

    s_root = NULL;
    s_canvas = NULL;
    s_gesture = NULL;
    s_name = NULL;
    s_counter = NULL;
    s_msg = NULL;
    s_capsule = NULL;
    s_pbar = NULL;
    s_pbar_track = NULL;
    s_pbar_fill = NULL;
    s_pbar_knob = NULL;
    s_pbar_val = NULL;
    s_rbar = NULL;
    s_rbar_track = NULL;
    s_rbar_fill = NULL;
    s_rbar_knob = NULL;
    s_rbar_val = NULL;
    s_act = NULL;
}

static const cos_activity_lifecycle_t s_lifecycle = {
    .on_enter   = _on_enter,
    .on_destroy = _on_destroy,
    .on_pause   = _on_pause,
    .on_resume  = _on_resume,
};

void cos_video_enter(void)
{
    COS_LOG_I("Video: enter");
    cos_activity_t *act = cos_activity_create(&s_lifecycle);
    if (!act) {
        COS_LOG_E("Video: activity create FAIL");
        return;
    }
    cos_activity_set_type(act, COS_ACTIVITY_TYPE_APP);
    cos_activity_enter(act);
}
