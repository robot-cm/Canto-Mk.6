/**
 * @file cos_texthub.c
 * @brief Texthub - native C text reader (.txt/.md) for /sdcard/texthub/
 *
 * Replaces the old JS app (apps/texthub) which crashed with
 * JERRY_FATAL_OUT_OF_MEMORY because it synchronously enumerated every file
 * under /sdcard/texthub/ into the fixed 512KB JerryScript heap.
 *
 * C version design:
 *   - File Manager (FM) overlay = single-folder window (like a desktop OS
 *     file manager), NOT a tree: only the current folder is listed; tapping a
 *     folder enters it, tapping a file opens it. The header carries an "up"
 *     button plus the current path (pixel-marquee when too long) and a close
 *     button. Only one folder's entries live in memory at a time.
 *   - Chunked reading: files <= 128KB load in one shot; larger files are
 *     read segment-by-segment (16KB, newline-aligned) on scroll end.
 *   - History: /sdcard/history/texthub/latest.txt stores the last opened
 *     file path (line 1), reading position permille (line 2), the FM anchor
 *     (line 3: last file opened from the FM) and the FM's current folder
 *     (line 4); the last file is auto-opened on entry (FM shown when
 *     absent).
 *   - UI (240x240 round, Album style): floating filename on top, prev/next
 *     arrows, bottom action capsule (delete + FM), bottom-left indicator.
 *     The capsule and arrows hide while the text scrolls and return when
 *     scrolling stops. English only; CJK shown via jbm_13's han_sans_13
 *     fallback.
 *
 * UI layout (all inside the round clipping region):
 *   System statusbar: y0..24 (owned by the framework)
 *   Floating filename: top-mid (0,24), w132, circular marquee
 *   Prev/next arrows: 30x56 at left/right mid
 *   Text card: x14 y60 w212 h132, rounded, drag-to-scroll
 *   Action capsule: 112x56 pill at bottom-mid (0,-12): delete + FM icons
 *   Bottom: bottom-left (8,-16), "idx/total | seg x"
 *
 * FM overlay layout (212x216 panel at 14,12):
 *   Header y8..32: [up 24x24] | path label (w144, marquee) | [close 24x24]
 *   List   (6,40) 200x148: 6 rows of 24px, dirs first, virtualised
 *   Locate FAB 40x30 at (86,172) -> jump to the current file's folder
 */

#include "cos_texthub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#include "cos_log.h"
#include "cos_config.h"
#include "cos_mem.h"
#include "cos_activity.h"
#include "cos_service_storage.h"
#include "cos_storage_paths.h"
#include "cos_font.h"
#include "cos_icon.h"
#include "cos_theme.h"
#include "input/touch/cos_touch.h"
#include "ui/system/cos_round_clip.h"
#include "cos_round_keyboard.h"
#include "lvgl.h"

#if COS_RTOS_TYPE == COS_RTOS_FREERTOS
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif

#define COS_LOG_TAG "Texthub"

/* ------------------------------------------------------------------ */
/* Config                                                             */
/* ------------------------------------------------------------------ */

#define TH_DIR          "/sdcard/texthub"
#define TH_HIST_DIR     "/sdcard/history/texthub"
#define TH_HIST_FILE    "/sdcard/history/texthub/latest.txt"
#define TH_STARS_FILE   "/sdcard/history/th_stars.txt"

/* 一次性目录整理:首次打开时把大文件夹横向拆分。锁文件存在则跳过。 */
#define TH_TIDY_LOCK        "/sdcard/texthub/TIDY_LOCK"
#define TH_TIDY_THRESHOLD   100    /* 文件夹内文件数超过该值就拆分 */
#define TH_TIDY_CHUNK       100    /* 每个拆分后子文件夹最多文件数 */

#define TH_READ_ONCE_MAX   (128 * 1024)   /* files this size load at once  */
#define TH_SEG_BYTES       (16 * 1024)    /* chunk size for large files    */
#define TH_SEG_LINE_MAX    (4096)         /* guard against one giant line  */
#define TH_MAX_FILE_SIZE   (32 * 1024 * 1024) /* refuse anything bigger    */
#define TH_FM_MAX_CHILD    300            /* entries listed per folder     */
#define TH_FM_MAX_VISIBLE  2048           /* visible rows cap (model only) */
#define TH_FM_OVERSCAN     3              /* rows kept above/below viewport */
#define TH_FM_ROW_H        24             /* compact row spacing (TINY 10px) */
#define TH_ICON_SZ         24             /* capsule / FAB icon display size */
#define TH_ICON_ROW        20             /* per-row star icon in Stars list */

#define TH_NAME_W          132            /* floating filename width      */

/* FM header: single-folder window (no tree). The path label is pixel-scrolled
 * when the current directory string is wider than the label. */
#define TH_FM_HDR_Y        8              /* header row y (panel-local)   */
#define TH_FM_BTN_SZ       24             /* up / close button size       */
#define TH_FM_HDR_GAP      6              /* gap between up btn and path  */
#define TH_FM_PATH_W       144            /* scrolling path label width   */
#define TH_FM_PATH_H       18
#define TH_FM_MARQ_STEP    1              /* px per marquee tick          */
#define TH_FM_MARQ_MS      40             /* marquee tick period (25px/s) */
#define TH_FM_TIPS_Y       204            /* root-dir tip (screen y)      */

#define _UI_BG        0x111319            /* C_SURFACE                     */
#define _UI_CARD      0xDFE2EA            /* C_ON_SURFACE (card stroke)     */
#define _UI_CARD_OPA  8
#define _UI_TEXT      0xDFE2EA            /* C_ON_SURFACE                  */
#define _UI_DIM       0xC0C6D5            /* C_ON_SURFACE_VARIANT          */
#define _UI_ACCENT    0xAAC7FF            /* C_PRIMARY                     */
#define _UI_BTN_BG    0x191C21            /* C_SURFACE_CONTAINER_LOW       */
#define _UI_CAPSULE   0x282A30            /* C_SURFACE_CONTAINER_HIGH      */
#define _UI_PANEL     0x191C21            /* C_SURFACE_CONTAINER_LOW       */

#define _UI_STAR_ON    0xFFC83D           /* favorited: highlighted gold  */
#define _UI_STAR_OFF   0x4A4D55           /* canceled: low-brightness     */

/* ------------------------------------------------------------------ */
/* Types                                                              */
/* ------------------------------------------------------------------ */

/* One entry of the folder currently shown by the FM. Flat: the FM is a
 * single-folder window (like a desktop OS), never a tree. */
typedef struct {
    char name[COS_FS_NAME_MAX];
    bool is_dir;
    bool is_parent;          /* synthetic ".." row: go up one level */
} th_entry_t;

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

static cos_activity_t *s_act;
static lv_obj_t *s_root, *s_name, *s_card, *s_body, *s_bottom;
static lv_obj_t *s_prev_btn, *s_next_btn;              /* side arrows   */
static lv_obj_t *s_pj_btn;                             /* PageJump button under right arrow */
static lv_obj_t *s_capsule, *s_trash_btn, *s_fm_btn, *s_star_btn;  /* capsule bar */

/* generated by scripts/icon/webp2c.py (compiled into the firmware) */
extern const lv_image_dsc_t cos_icon_fm;
extern const lv_image_dsc_t cos_icon_delete;
extern const lv_image_dsc_t cos_icon_star;
extern const lv_image_dsc_t cos_icon_position;
extern const lv_image_dsc_t cos_icon_goto;

/* current file */
static char     *s_cur_path;             /* full path or NULL            */
static char     *s_cur_dir;              /* parent dir or NULL           */
static int       s_cur_idx;              /* index inside same-dir list   */
static int       s_cur_total;
/* reading position (permille 0..10000) persisted to history on exit */
static uint32_t  s_cur_pos;              /* 0 = top, 10000 = end         */
static bool      s_restoring;            /* suppress scroll callbacks during restore */

/* text buffer */
static cos_file_t s_fp = COS_FILE_INVALID;
static char      *s_text;                /* full text (small) or segment */
static uint32_t   s_size;
static bool       s_seg_mode;
static uint32_t   s_seg_start, s_seg_end, s_seg_idx;

/* file manager overlay (single-folder window) */
static bool       s_fm_open;
static lv_obj_t  *s_fm_mask, *s_fm_panel, *s_fm_list, *s_fm_path;
static lv_obj_t  *s_fm_up_btn, *s_fm_up_lbl;      /* [↑] parent button     */
static lv_obj_t  *s_fm_path_hack;                 /* unclipped marquee host */
static lv_obj_t  *s_fm_empty;                     /* "EMPTY FOLDER" label  */
static lv_obj_t  *s_fm_pos_btn, *s_fm_pos_img;    /* bottom floating locate */
static th_entry_t *s_fm_items;                    /* entries of s_fm_dir   */
static int        s_fm_item_count;
static int        s_fm_cap;                       /* allocated items capacity */
static lv_obj_t  *s_fm_cont;                      /* virtual rows container */
static int        s_fm_win_first = -1, s_fm_win_last = -1;  /* rendered range */
static char       s_fm_dir[COS_FS_PATH_MAX];      /* folder shown by the FM */
/* 列表滚动位置(单位:行)。目录里有几十个条目时,退出 App 再进 FM 必须回到
 * 上次看到的那一行,否则每次都要从头翻。存行号而不是像素:行高变化/
 * 窗口尺寸变化后仍然有效,只有行数变少时才钳到末行。 */
static int        s_fm_top_row;
static char       s_fm_anchor[COS_FS_PATH_MAX];   /* last file opened from FM
                                                   * (history line 3: the FM
                                                   * reopens this folder and
                                                   * scrolls to the file) */
/* path marquee: pixel scroll for paths wider than TH_FM_PATH_W */
static lv_timer_t *s_fm_marq;
static int         s_fm_marq_x;
static int32_t     s_fm_marq_seg;                 /* one period in px     */
static bool        s_fm_marq_on;

/* Stars (favorites) overlay — flat list of paths from TH_STARS_FILE */
static bool       s_stars_open;
static lv_obj_t  *s_stars_mask, *s_stars_panel, *s_stars_list;
static lv_obj_t  *s_stars_fab_btn, *s_stars_fab_img;  /* bottom floating favorite */
static char     **s_stars_paths;     /* one full path per line              */
static bool      *s_stars_active;    /* true = still present in the file   */
static int        s_stars_count;
static lv_obj_t **s_stars_star_img;  /* star image per row (for recolor)   */

/* PageJump overlay: floating panel with a numeric input (8 source lines/page) */
static bool       s_pj_open;
static lv_obj_t  *s_pj_mask, *s_pj_panel, *s_pj_ta, *s_pj_kb, *s_pj_info;
static uint32_t   s_pj_lines;        /* cached line count of current file  */
static uint32_t   s_pj_pages;        /* ceil(lines / 8)                    */
static char       s_pj_last[12];     /* last valid input (for revert)      */
static bool       s_pj_guard;        /* suppress VALUE_CHANGED while fixing */

/* ------------------------------------------------------------------ */
/* Helpers                                                            */
/* ------------------------------------------------------------------ */

static const char *_base(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static bool _is_text_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot[1] == '\0') return false;
    const char *e = dot + 1;
    return (strcasecmp(e, "txt") == 0) || (strcasecmp(e, "md") == 0);
}

static void _dir_of(const char *path, char *buf, size_t sz)
{
    const char *s = strrchr(path, '/');
    size_t len = s ? (size_t)(s - path) : 0;
    if (len >= sz) len = sz - 1;
    memcpy(buf, path, len);
    buf[len] = '\0';
    if (len == 0) strcpy(buf, "/");
}

static int _cmp_name(const void *a, const void *b)
{
    const char *const *pa = (const char *const *)a;
    const char *const *pb = (const char *const *)b;
    return strcasecmp(*pa, *pb);
}

/* ------------------------------------------------------------------ */
/* Text loading                                                       */
/* ------------------------------------------------------------------ */

static void _free_text(void)
{
    if (s_fp != COS_FILE_INVALID) {
        cos_storage_file_close(s_fp);
        s_fp = COS_FILE_INVALID;
    }
    if (s_text) {
        cos_free(s_text);
        s_text = NULL;
    }
    s_seg_mode = false;
    s_seg_start = s_seg_end = s_seg_idx = 0;
    s_pj_lines = 0;
    s_pj_pages = 0;
}

