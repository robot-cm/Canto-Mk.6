/**
 * @file cos_notepad.c
 * @brief Notepad - native C editor, Texthub-style GUI, autosave + undo history.
 *
 * UI: floating filename, scrollable text card, bottom capsule (SAVE / UNDO / FM).
 * FM: single-folder window rooted at /sdcard/texthub, copied in spirit from
 *     Texthub (up / path / close, flat rows, right-arrow open, locate FAB).
 * Editing: tap the card -> shared cos_input_page (round keyboard, cursor keys).
 * Persistence: the current file is saved on every confirmed edit. Undo history
 *     lives in /sdcard/history/notepad/history.txt: one line per file, newest
 *     line = last edited file, each line holds at most 10 encoded snapshots.
 */

#include "cos_notepad.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#include "cos_log.h"
#include "cos_mem.h"
#include "cos_activity.h"
#include "cos_service_storage.h"
#include "cos_font.h"
#include "cos_icon.h"
#include "cos_input_page.h"
#include "ui/system/cos_round_clip.h"
#include "lvgl.h"

#define COS_LOG_TAG "Notepad"

#define NP_DIR              "/sdcard/texthub"
#define NP_HIST_DIR         "/sdcard/history/notepad"
#define NP_HIST_FILE        "/sdcard/history/notepad/history.txt"
#define NP_MAX_TEXT         511
#define NP_MAX_SNAP         10
#define NP_FM_MAX           80
#define NP_FM_ROW_H         24

#define _UI_BG              0x12121A
#define _UI_CARD            0xFFFFFF
#define _UI_CARD_OPA        10
#define _UI_TEXT            0xFFFFFF
#define _UI_DIM             0x8A8F98
#define _UI_ACCENT          0x6CB6FF
#define _UI_CAPSULE         0x34343F
#define _UI_BTN_BG          0x1E1E2E

/* generated from resources/images/icon/drawback.png by scripts/icon/webp2c.py */
extern const lv_image_dsc_t cos_icon_drawback;
extern const lv_image_dsc_t cos_icon_fm;
extern const lv_image_dsc_t cos_icon_position;

typedef struct {
    char name[COS_FS_NAME_MAX];
    bool is_dir;
    bool is_parent;
} np_entry_t;

static lv_obj_t *s_root, *s_name, *s_card, *s_body, *s_bottom, *s_capsule;
static lv_obj_t *s_save_btn, *s_undo_btn, *s_fm_btn;
static lv_timer_t *s_msg_timer;

static char     s_cur_path[COS_FS_PATH_MAX];
static char     s_text[NP_MAX_TEXT + 1];
static char     s_snaps[NP_MAX_SNAP][NP_MAX_TEXT + 1];
static int      s_snap_count;

static bool     s_fm_open;
static lv_obj_t *s_fm_mask, *s_fm_panel, *s_fm_list, *s_fm_path;
static lv_obj_t *s_fm_up_btn, *s_fm_pos_btn;
static np_entry_t s_fm_items[NP_FM_MAX];
static int      s_fm_count;
static char     s_fm_dir[COS_FS_PATH_MAX];

/* ------------------------------------------------------------------ */
/* History encoding: one physical line per file.                       */
/* '%' -> %%, '|' -> %p, '\n' -> %n, '\r' -> %r, '\t' -> %t             */
/* ------------------------------------------------------------------ */

static char *np_encode(const char *src)
{
    if (!src)
        return NULL;
    size_t cap = strlen(src) * 3 + 1;
    char *out = (char *)cos_malloc(cap);
    if (!out)
        return NULL;
    char *d = out;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++)
    {
        switch (*p)
        {
            case '%': *d++ = '%'; *d++ = '%'; break;
            case '|': *d++ = '%'; *d++ = 'p'; break;
            case '\n': *d++ = '%'; *d++ = 'n'; break;
            case '\r': *d++ = '%'; *d++ = 'r'; break;
            case '\t': *d++ = '%'; *d++ = 't'; break;
            default:  *d++ = (char)*p; break;
        }
    }
    *d = '\0';
    return out;
}

