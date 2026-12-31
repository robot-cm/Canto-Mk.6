/**
 * @file cos_calendar.c
 * @brief Calendar - native C app, two-week grid + festival lookup.
 *
 * 240x240 round screen, all-English, same visual language as the old JS app.
 * One page shows two weeks (7x2); the current week (containing today) is the
 * first row on boot, so today is always in the first week of the default page.
 * Tap title -> year/month picker; prev/next step by one two-week page.
 * Data: /sdcard/calendar/festival.json (solar/lunar/nthwd).
 * EVENT_CLICKED broken in this fork -> use EVENT_PRESSED.
 */

#include "cos_calendar.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "lvgl.h"
#include "cos_activity.h"
#include "cos_font.h"
#include "cos_theme.h"
#include "cos_fs_port.h"
#include "cos_log.h"
#include "cos_mem.h"
#include "cos_service_storage.h"
#include "cos_service_time.h"
#include "ui/system/cos_round_clip.h"

#define COS_LOG_TAG "Calendar"

#define CAL_FEST_PATH "/sdcard/calendar/festival.json"

#define CAL_COLS 7
#define CAL_ROWS 2
#define CAL_CELLS (CAL_COLS * CAL_ROWS)

#define CAL_BG 0x111319      /* C_SURFACE */
#define CAL_PANEL 0x1D2025   /* C_SURFACE_CONTAINER */
#define CAL_WHITE 0xDFE2EA   /* C_ON_SURFACE */
#define CAL_GREY 0xC0C6D5    /* C_ON_SURFACE_VARIANT */
#define CAL_ACCENT 0xAAC7FF  /* C_PRIMARY */

#define CAL_COL_W 26
#define CAL_COL_GAP 1
#define CAL_ROW_H 36
#define CAL_ROW_GAP 12
#define CAL_GRID_X 26
#define CAL_GRID_Y 88

#define CAL_SEL_AUTO ((int32_t)-1000000000)

typedef struct
{
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *dot;
    int y;
    int m;
    int d;
    bool has_fest;
} cal_cell_t;

typedef struct
{
    int type; /* 0 = solar, 1 = lunar, 2 = nthwd */
    int m;
    int d;
    int n;
    int w;
    char name[96];
} cal_fest_t;

static lv_obj_t *s_root;
static lv_obj_t *s_nav_prev;
static lv_obj_t *s_nav_next;
static lv_obj_t *s_nav_lbl;
static lv_obj_t *s_today_btn;
static lv_obj_t *s_fest_box;
static lv_obj_t *s_fest_lbl;
static lv_obj_t *s_picker_mask;
static lv_obj_t *s_picker_panel;
static lv_obj_t *s_picker_minus;
static lv_obj_t *s_picker_plus;
static lv_obj_t *s_picker_year_lbl;
static lv_obj_t *s_picker_cells[12];
static lv_timer_t *s_marq_timer;

static cal_cell_t s_cells[CAL_CELLS];
static cal_fest_t *s_fests;
static int s_fest_count;

static int s_now_y, s_now_m, s_now_d;
static int32_t s_today_serial;
static int32_t s_page_start;
static int s_today_idx = -1;
static int s_sel_idx = -1;
static int s_view_y, s_view_m;
static int s_picker_y;

static int s_marq_x;
static int s_marq_seg_w;

static char s_names_buf[512];
static char s_info_buf[640];

static const char *const s_wds[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const s_months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

/* ===================== date math ===================== */

static int32_t days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int)doe - 719468;
}

static void civil_from_days(int32_t z, int *y, int *m, int *d)
{
    z += 719468;
    int era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int yy = (int)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned dd = doy - (153 * mp + 2) / 5 + 1;
    unsigned mm = mp + (mp < 10 ? 3 : -9);
    *y = yy + (mm <= 2);
    *m = (int)mm;
    *d = (int)dd;
}

static int32_t date_to_serial(int y, int m, int d)
{
    return days_from_civil(y, m, d) - days_from_civil(1900, 1, 1);
}

static void serial_to_date(int32_t s, int *y, int *m, int *d)
{
    civil_from_days(s + days_from_civil(1900, 1, 1), y, m, d);
}

/* 1900-01-01 was a Monday -> weekday = (daysSince1900 + 1) % 7 (0 = Sun) */
static int weekday_from_serial(int32_t s)
{
    int w = (int)((s + 1) % 7);
    if (w < 0)
        w += 7;
    return w;
}

static int first_weekday(int y, int m)
{
    return weekday_from_serial(date_to_serial(y, m, 1));
}