/* Read one segment (newline-aligned) starting at s_seg_end (or 0 for seg 0)
 * into s_text, advancing s_seg_start / s_seg_end. */
static bool _seg_load(uint32_t idx)
{
    if (s_fp == COS_FILE_INVALID) return false;

    uint32_t start = (idx == 0) ? 0 : s_seg_end;
    if (start >= s_size) return false;

    if (cos_storage_file_seek(s_fp, start) != COS_OK) return false;

    char stack_buf[TH_SEG_BYTES];
    ssize_t rd = cos_storage_file_read(s_fp, stack_buf, TH_SEG_BYTES);
    if (rd <= 0) return false;
    uint32_t len = (uint32_t)rd;

    /* keep last whole line unless we reached EOF */
    if (start + len < s_size) {
        int32_t i = (int32_t)len - 1;
        while (i >= 0 && stack_buf[i] != '\n') i--;
        if (i >= 0) {
            len = (uint32_t)i + 1;               /* keep the '\n' */
        } else if (len > TH_SEG_LINE_MAX) {
            len = TH_SEG_LINE_MAX;               /* one giant line: clamp */
        }
        if (len == 0) return false;              /* nothing to show yet  */
    }

    char *txt = (char *)cos_malloc(len + 1);
    if (!txt) return false;
    memcpy(txt, stack_buf, len);
    txt[len] = '\0';

    if (s_text) cos_free(s_text);
    s_text = txt;
    s_seg_idx    = idx;
    s_seg_start  = start;
    s_seg_end    = start + len;
    return true;
}

static void _update_bar(void)
{
    /* filename (marquee handled by LVGL SCROLL_CIRCULAR) */
    if (s_cur_path) {
        lv_label_set_text(s_name, _base(s_cur_path));
    } else {
        lv_label_set_text(s_name, "Texthub");
    }

    /* bottom indicator */
    char buf[40];
    if (s_cur_total > 0) {
        if (s_seg_mode) {
            snprintf(buf, sizeof(buf), "%d/%d | seg %u",
                     s_cur_idx + 1, s_cur_total, (unsigned)(s_seg_idx + 1));
        } else {
            snprintf(buf, sizeof(buf), "%d/%d", s_cur_idx + 1, s_cur_total);
        }
    } else {
        strcpy(buf, "");
    }
    lv_label_set_text(s_bottom, buf);
}

static void _seg_next(void)
{
    if (s_seg_end >= s_size) return;
    uint32_t next = s_seg_idx + 1;
    if (_seg_load(next)) {
        lv_label_set_text(s_body, s_text);
        lv_obj_update_layout(s_card);
        lv_obj_scroll_to_y(s_card, 0, LV_ANIM_OFF);
        _update_bar();
    }
}

static void _seg_prev(void)
{
    if (s_seg_idx == 0) return;
    if (_seg_load(s_seg_idx - 1)) {
        lv_label_set_text(s_body, s_text);
        lv_obj_update_layout(s_card);
        lv_obj_scroll_to_y(s_card, LV_COORD_MAX, LV_ANIM_OFF);
        _update_bar();
    }
}

/* Update s_cur_pos (permille 0..10000) from the current scroll state. */
static void _update_cur_pos(void)
{
    if (!s_cur_path || s_size == 0) { s_cur_pos = 0; return; }

    int32_t sy = lv_obj_get_scroll_y(s_card);
    int32_t max_y = sy + lv_obj_get_scroll_bottom(s_card);
    if (max_y < 0) max_y = 0;

    if (!s_seg_mode) {
        s_cur_pos = (max_y > 0) ? (uint32_t)((uint64_t)sy * 10000 / (uint32_t)max_y) : 0;
    } else {
        /* position in file = seg_start + ratio inside the segment */
        uint32_t seg_len = s_seg_end - s_seg_start;
        uint32_t in_seg  = (max_y > 0)
            ? (uint32_t)((uint64_t)sy * seg_len / (uint32_t)max_y)
            : 0;
        s_cur_pos = (uint32_t)(((uint64_t)(s_seg_start + in_seg) * 10000) / s_size);
    }
    if (s_cur_pos > 10000) s_cur_pos = 10000;
}

/* Load a segment starting at an arbitrary byte offset (history restore).
 * Displayed segment number is approximated by start / TH_SEG_BYTES. */
static bool _seg_load_at(uint32_t start)
{
    if (s_fp == COS_FILE_INVALID) return false;
    if (start >= s_size) return false;
    if (cos_storage_file_seek(s_fp, start) != COS_OK) return false;

    char stack_buf[TH_SEG_BYTES];
    ssize_t rd = cos_storage_file_read(s_fp, stack_buf, TH_SEG_BYTES);
    if (rd <= 0) return false;
    uint32_t len = (uint32_t)rd;

    if (start + len < s_size) {
        int32_t i = (int32_t)len - 1;
        while (i >= 0 && stack_buf[i] != '\n') i--;
        if (i >= 0) {
            len = (uint32_t)i + 1;
        } else if (len > TH_SEG_LINE_MAX) {
            len = TH_SEG_LINE_MAX;
        }
        if (len == 0) return false;
    }

    char *txt = (char *)cos_malloc(len + 1);
    if (!txt) return false;
    memcpy(txt, stack_buf, len);
    txt[len] = '\0';

    if (s_text) cos_free(s_text);
    s_text = txt;
    s_seg_idx    = start / TH_SEG_BYTES;  /* approximate, display only */
    s_seg_start  = start;
    s_seg_end    = start + len;
    return true;
}

/* Restore reading position (permille 0..10000) right after _open_path. */
static void _restore_pos(uint32_t pos)
{
    if (!s_card || !s_cur_path || pos == 0 || pos > 10000) return;

    s_restoring = true;   /* suppress SCROLL_END handler during restore */
    if (!s_seg_mode) {
        int32_t max_y = lv_obj_get_scroll_y(s_card) + lv_obj_get_scroll_bottom(s_card);
        if (max_y > 0) {
            lv_obj_scroll_to_y(s_card, (int32_t)((uint64_t)max_y * pos / 10000), LV_ANIM_OFF);
        }
    } else {
        /* resume from a byte offset; segment granularity is acceptable */
        uint32_t byte = (uint32_t)((uint64_t)s_size * pos / 10000);
        if (_seg_load_at(byte)) {
            lv_label_set_text(s_body, s_text);
            lv_obj_update_layout(s_card);
            lv_obj_scroll_to_y(s_card, 0, LV_ANIM_OFF);
            _update_bar();
        }
    }
    s_restoring = false;
    _update_cur_pos();
}

/* ------------------------------------------------------------------ */
/* PageJump overlay (8 source lines per page, fuzzy jump)             */
/* ------------------------------------------------------------------ */

/* Count lines of the currently open file (cached per file). A trailing
 * newline does not start an extra line; an empty file has 0 lines. */
static uint32_t _pj_count_lines(void)
{
    if (s_pj_lines) return s_pj_lines;
    if (s_fp == COS_FILE_INVALID || s_size == 0) return 0;
    if (cos_storage_file_seek(s_fp, 0) != COS_OK) return 0;

    char buf[2048];
    uint32_t pos = 0, lines = 0;
    char last = '\n';
    while (pos < s_size) {
        uint32_t want = s_size - pos;
        if (want > sizeof(buf)) want = sizeof(buf);
        ssize_t rd = cos_storage_file_read(s_fp, buf, want);
        if (rd <= 0) break;
        for (ssize_t i = 0; i < rd; i++) {
            if (buf[i] == '\n') lines++;
            last = buf[i];
        }
        pos += (uint32_t)rd;
    }
    if (pos > 0 && last != '\n') lines++;
    s_pj_lines = lines;
    return lines;
}

static void _write_history(const char *path, uint32_t pos);   /* fwd */

/* Byte offset of the first byte of line_idx (0-based). */
static bool _pj_line_offset(uint32_t line_idx, uint32_t *out)
{
    if (line_idx == 0) { *out = 0; return true; }
    if (s_fp == COS_FILE_INVALID || s_size == 0) return false;
    if (cos_storage_file_seek(s_fp, 0) != COS_OK) return false;

    char buf[2048];
    uint32_t pos = 0, line = 0;
    while (pos < s_size) {
        uint32_t want = s_size - pos;
        if (want > sizeof(buf)) want = sizeof(buf);
        ssize_t rd = cos_storage_file_read(s_fp, buf, want);
        if (rd <= 0) break;
        for (ssize_t i = 0; i < rd; i++) {
            if (buf[i] == '\n') {
                line++;
                if (line == line_idx) {
                    *out = pos + (uint32_t)i + 1;
                    return true;
                }
            }
        }
        pos += (uint32_t)rd;
    }
    return false;
}

static uint32_t _pj_cur_page(void)
{
    if (s_pj_lines == 0) return 0;
    _update_cur_pos();
    uint32_t line = (uint32_t)((uint64_t)s_cur_pos * s_pj_lines / 10000);
    if (line >= s_pj_lines) line = s_pj_lines - 1;
    return line / 8u + 1u;
}

static int _pj_digits(uint32_t v)
{
    int d = 1;
    while (v >= 10u) { v /= 10u; d++; }
    return d;
}

/* Fuzzy jump to page (1-based): locate the first line of the page and
 * scroll proportionally (small files) or load the segment at that byte
 * offset (large files). */
static void _pj_jump(uint32_t page)
{
    if (!s_cur_path || s_pj_lines == 0) return;
    if (page < 1u) page = 1u;
    if (s_pj_pages && page > s_pj_pages) page = s_pj_pages;

    uint32_t target_line = (page - 1u) * 8u;
    if (target_line >= s_pj_lines) return;

    uint32_t off = 0;
    if (!_pj_line_offset(target_line, &off)) return;

    s_restoring = true;
    if (!s_seg_mode) {
        int32_t max_y = lv_obj_get_scroll_y(s_card) + lv_obj_get_scroll_bottom(s_card);
        if (max_y < 0) max_y = 0;
        int32_t y = (s_size > 0)
            ? (int32_t)((uint64_t)max_y * off / s_size) : 0;
        lv_obj_scroll_to_y(s_card, y, LV_ANIM_OFF);
    } else {
        if (_seg_load_at(off)) {
            lv_label_set_text(s_body, s_text);
            lv_obj_update_layout(s_card);
            lv_obj_scroll_to_y(s_card, 0, LV_ANIM_OFF);
            _update_bar();
        }
    }
    s_restoring = false;
    _update_cur_pos();
    if (s_cur_path) _write_history(s_cur_path, s_cur_pos);
    COS_LOG_I("Texthub: page jump %u/%u (line %u, off %u)",
              (unsigned)page, (unsigned)s_pj_pages,
              (unsigned)target_line, (unsigned)off);
}

static void _pj_close(void)
{
    if (!s_pj_open) return;
    s_pj_open = false;
    if (s_pj_mask) lv_obj_delete(s_pj_mask);
    s_pj_mask = s_pj_panel = s_pj_ta = s_pj_kb = s_pj_info = NULL;
    s_pj_guard = false;
    s_pj_last[0] = '\0';
}

static void _pj_mask_cb(lv_event_t *e)
{
    (void)e;
    _pj_close();   /* tap outside the panel: resume reading */
}

static void _pj_open_kb(void)
{
    if (!s_pj_open || s_pj_kb) return;
    s_pj_kb = cos_round_keyboard_create(s_pj_mask);
    if (!s_pj_kb) return;
    cos_round_keyboard_set_mode(s_pj_kb, COS_RKB_MODE_NUM);
    cos_round_keyboard_set_textarea(s_pj_kb, s_pj_ta);
    /* keyboard occupies y120..240: move the panel up so the input stays visible */
    if (s_pj_panel) lv_obj_set_pos(s_pj_panel, 54, 24);
}

static void _pj_ta_cb(lv_event_t *e)
{
    (void)e;
    _pj_open_kb();
}