static void np_decode(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    while (src && *src && j + 1 < dst_size)
    {
        if (src[0] == '%' && src[1])
        {
            switch (src[1])
            {
                case '%': dst[j++] = '%'; break;
                case 'p': dst[j++] = '|'; break;
                case 'n': dst[j++] = '\n'; break;
                case 'r': dst[j++] = '\r'; break;
                case 't': dst[j++] = '\t'; break;
                default:  dst[j++] = src[1]; break;
            }
            src += 2;
        }
        else
        {
            dst[j++] = *src++;
        }
    }
    dst[j] = '\0';
}

static bool np_read_field(const char **pp, char *out, size_t out_size, char delim)
{
    const char *p = *pp;
    size_t j = 0;
    while (p && *p && *p != delim)
    {
        if (j + 1 >= out_size)
            return false;
        out[j++] = *p++;
    }
    out[j] = '\0';
    *pp = (p && *p == delim) ? p + 1 : p;
    return true;
}

static size_t np_line_len(const char *p, const char *end)
{
    const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
    return nl ? (size_t)(nl - p) : (size_t)(end - p);
}

static bool np_line_matches(const char *line, size_t len, const char *enc_path)
{
    size_t n = strlen(enc_path);
    return len >= n && strncmp(line, enc_path, n) == 0 && line[n] == '|';
}

static void np_append(char **dst, size_t *used, size_t *cap, const char *data, size_t len)
{
    if (*used + len + 1 > *cap)
    {
        size_t ncap = *cap + len + 256;
        char *p = (char *)cos_realloc(*dst, ncap);
        if (!p)
            return;
        *dst = p;
        *cap = ncap;
    }
    memcpy(*dst + *used, data, len);
    *used += len;
    (*dst)[*used] = '\0';
}

static void np_append_str(char **dst, size_t *used, size_t *cap, const char *s)
{
    np_append(dst, used, cap, s, strlen(s));
}

static char *np_build_line(const char *path)
{
    char *enc_path = np_encode(path);
    if (!enc_path)
        return NULL;

    size_t cap = strlen(enc_path) + 64;
    size_t used = 0;
    char *line = (char *)cos_malloc(cap);
    if (!line)
    {
        cos_free(enc_path);
        return NULL;
    }
    np_append_str(&line, &used, &cap, enc_path);
    np_append_str(&line, &used, &cap, "|");
    for (int i = 0; i < s_snap_count; i++)
    {
        char *e = np_encode(s_snaps[i]);
        if (!e)
            break;
        np_append_str(&line, &used, &cap, e);
        np_append_str(&line, &used, &cap, "|");
        cos_free(e);
    }
    cos_free(enc_path);
    return line;
}

/* Newest line first, so entry can restore the last edited file. */
static void np_history_upsert(const char *path)
{
    if (!path || !path[0])
        return;
    cos_storage_mkdir_recursive(NP_HIST_DIR);

    char *line = np_build_line(path);
    if (!line)
        return;
    char *enc_path = np_encode(path);
    if (!enc_path)
    {
        cos_free(line);
        return;
    }

    char *old = cos_storage_read_file(NP_HIST_FILE);
    size_t cap = strlen(line) + (old ? strlen(old) : 0) + 64;
    size_t used = 0;
    char *out = (char *)cos_malloc(cap);
    if (out)
    {
        out[0] = '\0';
        np_append_str(&out, &used, &cap, line);
        np_append_str(&out, &used, &cap, "\n");

        const char *cur = old ? old : "";
        const char *end = cur + strlen(cur);
        while (cur < end)
        {
            size_t len = np_line_len(cur, end);
            const char *nl = cur + len;
            size_t real = len;
            if (real > 0 && cur[real - 1] == '\r')
                real--;
            if (!np_line_matches(cur, real, enc_path))
                np_append(&out, &used, &cap, cur, len);
            if (nl < end && *nl == '\n')
                np_append_str(&out, &used, &cap, "\n");
            cur = (nl < end) ? nl + 1 : end;
        }
        cos_storage_write_file_immediate(NP_HIST_FILE, out, used);
        cos_free(out);
    }
    if (old)
        cos_free(old);
    cos_free(enc_path);
    cos_free(line);
}