static bool is_leap_g(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static int month_days_g(int y, int m)
{
    if (m == 2)
        return is_leap_g(y) ? 29 : 28;
    return (m == 4 || m == 6 || m == 9 || m == 11) ? 30 : 31;
}

static int32_t min_page_start(void)
{
    int32_t s = date_to_serial(1900, 1, 1);
    return s - weekday_from_serial(s);
}

static int32_t max_page_start(void)
{
    int32_t s = date_to_serial(2100, 12, 31);
    return s - weekday_from_serial(s);
}

/* ===================== lunar math ===================== */

static const uint32_t s_lunar_info[201] = {
    0x04bd8, 0x04ae0, 0x0a570, 0x054d5, 0x0d260, 0x0d950, 0x16554, 0x056a0, 0x09ad0, 0x055d2, /*1900-1909*/
    0x04ae0, 0x0a5b6, 0x0a4d0, 0x0d250, 0x1d255, 0x0b540, 0x0d6a0, 0x0ada2, 0x095b0, 0x14977, /*1910-1919*/
    0x04970, 0x0a4b0, 0x0b4b5, 0x06a50, 0x06d40, 0x1ab54, 0x02b60, 0x09570, 0x052f2, 0x04970, /*1920-1929*/
    0x06566, 0x0d4a0, 0x0ea50, 0x06e95, 0x05ad0, 0x02b60, 0x186e3, 0x092e0, 0x1c8d7, 0x0c950, /*1930-1939*/
    0x0d4a0, 0x1d8a6, 0x0b550, 0x056a0, 0x1a5b4, 0x025d0, 0x092d0, 0x0d2b2, 0x0a950, 0x0b557, /*1940-1949*/
    0x06ca0, 0x0b550, 0x15355, 0x04da0, 0x0a5b0, 0x14573, 0x052b0, 0x0a9a8, 0x0e950, 0x06aa0, /*1950-1959*/
    0x0aea6, 0x0ab50, 0x04b60, 0x0aae4, 0x0a570, 0x05260, 0x0f263, 0x0d950, 0x05b57, 0x056a0, /*1960-1969*/
    0x096d0, 0x04dd5, 0x04ad0, 0x0a4d0, 0x0d4d4, 0x0d250, 0x0d558, 0x0b540, 0x0b6a0, 0x195a6, /*1970-1979*/
    0x095b0, 0x049b0, 0x0a974, 0x0a4b0, 0x0b27a, 0x06a50, 0x06d40, 0x0af46, 0x0ab60, 0x09570, /*1980-1989*/
    0x04af5, 0x04970, 0x064b0, 0x074a3, 0x0ea50, 0x06b58, 0x055c0, 0x0ab60, 0x096d5, 0x092e0, /*1990-1999*/
    0x0c960, 0x0d954, 0x0d4a0, 0x0da50, 0x07552, 0x056a0, 0x0abb7, 0x025d0, 0x092d0, 0x0cab5, /*2000-2009*/
    0x0a950, 0x0b4a0, 0x0baa4, 0x0ad50, 0x055d9, 0x04ba0, 0x0a5b0, 0x15176, 0x052b0, 0x0a930, /*2010-2019*/
    0x07954, 0x06aa0, 0x0ad50, 0x05b52, 0x04b60, 0x0a6e6, 0x0a4e0, 0x0d260, 0x0ea65, 0x0d530, /*2020-2029*/
    0x05aa0, 0x076a3, 0x096d0, 0x04afb, 0x04ad0, 0x0a4d0, 0x1d0b6, 0x0d250, 0x0d520, 0x0dd45, /*2030-2039*/
    0x0b5a0, 0x056d0, 0x055b2, 0x049b0, 0x0a577, 0x0a4b0, 0x0aa50, 0x1b255, 0x06d20, 0x0ada0, /*2040-2049*/
    0x14b63, 0x09370, 0x049f8, 0x04970, 0x064b0, 0x168a6, 0x0ea50, 0x06b20, 0x1a6c4, 0x0aae0, /*2050-2059*/
    0x092e0, 0x0d2e3, 0x0c960, 0x0d557, 0x0d4a0, 0x0da50, 0x05d55, 0x056a0, 0x0a6d0, 0x055d4, /*2060-2069*/
    0x052d0, 0x0a9b8, 0x0a950, 0x0b4a0, 0x0b6a6, 0x0ad50, 0x055a0, 0x0aba4, 0x0a5b0, 0x052b0, /*2070-2079*/
    0x0b273, 0x06930, 0x07337, 0x06aa0, 0x0ad50, 0x14b55, 0x04b60, 0x0a570, 0x054e4, 0x0d160, /*2080-2089*/
    0x0e968, 0x0d520, 0x0daa0, 0x16aa6, 0x056d0, 0x04ae0, 0x0a9d4, 0x0a2d0, 0x0d150, 0x0f252, /*2090-2099*/
    0x0d520                                                                                  /*2100*/
};

static int leap_month(int y)
{
    if (y < 1900 || y > 2100)
        return 0;
    return (int)(s_lunar_info[y - 1900] & 0xf);
}

static int leap_days(int y)
{
    if (y < 1900 || y > 2100 || !leap_month(y))
        return 0;
    return (s_lunar_info[y - 1900] & 0x10000) ? 30 : 29;
}

static int month_days_l(int y, int m)
{
    if (y < 1900 || y > 2100 || m < 1 || m > 12)
        return 29;
    return (s_lunar_info[y - 1900] & (0x10000 >> m)) ? 30 : 29;
}

static int lunar_year_days(int y)
{
    if (y < 1900 || y > 2100)
        return 0;
    uint32_t info = s_lunar_info[y - 1900];
    int sum = 348;
    for (uint32_t i = 0x8000; i > 0x8; i >>= 1)
        sum += (info & i) ? 1 : 0;
    return sum + leap_days(y);
}

static bool solar2lunar(int y, int m, int d, int *lm, int *ld, bool *is_leap_out)
{
    if (y < 1900 || y > 2100)
        return false;
    int offset = (int)date_to_serial(y, m, d) - 30; /* 1900-01-31 == lunar 1900-1-1 */
    int i;
    int temp = 0;
    for (i = 1900; i < 2101 && offset > 0; i++)
    {
        temp = lunar_year_days(i);
        offset -= temp;
    }
    if (offset < 0)
    {
        offset += temp;
        i--;
    }
    int year = i;
    int leap = leap_month(year);
    bool is_leap = false;
    for (i = 1; i < 13 && offset > 0; i++)
    {
        if (leap > 0 && i == (leap + 1) && !is_leap)
        {
            --i;
            is_leap = true;
            temp = leap_days(year);
        }
        else
        {
            temp = month_days_l(year, i);
        }
        if (is_leap && i == (leap + 1))
            is_leap = false;
        offset -= temp;
    }
    if (offset == 0 && leap > 0 && i == leap + 1)
    {
        if (is_leap)
            is_leap = false;
        else
        {
            is_leap = true;
            --i;
        }
    }
    if (offset < 0)
    {
        offset += temp;
        --i;
    }
    *lm = i;
    *ld = offset + 1;
    *is_leap_out = is_leap;
    return true;
}

static int nth_wd_day(int y, int m, int n, int w)
{
    int d = 1 + ((w - first_weekday(y, m) + 7) % 7) + 7 * (n - 1);
    return d > month_days_g(y, m) ? -1 : d;
}

/* ===================== festivals data ===================== */

static void fest_clear(void)
{
    if (s_fests)
    {
        cos_free(s_fests);
        s_fests = NULL;
    }
    s_fest_count = 0;
}

static bool fest_match(const cal_fest_t *f, int y, int m, int d, bool has_lun, int lm, int ld)
{
    if (f->type == 1)
        return has_lun && f->m == lm && f->d == ld;
    if (f->type == 2)
        return f->m == m && nth_wd_day(y, m, f->n, f->w) == d;
    return f->m == m && f->d == d;
}

static bool date_has_fest(int y, int m, int d)
{
    int lm = 0, ld = 0;
    bool leap = false;
    bool has_lun = solar2lunar(y, m, d, &lm, &ld, &leap);
    for (int i = 0; i < s_fest_count; i++)
    {
        if (fest_match(&s_fests[i], y, m, d, has_lun, lm, ld))
            return true;
    }
    return false;
}

static void fest_join(int y, int m, int d, bool has_lun, int lm, int ld, char *out, size_t out_sz)
{
    if (out_sz == 0)
        return;
    out[0] = '\0';
    size_t used = 0;
    bool first = true;
    for (int i = 0; i < s_fest_count; i++)
    {
        if (!fest_match(&s_fests[i], y, m, d, has_lun, lm, ld))
            continue;
        int n = snprintf(out + used, out_sz - used, "%s%s", first ? "" : " | ", s_fests[i].name);
        if (n < 0)
            break;
        if ((size_t)n >= out_sz - used)
        {
            used = out_sz - 1;
            break;
        }
        used += (size_t)n;
        first = false;
    }
}

/* ===================== UI helpers ===================== */

static int est_w(const char *str)
{
    int w = 0;
    const unsigned char *p = (const unsigned char *)str;
    while (*p)
    {
        if (*p < 0x80)
        {
            w += 7;
            p++;
        }
        else
        {
            w += 13;
            if ((*p & 0xE0) == 0xC0 && p[1])
                p += 2;
            else if ((*p & 0xF0) == 0xE0 && p[1] && p[2])
                p += 3;
            else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3])
                p += 4;
            else
                p++;
        }
    }
    return w;
}