static void _pj_value_cb(lv_event_t *e)
{
    (void)e;
    if (s_pj_guard || !s_pj_ta) return;
    const char *txt = lv_textarea_get_text(s_pj_ta);
    if (!txt) return;
    if (txt[0] == '\0') { s_pj_last[0] = '\0'; return; }

    char *end = NULL;
    unsigned long v = strtoul(txt, &end, 10);
    bool ok = (end && *end == '\0' && v >= 1u &&
               (s_pj_pages == 0 || v <= s_pj_pages));
    if (!ok) {
        s_pj_guard = true;
        lv_textarea_set_text(s_pj_ta, s_pj_last);
        if (s_pj_last[0])
            lv_textarea_set_cursor_pos(s_pj_ta, (int32_t)strlen(s_pj_last));
        s_pj_guard = false;
        return;
    }
    if (strlen(txt) < sizeof(s_pj_last))
        strcpy(s_pj_last, txt);
}

static void _pj_ready_cb(lv_event_t *e)
{
    (void)e;
    if (!s_pj_ta) return;
    const char *txt = lv_textarea_get_text(s_pj_ta);
    if (!txt || txt[0] == '\0') return;
    char *end = NULL;
    unsigned long v = strtoul(txt, &end, 10);
    if (!end || *end != '\0' || v < 1u) return;
    if (s_pj_pages && v > s_pj_pages) return;
    _pj_jump((uint32_t)v);
    _pj_close();
}