static void np_history_load(const char *path, char snaps[][NP_MAX_TEXT + 1], int *count)
{
    *count = 0;
    if (!path || !path[0])
        return;
    char *enc_path = np_encode(path);
    char *buf = cos_storage_read_file(NP_HIST_FILE);
    if (!enc_path || !buf)
    {
        if (enc_path) cos_free(enc_path);
        if (buf) cos_free(buf);
        return;
    }

    char *p = buf;
    while (*p && *count < NP_MAX_SNAP)
    {
        char *nl = strchr(p, '\n');
        if (nl)
            *nl = '\0';
        size_t len = strlen(p);
        if (len > 0 && p[len - 1] == '\r')
            p[--len] = '\0';
        if (np_line_matches(p, len, enc_path))
        {
            const char *q = p + strlen(enc_path) + 1;
            while (*q && *count < NP_MAX_SNAP)
            {
                char field[NP_MAX_TEXT * 2 + 8];
                if (!np_read_field(&q, field, sizeof(field), '|'))
                    break;
                if (field[0] == '\0' && *q == '\0')
                    break;
                np_decode(field, snaps[*count], NP_MAX_TEXT + 1);
                (*count)++;
            }
            break;
        }
        p = nl ? nl + 1 : p + len;
    }
    cos_free(enc_path);
    cos_free(buf);
}

static void np_history_last_path(char *out, size_t out_size)
{
    out[0] = '\0';
    char *buf = cos_storage_read_file(NP_HIST_FILE);
    if (!buf)
        return;
    char *nl = strchr(buf, '\n');
    if (nl)
        *nl = '\0';
    char field[COS_FS_PATH_MAX * 3];
    const char *p = buf;
    if (np_read_field(&p, field, sizeof(field), '|'))
        np_decode(field, out, out_size);
    cos_free(buf);
}

/* ------------------------------------------------------------------ */
/* Text / file state                                                   */
/* ------------------------------------------------------------------ */

static void np_update_status(void)
{
    if (!s_bottom)
        return;
    char buf[64];
    snprintf(buf, sizeof(buf), "AUTOSAVE  UNDO %d/%d", s_snap_count, NP_MAX_SNAP);
    lv_label_set_text(s_bottom, buf);
}

static void np_msg_timer_cb(lv_timer_t *t)
{
    (void)t;
    s_msg_timer = NULL;
    np_update_status();
}

static void np_show_msg(const char *msg)
{
    if (s_msg_timer)
    {
        lv_timer_delete(s_msg_timer);
        s_msg_timer = NULL;
    }
    if (s_bottom)
        lv_label_set_text(s_bottom, msg);
    s_msg_timer = lv_timer_create(np_msg_timer_cb, 1400, NULL);
    lv_timer_set_repeat_count(s_msg_timer, 1);
}

static void np_set_text(const char *text)
{
    size_t n = text ? strlen(text) : 0;
    if (n > NP_MAX_TEXT)
        n = NP_MAX_TEXT;
    memcpy(s_text, text ? text : "", n);
    s_text[n] = '\0';
    if (s_body && lv_obj_is_valid(s_body))
        lv_label_set_text(s_body, s_text);
}

static void np_push_snapshot(const char *text)
{
    if (!text)
        return;
    if (s_snap_count > 0 && strcmp(s_snaps[0], text) == 0)
        return;
    for (int i = NP_MAX_SNAP - 1; i > 0; i--)
        memcpy(s_snaps[i], s_snaps[i - 1], NP_MAX_TEXT + 1);
    snprintf(s_snaps[0], sizeof(s_snaps[0]), "%s", text);
    if (s_snap_count < NP_MAX_SNAP)
        s_snap_count++;
    np_history_upsert(s_cur_path);
    np_update_status();
}

static void np_store_current(void)
{
    if (!s_cur_path[0])
        return;
    cos_result_t r = cos_storage_write_file_immediate(s_cur_path, s_text, strlen(s_text));
    if (r != COS_OK)
        COS_LOG_W("Notepad: save FAIL %s (%d)", s_cur_path, (int)r);
}

static bool np_open_path(const char *path)
{
    if (!path || !path[0] || !cos_storage_is_file(path))
        return false;
    char *buf = cos_storage_read_file(path);
    if (!buf)
        return false;
    snprintf(s_cur_path, sizeof(s_cur_path), "%s", path);
    np_set_text(buf);
    cos_free(buf);

    s_snap_count = 0;
    np_history_load(s_cur_path, s_snaps, &s_snap_count);
    if (s_snap_count == 0)
        np_push_snapshot(s_text);
    else
        np_update_status();

    const char *base = strrchr(s_cur_path, '/');
    lv_label_set_text(s_name, base ? base + 1 : s_cur_path);
    np_show_msg("READY  tap card to edit");
    return true;
}