static void stop_marquee(void)
{
    if (s_marq_timer)
    {
        lv_timer_delete(s_marq_timer);
        s_marq_timer = NULL;
    }
}

static void marq_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_fest_lbl)
        return;
    s_marq_x -= 1;
    if (s_marq_x <= 6 - s_marq_seg_w)
        s_marq_x += s_marq_seg_w;
    lv_obj_set_pos(s_fest_lbl, s_marq_x, 1);
}

static void set_static_text(const char *s)
{
    stop_marquee();
    if (!s_fest_lbl)
        return;
    lv_obj_set_width(s_fest_lbl, 204);
    lv_label_set_text(s_fest_lbl, s ? s : "");
    lv_obj_set_pos(s_fest_lbl, 6, 1);
}

static void show_info(int idx)
{
    if (idx < 0 || idx >= CAL_CELLS)
        return;
    cal_cell_t *c = &s_cells[idx];
    int lm = 0, ld = 0;
    bool leap = false;
    bool has_lun = solar2lunar(c->y, c->m, c->d, &lm, &ld, &leap);
    fest_join(c->y, c->m, c->d, has_lun, lm, ld, s_names_buf, sizeof(s_names_buf));

    char base[512];
    if (s_names_buf[0])
        snprintf(base, sizeof(base), "%s", s_names_buf);
    else if (has_lun)
        snprintf(base, sizeof(base), "Lunar %d/%d", lm, ld);
    else
        base[0] = '\0';

    if (idx == s_today_idx)
    {
        if (base[0])
            snprintf(s_info_buf, sizeof(s_info_buf), "Today \xC2\xB7 %s", base);
        else
            snprintf(s_info_buf, sizeof(s_info_buf), "Today");
    }
    else
    {
        snprintf(s_info_buf, sizeof(s_info_buf), "%s", base);
    }

    stop_marquee();
    const char *sep = "     ";
    int seg_w = est_w(s_info_buf) + est_w(sep);
    if (seg_w < 16)
        seg_w = 16;
    lv_obj_set_width(s_fest_lbl, 3 * seg_w);

    size_t need = strlen(s_info_buf) * 3 + strlen(sep) * 2 + 1;
    char *txt = (char *)cos_malloc(need);
    if (txt)
    {
        snprintf(txt, need, "%s%s%s%s%s", s_info_buf, sep, s_info_buf, sep, s_info_buf);
        lv_label_set_text(s_fest_lbl, txt);
        cos_free(txt);
    }
    else
    {
        lv_label_set_text(s_fest_lbl, s_info_buf);
    }

    s_marq_seg_w = seg_w;
    s_marq_x = 6;
    lv_obj_set_pos(s_fest_lbl, 6, 1);
    s_marq_timer = lv_timer_create(marq_timer_cb, 40, NULL);
    if (s_marq_timer)
        lv_timer_set_repeat_count(s_marq_timer, -1);
}