static void _pj_open(void)
{
    if (s_pj_open || !s_cur_path) return;
    s_pj_open = true;

    uint32_t lines = _pj_count_lines();
    s_pj_pages = (lines + 7u) / 8u;
    uint32_t cur_page = _pj_cur_page();
    s_pj_last[0] = '\0';
    s_pj_guard = false;

    s_pj_mask = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_pj_mask);
    lv_obj_set_size(s_pj_mask, 240, 240);
    lv_obj_set_pos(s_pj_mask, 0, 0);
    lv_obj_set_style_bg_color(s_pj_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_pj_mask, 150, 0);
    lv_obj_set_style_radius(s_pj_mask, 0, 0);
    lv_obj_clear_flag(s_pj_mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_pj_mask, _pj_mask_cb, LV_EVENT_CLICKED, NULL);

    s_pj_panel = lv_obj_create(s_pj_mask);
    lv_obj_remove_style_all(s_pj_panel);
    lv_obj_set_size(s_pj_panel, 132, 92);
    lv_obj_set_pos(s_pj_panel, 54, 74);
    lv_obj_set_style_bg_color(s_pj_panel, lv_color_hex(_UI_PANEL), 0);
    lv_obj_set_style_bg_opa(s_pj_panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pj_panel, 14, 0);
    lv_obj_set_style_border_width(s_pj_panel, 0, 0);
    lv_obj_set_style_pad_all(s_pj_panel, 0, 0);
    lv_obj_add_flag(s_pj_panel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_pj_panel, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(s_pj_panel);
    cos_label_set_font_size(hdr, COS_FONT_SIZE_TINY);
    lv_obj_set_style_text_color(hdr, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_size(hdr, 120, 14);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_set_style_text_align(hdr, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(hdr, "PAGE JUMP");
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    s_pj_info = lv_label_create(s_pj_panel);
    cos_label_set_font_size(s_pj_info, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_pj_info, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_size(s_pj_info, 120, 18);
    lv_obj_align(s_pj_info, LV_ALIGN_TOP_MID, 0, 21);
    lv_obj_set_style_text_align(s_pj_info, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_fmt(s_pj_info, "%u / %u",
                          (unsigned)cur_page, (unsigned)s_pj_pages);
    lv_obj_remove_flag(s_pj_info, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_pj_info, LV_OBJ_FLAG_SCROLLABLE);

    s_pj_ta = lv_textarea_create(s_pj_panel);
    lv_obj_set_size(s_pj_ta, 76, 26);
    lv_obj_align(s_pj_ta, LV_ALIGN_BOTTOM_MID, 0, -8);
    lv_obj_set_style_bg_color(s_pj_ta, lv_color_hex(_UI_BG), 0);
    lv_obj_set_style_bg_opa(s_pj_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_pj_ta, 1, 0);
    lv_obj_set_style_border_color(s_pj_ta, lv_color_hex(_UI_ACCENT), 0);
    lv_obj_set_style_radius(s_pj_ta, SHAPE_SM, 0);
    lv_obj_set_style_pad_all(s_pj_ta, 2, 0);
    lv_obj_set_style_text_color(s_pj_ta, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_text_align(s_pj_ta, LV_TEXT_ALIGN_CENTER, 0);
    cos_label_set_font_size(s_pj_ta, COS_FONT_SIZE_MICRO);
    lv_textarea_set_one_line(s_pj_ta, true);
    lv_textarea_set_accepted_chars(s_pj_ta, "0123456789");
    lv_textarea_set_max_length(s_pj_ta,
        (uint32_t)(s_pj_pages ? _pj_digits(s_pj_pages) : 1));
    lv_textarea_set_placeholder_text(s_pj_ta, "Page");
    lv_obj_add_event_cb(s_pj_ta, _pj_ta_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_pj_ta, _pj_value_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_pj_ta, _pj_ready_cb, LV_EVENT_READY, NULL);

    COS_LOG_I("Texthub: PageJump open %u/%u (lines=%u)",
              (unsigned)cur_page, (unsigned)s_pj_pages, (unsigned)lines);
}

static void _pj_btn_cb(lv_event_t *e)
{
    (void)e;
    _pj_open();
}

/* ------------------------------------------------------------------ */
/* Same-directory text file listing (for idx/total and [>] next)      */
/* ------------------------------------------------------------------ */

/* Returns an cos_malloc'd array of cos_strdup'd names (sorted), or NULL. */
static char **_scan_text_names(const char *dir, int *out_count, const char *cur_path, int *out_idx)
{
    *out_count = 0;
    if (out_idx) *out_idx = -1;

    cos_dir_t d = cos_storage_dir_open(dir);
    if (!d) return NULL;

    char **names = NULL;
    int cap = 0, cnt = 0;
    char name[COS_FS_NAME_MAX];

    while (cos_storage_dir_read(d, name, sizeof(name)) == COS_OK) {
        if (name[0] == '\0' || name[0] == '.' || !_is_text_ext(name)) continue;
        if (cnt >= TH_FM_MAX_CHILD) break;
        if (cnt >= cap) {
            int ncap = cap ? cap * 2 : 16;
            char **nn = (char **)cos_realloc(names, (size_t)ncap * sizeof(char *));
            if (!nn) break;
            names = nn;
            cap = ncap;
        }
        names[cnt++] = cos_strdup(name);
    }
    cos_storage_dir_close(d);

    if (cnt == 0) {
        cos_free(names);
        return NULL;
    }
    qsort(names, cnt, sizeof(char *), _cmp_name);

    if (out_idx && cur_path) {
        const char *b = _base(cur_path);
        for (int i = 0; i < cnt; i++) {
            if (strcmp(names[i], b) == 0) { *out_idx = i; break; }
        }
    }
    *out_count = cnt;
    return names;
}

static void _free_names(char **names, int count)
{
    for (int i = 0; i < count; i++) cos_free(names[i]);
    cos_free(names);
}

/* ------------------------------------------------------------------ */
/* Open a file (full path)                                            */
/* ------------------------------------------------------------------ */

static void _show_centered_msg(const char *txt)
{
    if (!s_body) return;
    lv_label_set_text(s_body, txt);
    lv_obj_update_layout(s_card);
    lv_obj_scroll_to_y(s_card, 0, LV_ANIM_OFF);
}

/* 历史文件格式(逐行):
 *   1) 最后打开的文件全路径(空 = 从未打开)
 *   2) 阅读位置(0..10000 千分位)
 *   3) FM 锚点:最后一次从 FM 打开的文件(空 = 无)
 *   4) FM 当前浏览的目录(单文件夹窗口:下次进入 FM 直接回到这里)
 *   5) FM 列表滚动位置(行号,= 视口首行;0 = 顶部)
 * 旧版本第 4 行是 "p1|p2|p3" 展开记录,读取时整行当作一个目录即可:
 * 它含 '|' 不会是合法目录,校验失败自动回落 TH_DIR。
 * 第 5 行缺失(旧版本历史)时按 0 处理,即回到列表顶部。 */
static void _fm_hist_write(const char *path, uint32_t pos)
{
    cos_storage_mkdir_recursive(TH_HIST_DIR);
    char buf[COS_FS_PATH_MAX * 3 + 48];
    int n = snprintf(buf, sizeof(buf), "%s\n%u\n%s\n%s\n%d\n",
                     path ? path : "", (unsigned)pos, s_fm_anchor, s_fm_dir,
                     s_fm_top_row);
    if (n < 0) n = 0;
    if ((size_t)n > sizeof(buf)) n = (int)sizeof(buf);
    cos_storage_write_file(TH_HIST_FILE, buf, (size_t)n);
}

static void _write_history(const char *path, uint32_t pos)
{
    if (!path) return;
    _fm_hist_write(path, pos);
}

static bool _open_path(const char *path)
{
    if (!path || !_is_text_ext(path)) return false;

    cos_file_t fp = cos_storage_file_open_read(path);
    if (fp == COS_FILE_INVALID) {
        COS_LOG_W("Texthub: open fail %s", path);
        _show_centered_msg("OPEN FAIL");
        return false;
    }

    uint32_t size = 0;
    if (cos_storage_file_size(fp, &size) != COS_OK) {
        cos_storage_file_close(fp);
        _show_centered_msg("SIZE FAIL");
        return false;
    }
    if (size > TH_MAX_FILE_SIZE) {
        cos_storage_file_close(fp);
        _show_centered_msg("FILE TOO BIG");
        return false;
    }

    /* release previous file */
    _free_text();
    if (s_cur_path) { cos_free(s_cur_path); s_cur_path = NULL; }
    if (s_cur_dir)  { cos_free(s_cur_dir);  s_cur_dir  = NULL; }

    s_fp  = fp;
    s_size = size;

    if (size <= TH_READ_ONCE_MAX) {
        s_seg_mode = false;
        char *txt = (char *)cos_malloc(size + 1);
        if (!txt) {
            _free_text();
            _show_centered_msg("NO MEM");
            return false;
        }
        ssize_t rd = cos_storage_file_read(fp, txt, size);
        if (rd < 0) rd = 0;
        txt[rd] = '\0';
        s_text = txt;
    } else {
        s_seg_mode = true;
        if (!_seg_load(0)) {
            _free_text();
            _show_centered_msg("READ FAIL");
            return false;
        }
    }

    s_cur_path = cos_strdup(path);
    char dirbuf[COS_FS_PATH_MAX];
    _dir_of(path, dirbuf, sizeof(dirbuf));
    s_cur_dir = cos_strdup(dirbuf);

    /* index / total within the same directory */
    int count = 0, idx = -1;
    char **names = _scan_text_names(s_cur_dir, &count, path, &idx);
    _free_names(names, count);
    s_cur_idx   = (idx >= 0) ? idx : 0;
    s_cur_total = count;

    /* render */
    lv_label_set_text(s_body, s_text);
    lv_obj_update_layout(s_card);
    lv_obj_scroll_to_y(s_card, 0, LV_ANIM_OFF);
    _update_bar();

    /* a fresh file always starts at the top */
    s_cur_pos = 0;
    _write_history(path, s_cur_pos);
    COS_LOG_I("Texthub: opened %s (%u bytes%s)", path, size,
              s_seg_mode ? ", seg-mode" : "");
    return true;
}

/* [>] next file in the same directory */
static void _next_file(void)
{
    if (!s_cur_path || !s_cur_dir) return;

    int count = 0, idx = -1;
    char **names = _scan_text_names(s_cur_dir, &count, s_cur_path, &idx);
    if (!names || idx < 0 || idx >= count - 1) {
        _free_names(names, count);
        return;
    }
    char next_path[COS_FS_PATH_MAX];
    snprintf(next_path, sizeof(next_path), "%s/%s", s_cur_dir, names[idx + 1]);
    _free_names(names, count);

    _open_path(next_path);
}

/* [<] previous file in the same directory */
static void _prev_file(void)
{
    if (!s_cur_path || !s_cur_dir) return;

    int count = 0, idx = -1;
    char **names = _scan_text_names(s_cur_dir, &count, s_cur_path, &idx);
    if (!names || idx <= 0) {
        _free_names(names, count);
        return;
    }
    char prev_path[COS_FS_PATH_MAX];
    snprintf(prev_path, sizeof(prev_path), "%s/%s", s_cur_dir, names[idx - 1]);
    _free_names(names, count);

    _open_path(prev_path);
}

/* Trash can: delete the current file, then open the next one in the same
 * directory (or the first, or show an empty state). */
static void _trash_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cur_path) return;
    COS_LOG_I("Texthub: delete %s", s_cur_path);

    char dirbuf[COS_FS_PATH_MAX];
    strncpy(dirbuf, s_cur_dir ? s_cur_dir : TH_DIR, sizeof(dirbuf) - 1);
    dirbuf[sizeof(dirbuf) - 1] = '\0';
    char cur[COS_FS_PATH_MAX];
    strncpy(cur, s_cur_path, sizeof(cur) - 1);
    cur[sizeof(cur) - 1] = '\0';

    cos_storage_file_remove(s_cur_path);

    /* if the FM anchor points at the deleted file, drop it */
    if (s_fm_anchor[0] && strcmp(s_fm_anchor, cur) == 0) {
        s_fm_anchor[0] = '\0';
    }

    /* if history points at the deleted file, drop the record */
    if (cos_storage_is_file(TH_HIST_FILE)) {
        char *last = cos_storage_read_file(TH_HIST_FILE);
        if (last) {
            size_t cl = strlen(cur);
            if (strncmp(last, cur, cl) == 0 &&
                (last[cl] == '\0' || last[cl] == '\n')) {
                cos_storage_file_remove(TH_HIST_FILE);
            }
            cos_free(last);
        }
    }

    /* release current file */
    _free_text();
    cos_free(s_cur_path); s_cur_path = NULL;
    cos_free(s_cur_dir);  s_cur_dir  = NULL;
    s_cur_idx = s_cur_total = 0;
    s_cur_pos = 0;

    /* reopen the next remaining file, or the first, or empty state */
    int count = 0, idx = -1;
    char **names = _scan_text_names(dirbuf, &count, cur, &idx);
    int target = -1;
    if (names && count > 0) {
        target = (idx >= 0 && idx + 1 < count) ? idx + 1 : 0;
    }
    if (target >= 0) {
        char next_path[COS_FS_PATH_MAX];
        snprintf(next_path, sizeof(next_path), "%s/%s", dirbuf, names[target]);
        _free_names(names, count);
        _open_path(next_path);
    } else {
        _free_names(names, count);
        _show_centered_msg("NO FILES\nTap FM to browse");
        lv_label_set_text(s_name, "Texthub");
        lv_label_set_text(s_bottom, "");
    }
}

/* ------------------------------------------------------------------ */
/* File Manager overlay (single-folder window)                        */
/* ------------------------------------------------------------------ */
/* 与常见桌面 OS 的"单文件夹窗口"一致:一次只列出一个文件夹,没有树形层级。
 *   - 头部: [↑] 上一级按钮 + 当前路径(过长时像素级滚动) + [X] 关闭。
 *   - 列表: 当前文件夹下的子文件夹 + 文本文件,平铺一行一项(目录在前)。
 *   - 点目录 = 进入该目录;点文件 = 打开;
 *   - 已在根目录(TH_DIR)时 [↑] 变暗且无动作(窗口用右上角 X 关闭)。
 * 内存:只保留当前目录的条目数组(≤ TH_FM_MAX_CHILD 项),切换目录即释放,
 * 从根上避免经验 §9.1 记录过的"全量枚举几万文件 OOM"。 */

/* "/a/b/c" -> "/a/b"。已是根或无法拆分时返回 false。 */
static bool _parent_of(const char *path, char *out, size_t sz)
{
    if (!path || !path[0]) return false;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;      /* 去掉尾部 '/' */

    const char *slash = NULL;
    for (int i = (int)len - 1; i >= 0; i--) {
        if (path[i] == '/') { slash = path + i; break; }
    }
    if (!slash) return false;
    size_t pl = (size_t)(slash - path);
    if (pl >= sz) return false;
    if (pl == 0) pl = 1;                                 /* "/x" -> "/" */
    memcpy(out, path, pl);
    out[pl] = '\0';
    return true;
}

static int _fm_cmp(const void *a, const void *b)
{
    const th_entry_t *ea = (const th_entry_t *)a;
    const th_entry_t *eb = (const th_entry_t *)b;
    if (ea->is_parent != eb->is_parent) return ea->is_parent ? -1 : 1;  /* ".." first */
    if (ea->is_dir != eb->is_dir) return eb->is_dir - ea->is_dir;  /* dirs first */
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

/* 按需扩容条目数组(先数后分配能省掉大目录反复 realloc 的抖动) */
static bool _fm_items_reserve(int need)
{
    if (need <= s_fm_cap) return true;
    if (need <= 0) return true;
    if (need > TH_FM_MAX_VISIBLE) need = TH_FM_MAX_VISIBLE;

    th_entry_t *p = (th_entry_t *)cos_realloc(s_fm_items,
                                             (size_t)need * sizeof(th_entry_t));
    if (!p) {
        COS_LOG_E("Texthub: items grow FAIL need=%d", need);
        return false;
    }
    s_fm_items = p;
    s_fm_cap   = need;
    return true;
}

/* 收集 dir 下的条目(不递归):目录 + .txt/.md 文件。 */
static int _fm_read_dir(const char *dir)
{
    _fm_items_free();
    if (!dir || !dir[0]) return 0;

    cos_dir_t d = cos_storage_dir_open(dir);
    if (!d) {
        /* 目录打不开(被删/拔卡):保持空列表,调用方决定是否回落根 */
        COS_LOG_W("Texthub: opendir FAIL %s", dir);
        return 0;
    }

    int cnt = 0;
    char name[COS_FS_NAME_MAX];
    while (cos_storage_dir_read(d, name, sizeof(name)) == COS_OK) {
        if (name[0] == '\0' || name[0] == '.') continue;  /* . .. .thumb   */
        char full[COS_FS_PATH_MAX];
        size_t dl = strlen(dir), nl = strlen(name);
        if (dl + 1 + nl + 1 > sizeof(full)) continue;     /* path too long */
        memcpy(full, dir, dl);
        full[dl] = '/';
        strcpy(full + dl + 1, name);

        bool is_dir = cos_storage_is_dir(full);
        if (!is_dir && !_is_text_ext(name)) continue;     /* text files only */

        if (!_fm_items_reserve(cnt + 1)) break;
        th_entry_t *e = &s_fm_items[cnt];
        strncpy(e->name, name, sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->is_dir = is_dir;
        e->is_parent = false;      /* realloc'd memory is not zeroed */
        cnt++;
        if (cnt >= TH_FM_MAX_CHILD) break;
    }
    cos_storage_dir_close(d);

    /* 合成 ".." 行:与桌面 OS 一致,列表里直接有返回父级。只在非根目录出现,
     * 所以不可能靠它走出 TH_DIR;排序后它恒在首行(sort_key 最小)。 */
    if (strcmp(dir, TH_DIR) != 0 && cnt < TH_FM_MAX_CHILD &&
        _fm_items_reserve(cnt + 1)) {
        th_entry_t *e = &s_fm_items[cnt];
        strncpy(e->name, "..", sizeof(e->name) - 1);
        e->name[sizeof(e->name) - 1] = '\0';
        e->is_dir = true;
        e->is_parent = true;
        cnt++;
    }

    if (cnt > 1) qsort(s_fm_items, (size_t)cnt, sizeof(th_entry_t), _fm_cmp);
    s_fm_item_count = cnt;
    COS_LOG_I("Texthub: dir %s entries=%d", dir, cnt);
    return cnt;
}

/* ---------------- header path label: pixel marquee ---------------- */

static void _fm_marq_stop(void)
{
    if (s_fm_marq) {
        lv_timer_delete(s_fm_marq);   /* 每次重开都重建,直接删而不是 pause */
        s_fm_marq = NULL;
    }
    s_fm_marq_on  = false;
    s_fm_marq_x   = 0;
    s_fm_marq_seg = 0;
}

static void _fm_marq_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fm_path || !s_fm_marq_on) return;
    s_fm_marq_x -= TH_FM_MARQ_STEP;
    if (s_fm_marq_x <= -s_fm_marq_seg) s_fm_marq_x += s_fm_marq_seg;
    lv_obj_set_x(s_fm_path, s_fm_marq_x);
}

/* 估算单行文本像素宽度(13px 档:ASCII 7px,其余按全角 13px)。 */
static int32_t _fm_text_px(const char *s)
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

/* 更新头部路径:放得下就静态显示,放不下就 1px/40ms 像素级滚动回绕。 */
static void _fm_set_path(const char *path)
{
    if (!s_fm_path) return;
    const char *txt = (path && path[0]) ? path : TH_DIR;
    lv_label_set_text(s_fm_path, txt);

    _fm_marq_stop();
    lv_obj_set_x(s_fm_path, 0);
    lv_obj_set_width(s_fm_path, TH_FM_PATH_W);

    /* setWidth 之后 label 需要重新布局才能拿到真实文本宽度 */
    lv_obj_update_layout(s_fm_path);

    int32_t est = _fm_text_px(txt);
    int32_t need = lv_obj_get_width(s_fm_path);
    if (need < est) need = est;
    if (need <= TH_FM_PATH_W) return;                    /* 放得下,不滚 */

    /* 展开成完整宽度(宿主固定宽度、不裁剪,label 溢出部分被宿主裁) */
    lv_obj_set_width(s_fm_path, need);
    s_fm_marq_seg = need + 24;                           /* 尾部留白,回绕无缝 */
    s_fm_marq_x   = 0;
    s_fm_marq_on  = true;
    s_fm_marq = lv_timer_create(_fm_marq_cb, TH_FM_MARQ_MS, NULL);
}

/* ---------------- list rendering (virtual) ---------------- */

static void _fm_row_cb(lv_event_t *e);   /* fwd decl */
static void _fm_make_row(int i);
static void _fm_update_window(bool force);
static void _fm_list_scroll_cb(lv_event_t *e);
static void _fm_rebuild(void);
static void _fm_nav(const char *dir);
static void _fm_nav_ex(const char *dir, bool keep_row);
static void _fm_scroll_to_row(int row);
static void _fm_capture_top_row(void);
static void _fm_empty_update(void);
static void _fm_close(void);

/* 只渲染视口附近的行(虚拟列表):一次创建 300 行会阻塞 UI 任务触发 TWDT */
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
    int32_t h  = lv_obj_get_height(s_fm_list);
    if (h <= 0) h = 140;

    int first = (int)(sy / TH_FM_ROW_H) - TH_FM_OVERSCAN;
    if (first < 0) first = 0;
    int last  = (int)((sy + h) / TH_FM_ROW_H) + TH_FM_OVERSCAN;
    if (last > s_fm_item_count - 1) last = s_fm_item_count - 1;
    if (!force && first == s_fm_win_first && last == s_fm_win_last) return;

    s_fm_win_first = first;
    s_fm_win_last  = last;
    lv_obj_clean(s_fm_cont);
    for (int i = first; i <= last; i++) _fm_make_row(i);
}

static void _fm_list_scroll_cb(lv_event_t *e)
{
    (void)e;
    _fm_update_window(false);
    _fm_capture_top_row();        /* 滚动即更新,退出时无需再量 */
}

/* 创建第 i 行(索引基于 s_fm_items)。 */
static void _fm_make_row(int i)
{
    th_entry_t *e = &s_fm_items[i];

    lv_obj_t *row = lv_button_create(s_fm_cont);
    lv_obj_remove_style_all(row);
    /* 固定宽度:刚创建时 s_fm_cont 尚未布局,get_width() 会返回 0,
     * 负宽度会让整行永不绘制(经验 §11.4 的同类坑)。 */
    lv_obj_set_size(row, 196, TH_FM_ROW_H);
    /* 行不能是滚动目标,否则会吞掉拖动手势,父列表滚不动 */
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(row, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(row, i % 2 ? 12 : 0, 0);      /* faint zebra */
    lv_obj_set_style_bg_opa(row, i % 2 ? 12 : 0, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, 40, LV_STATE_PRESSED);
    lv_obj_set_style_radius(row, SHAPE_SM, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_pos(row, 2, i * TH_FM_ROW_H);

    /* 目录前面加文件夹图标(纯视觉提示,点击由整行处理) */
    if (e->is_dir) {
        lv_obj_t *ic = lv_label_create(row);
        lv_obj_set_style_text_font(ic, &COS_FONT_ICON, 0);
        lv_obj_set_style_text_color(ic, lv_color_hex(_UI_ACCENT), 0);
        lv_label_set_text(ic, RI_FOLDER_3_LINE);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 6, 0);
        lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(ic, LV_OBJ_FLAG_SCROLLABLE);
    }

    lv_obj_t *lbl = lv_label_create(row);
    /* 文件名可能含中文:必须走带 CJK 字形的字体档,不能用 montserrat
     * (纯 ASCII,中文渲染成下划线)。13px 档链路:
     * jbm_13 → han_sans_13(GB2312 一级 3755 字) → han_sans_16 → han_sans_22。 */
    cos_label_set_font_size(lbl, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(lbl, e->is_dir ? lv_color_hex(_UI_ACCENT)
                                               : lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    lv_obj_set_width(lbl, e->is_dir ? 128 : 156);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, e->is_dir ? 26 : 8, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(lbl, e->name);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_SCROLLABLE);

    /* 右侧箭头 = 唯一的打开入口。
     * 整行可点会让"滚动列表"和"打开文件"变成同一个手势,极易误触;
     * 30x24 的右缘热区意图明确,其余区域留给拖动滚动。 */
    lv_obj_t *open = lv_button_create(row);
    lv_obj_remove_style_all(open);
    lv_obj_set_size(open, 30, TH_FM_ROW_H);
    lv_obj_align(open, LV_ALIGN_RIGHT_MID, -2, 0);
    lv_obj_clear_flag(open, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(open, 0, 0);
    lv_obj_set_style_bg_color(open, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(open, 45, LV_STATE_PRESSED);
    lv_obj_set_style_radius(open, SHAPE_SM, 0);
    lv_obj_add_event_cb(open, _fm_row_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)i);

    lv_obj_t *arr = lv_label_create(open);
    lv_obj_set_style_text_font(arr, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(arr,
        lv_color_hex(e->is_dir ? _UI_ACCENT : _UI_DIM), 0);
    lv_label_set_text(arr, e->is_dir ? RI_ARROW_RIGHT_S_LINE
                                     : RI_FILE_TEXT_LINE);
    lv_obj_center(arr);
    lv_obj_remove_flag(arr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(arr, LV_OBJ_FLAG_SCROLLABLE);

    /* 行本身不可点:拖动才能正常落到列表上滚动 */
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);
}

/* 空目录提示:只在条目数为 0 时存在于 panel 上(不随视图滚动) */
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
    lv_obj_align(s_fm_empty, LV_ALIGN_TOP_MID, 0, 96);
    lv_label_set_text(s_fm_empty, "EMPTY FOLDER");
    lv_obj_remove_flag(s_fm_empty, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_fm_empty, LV_OBJ_FLAG_SCROLLABLE);
}

/* 重建列表容器(切换目录后调用):容器高度跟着条目数走 */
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
                    s_fm_item_count > 0 ? s_fm_item_count * TH_FM_ROW_H : 1);
    lv_obj_clean(s_fm_cont);
    s_fm_win_first = s_fm_win_last = -1;

    /* 根目录没有"上一级":按钮变暗提示不可用 */
    if (s_fm_up_lbl) {
        lv_obj_set_style_text_color(s_fm_up_lbl,
            lv_color_hex(strcmp(s_fm_dir, TH_DIR) == 0 ? 0x3A3D45 : _UI_TEXT), 0);
    }

    _fm_empty_update();
    _fm_update_window(true);
}

/* 记录当前列表首行到 s_fm_top_row(供历史落盘) */
static void _fm_capture_top_row(void)
{
    if (!s_fm_open || !s_fm_list) return;
    int32_t sy = lv_obj_get_scroll_y(s_fm_list);
    if (sy < 0) sy = 0;
    s_fm_top_row = (int)(sy / TH_FM_ROW_H);
}

/* 把列表滚到第 row 行(越界自动钳到可滚范围内,LVGL 内部再 clamp 一次) */
static void _fm_scroll_to_row(int row)
{
    if (!s_fm_list) return;
    if (row < 0) row = 0;
    if (s_fm_item_count > 0 && row > s_fm_item_count - 1) row = s_fm_item_count - 1;
    lv_obj_scroll_to_y(s_fm_list, row * TH_FM_ROW_H, LV_ANIM_OFF);
    _fm_update_window(true);
}

/* 进入某个目录(常见 OS 行为:列表回到顶部)
 * keep_row = true 时保留 s_fm_top_row(首次打开恢复历史位置用),
 * 否则清零 —— 用户主动切换目录一律从顶部开始,并且立刻落盘。 */
static void _fm_nav_ex(const char *dir, bool keep_row)
{
    if (!dir || !dir[0]) return;
    strncpy(s_fm_dir, dir, sizeof(s_fm_dir) - 1);
    s_fm_dir[sizeof(s_fm_dir) - 1] = '\0';

    if (!keep_row) s_fm_top_row = 0;
    _fm_read_dir(s_fm_dir);
    _fm_rebuild();
    if (s_fm_list) lv_obj_scroll_to_y(s_fm_list, 0, LV_ANIM_OFF);
    _fm_update_window(true);
    _fm_set_path(s_fm_dir);
    if (!keep_row) _fm_hist_write(s_cur_path, s_cur_pos); /* 记住 FM 浏览位置 */
}

static void _fm_nav(const char *dir)
{
    _fm_nav_ex(dir, false);
}

/* 头部 [↑]:回到上一级,永不越过 TH_DIR */
static void _fm_up_cb(lv_event_t *e)
{
    (void)e;
    if (strcmp(s_fm_dir, TH_DIR) == 0) return;            /* 已在根目录 */
    char parent[COS_FS_PATH_MAX];
    if (!_parent_of(s_fm_dir, parent, sizeof(parent))) return;
    size_t rl = strlen(TH_DIR);
    if (strncmp(parent, TH_DIR, rl) != 0) return;         /* 不越出根 */
    if (parent[rl] != '\0' && parent[rl] != '/') return;  /* 前缀误判保护 */
    _fm_nav(parent);
}

/* 右侧箭头:目录进入 / ".." 返回上一级 / 文件打开 */
static void _fm_row_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_fm_item_count) return;

    if (s_fm_items[i].is_parent) {
        _fm_up_cb(e);                    /* 与头部 [↑] 同一套越界保护 */
        return;
    }

    size_t dl = strlen(s_fm_dir);
    char path[COS_FS_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s%s%s", s_fm_dir,
                     (dl > 0 && s_fm_dir[dl - 1] == '/') ? "" : "/",
                     s_fm_items[i].name);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;

    if (s_fm_items[i].is_dir) {
        _fm_nav(path);
        return;
    }

    /* 文件:记 anchor(下次开 FM 回到此目录并滚到它),关闭弹层后打开 */
    strncpy(s_fm_anchor, path, sizeof(s_fm_anchor) - 1);
    s_fm_anchor[sizeof(s_fm_anchor) - 1] = '\0';
    _fm_close();
    _open_path(path);
}

static void _fm_close(void)
{
    if (!s_fm_open) return;

    /* 关闭前先把滚动位置落到 s_fm_top_row 并写历史:关闭 FM 弹层后用户可能
     * 一直看文件直到退出 App,那时列表已销毁,再量滚动位置就来不及了。 */
    _fm_capture_top_row();
    _fm_hist_write(s_cur_path, s_cur_pos);

    s_fm_open = false;

    _fm_marq_stop();

    _fm_items_free();
    s_fm_cont = NULL;                    /* deleted together with the mask  */
    s_fm_empty = NULL;
    s_fm_win_first = s_fm_win_last = -1;

    if (s_fm_mask) { lv_obj_delete(s_fm_mask); s_fm_mask = NULL; }
    s_fm_panel   = NULL;
    s_fm_list    = NULL;
    s_fm_path    = NULL;
    s_fm_path_hack = NULL;
    s_fm_up_btn  = NULL;
    s_fm_up_lbl  = NULL;
    s_fm_pos_btn = NULL;
    s_fm_pos_img = NULL;
}

static void _fm_close_cb(lv_event_t *e)
{
    (void)e;
    _fm_close();
}

/* 悬浮定位:切到当前阅读文件所在文件夹,并把它滚进视口居中 */
static void _fm_pos_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cur_path) return;

    char dirbuf[COS_FS_PATH_MAX];
    _dir_of(s_cur_path, dirbuf, sizeof(dirbuf));
    if (strncmp(dirbuf, TH_DIR, strlen(TH_DIR)) != 0) return;

    if (strcmp(dirbuf, s_fm_dir) != 0) _fm_nav(dirbuf);

    const char *want = _base(s_cur_path);
    for (int i = 0; i < s_fm_item_count; i++) {
        if (!s_fm_items[i].is_dir && strcmp(s_fm_items[i].name, want) == 0) {
            int32_t y = i * TH_FM_ROW_H - (140 - TH_FM_ROW_H) / 2;
            if (y < 0) y = 0;
            lv_obj_scroll_to_y(s_fm_list, y, LV_ANIM_OFF);
            _fm_update_window(true);
            return;
        }
    }
}