static void np_input_cb(const char *text, cos_input_result_t result, void *user_data)
{
    (void)user_data;
    if (result != COS_INPUT_RESULT_OK || !text)
        return;
    np_set_text(text);
    np_store_current();
    np_push_snapshot(s_text);
    np_show_msg("AUTOSAVED");
}

/* ------------------------------------------------------------------ */
/* FM helpers                                                          */
/* ------------------------------------------------------------------ */

static void np_join(char *out, size_t out_size, const char *dir, const char *name)
{
    size_t dl = strlen(dir);
    snprintf(out, out_size, "%s%s%s", dir,
             (dl > 0 && dir[dl - 1] == '/') ? "" : "/", name);
}

static bool np_parent_of(const char *path, char *out, size_t out_size)
{
    if (!path || !path[0])
        return false;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
        len--;
    const char *slash = NULL;
    for (size_t i = len; i > 0; i--)
    {
        if (path[i - 1] == '/')
        {
            slash = path + i - 1;
            break;
        }
    }
    if (!slash)
        return false;
    size_t pl = (size_t)(slash - path);
    if (pl == 0)
        pl = 1;
    if (pl >= out_size)
        return false;
    memcpy(out, path, pl);
    out[pl] = '\0';
    return true;
}

static void np_dir_of(const char *path, char *out, size_t out_size)
{
    if (!np_parent_of(path, out, out_size))
        snprintf(out, out_size, "/");
}

static bool np_is_text(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot)
        return false;
    return strcasecmp(dot, ".txt") == 0 || strcasecmp(dot, ".md") == 0;
}

static int np_entry_cmp(const void *a, const void *b)
{
    const np_entry_t *ea = (const np_entry_t *)a;
    const np_entry_t *eb = (const np_entry_t *)b;
    if (ea->is_parent != eb->is_parent)
        return ea->is_parent ? -1 : 1;
    if (ea->is_dir != eb->is_dir)
        return eb->is_dir - ea->is_dir;
    return strcasecmp(ea->name, eb->name);
}

static int np_fm_read(const char *dir)
{
    s_fm_count = 0;
    cos_dir_t d = cos_storage_dir_open(dir);
    if (!d)
        return 0;
    char name[COS_FS_NAME_MAX];
    while (cos_storage_dir_read(d, name, sizeof(name)) == COS_OK && s_fm_count < NP_FM_MAX)
    {
        if (!name[0] || name[0] == '.')
            continue;
        char full[COS_FS_PATH_MAX];
        np_join(full, sizeof(full), dir, name);
        bool is_dir = cos_storage_is_dir(full);
        if (!is_dir && !np_is_text(name))
            continue;
        np_entry_t *e = &s_fm_items[s_fm_count++];
        snprintf(e->name, sizeof(e->name), "%s", name);
        e->is_dir = is_dir;
        e->is_parent = false;
    }
    cos_storage_dir_close(d);
    if (strcmp(dir, NP_DIR) != 0 && s_fm_count < NP_FM_MAX)
    {
        np_entry_t *e = &s_fm_items[s_fm_count++];
        strcpy(e->name, "..");
        e->is_dir = true;
        e->is_parent = true;
    }
    if (s_fm_count > 1)
        qsort(s_fm_items, (size_t)s_fm_count, sizeof(np_entry_t), np_entry_cmp);
    return s_fm_count;
}

static void np_fm_close(void);
static void np_fm_nav(const char *dir);

static void np_fm_row_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_fm_count)
        return;
    if (s_fm_items[i].is_parent)
    {
        char parent[COS_FS_PATH_MAX];
        if (np_parent_of(s_fm_dir, parent, sizeof(parent)) &&
            strncmp(parent, NP_DIR, strlen(NP_DIR)) == 0)
            np_fm_nav(parent);
        return;
    }
    char full[COS_FS_PATH_MAX];
    np_join(full, sizeof(full), s_fm_dir, s_fm_items[i].name);
    if (s_fm_items[i].is_dir)
    {
        np_fm_nav(full);
        return;
    }
    np_fm_close();
    np_open_path(full);
}