static void press_scale_exec_cb(void *var, int32_t v)
{
    lv_obj_set_style_transform_scale((lv_obj_t *)var, v, 0);
}

static void press_fx(lv_obj_t *b)
{
    if (!b)
        return;
    lv_obj_set_style_transform_scale(b, 232, 0);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, b);
    lv_anim_set_values(&a, 232, 256);
    lv_anim_set_duration(&a, 120);
    lv_anim_set_exec_cb(&a, press_scale_exec_cb);
    lv_anim_start(&a);
}

/* ===================== forward declarations ===================== */

static void refresh_page(int32_t sel_serial);
static void mark_dots(void);
static void paint_all(void);
static void paint_cell(int idx, bool sel);
static void select_idx(int idx);
static void go_prev(void);
static void go_next(void);
static void jump_today(void);
static void refresh_picker(void);
static void open_picker(void);
static void close_picker(void);
static void toggle_picker(void);
static void load_fest(void);

/* ===================== callbacks ===================== */

static void prev_cb(lv_event_t *e)
{
    (void)e;
    press_fx(s_nav_prev);
    go_prev();
}

static void next_cb(lv_event_t *e)
{
    (void)e;
    press_fx(s_nav_next);
    go_next();
}

static void title_cb(lv_event_t *e)
{
    (void)e;
    toggle_picker();
}

static void today_cb(lv_event_t *e)
{
    (void)e;
    press_fx(s_today_btn);
    jump_today();
}

static void mask_cb(lv_event_t *e)
{
    (void)e;
    close_picker();
}

static void picker_minus_cb(lv_event_t *e)
{
    (void)e;
    press_fx(s_picker_minus);
    if (s_picker_y > 1900)
    {
        s_picker_y--;
        refresh_picker();
    }
}

static void picker_plus_cb(lv_event_t *e)
{
    (void)e;
    press_fx(s_picker_plus);
    if (s_picker_y < 2100)
    {
        s_picker_y++;
        refresh_picker();
    }
}

static void picker_month_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    int m0 = (int)(intptr_t)lv_event_get_user_data(e);
    press_fx(btn);
    s_view_y = s_picker_y;
    s_view_m = m0 + 1;
    close_picker();
    int32_t target;
    if (s_view_y == s_now_y && s_view_m == s_now_m)
        target = s_today_serial;
    else
        target = date_to_serial(s_view_y, s_view_m, 1);
    s_page_start = target - weekday_from_serial(target);
    refresh_page(target);
}

static void day_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    select_idx(idx);
}

/* ===================== picker ===================== */

static void refresh_picker(void)
{
    lv_label_set_text_fmt(s_picker_year_lbl, "%d", s_picker_y);
    for (int m0 = 0; m0 < 12; m0++)
    {
        bool on = (s_picker_y == s_view_y && m0 + 1 == s_view_m);
        lv_obj_set_style_bg_opa(s_picker_cells[m0], on ? 200 : 14, 0);
    }
}

static void open_picker(void)
{
    s_picker_y = s_view_y;
    refresh_picker();
    lv_obj_remove_flag(s_picker_mask, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_picker_panel, LV_OBJ_FLAG_HIDDEN);
}

static void close_picker(void)
{
    lv_obj_add_flag(s_picker_mask, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_picker_panel, LV_OBJ_FLAG_HIDDEN);
}

static void toggle_picker(void)
{
    if (lv_obj_has_flag(s_picker_mask, LV_OBJ_FLAG_HIDDEN))
        open_picker();
    else
        close_picker();
}

/* ===================== drawing / selection ===================== */

static void paint_cell(int idx, bool sel)
{
    cal_cell_t *cell = &s_cells[idx];
    bool is_today = (s_today_idx >= 0 && idx == s_today_idx);
    bool weekend = (idx % 7 == 0 || idx % 7 == 6);
    if (sel)
    {
        lv_obj_set_style_bg_opa(cell->btn, 200, 0);
        lv_obj_set_style_text_color(cell->lbl, lv_color_hex(CAL_WHITE), 0);
        lv_obj_set_style_bg_color(cell->dot, lv_color_hex(CAL_WHITE), 0);
        lv_obj_set_style_bg_opa(cell->dot, 255, 0);
    }
    else if (is_today)
    {
        lv_obj_set_style_bg_opa(cell->btn, 30, 0);
        lv_obj_set_style_text_color(cell->lbl, lv_color_hex(CAL_ACCENT), 0);
        lv_obj_set_style_bg_color(cell->dot, lv_color_hex(CAL_ACCENT), 0);
        lv_obj_set_style_bg_opa(cell->dot, cell->has_fest ? 255 : 0, 0);
    }
    else
    {
        lv_obj_set_style_bg_opa(cell->btn, 0, 0);
        lv_obj_set_style_text_color(cell->lbl, lv_color_hex(weekend ? CAL_GREY : CAL_WHITE), 0);
        lv_obj_set_style_bg_color(cell->dot, lv_color_hex(CAL_ACCENT), 0);
        lv_obj_set_style_bg_opa(cell->dot, cell->has_fest ? 255 : 0, 0);
    }
}

static void paint_all(void)
{
    for (int i = 0; i < CAL_CELLS; i++)
        paint_cell(i, i == s_sel_idx);
}

static void select_idx(int idx)
{
    if (idx < 0 || idx >= CAL_CELLS)
        return;
    if (s_sel_idx >= 0 && s_sel_idx < CAL_CELLS && s_sel_idx != idx)
        paint_cell(s_sel_idx, false);
    s_sel_idx = idx;
    paint_cell(idx, true);
    show_info(idx);
}