static void _fm_open(void)
{
    if (s_fm_open) return;
    s_fm_open = true;

    /* 初始目录优先级:历史浏览目录 → 锚点文件所在目录 → 根目录 TH_DIR */
    char start[COS_FS_PATH_MAX];
    start[0] = '\0';
    size_t rl = strlen(TH_DIR);
    if (s_fm_dir[0] && cos_storage_is_dir(s_fm_dir) &&
        strncmp(s_fm_dir, TH_DIR, rl) == 0 && s_fm_dir[rl] <= '/') {
        strncpy(start, s_fm_dir, sizeof(start) - 1);
    } else if (s_fm_anchor[0]) {
        char d[COS_FS_PATH_MAX];
        _dir_of(s_fm_anchor, d, sizeof(d));
        if (cos_storage_is_dir(d)) {
            strncpy(start, d, sizeof(start) - 1);
        }
    }
    if (!start[0]) strncpy(start, TH_DIR, sizeof(start) - 1);
    start[sizeof(start) - 1] = '\0';
    COS_LOG_I("Texthub: fm open %s", start);

    /* mask: full-screen solid dark backdrop + tap-to-close */
    s_fm_mask = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_fm_mask);
    lv_obj_set_size(s_fm_mask, 240, 240);
    lv_obj_set_pos(s_fm_mask, 0, 0);
    lv_obj_set_style_bg_color(s_fm_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_fm_mask, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_fm_mask, 0, 0);
    lv_obj_clear_flag(s_fm_mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_fm_mask, _fm_close_cb, LV_EVENT_CLICKED, NULL);

    /* panel: transparent, rows render directly on the solid backdrop.
     * 212x216 @ (14,12): the whole vertical band stays inside the 240px
     * circle; the header row and the bottom FAB are the only content near
     * the top/bottom edges. */
    s_fm_panel = lv_obj_create(s_fm_mask);
    lv_obj_remove_style_all(s_fm_panel);
    lv_obj_set_size(s_fm_panel, 212, 216);
    lv_obj_set_pos(s_fm_panel, 14, 12);
    lv_obj_set_style_bg_opa(s_fm_panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(s_fm_panel, 0, 0);
    lv_obj_set_style_border_width(s_fm_panel, 0, 0);
    lv_obj_clear_flag(s_fm_panel, LV_OBJ_FLAG_SCROLLABLE);
    /* panel sits above the mask; no event bubbling to mask by default */

    /* --- header row : [↑]  |  path (marquee)  |  [X] --- */
    s_fm_up_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_up_btn);
    lv_obj_set_size(s_fm_up_btn, TH_FM_BTN_SZ, TH_FM_BTN_SZ);
    lv_obj_set_pos(s_fm_up_btn, 4, TH_FM_HDR_Y);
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

    /* 路径宿主:固定宽度、不裁剪子对象;内部 label 超宽时由宿主裁切并
     * 由定时器像素平移(经验 §4.2:滚动 label 必须挂在不裁剪的父对象上) */
    s_fm_path_hack = lv_obj_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_path_hack);
    lv_obj_set_size(s_fm_path_hack, TH_FM_PATH_W, TH_FM_PATH_H);
    lv_obj_set_pos(s_fm_path_hack, 4 + TH_FM_BTN_SZ + TH_FM_HDR_GAP,
                   TH_FM_HDR_Y + 3);
    lv_obj_set_style_bg_opa(s_fm_path_hack, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_fm_path_hack, 0, 0);
    lv_obj_set_style_pad_all(s_fm_path_hack, 0, 0);
    lv_obj_clear_flag(s_fm_path_hack, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_fm_path_hack, LV_OBJ_FLAG_CLICKABLE);

    s_fm_path = lv_label_create(s_fm_path_hack);
    cos_label_set_font_size(s_fm_path, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_fm_path, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_opa(s_fm_path, LV_OPA_COVER, 0);
    lv_obj_set_width(s_fm_path, TH_FM_PATH_W);
    lv_obj_set_pos(s_fm_path, 0, 0);
    lv_label_set_long_mode(s_fm_path, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_align(s_fm_path, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(s_fm_path, start);
    lv_obj_remove_flag(s_fm_path, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_fm_path, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *close = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(close);
    lv_obj_set_size(close, TH_FM_BTN_SZ, TH_FM_BTN_SZ);
    lv_obj_set_pos(close, 212 - 4 - TH_FM_BTN_SZ, TH_FM_HDR_Y);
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

    /* --- list: 200x148 @ (6,40) → 6 rows of 24px fully visible --- */
    s_fm_list = lv_obj_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_list);
    lv_obj_set_size(s_fm_list, 200, 148);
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

    /* floating locate button (bottom of the list): jump to the folder of the
     * file currently being read. */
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

    /* 读目录 + 渲染(路径/空提示/上一级按钮状态都在 _fm_nav 里统一设置)
     * keep_row=true:保留下面的恢复步骤要用的历史行号 */
    _fm_nav_ex(start, true);

    /* 恢复上次浏览的行。若锚点文件就在当前目录,锚点优先(比行号更精确);
     * 否则回到上次看到的那一行,避免几十个文件夹每次从头翻找。 */
    bool restored = false;
    if (s_fm_anchor[0]) {
        char adir[COS_FS_PATH_MAX];
        _dir_of(s_fm_anchor, adir, sizeof(adir));
        if (strcmp(adir, s_fm_dir) == 0) {
            const char *want = _base(s_fm_anchor);
            for (int i = 0; i < s_fm_item_count; i++) {
                if (!s_fm_items[i].is_dir &&
                    strcmp(s_fm_items[i].name, want) == 0) {
                    int32_t y = i * TH_FM_ROW_H - (140 - TH_FM_ROW_H) / 2;
                    if (y < 0) y = 0;
                    lv_obj_scroll_to_y(s_fm_list, y, LV_ANIM_OFF);
                    _fm_update_window(true);
                    restored = true;
                    break;
                }
            }
        }
    }
    if (!restored && s_fm_top_row > 0) {
        _fm_scroll_to_row(s_fm_top_row);
        COS_LOG_I("Texthub: fm restore row %d/%d",
                  s_fm_top_row, s_fm_item_count);
    }
    _fm_capture_top_row();            /* 行数变少时把行号钳回有效范围 */
}
/* ------------------------------------------------------------------ */
/* Stars (favorites) overlay                                          */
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

/* Rewrite TH_STARS_FILE keeping only the still-active entries. */
static void _stars_write_file(void)
{
    cos_storage_mkdir_recursive(TH_HIST_DIR);
    size_t cap = 16;
    for (int i = 0; i < s_stars_count; i++) {
        if (s_stars_active[i]) cap += strlen(s_stars_paths[i]) + 2;
    }
    char *buf = (char *)cos_malloc(cap);
    if (!buf) return;
    int n = 0;
    for (int i = 0; i < s_stars_count; i++) {
        if (!s_stars_active[i]) continue;
        n += snprintf(buf + n, cap - (size_t)n, "%s\n", s_stars_paths[i]);
    }
    cos_storage_write_file(TH_STARS_FILE, buf, (size_t)n);
    cos_free(buf);
}

/* Does the (newline-separated) buffer already contain this exact path? */
static bool _th_stars_contains(const char *buf, const char *path)
{
    size_t plen = strlen(path);
    const char *p = buf;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == ' '
                      || p[l - 1] == '\t')) l--;
        if (l == plen && strncmp(p, path, plen) == 0) return true;
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

/* Append a path to TH_STARS_FILE (newline separated); skip duplicates. */
static void _th_stars_append(const char *path)
{
    if (!path || !*path) return;
    cos_storage_mkdir_recursive(TH_HIST_DIR);

    char *buf = NULL;
    size_t len = 0;
    if (cos_storage_is_file(TH_STARS_FILE)) {
        buf = cos_storage_read_file(TH_STARS_FILE);
        if (buf) {
            if (_th_stars_contains(buf, path)) {
                COS_LOG_I("Texthub: already starred %s", path);
                cos_free(buf);
                return;
            }
            len = strlen(buf);
        }
    }

    size_t add = strlen(path) + 1;   /* + '\n' */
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

    cos_storage_write_file(TH_STARS_FILE, out, n);
    cos_free(out);
    cos_free(buf);
}

/* Load the flat list of favorited paths from TH_STARS_FILE. */
static void _stars_load(void)
{
    _stars_free_data();
    if (!cos_storage_is_file(TH_STARS_FILE)) return;
    char *buf = cos_storage_read_file(TH_STARS_FILE);
    if (!buf) return;

    /* first pass: count non-empty lines */
    int cnt = 0;
    for (char *p = buf; *p; ) {
        char *nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' '
                        || p[len - 1] == '\t')) len--;
        if (len > 0) cnt++;
        if (!nl) break;
        p = nl + 1;
    }
    if (cnt == 0) { cos_free(buf); return; }

    char **paths = (char **)cos_malloc((size_t)cnt * sizeof(char *));
    bool  *act   = (bool  *)cos_malloc((size_t)cnt * sizeof(bool));
    if (!paths || !act) {
        cos_free(paths); cos_free(act);
        cos_free(buf);
        return;
    }

    /* second pass: fill */
    int i = 0;
    for (char *p = buf; *p && i < cnt; ) {
        char *nl = strchr(p, '\n');
        int len = nl ? (int)(nl - p) : (int)strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' '
                        || p[len - 1] == '\t')) len--;
        if (len > 0) {
            paths[i] = (char *)cos_malloc((size_t)len + 1);
            if (paths[i]) {
                memcpy(paths[i], p, (size_t)len);
                paths[i][len] = '\0';
                act[i] = true;
                i++;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    cos_free(buf);

    s_stars_paths  = paths;
    s_stars_active = act;
    s_stars_count  = i;
}

static void _stars_close(void)
{
    if (!s_stars_open) return;
    s_stars_open = false;
    if (s_stars_mask) { lv_obj_delete(s_stars_mask); s_stars_mask = NULL; }
    s_stars_panel = NULL;
    s_stars_list  = NULL;
    s_stars_fab_btn = NULL;
    s_stars_fab_img = NULL;
    _stars_free_data();
}

static void _stars_close_cb(lv_event_t *e) { (void)e; _stars_close(); }

static void _stars_set_star(int i, bool active)
{
    if (!s_stars_star_img || !s_stars_star_img[i]) return;
    lv_obj_set_style_img_recolor(s_stars_star_img[i],
        lv_color_hex(active ? _UI_STAR_ON : _UI_STAR_OFF), 0);
    lv_obj_set_style_img_recolor_opa(s_stars_star_img[i], LV_OPA_COVER, 0);
}

static void _stars_arrow_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_stop_bubbling(e);
    if (i < 0 || i >= s_stars_count) return;
    char path[COS_FS_PATH_MAX];
    strncpy(path, s_stars_paths[i], sizeof(path) - 1);
    path[sizeof(path) - 1] = '\0';
    if (_open_path(path)) {
        _stars_close();
    } else {
        COS_LOG_W("Texthub: stars open fail %s", path);
    }
}