static void np_fm_up_cb(lv_event_t *e)
{
    (void)e;
    if (strcmp(s_fm_dir, NP_DIR) == 0)
        return;
    char parent[COS_FS_PATH_MAX];
    if (np_parent_of(s_fm_dir, parent, sizeof(parent)) &&
        strncmp(parent, NP_DIR, strlen(NP_DIR)) == 0)
        np_fm_nav(parent);
}

static void np_fm_close_cb(lv_event_t *e)
{
    (void)e;
    np_fm_close();
}

static void np_fm_pos_cb(lv_event_t *e)
{
    (void)e;
    char dir[COS_FS_PATH_MAX];
    if (!s_cur_path[0])
        return;
    np_dir_of(s_cur_path, dir, sizeof(dir));
    if (strncmp(dir, NP_DIR, strlen(NP_DIR)) == 0 && cos_storage_is_dir(dir))
        np_fm_nav(dir);
}

static void np_fm_render(void)
{
    if (!s_fm_list)
        return;
    lv_obj_clean(s_fm_list);
    for (int i = 0; i < s_fm_count; i++)
    {
        np_entry_t *en = &s_fm_items[i];
        lv_obj_t *row = lv_button_create(s_fm_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 196, NP_FM_ROW_H);
        lv_obj_set_pos(row, 2, i * NP_FM_ROW_H);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(row, lv_color_hex(_UI_TEXT), 0);
        lv_obj_set_style_bg_opa(row, i % 2 ? 12 : 0, 0);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);

        if (en->is_dir)
        {
            lv_obj_t *ic = lv_label_create(row);
            lv_obj_set_style_text_font(ic, &COS_FONT_ICON, 0);
            lv_obj_set_style_text_color(ic, lv_color_hex(_UI_ACCENT), 0);
            lv_label_set_text(ic, RI_FOLDER_3_LINE);
            lv_obj_align(ic, LV_ALIGN_LEFT_MID, 6, 0);
            lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);
        }
        lv_obj_t *lbl = lv_label_create(row);
        cos_label_set_font_size(lbl, COS_FONT_SIZE_MICRO);
        lv_obj_set_style_text_color(lbl, en->is_dir ? lv_color_hex(_UI_ACCENT)
                                                    : lv_color_hex(_UI_TEXT), 0);
        lv_obj_set_width(lbl, en->is_dir ? 128 : 156);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, en->is_dir ? 26 : 8, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_CLIP);
        lv_label_set_text(lbl, en->name);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *open = lv_button_create(row);
        lv_obj_remove_style_all(open);
        lv_obj_set_size(open, 30, NP_FM_ROW_H);
        lv_obj_align(open, LV_ALIGN_RIGHT_MID, -2, 0);
        lv_obj_clear_flag(open, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(open, 0, 0);
        lv_obj_set_style_bg_color(open, lv_color_hex(_UI_TEXT), 0);
        lv_obj_set_style_bg_opa(open, 45, LV_STATE_PRESSED);
        lv_obj_set_style_radius(open, 8, 0);
        lv_obj_add_event_cb(open, np_fm_row_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        lv_obj_t *arr = lv_label_create(open);
        lv_obj_set_style_text_font(arr, &COS_FONT_ICON, 0);
        lv_obj_set_style_text_color(arr, lv_color_hex(_UI_TEXT), 0);
        lv_label_set_text(arr, RI_ARROW_RIGHT_S_LINE);
        lv_obj_center(arr);
        lv_obj_remove_flag(arr, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void np_fm_nav(const char *dir)
{
    if (!dir || !dir[0])
        return;
    snprintf(s_fm_dir, sizeof(s_fm_dir), "%s", dir);
    if (s_fm_path)
        lv_label_set_text(s_fm_path, s_fm_dir);
    if (s_fm_up_btn)
        lv_obj_set_style_bg_opa(s_fm_up_btn,
                                strcmp(s_fm_dir, NP_DIR) == 0 ? 8 : 24, 0);
    np_fm_read(s_fm_dir);
    np_fm_render();
    lv_obj_scroll_to_y(s_fm_list, 0, LV_ANIM_OFF);
}

static void np_fm_open(void)
{
    if (s_fm_open)
        return;
    s_fm_open = true;
    if (!s_fm_dir[0] || strncmp(s_fm_dir, NP_DIR, strlen(NP_DIR)) != 0)
    {
        if (s_cur_path[0])
            np_dir_of(s_cur_path, s_fm_dir, sizeof(s_fm_dir));
        else
            snprintf(s_fm_dir, sizeof(s_fm_dir), "%s", NP_DIR);
    }
    if (!cos_storage_is_dir(s_fm_dir))
        snprintf(s_fm_dir, sizeof(s_fm_dir), "%s", NP_DIR);

    s_fm_mask = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_fm_mask);
    lv_obj_set_size(s_fm_mask, 240, 240);
    lv_obj_set_pos(s_fm_mask, 0, 0);
    lv_obj_set_style_bg_color(s_fm_mask, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_fm_mask, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_fm_mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_fm_mask, np_fm_close_cb, LV_EVENT_CLICKED, NULL);

    s_fm_panel = lv_obj_create(s_fm_mask);
    lv_obj_remove_style_all(s_fm_panel);
    lv_obj_set_size(s_fm_panel, 212, 216);
    lv_obj_set_pos(s_fm_panel, 14, 12);
    lv_obj_set_style_bg_opa(s_fm_panel, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(s_fm_panel, LV_OBJ_FLAG_SCROLLABLE);

    s_fm_up_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_up_btn);
    lv_obj_set_size(s_fm_up_btn, 24, 24);
    lv_obj_set_pos(s_fm_up_btn, 4, 8);
    lv_obj_set_style_bg_color(s_fm_up_btn, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(s_fm_up_btn, 24, 0);
    lv_obj_set_style_radius(s_fm_up_btn, 8, 0);
    lv_obj_set_style_border_width(s_fm_up_btn, 0, 0);
    lv_obj_add_event_cb(s_fm_up_btn, np_fm_up_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *up_lbl = lv_label_create(s_fm_up_btn);
    lv_obj_set_style_text_font(up_lbl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(up_lbl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(up_lbl, RI_ARROW_UP_S_LINE);
    lv_obj_center(up_lbl);
    lv_obj_remove_flag(up_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_fm_path = lv_label_create(s_fm_panel);
    cos_label_set_font_size(s_fm_path, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_fm_path, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_size(s_fm_path, 144, 18);
    lv_obj_set_pos(s_fm_path, 34, 11);
    lv_label_set_long_mode(s_fm_path, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_remove_flag(s_fm_path, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *close = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(close);
    lv_obj_set_size(close, 24, 24);
    lv_obj_set_pos(close, 184, 8);
    lv_obj_set_style_bg_color(close, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(close, 24, 0);
    lv_obj_set_style_radius(close, 8, 0);
    lv_obj_set_style_border_width(close, 0, 0);
    lv_obj_add_event_cb(close, np_fm_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(close);
    lv_obj_set_style_text_font(cl, &COS_FONT_ICON, 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(cl, RI_CLOSE_FILL);
    lv_obj_center(cl);
    lv_obj_remove_flag(cl, LV_OBJ_FLAG_CLICKABLE);

    s_fm_list = lv_obj_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_list);
    lv_obj_set_size(s_fm_list, 200, 148);
    lv_obj_set_pos(s_fm_list, 6, 40);
    lv_obj_set_style_radius(s_fm_list, 10, 0);
    lv_obj_set_style_pad_all(s_fm_list, 0, 0);
    lv_obj_set_style_border_width(s_fm_list, 0, 0);
    lv_obj_add_flag(s_fm_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_fm_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_fm_list, LV_DIR_VER);
    lv_obj_set_style_pad_bottom(s_fm_list, 36, 0);

    s_fm_pos_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_pos_btn);
    lv_obj_set_size(s_fm_pos_btn, 40, 30);
    lv_obj_set_pos(s_fm_pos_btn, 86, 172);
    lv_obj_set_style_bg_color(s_fm_pos_btn, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(s_fm_pos_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_fm_pos_btn, 15, 0);
    lv_obj_add_event_cb(s_fm_pos_btn, np_fm_pos_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pos_ic = lv_image_create(s_fm_pos_btn);
    lv_image_set_src(pos_ic, &cos_icon_position);
    lv_obj_center(pos_ic);
    lv_obj_set_style_img_recolor_opa(pos_ic, LV_OPA_COVER, 0);
    lv_obj_set_style_img_recolor(pos_ic, lv_color_hex(_UI_TEXT), 0);
    lv_obj_remove_flag(pos_ic, LV_OBJ_FLAG_CLICKABLE);

    np_fm_nav(s_fm_dir);
}

static void np_fm_close(void)
{
    if (!s_fm_open)
        return;
    s_fm_open = false;
    if (s_fm_mask)
        lv_obj_delete(s_fm_mask);
    s_fm_mask = s_fm_panel = s_fm_list = s_fm_path = NULL;
    s_fm_up_btn = s_fm_pos_btn = NULL;
    s_fm_count = 0;
}

/* ------------------------------------------------------------------ */
/* GUI + lifecycle                                                     */
/* ------------------------------------------------------------------ */

static void np_edit_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cur_path[0])
    {
        np_show_msg("OPEN FILE VIA FM");
        return;
    }
    if (!s_body || !lv_obj_is_valid(s_body))
        return;
    if (cos_input_page_open_with_callback(s_body, np_input_cb, NULL) != COS_OK)
        np_show_msg("INPUT ERROR");
}

static void np_save_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cur_path[0])
    {
        np_show_msg("NO FILE");
        return;
    }
    np_store_current();
    np_push_snapshot(s_text);
    np_show_msg("SAVED");
}

static void np_undo_cb(lv_event_t *e)
{
    (void)e;
    if (!s_cur_path[0])
    {
        np_show_msg("NO FILE");
        return;
    }
    if (s_snap_count <= 1)
    {
        np_show_msg("NO UNDO");
        return;
    }
    for (int i = 0; i < s_snap_count - 1; i++)
        memcpy(s_snaps[i], s_snaps[i + 1], NP_MAX_TEXT + 1);
    s_snap_count--;
    np_set_text(s_snaps[0]);
    np_store_current();
    np_history_upsert(s_cur_path);
    np_update_status();
    np_show_msg("UNDONE");
}

static void np_fm_cb(lv_event_t *e)
{
    (void)e;
    np_fm_open();
}

static lv_obj_t *np_img_btn(lv_obj_t *parent, lv_align_t align, int x,
                            lv_event_cb_t cb, const lv_image_dsc_t *img)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 38, 32);
    lv_obj_set_style_bg_color(btn, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_align(btn, align, x, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ic = lv_image_create(btn);
    lv_image_set_src(ic, img);
    lv_obj_center(ic);
    lv_obj_set_style_img_recolor_opa(ic, LV_OPA_COVER, 0);
    lv_obj_set_style_img_recolor(ic, lv_color_hex(_UI_TEXT), 0);
    lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);
    return btn;
}

static void np_build_ui(cos_activity_t *act)
{
    s_root = cos_activity_get_view(act);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(_UI_BG), 0);
    cos_round_clip(s_root);

    s_name = lv_label_create(s_root);
    cos_label_set_font_size(s_name, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_name, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_width(s_name, 132);
    lv_obj_align(s_name, LV_ALIGN_TOP_MID, 0, 24);
    lv_label_set_long_mode(s_name, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_text(s_name, "Notepad");
    lv_obj_remove_flag(s_name, LV_OBJ_FLAG_CLICKABLE);

    s_card = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_card);
    lv_obj_set_size(s_card, 168, 132);
    lv_obj_set_pos(s_card, 36, 60);
    lv_obj_set_style_bg_color(s_card, lv_color_hex(_UI_CARD), 0);
    lv_obj_set_style_bg_opa(s_card, _UI_CARD_OPA, 0);
    lv_obj_set_style_radius(s_card, 12, 0);
    lv_obj_set_style_border_width(s_card, 0, 0);
    lv_obj_set_style_pad_all(s_card, 0, 0);
    lv_obj_add_flag(s_card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scrollbar_mode(s_card, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_card, LV_DIR_VER);
    lv_obj_add_event_cb(s_card, np_edit_cb, LV_EVENT_CLICKED, NULL);

    s_body = lv_label_create(s_card);
    cos_label_set_font_size(s_body, COS_FONT_SIZE_MICRO);
    lv_obj_set_style_text_color(s_body, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_text_opa(s_body, 235, 0);
    lv_obj_set_width(s_body, 144);
    lv_obj_set_pos(s_body, 12, 8);
    lv_label_set_long_mode(s_body, LV_LABEL_LONG_MODE_WRAP);
    lv_label_set_text(s_body, s_text);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_SCROLLABLE);

    s_capsule = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_capsule);
    lv_obj_set_size(s_capsule, 132, 40);
    lv_obj_set_style_bg_color(s_capsule, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(s_capsule, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_capsule, 20, 0);
    lv_obj_set_style_border_width(s_capsule, 0, 0);
    lv_obj_set_pos(s_capsule, 54, 180);

    s_save_btn = lv_button_create(s_capsule);
    lv_obj_remove_style_all(s_save_btn);
    lv_obj_set_size(s_save_btn, 38, 32);
    lv_obj_set_style_bg_color(s_save_btn, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_radius(s_save_btn, 14, 0);
    lv_obj_set_style_border_width(s_save_btn, 0, 0);
    lv_obj_align(s_save_btn, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_add_event_cb(s_save_btn, np_save_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *save_lbl = lv_label_create(s_save_btn);
    cos_label_set_font_size(save_lbl, COS_FONT_SIZE_TINY);
    lv_obj_set_style_text_color(save_lbl, lv_color_hex(_UI_TEXT), 0);
    lv_label_set_text(save_lbl, "SAVE");
    lv_obj_center(save_lbl);
    lv_obj_remove_flag(save_lbl, LV_OBJ_FLAG_CLICKABLE);

    s_undo_btn = np_img_btn(s_capsule, LV_ALIGN_CENTER, 0,
                            np_undo_cb, &cos_icon_drawback);
    s_fm_btn = np_img_btn(s_capsule, LV_ALIGN_RIGHT_MID, -6,
                          np_fm_cb, &cos_icon_fm);

    s_bottom = lv_label_create(s_root);
    cos_label_set_font_size(s_bottom, COS_FONT_SIZE_TINY);
    lv_obj_set_style_text_color(s_bottom, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_opa(s_bottom, 200, 0);
    lv_obj_set_size(s_bottom, 140, 12);
    lv_obj_align(s_bottom, LV_ALIGN_BOTTOM_LEFT, 8, -16);
    lv_label_set_long_mode(s_bottom, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_remove_flag(s_bottom, LV_OBJ_FLAG_CLICKABLE);
    np_update_status();
}

static bool np_on_swipe_back(cos_activity_t *self, lv_dir_t dir)
{
    (void)self;
    (void)dir;
    if (s_fm_open)
    {
        np_fm_close();
        return true;
    }
    return false;
}

static void np_on_enter(cos_activity_t *act)
{
    np_build_ui(act);

    char last[COS_FS_PATH_MAX];
    np_history_last_path(last, sizeof(last));
    if (last[0] && cos_storage_is_file(last) && np_open_path(last))
        return;
    lv_label_set_text(s_bottom, "TAP FM TO OPEN");
    np_fm_open();
}

static void np_on_destroy(cos_activity_t *act)
{
    (void)act;
    if (s_msg_timer)
    {
        lv_timer_delete(s_msg_timer);
        s_msg_timer = NULL;
    }
    np_fm_close();
    s_root = s_name = s_card = s_body = s_bottom = s_capsule = NULL;
    s_save_btn = s_undo_btn = s_fm_btn = NULL;
}

static const cos_activity_lifecycle_t s_lifecycle = {
    .on_enter = np_on_enter,
    .on_destroy = np_on_destroy,
    .on_swipe_back = np_on_swipe_back,
};

void cos_notepad_enter(void)
{
    COS_LOG_I("Notepad: enter");
    cos_activity_t *act = cos_activity_create(&s_lifecycle);
    if (!act)
        return;
    cos_activity_set_type(act, COS_ACTIVITY_TYPE_APP);
    cos_activity_set_app_header_visible(act, false);
    cos_activity_set_title(act, "Notepad");
    cos_activity_enter(act);
}