static void mark_dots(void)
{
    for (int i = 0; i < CAL_CELLS; i++)
    {
        cal_cell_t *cell = &s_cells[i];
        cell->has_fest = date_has_fest(cell->y, cell->m, cell->d);
    }
}

static void update_title(void)
{
    int fy, fm, fd, ly, lm, ld;
    serial_to_date(s_page_start, &fy, &fm, &fd);
    serial_to_date(s_page_start + CAL_CELLS - 1, &ly, &lm, &ld);
    char buf[40];
    if (fy == ly && fm == lm)
        snprintf(buf, sizeof(buf), "%s %d-%d", s_months[fm - 1], fd, ld);
    else
        snprintf(buf, sizeof(buf), "%s %d-%s %d", s_months[fm - 1], fd, s_months[lm - 1], ld);
    lv_label_set_text(s_nav_lbl, buf);
}

static void refresh_page(int32_t sel_serial)
{
    s_today_idx = -1;
    if (s_today_serial >= s_page_start && s_today_serial < s_page_start + CAL_CELLS)
        s_today_idx = (int)(s_today_serial - s_page_start);

    for (int i = 0; i < CAL_CELLS; i++)
    {
        cal_cell_t *cell = &s_cells[i];
        serial_to_date(s_page_start + i, &cell->y, &cell->m, &cell->d);
        lv_obj_remove_flag(cell->btn, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_fmt(cell->lbl, "%d", cell->d);
    }

    if (sel_serial >= s_page_start && sel_serial < s_page_start + CAL_CELLS)
        s_sel_idx = (int)(sel_serial - s_page_start);
    else if (s_today_idx >= 0)
        s_sel_idx = s_today_idx;
    else
        s_sel_idx = 0;

    update_title();

    if (s_page_start <= min_page_start())
        lv_obj_add_flag(s_nav_prev, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_remove_flag(s_nav_prev, LV_OBJ_FLAG_HIDDEN);
    if (s_page_start >= max_page_start())
        lv_obj_add_flag(s_nav_next, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_remove_flag(s_nav_next, LV_OBJ_FLAG_HIDDEN);

    mark_dots();
    paint_all();
    show_info(s_sel_idx);
}

static void go_prev(void)
{
    int32_t min_s = min_page_start();
    if (s_page_start <= min_s)
        return;
    int32_t np = s_page_start - CAL_CELLS;
    if (np < min_s)
        np = min_s;
    s_page_start = np;
    int y, m, d;
    serial_to_date(s_page_start, &y, &m, &d);
    s_view_y = y;
    s_view_m = m;
    refresh_page(CAL_SEL_AUTO);
}

static void go_next(void)
{
    int32_t max_s = max_page_start();
    if (s_page_start >= max_s)
        return;
    int32_t np = s_page_start + CAL_CELLS;
    if (np > max_s)
        np = max_s;
    s_page_start = np;
    int y, m, d;
    serial_to_date(s_page_start, &y, &m, &d);
    s_view_y = y;
    s_view_m = m;
    refresh_page(CAL_SEL_AUTO);
}

static void jump_today(void)
{
    s_view_y = s_now_y;
    s_view_m = s_now_m;
    s_page_start = s_today_serial - weekday_from_serial(s_today_serial);
    refresh_page(s_today_serial);
}

/* ===================== festival file ===================== */

static int json_num(cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsNumber(it))
        return (int)it->valuedouble;
    return 0;
}

static void load_fest(void)
{
    fest_clear();
    if (!cos_storage_is_file(CAL_FEST_PATH))
    {
        set_static_text("No /sdcard/calendar/festival.json");
        return;
    }

    cos_file_t fp = cos_fs_open_read(CAL_FEST_PATH);
    if (fp != COS_FILE_INVALID)
    {
        uint32_t sz = 0;
        if (cos_fs_size(fp, &sz) == COS_OK && sz > 32768)
        {
            cos_fs_close(fp);
            set_static_text("festival.json too big");
            return;
        }
        cos_fs_close(fp);
    }

    char *raw = cos_storage_read_file_immediate(CAL_FEST_PATH);
    if (!raw)
    {
        set_static_text("No /sdcard/calendar/festival.json");
        return;
    }

    cJSON *root = cJSON_Parse(raw);
    cos_free(raw);
    if (!root)
    {
        set_static_text("Bad festival.json");
        return;
    }
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "festivals");
    if (!arr || !cJSON_IsArray(arr))
    {
        cJSON_Delete(root);
        set_static_text("Bad festival.json");
        return;
    }
    int n = cJSON_GetArraySize(arr);
    if (n <= 0)
    {
        cJSON_Delete(root);
        set_static_text("Bad festival.json");
        return;
    }

    s_fests = (cal_fest_t *)cos_malloc_zeroed(sizeof(cal_fest_t) * (size_t)n);
    if (!s_fests)
    {
        cJSON_Delete(root);
        set_static_text("Bad festival.json");
        return;
    }

    int count = 0;
    for (int i = 0; i < n; i++)
    {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!it || !cJSON_IsObject(it))
            continue;
        cJSON *jn = cJSON_GetObjectItemCaseSensitive(it, "name");
        if (!jn || !cJSON_IsString(jn) || !jn->valuestring)
            continue;
        cal_fest_t *f = &s_fests[count];
        const char *ts = "solar";
        cJSON *jt = cJSON_GetObjectItemCaseSensitive(it, "type");
        if (jt && cJSON_IsString(jt) && jt->valuestring)
            ts = jt->valuestring;
        if (strcmp(ts, "lunar") == 0)
            f->type = 1;
        else if (strcmp(ts, "nthwd") == 0)
            f->type = 2;
        else
            f->type = 0;
        f->m = json_num(it, "m");
        f->d = json_num(it, "d");
        f->n = json_num(it, "n");
        f->w = json_num(it, "w");
        snprintf(f->name, sizeof(f->name), "%s", jn->valuestring);
        count++;
    }
    cJSON_Delete(root);
    s_fest_count = count;
    if (count == 0)
    {
        fest_clear();
        set_static_text("Bad festival.json");
        return;
    }

    mark_dots();
    paint_all();
    show_info(s_sel_idx);
}