static void _stars_star_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_stop_bubbling(e);
    if (i < 0 || i >= s_stars_count) return;
    /* Toggle: canceling drops the path from the file, tapping the dimmed
     * star again re-adds it. Rewriting from the in-memory list (instead of
     * appending) keeps the on-screen order, so no row jumps around. */
    s_stars_active[i] = !s_stars_active[i];
    _stars_write_file();
    _stars_set_star(i, s_stars_active[i]);
}

/* Rebuild the flat, non-nested list of favorited files. */
static void _stars_rebuild(void)
{
    if (!s_stars_open || !s_stars_list) return;
    lv_obj_clean(s_stars_list);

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

    cos_free(s_stars_star_img);
    s_stars_star_img = (lv_obj_t **)cos_malloc((size_t)s_stars_count * sizeof(lv_obj_t *));
    if (!s_stars_star_img) return;
    for (int i = 0; i < s_stars_count; i++) s_stars_star_img[i] = NULL;

    for (int i = 0; i < s_stars_count; i++) {
        lv_obj_t *row = lv_button_create(s_stars_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 196, TH_FM_ROW_H);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(row, lv_color_hex(_UI_TEXT), 0);
        lv_obj_set_style_bg_opa(row, i % 2 ? 12 : 0, 0);
        lv_obj_set_style_radius(row, SHAPE_SM, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_pos(row, 2, i * TH_FM_ROW_H);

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

        /* star (cancel favorite): left of the arrow */
        lv_obj_t *starbtn = lv_button_create(row);
        lv_obj_remove_style_all(starbtn);
        lv_obj_set_size(starbtn, 34, TH_FM_ROW_H);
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

        /* arrow (open): far right */
        lv_obj_t *arrbtn = lv_button_create(row);
        lv_obj_remove_style_all(arrbtn);
        lv_obj_set_size(arrbtn, 34, TH_FM_ROW_H);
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

/* Bottom floating FAB: favorite the currently viewed file, then refresh. */
static void _stars_fab_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cur_path) return;            /* nothing is being viewed */
    _th_stars_append(s_cur_path);
    _stars_load();                     /* re-read th_stars.txt */
    _stars_rebuild();                  /* show the new entry */
    COS_LOG_I("Texthub: starred %s", s_cur_path);
}

static void _stars_open(void)
{
    if (s_stars_open) return;
    s_stars_open = true;
    COS_LOG_I("Texthub: stars open");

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

    /* header */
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

    /* list */
    s_stars_list = lv_obj_create(s_stars_panel);
    lv_obj_remove_style_all(s_stars_list);
    lv_obj_set_size(s_stars_list, 200, 152);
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
    lv_obj_set_style_pad_bottom(s_stars_list, 36, 0);   /* room for the FAB */

    /* floating star button (bottom of the list): favorite current file */
    s_stars_fab_btn = lv_button_create(s_stars_panel);
    lv_obj_remove_style_all(s_stars_fab_btn);
    lv_obj_set_size(s_stars_fab_btn, 40, 30);
    lv_obj_set_pos(s_stars_fab_btn, 86, 162);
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

/* ------------------------------------------------------------------ */
/* UI                                                                 */
/* ------------------------------------------------------------------ */

/* Rounded button in capsule grey with an image icon (bottom capsule bar). */
static lv_obj_t *_make_img_btn(lv_obj_t *parent, int w, int h, uint32_t bg,
                               lv_align_t align, int x, int y,
                               lv_event_cb_t cb, const lv_image_dsc_t *img)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, align, x, y);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ic = lv_image_create(btn);
    lv_image_set_src(ic, img);
    lv_obj_center(ic);
    lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ic, LV_OBJ_FLAG_SCROLLABLE);
    return btn;
}

/* Small square-ish arrow button hugging the left/right edge (Album style). */
static lv_obj_t *_make_arrow(lv_obj_t *parent, lv_align_t align, int x, int y,
                             lv_event_cb_t cb, const char *icon)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 34, 64);
    lv_obj_set_style_bg_color(btn, lv_color_hex(_UI_BTN_BG), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(btn, 200, LV_STATE_PRESSED);  /* press feedback */
    lv_obj_set_style_radius(btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(btn, align, x, y);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_set_style_text_font(lbl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(lbl, icon);
    lv_obj_center(lbl);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_SCROLLABLE);
    return btn;
}

/* Show / hide the capsule only.  The side arrows stay visible: hiding a
 * widget while it is being pressed makes it miss RELEASED, so LVGL never
 * fires CLICKED and the tap is silently dropped (this is why paging needed
 * several attempts). */
static void _ui_controls(bool vis)
{
    if (!s_capsule) return;
    if (vis) lv_obj_remove_flag(s_capsule, LV_OBJ_FLAG_HIDDEN);
    else     lv_obj_add_flag(s_capsule, LV_OBJ_FLAG_HIDDEN);
}

static void _card_scroll_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_SCROLL_BEGIN) {
        _ui_controls(false);            /* hide while reading / panning */
        return;
    }

    lv_obj_t *card = lv_event_get_target(e);
    if (s_restoring) return;            /* position restore in progress */

    _ui_controls(true);                 /* scroll stopped: bring back UI */

    /* keep reading position fresh (non-seg mode too) */
    _update_cur_pos();

    if (!s_seg_mode || s_fp == COS_FILE_INVALID) return;

    int32_t sy = lv_obj_get_scroll_y(card);
    int32_t bottom = lv_obj_get_scroll_bottom(card);
    if (bottom <= 0) return;

    if (sy >= bottom - 6) {
        _seg_next();
    } else if (sy <= 0) {
        _seg_prev();
    }
}

static void _fm_btn_cb(lv_event_t *e)  { (void)e; _fm_open(); }
static void _star_btn_cb(lv_event_t *e) { (void)e; _stars_open(); }
static void _prev_btn_cb(lv_event_t *e) { (void)e; _prev_file(); }
static void _next_btn_cb(lv_event_t *e) { (void)e; _next_file(); }

static void _build_ui(cos_activity_t *act)
{
    s_root = cos_activity_get_view(act);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(_UI_BG), 0);
    cos_round_clip(s_root);

    /* floating filename, no chassis (Album style) */
    s_name = lv_label_create(s_root);
    cos_label_set_font_size(s_name, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_name, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_text_opa(s_name, LV_OPA_COVER, 0);
    lv_obj_set_width(s_name, TH_NAME_W);
    lv_obj_align(s_name, LV_ALIGN_TOP_MID, 0, 24);
    lv_label_set_long_mode(s_name, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_text(s_name, "Texthub");
    lv_obj_remove_flag(s_name, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_name, LV_OBJ_FLAG_SCROLLABLE);

    /* text card -- width leaves a clear gutter on both sides so the side
     * arrows are never overlapped by the (created later) card.  Overlap made
     * the card eat the press: LVGL picks the topmost sibling under the
     * finger, and only the outer ~12 px of each arrow used to be hittable. */
    s_card = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_card);
    lv_obj_set_size(s_card, 168, 132);
    lv_obj_set_pos(s_card, 36, 60);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(_UI_CARD), 0);
    lv_obj_set_style_bg_opa(s_card, _UI_CARD_OPA, 0);
    lv_obj_set_style_radius(s_card, SHAPE_MD, 0);
    lv_obj_set_style_border_width(s_card, 0, 0);
    lv_obj_set_style_pad_all(s_card, 0, 0);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_card, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_scrollbar_mode(s_card, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(s_card, LV_DIR_VER);
    lv_obj_add_event_cb(s_card, _card_scroll_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_card, _card_scroll_cb, LV_EVENT_SCROLL_END, NULL);

    s_body = lv_label_create(s_card);
    cos_label_set_font_size(s_body, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_body, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_text_opa(s_body, 235, 0);
    lv_obj_set_style_text_align(s_body, LV_TEXT_ALIGN_LEFT, 0);
    /* width matches the card interior (168 - 2*12): lines never render wider
     * than the card, so per-frame glyph drawing skips nothing to clipping. */
    lv_obj_set_width(s_body, 144);
    lv_obj_set_pos(s_body, 12, 8);
    lv_label_set_long_mode(s_body, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(s_body, "");
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_SCROLLABLE);

    /* side arrows: created AFTER the card so they sit on top in z-order;
     * without this the card (a scrollable sibling) swallowed presses first. */
    s_prev_btn = _make_arrow(s_root, LV_ALIGN_LEFT_MID, 2, 0,
                             _prev_btn_cb, RI_ARROW_LEFT_S_LINE);
    s_next_btn = _make_arrow(s_root, LV_ALIGN_RIGHT_MID, -2, 0,
                             _next_btn_cb, RI_ARROW_RIGHT_S_LINE);

    /* small PageJump button below the right arrow (inside the round edge) */
    s_pj_btn = lv_button_create(s_root);
    lv_obj_remove_style_all(s_pj_btn);
    lv_obj_set_size(s_pj_btn, 24, 24);
    lv_obj_set_pos(s_pj_btn, 192, 154);
    lv_obj_set_style_bg_color(s_pj_btn, lv_color_hex(_UI_BTN_BG), 0);
    lv_obj_set_style_bg_opa(s_pj_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(s_pj_btn, 200, LV_STATE_PRESSED);
    lv_obj_set_style_radius(s_pj_btn, SHAPE_SM, 0);
    lv_obj_set_style_border_width(s_pj_btn, 0, 0);
    lv_obj_set_style_pad_all(s_pj_btn, 0, 0);
    lv_obj_clear_flag(s_pj_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_pj_btn, _pj_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pj_ic = lv_image_create(s_pj_btn);
    lv_image_set_src(pj_ic, &cos_icon_goto);
    lv_obj_center(pj_ic);
    lv_obj_remove_flag(pj_ic, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(pj_ic, LV_OBJ_FLAG_SCROLLABLE);

    /* bottom action capsule: delete + FM + Stars (Album style).
     *
     * Sized 132x40 @ y180 to match the Video app. The old 156x56 pill at
     * -12 from the bottom had its lower corners outside the 240 px circle
     * ((42,228) / (198,228) were clipped by the round mask). */
    s_capsule = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_capsule);
    lv_obj_set_size(s_capsule, 132, 40);
    lv_obj_set_style_bg_color(s_capsule, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(s_capsule, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_capsule, SHAPE_FULL, 0);   /* pill shape = h/2 */
    lv_obj_set_style_border_width(s_capsule, 0, 0);
    lv_obj_set_pos(s_capsule, (240 - 132) / 2, 240 - 20 - 40);  /* y = 180 */

    s_trash_btn = _make_img_btn(s_capsule, 38, 32, _UI_CAPSULE,
                                LV_ALIGN_LEFT_MID, 6, 0,
                                _trash_cb, &cos_icon_delete);
    s_fm_btn = _make_img_btn(s_capsule, 38, 32, _UI_CAPSULE,
                             LV_ALIGN_CENTER, 0, 0,
                             _fm_btn_cb, &cos_icon_fm);
    s_star_btn = _make_img_btn(s_capsule, 38, 32, _UI_CAPSULE,
                               LV_ALIGN_RIGHT_MID, -6, 0,
                               _star_btn_cb, &cos_icon_star);

    /* bottom-left indicator */
    s_bottom = lv_label_create(s_root);
    cos_label_set_font_size(s_bottom, COS_FONT_SIZE_TINY);
    lv_obj_set_style_text_color(s_bottom, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_opa(s_bottom, 200, 0);
    lv_obj_set_size(s_bottom, 96, 12);
    lv_obj_align(s_bottom, LV_ALIGN_BOTTOM_LEFT, 8, -16);
    lv_label_set_long_mode(s_bottom, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(s_bottom, "");
    lv_obj_remove_flag(s_bottom, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_bottom, LV_OBJ_FLAG_SCROLLABLE);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

static bool _on_swipe_back(cos_activity_t *self, lv_dir_t dir)
{
    (void)self;
    (void)dir;
    if (s_pj_open)    { _pj_close();    return true; }
    if (s_stars_open) { _stars_close(); return true; }
    if (s_fm_open)    { _fm_close();    return true; }
    return false;
}

/* ------------------------------------------------------------------ */
/* One-shot directory tidy                                            */
/* ------------------------------------------------------------------ */
/* 首次打开时把大文件夹横向拆分(每个子文件夹 ≤ TH_TIDY_CHUNK 个文件),
 * 完成后写入 TH_TIDY_LOCK 空文件;锁存在则跳过,除非用户手动删锁再打开。 */

typedef struct {
    char name[COS_FS_NAME_MAX];
} _tidy_name_t;

static int _tidy_name_cmp(const void *a, const void *b)
{
    return strcasecmp(((const _tidy_name_t *)a)->name,
                      ((const _tidy_name_t *)b)->name);
}

static void _tidy_join(char *out, size_t outsz, const char *dir, const char *name)
{
    size_t dl = strlen(dir);
    snprintf(out, outsz, "%s%s%s",
             dir, (dl > 0 && dir[dl - 1] == '/') ? "" : "/", name);
}

static void _tidy_yield(void)
{
#if COS_RTOS_TYPE == COS_RTOS_FREERTOS
    vTaskDelay(pdMS_TO_TICKS(1));   /* 让 IDLE 喂看门狗,避免大目录拆分触发 TWDT */
#else
    (void)0;
#endif
}

/* 文本文件没有预编码附属资源,但拆分后文件的绝对路径变了,
 * 而历史记录(锚点/当前目录)和星标文件里存的都是绝对路径。
 * 不重写就会指向已不存在的旧路径:下次进 App 恢复失败、星标点不开。 */
static void _tidy_fix_recorded_path(const char *old_path, const char *new_path)
{
    if (!old_path || !new_path) return;

    /* 历史第 3 行 = FM 锚点,第 4 行 = FM 当前目录 */
    if (s_fm_anchor[0] && strcmp(s_fm_anchor, old_path) == 0) {
        strncpy(s_fm_anchor, new_path, sizeof(s_fm_anchor) - 1);
        s_fm_anchor[sizeof(s_fm_anchor) - 1] = '\0';
        _fm_hist_write(s_cur_path, s_cur_pos);
    }

    /* 星标文件:逐行替换精确匹配的路径 */
    if (!cos_storage_is_file(TH_STARS_FILE)) return;
    char *buf = cos_storage_read_file(TH_STARS_FILE);
    if (!buf) return;
    if (!strstr(buf, old_path)) { cos_free(buf); return; }

    size_t olen = strlen(old_path), nlen = strlen(new_path);
    size_t cap = strlen(buf) + 1;
    char *out = (char *)cos_malloc(cap);
    if (!out) { cos_free(buf); return; }

    size_t n = 0;
    for (char *p = buf; *p; ) {
        char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;

        if (len == olen && strncmp(p, old_path, olen) == 0) {
            if (n + nlen + 1 >= cap) break;
            memcpy(out + n, new_path, nlen);
            n += nlen;
        } else {
            if (n + len + 1 >= cap) break;
            memcpy(out + n, p, len);
            n += len;
        }
        out[n++] = '\n';
        if (!nl) break;
        p = nl + 1;
    }
    out[n] = '\0';
    cos_storage_write_file(TH_STARS_FILE, out, n);
    cos_free(out);
    cos_free(buf);
}

static _tidy_name_t *_tidy_grow(_tidy_name_t *arr, int *cap, int need)
{
    if (need <= *cap) return arr;
    int ncap = *cap ? *cap * 2 : 16;
    while (ncap < need) ncap *= 2;
    _tidy_name_t *n = arr
        ? (_tidy_name_t *)cos_realloc(arr, (size_t)ncap * sizeof(*arr))
        : (_tidy_name_t *)cos_malloc((size_t)ncap * sizeof(*arr));
    if (n) *cap = ncap;
    return n;
}

/* 收集目录下的普通文件与子目录(跳过 . 与 . 开头的隐藏项)。
 * 返回 false 表示目录打不开。 */
static bool _tidy_list(const char *dir,
                       _tidy_name_t **files, int *file_cnt,
                       _tidy_name_t **subs,  int *sub_cnt)
{
    *files = NULL; *file_cnt = 0;
    *subs  = NULL; *sub_cnt  = 0;

    cos_dir_t d = cos_storage_dir_open(dir);
    if (!d) return false;

    _tidy_name_t *f = NULL; int fc = 0, fcap = 0;
    _tidy_name_t *s = NULL; int sc = 0, scap = 0;
    char name[COS_FS_NAME_MAX];
    cos_fs_type_t t;
    while (cos_storage_dir_read_ex(d, name, sizeof(name), &t) == COS_OK) {
        if (name[0] == '\0' || name[0] == '.') continue;  /* . .. .thumb ... */
        bool is_dir;
        if (t == COS_FS_TYPE_DIR)      is_dir = true;
        else if (t == COS_FS_TYPE_FILE) is_dir = false;
        else {
            /* 后端拿不到类型(FAT 上通常不会),退回 stat 兜底 */
            char full[COS_FS_PATH_MAX];
            _tidy_join(full, sizeof(full), dir, name);
            is_dir = cos_storage_is_dir(full);
        }
        if (is_dir) {
            _tidy_name_t *ns = _tidy_grow(s, &scap, sc + 1);
            if (!ns) break;
            s = ns;
            strncpy(s[sc].name, name, sizeof(s[sc].name) - 1);
            s[sc].name[sizeof(s[sc].name) - 1] = '\0';
            sc++;
        } else {
            _tidy_name_t *nf = _tidy_grow(f, &fcap, fc + 1);
            if (!nf) break;
            f = nf;
            strncpy(f[fc].name, name, sizeof(f[fc].name) - 1);
            f[fc].name[sizeof(f[fc].name) - 1] = '\0';
            fc++;
        }
    }
    cos_storage_dir_close(d);
    *files = f; *file_cnt = fc;
    *subs  = s; *sub_cnt  = sc;
    return true;
}

/* 递归:文件数超过阈值则横向拆成 base_1、base_2…;子目录原样保留并继续递归。 */
static bool _tidy_dir(const char *dir, const char *base)
{
    _tidy_name_t *files = NULL; int fc = 0;
    _tidy_name_t *subs  = NULL; int sc = 0;
    if (!_tidy_list(dir, &files, &fc, &subs, &sc)) return false;

    bool changed = false;

    if (fc > TH_TIDY_THRESHOLD) {
        COS_LOG_I("Texthub: split %s (%d files)", dir, fc);
        qsort(files, (size_t)fc, sizeof(*files), _tidy_name_cmp);
        int idx = 0, part = 1;
        while (idx < fc) {
            char sub[COS_FS_NAME_MAX + 16];
            snprintf(sub, sizeof(sub), "%s_%d", base, part);

            char subdir[COS_FS_PATH_MAX];
            _tidy_join(subdir, sizeof(subdir), dir, sub);
            while (cos_storage_is_dir(subdir)) {   /* 重跑时跳过已存在分组 */
                part++;
                snprintf(sub, sizeof(sub), "%s_%d", base, part);
                _tidy_join(subdir, sizeof(subdir), dir, sub);
            }
            if (cos_storage_mkdir_recursive(subdir) != COS_OK) break;

            int end = idx + TH_TIDY_CHUNK;
            if (end > fc) end = fc;
            for (int i = idx; i < end; i++) {
                char src[COS_FS_PATH_MAX], dst[COS_FS_PATH_MAX];
                _tidy_join(src, sizeof(src), dir, files[i].name);
                _tidy_join(dst, sizeof(dst), subdir, files[i].name);
                if (cos_storage_file_move(src, dst) == COS_OK) {
                    /* 历史/星标里存的是绝对路径,移动后必须跟着改 */
                    _tidy_fix_recorded_path(src, dst);
                }
                if (((i - idx) & 7) == 0) _tidy_yield();
            }
            COS_LOG_I("Texthub: %s -> %s (%d files)", dir, sub, end - idx);
            idx = end;
            part++;
            changed = true;
        }
    }

    for (int i = 0; i < sc; i++) {
        char full[COS_FS_PATH_MAX];
        _tidy_join(full, sizeof(full), dir, subs[i].name);
        changed |= _tidy_dir(full, subs[i].name);
    }

    if (files) cos_free(files);
    if (subs)  cos_free(subs);
    return changed;
}

/* 后台整理状态(跨任务用 volatile 共享) */
static volatile bool s_tidy_done = false;
static volatile bool s_tidy_running = false;
static bool s_app_alive = false;          /* UI 线程上置位,on_destroy 清零 */

static void _on_enter_after_tidy(void);   /* fwd */

/* 实际整理动作:同步、独占 SD 访问,在后台任务里跑,不在 UI 线程跑。 */
static void _tidy_work(void)
{
    COS_LOG_I("Texthub: tidying %s", TH_DIR);
    bool changed = _tidy_dir(TH_DIR, "texthub");
    COS_LOG_I("Texthub: tidy done changed=%d", (int)changed);
    /* 写空锁:以后不再清理,除非用户手动删锁后重新打开 */
    cos_storage_create_file_if_not_exist(TH_TIDY_LOCK, NULL);
    s_tidy_done = true;
    s_tidy_running = false;
}

static void _tidy_done_cb(void *arg)
{
    (void)arg;
    s_tidy_running = false;
    if (!s_app_alive) return;             /* 整理期间 App 已被退出 */
    _on_enter_after_tidy();
}

#if COS_RTOS_TYPE == COS_RTOS_FREERTOS
static void _tidy_task(void *arg)
{
    (void)arg;
    _tidy_work();
    lv_async_call(_tidy_done_cb, NULL);   /* 回主线程刷新界面 */
    vTaskDelete(NULL);
}
#endif

/* 需要整理且未加锁时返回 true。 */
static bool _tidy_needed(void)
{
    return !cos_storage_is_file(TH_TIDY_LOCK);
}

static void _tidy_start_async(void)
{
    s_tidy_done = false;
#if COS_RTOS_TYPE == COS_RTOS_FREERTOS
    s_tidy_running = true;
    if (xTaskCreatePinnedToCore(_tidy_task, "th_tidy", 16384, NULL,
                                tskIDLE_PRIORITY + 2, NULL,
                                tskNO_AFFINITY) == pdPASS) {
        return;                            /* 后台跑,完成后走 _tidy_done_cb */
    }
    /* 任务创建失败:退化为同步执行(罕见) */
    s_tidy_running = false;
#endif
    /* 裸机/模拟器或退化路径:本地文件系统快,直接同步跑 */
    _tidy_work();
    _on_enter_after_tidy();
}

static void _on_enter(cos_activity_t *act)
{
    s_act = act;
    s_app_alive = true;
    _build_ui(act);

    /* 惯性参数微调(真机 SPI 单缓冲 ~35ms/帧,甩动帧跟不上时观感掉帧):
     * throw 调大 -> 减速更快、甩动距离更短 -> 惯性期间需要渲染的帧数更少。
     * LVGL 无 getter,退出时恢复默认值 10(LV_INDEV_DEF_SCROLL_THROW)。 */
    lv_indev_t *tdev = cos_touch_get_indev();
    if (tdev) lv_indev_set_scroll_throw(tdev, 25);

    /* 首次打开:先显示"整理中"并后台整理,完成后回到 _on_enter_after_tidy */
    if (_tidy_needed()) {
        _show_centered_msg("整理文件中...");
        _tidy_start_async();
        return;
    }
    _on_enter_after_tidy();
}

static void _on_enter_after_tidy(void)
{
    /* try history first */
    if (cos_storage_is_file(TH_HIST_FILE)) {
        char *last = cos_storage_read_file(TH_HIST_FILE);
        if (last) {
            uint32_t pos = 0;
            char *nl = strchr(last, '\n');
            if (nl) {
                /* format: "<path>\n<pos>\n<fm_anchor>\n" */
                *nl = '\0';
                const char *ps = nl + 1;
                char *pe = strchr(ps, '\n');
                if (pe) *pe = '\0';
                pos = (uint32_t)strtoul(ps, NULL, 10);
                if (pos > 10000) pos = 10000;
                /* line 3: FM anchor (last file opened from the FM) */
                if (pe && pe[1] != '\0') {
                    char *l3 = pe + 1;
                    char *nl3 = strchr(l3, '\n');
                    if (nl3) *nl3 = '\0';
                    size_t l3len = strlen(l3);
                    while (l3len > 0 && (l3[l3len - 1] == '\r' ||
                                         l3[l3len - 1] == ' ')) {
                        l3[--l3len] = '\0';
                    }
                    if (l3len > 0 &&
                        strncmp(l3, TH_DIR "/", strlen(TH_DIR) + 1) == 0 &&
                        cos_storage_is_file(l3)) {
                        strncpy(s_fm_anchor, l3, sizeof(s_fm_anchor) - 1);
                        s_fm_anchor[sizeof(s_fm_anchor) - 1] = '\0';
                    }
                    /* line 4: FM 当前浏览目录(单文件夹窗口)。
                     * 只接受"根目录或根的子路径 + 真实目录",旧的展开记录行
                     * (含 '|')会自然校验失败并回落 TH_DIR。 */
                    if (nl3 && nl3[1] != '\0') {
                        char *l4 = nl3 + 1;
                        char *nl4 = strchr(l4, '\n');
                        if (nl4) *nl4 = '\0';
                        size_t l4len = strlen(l4);
                        while (l4len > 0 && (l4[l4len - 1] == '\r' ||
                                             l4[l4len - 1] == ' ')) {
                            l4[--l4len] = '\0';
                        }
                        size_t rl = strlen(TH_DIR);
                        if (l4len > 0 && l4len < COS_FS_PATH_MAX &&
                            strncmp(l4, TH_DIR, rl) == 0 &&
                            (l4[rl] == '\0' || l4[rl] == '/') &&
                            cos_storage_is_dir(l4)) {
                            strncpy(s_fm_dir, l4, sizeof(s_fm_dir) - 1);
                            s_fm_dir[sizeof(s_fm_dir) - 1] = '\0';
                        }
                        /* line 5: FM 列表滚动位置(行号)。旧版本历史没有这
                         * 一行 → 保持 0,列表从顶部开始。 */
                        if (nl4 && nl4[1] != '\0') {
                            char *l5 = nl4 + 1;
                            char *nl5 = strchr(l5, '\n');
                            if (nl5) *nl5 = '\0';
                            long v = strtol(l5, NULL, 10);
                            if (v > 0) s_fm_top_row = (v > TH_FM_MAX_VISIBLE)
                                ? TH_FM_MAX_VISIBLE : (int)v;
                        }
                    }
                }
            } else {
                /* legacy format: bare path only (position = top) */
                size_t len = strlen(last);
                while (len > 0 && (last[len - 1] == '\n' || last[len - 1] == '\r')) {
                    last[--len] = '\0';
                }
            }
            size_t len = strlen(last);
            if (len > 1 && strncmp(last, TH_DIR "/", strlen(TH_DIR) + 1) == 0) {
                if (cos_storage_is_file(last) && _open_path(last)) {
                    cos_free(last);
                    _restore_pos(pos);
                    return;
                }
            }
            cos_free(last);
        }
    }
    /* no valid record -> File Manager */
    COS_LOG_I("Texthub: no valid history, open FM");
    if (s_cur_path) {
        _free_text();
        cos_free(s_cur_path); s_cur_path = NULL;
        cos_free(s_cur_dir);  s_cur_dir  = NULL;
        s_cur_idx = s_cur_total = 0;
        lv_label_set_text(s_name, "Texthub");
        lv_label_set_text(s_bottom, "");
    }
    _show_centered_msg("NO FILES\nTap FM to browse");
    _fm_open();
}

static void _on_destroy(cos_activity_t *act)
{
    (void)act;
    s_app_alive = false;
    lv_async_call_cancel(_tidy_done_cb, NULL);   /* 退出期间取消待回调 */
    /* restore the default fling tuning changed in _on_enter */
    lv_indev_t *tdev = cos_touch_get_indev();
    if (tdev) lv_indev_set_scroll_throw(tdev, 10);
    /* FM 还开着(用户直接退出 App 而没关弹层)时,先量取列表首行并关闭;
     * _fm_close 内部会把手里的行号连同阅读位置一起落盘。 */
    _pj_close();
    _stars_close();
    _fm_close();
    /* persist the reading position (view is still valid during on_destroy) */
    if (s_cur_path) {
        _update_cur_pos();
        _write_history(s_cur_path, s_cur_pos);
    }
    _free_text();
    if (s_cur_path) { cos_free(s_cur_path); s_cur_path = NULL; }
    if (s_cur_dir)  { cos_free(s_cur_dir);  s_cur_dir  = NULL; }
    s_cur_idx = s_cur_total = 0;
    s_cur_pos = 0;
}

static const cos_activity_lifecycle_t s_lifecycle = {
    .on_enter      = _on_enter,
    .on_destroy    = _on_destroy,
    .on_swipe_back = _on_swipe_back,
};

void cos_texthub_enter(void)
{
    COS_LOG_I("Texthub: enter");
    cos_activity_t *act = cos_activity_create(&s_lifecycle);
    cos_activity_set_type(act, COS_ACTIVITY_TYPE_APP);
    cos_activity_set_app_header_visible(act, false);
    cos_activity_set_title(act, "Texthub");
    cos_activity_enter(act);
}