/* ===================== UI construction ===================== */

static lv_obj_t *make_pill(lv_obj_t *parent, int x, int y, int w, int h, int bg_opa, uint32_t bg_color,
                           int ext_click)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_radius(b, SHAPE_MD, 0);
    lv_obj_set_style_bg_opa(b, bg_opa, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg_color), 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    if (ext_click > 0)
        lv_obj_set_ext_click_area(b, ext_click);
    return b;
}

static lv_obj_t *make_pill_label(lv_obj_t *btn, int w, int h, int font_size, const char *txt)
{
    lv_obj_t *l = lv_label_create(btn);
    lv_obj_set_size(l, w, h);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    cos_label_set_font_size(l, (cos_font_size_t)font_size);
    lv_obj_set_style_text_color(l, lv_color_hex(CAL_WHITE), 0);
    lv_obj_set_style_text_opa(l, 250, 0);
    lv_label_set_text(l, txt);
    lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

static void build_ui(cos_activity_t *act)
{
    lv_obj_t *view = cos_activity_get_view(act);
    cos_round_clip(view);

    s_root = lv_obj_create(view);
    lv_obj_set_size(s_root, 240, 240);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_bg_opa(s_root, 255, 0);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(CAL_BG), 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_root, LV_SCROLLBAR_MODE_OFF);

    /* nav row */
    s_nav_prev = make_pill(s_root, 20, 25, 36, 22, 14, CAL_WHITE, 8);
    make_pill_label(s_nav_prev, 36, 22, 16, "<");
    lv_obj_add_event_cb(s_nav_prev, prev_cb, LV_EVENT_PRESSED, NULL);

    s_nav_next = make_pill(s_root, 184, 25, 36, 22, 14, CAL_WHITE, 8);
    make_pill_label(s_nav_next, 36, 22, 16, ">");
    lv_obj_add_event_cb(s_nav_next, next_cb, LV_EVENT_PRESSED, NULL);

    s_nav_lbl = lv_label_create(s_root);
    lv_obj_set_size(s_nav_lbl, 90, 16);
    lv_obj_set_pos(s_nav_lbl, 62, 28);
    lv_obj_set_style_text_align(s_nav_lbl, LV_TEXT_ALIGN_CENTER, 0);
    cos_label_set_font_size(s_nav_lbl, (cos_font_size_t)15);
    lv_obj_set_style_text_color(s_nav_lbl, lv_color_hex(CAL_WHITE), 0);
    lv_obj_set_style_text_opa(s_nav_lbl, 250, 0);
    lv_label_set_long_mode(s_nav_lbl, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_add_flag(s_nav_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_nav_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_nav_lbl, title_cb, LV_EVENT_PRESSED, NULL);

    s_today_btn = make_pill(s_root, 154, 25, 24, 22, 200, CAL_ACCENT, 8);
    make_pill_label(s_today_btn, 24, 22, 12, "T");
    lv_obj_add_event_cb(s_today_btn, today_cb, LV_EVENT_PRESSED, NULL);

    /* weekday labels */
    for (int w = 0; w < 7; w++)
    {
        lv_obj_t *wl = lv_label_create(s_root);
        lv_obj_set_size(wl, CAL_COL_W, 15);
        lv_obj_set_pos(wl, CAL_GRID_X + w * (CAL_COL_W + CAL_COL_GAP), 48);
        lv_obj_set_style_text_align(wl, LV_TEXT_ALIGN_CENTER, 0);
        cos_label_set_font_size(wl, (cos_font_size_t)10);
        lv_obj_set_style_text_color(wl, lv_color_hex(CAL_GREY), 0);
        lv_obj_set_style_text_opa(wl, 190, 0);
        lv_label_set_text(wl, s_wds[w]);
        lv_obj_remove_flag(wl, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(wl, LV_OBJ_FLAG_SCROLLABLE);
    }

    /* day grid: 2 rows x 7 columns = two weeks */
    for (int r = 0; r < CAL_ROWS; r++)
    {
        for (int c = 0; c < CAL_COLS; c++)
        {
            int i = r * CAL_COLS + c;
            cal_cell_t *cell = &s_cells[i];
            memset(cell, 0, sizeof(*cell));
            lv_obj_t *b = lv_button_create(s_root);
            lv_obj_set_size(b, CAL_COL_W, CAL_ROW_H);
            lv_obj_set_pos(b, CAL_GRID_X + c * (CAL_COL_W + CAL_COL_GAP),
                           CAL_GRID_Y + r * (CAL_ROW_H + CAL_ROW_GAP));
            lv_obj_set_style_radius(b, SHAPE_SM, 0);
            lv_obj_set_style_bg_opa(b, 0, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(CAL_ACCENT), 0);
            lv_obj_set_style_pad_all(b, 0, 0);
            lv_obj_set_style_border_width(b, 0, 0);

            lv_obj_t *l = lv_label_create(b);
            lv_obj_set_size(l, CAL_COL_W, CAL_ROW_H);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            cos_label_set_font_size(l, (cos_font_size_t)13);
            lv_obj_set_style_text_color(l, lv_color_hex(CAL_WHITE), 0);
            lv_obj_set_style_text_opa(l, 240, 0);
            lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
            lv_obj_remove_flag(l, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);

            lv_obj_t *dot = lv_obj_create(b);
            lv_obj_set_size(dot, 4, 4);
            lv_obj_set_pos(dot, CAL_COL_W - 9, 2);
            lv_obj_set_style_radius(dot, 2, 0);
            lv_obj_set_style_bg_color(dot, lv_color_hex(CAL_ACCENT), 0);
            lv_obj_set_style_bg_opa(dot, 0, 0);
            lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);

            cell->btn = b;
            cell->lbl = l;
            cell->dot = dot;
            lv_obj_add_event_cb(b, day_cb, LV_EVENT_PRESSED, (void *)(intptr_t)i);
        }
    }

    /* info bar */
    s_fest_box = lv_obj_create(s_root);
    lv_obj_set_size(s_fest_box, 216, 40);
    lv_obj_set_pos(s_fest_box, 12, 200);
    lv_obj_set_style_bg_opa(s_fest_box, 8, 0);
    lv_obj_set_style_bg_color(s_fest_box, lv_color_hex(CAL_WHITE), 0);
    lv_obj_set_style_radius(s_fest_box, SHAPE_SM, 0);
    lv_obj_set_style_pad_all(s_fest_box, 0, 0);
    lv_obj_set_style_border_width(s_fest_box, 0, 0);
    lv_obj_remove_flag(s_fest_box, LV_OBJ_FLAG_SCROLLABLE);

    s_fest_lbl = lv_label_create(s_fest_box);
    lv_obj_set_size(s_fest_lbl, 204, 38);
    lv_obj_set_pos(s_fest_lbl, 6, 1);
    cos_label_set_font_size(s_fest_lbl, (cos_font_size_t)13);
    lv_obj_set_style_text_color(s_fest_lbl, lv_color_hex(CAL_WHITE), 0);
    lv_obj_set_style_text_opa(s_fest_lbl, 235, 0);
    lv_obj_set_style_text_align(s_fest_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_remove_flag(s_fest_lbl, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_fest_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_long_mode(s_fest_lbl, LV_LABEL_LONG_MODE_CLIP);
    lv_label_set_text(s_fest_lbl, "Tap a day\xE2\x80\xA6");

    /* year/month picker */
    s_picker_mask = lv_button_create(s_root);
    lv_obj_set_size(s_picker_mask, 240, 240);
    lv_obj_set_pos(s_picker_mask, 0, 0);
    lv_obj_set_style_radius(s_picker_mask, 0, 0);
    lv_obj_set_style_bg_opa(s_picker_mask, 140, 0);
    lv_obj_set_style_bg_color(s_picker_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_pad_all(s_picker_mask, 0, 0);
    lv_obj_set_style_border_width(s_picker_mask, 0, 0);
    lv_obj_add_event_cb(s_picker_mask, mask_cb, LV_EVENT_PRESSED, NULL);

    s_picker_panel = lv_button_create(s_root);
    lv_obj_set_size(s_picker_panel, 180, 134);
    lv_obj_set_pos(s_picker_panel, 30, 45);
    lv_obj_set_style_radius(s_picker_panel, 16, 0);
    lv_obj_set_style_bg_opa(s_picker_panel, 255, 0);
    lv_obj_set_style_bg_color(s_picker_panel, lv_color_hex(CAL_PANEL), 0);
    lv_obj_set_style_pad_all(s_picker_panel, 0, 0);
    lv_obj_set_style_border_width(s_picker_panel, 0, 0);
    lv_obj_remove_flag(s_picker_panel, LV_OBJ_FLAG_SCROLLABLE);

    s_picker_minus = make_pill(s_picker_panel, 10, 5, 36, 24, 14, CAL_WHITE, 6);
    make_pill_label(s_picker_minus, 36, 24, 16, "-");
    lv_obj_add_event_cb(s_picker_minus, picker_minus_cb, LV_EVENT_PRESSED, NULL);

    s_picker_plus = make_pill(s_picker_panel, 134, 5, 36, 24, 14, CAL_WHITE, 6);
    make_pill_label(s_picker_plus, 36, 24, 16, "+");
    lv_obj_add_event_cb(s_picker_plus, picker_plus_cb, LV_EVENT_PRESSED, NULL);

    s_picker_year_lbl = lv_label_create(s_picker_panel);
    lv_obj_set_size(s_picker_year_lbl, 88, 24);
    lv_obj_set_pos(s_picker_year_lbl, 46, 5);
    lv_obj_set_style_text_align(s_picker_year_lbl, LV_TEXT_ALIGN_CENTER, 0);
    cos_label_set_font_size(s_picker_year_lbl, (cos_font_size_t)15);
    lv_obj_set_style_text_color(s_picker_year_lbl, lv_color_hex(CAL_WHITE), 0);
    lv_obj_set_style_text_opa(s_picker_year_lbl, 250, 0);
    lv_obj_remove_flag(s_picker_year_lbl, LV_OBJ_FLAG_SCROLLABLE);

    for (int m0 = 0; m0 < 12; m0++)
    {
        lv_obj_t *b = make_pill(s_picker_panel, 12 + (m0 % 4) * 40, 35 + (m0 / 4) * 28, 36, 24, 14,
                                CAL_ACCENT, 4);
        make_pill_label(b, 36, 24, 12, s_months[m0]);
        s_picker_cells[m0] = b;
        lv_obj_add_event_cb(b, picker_month_cb, LV_EVENT_PRESSED, (void *)(intptr_t)m0);
    }

    lv_obj_add_flag(s_picker_mask, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_picker_panel, LV_OBJ_FLAG_HIDDEN);
}

/* ===================== activity lifecycle ===================== */

static void on_enter(cos_activity_t *act)
{
    cos_datetime_t now = cos_time_get();
    s_now_y = (int)now.year;
    s_now_m = (int)now.month;
    s_now_d = (int)now.day;
    s_today_serial = date_to_serial(s_now_y, s_now_m, s_now_d);
    /* Default page: the week containing today is the first row. */
    s_page_start = s_today_serial - weekday_from_serial(s_today_serial);
    s_view_y = s_now_y;
    s_view_m = s_now_m;
    s_today_idx = -1;
    s_sel_idx = -1;

    build_ui(act);
    refresh_page(CAL_SEL_AUTO);
    load_fest();
}

static void on_destroy(cos_activity_t *act)
{
    (void)act;
    stop_marquee();
    fest_clear();
    s_root = NULL;
    s_nav_prev = NULL;
    s_nav_next = NULL;
    s_nav_lbl = NULL;
    s_today_btn = NULL;
    s_fest_box = NULL;
    s_fest_lbl = NULL;
    s_picker_mask = NULL;
    s_picker_panel = NULL;
    s_picker_minus = NULL;
    s_picker_plus = NULL;
    s_picker_year_lbl = NULL;
    for (int i = 0; i < 12; i++)
        s_picker_cells[i] = NULL;
    for (int i = 0; i < CAL_CELLS; i++)
    {
        s_cells[i].btn = NULL;
        s_cells[i].lbl = NULL;
        s_cells[i].dot = NULL;
    }
}

void cos_calendar_enter(void)
{
    static const cos_activity_lifecycle_t lifecycle = {
        .on_enter = on_enter,
        .on_destroy = on_destroy,
    };
    cos_activity_t *act = cos_activity_create(&lifecycle);
    if (!act)
        return;
    cos_activity_set_title(act, "Calendar");
    cos_activity_set_type(act, COS_ACTIVITY_TYPE_APP);
    cos_activity_enter(act);
}

/* ===================== watchface festival API =====================
 * 供表盘等系统模块按日期查询节日。与 App 的 s_fests/s_fest_count 完全
 * 解耦：使用独立的惰性缓存，加载时不触发任何 UI 刷新，重复调用只做纯计算。
 * 数据格式与 App 一致（/sdcard/calendar/festival.json，solar/lunar/nthwd）。 */

static cal_fest_t *s_wf_fests;
static int s_wf_fest_count;
static bool s_wf_fest_loaded;

static void wf_fest_cache_clear(void)
{
    if (s_wf_fests)
    {
        cos_free(s_wf_fests);
        s_wf_fests = NULL;
    }
    s_wf_fest_count = 0;
    s_wf_fest_loaded = false;
}

static void wf_fest_cache_load(void)
{
    /* 已尝试过加载（成功或失败）就不再重复 IO */
    if (s_wf_fest_loaded)
        return;

    char *raw = cos_storage_read_file_immediate(CAL_FEST_PATH);
    if (!raw)
    {
        s_wf_fest_loaded = true;
        return;
    }

    cJSON *root = cJSON_Parse(raw);
    cos_free(raw);
    if (!root)
    {
        s_wf_fest_loaded = true;
        return;
    }

    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "festivals");
    int n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
    if (n > 0)
    {
        s_wf_fests = (cal_fest_t *)cos_malloc_zeroed(sizeof(cal_fest_t) * (size_t)n);
    }

    int count = 0;
    for (int i = 0; i < n && s_wf_fests; i++)
    {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!it || !cJSON_IsObject(it))
            continue;
        cJSON *jn = cJSON_GetObjectItemCaseSensitive(it, "name");
        if (!jn || !cJSON_IsString(jn) || !jn->valuestring)
            continue;
        cal_fest_t *f = &s_wf_fests[count];
        const char *ts = "solar";
        cJSON *jt = cJSON_GetObjectItemCaseSensitive(it, "type");
        if (jt && cJSON_IsString(jt) && jt->valuestring)
            ts = jt->valuestring;
        if (strcmp(ts, "lunar") == 0)
            f->type = 1;
        else if (strcmp(ts, "nthwd") == 0)
            f->type = 2;
        else
            f->type = 0;
        f->m = json_num(it, "m");
        f->d = json_num(it, "d");
        f->n = json_num(it, "n");
        f->w = json_num(it, "w");
        snprintf(f->name, sizeof(f->name), "%s", jn->valuestring);
        count++;
    }
    cJSON_Delete(root);
    s_wf_fest_count = count;
    s_wf_fest_loaded = true;
}

bool cos_calendar_festival_name(int year, int month, int day, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return false;
    out[0] = '\0';

    if (year < 1900 || year > 2100)
        return false;

    wf_fest_cache_load();
    if (s_wf_fest_count == 0)
        return false;

    int lm = 0, ld = 0;
    bool leap = false;
    bool has_lun = solar2lunar(year, month, day, &lm, &ld, &leap);

    bool found = false;
    size_t used = 0;
    for (int i = 0; i < s_wf_fest_count; i++)
    {
        if (!fest_match(&s_wf_fests[i], year, month, day, has_lun, lm, ld))
            continue;
        int n = snprintf(out + used, out_sz - used, "%s%s", found ? " | " : "",
                         s_wf_fests[i].name);
        if (n < 0)
            break;
        if ((size_t)n >= out_sz - used)
        {
            used = out_sz - 1;
            break;
        }
        used += (size_t)n;
        found = true;
    }
    return found;
}
