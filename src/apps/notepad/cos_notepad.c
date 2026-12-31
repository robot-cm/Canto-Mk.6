/**
 * @file cos_notepad.c
 * @brief Notepad - native C text editor, FM-first, no reading view.
 *
 * Launch: always opens the FM rooted at /sdcard/texthub/notepad.
 * FM rows: .txt/.md files get DELETE (Texthub trash icon) and EDIT (>) buttons.
 * Editing: shared cos_input_page; OK saves; swipe-back returns to the FM.
 * Autosave: every 3s while a file is open. No undo/history UI.
 * FM swipe-back exits the app.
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
#include "cos_fs_port.h"
#include "cos_font.h"
#include "cos_theme.h"
#include "cos_icon.h"
#include "cos_input_page.h"
#include "ui/system/cos_round_clip.h"
#include "lvgl.h"

#define COS_LOG_TAG "Notepad"

#define NP_DIR              "/sdcard/texthub/notepad"
#define NP_AUTOSAVE_MS      3000
#define NP_MAX_TEXT         511
#define NP_FM_MAX           80
#define NP_FM_ROW_H         24

#define _UI_BG              0x111319   /* C_SURFACE */
#define _UI_TEXT            0xDFE2EA   /* C_ON_SURFACE */
#define _UI_DIM             0xC0C6D5   /* C_ON_SURFACE_VARIANT */
#define _UI_ACCENT          0xAAC7FF   /* C_PRIMARY */
#define _UI_PANEL           0x282A30   /* C_SURFACE_CONTAINER_HIGH */

/* Texthub capsule delete icon, create FAB icon + locate FAB icon. */
extern const lv_image_dsc_t cos_icon_delete;
extern const lv_image_dsc_t cos_icon_create;
extern const lv_image_dsc_t cos_icon_position;

typedef struct {
    char name[COS_FS_NAME_MAX];
    bool is_dir;
    bool is_parent;
} np_entry_t;

static lv_obj_t *s_root, *s_hidden_text;
static lv_timer_t *s_autosave_timer;

static char     s_cur_path[COS_FS_PATH_MAX];
static char     s_text[NP_MAX_TEXT + 1];

static bool     s_fm_open;
static lv_obj_t *s_fm_mask, *s_fm_panel, *s_fm_list, *s_fm_path;
static lv_obj_t *s_fm_up_btn, *s_fm_pos_btn;
static np_entry_t s_fm_items[NP_FM_MAX];
static int      s_fm_count;
static char     s_fm_dir[COS_FS_PATH_MAX];

/* ------------------------------------------------------------------ */
/* Text + autosave                                                     */
/* ------------------------------------------------------------------ */

static void np_set_text(const char *text)
{
    size_t n = text ? strlen(text) : 0;
    if (n > NP_MAX_TEXT)
        n = NP_MAX_TEXT;
    memcpy(s_text, text ? text : "", n);
    s_text[n] = '\0';
    if (s_hidden_text && lv_obj_is_valid(s_hidden_text))
        lv_label_set_text(s_hidden_text, s_text);
}

static void np_store_current(void)
{
    if (!s_cur_path[0])
        return;
    size_t len = strlen(s_text);
    if (len == 0)
    {
        cos_file_t fp = cos_fs_open_write(s_cur_path);
        if (fp == COS_FILE_INVALID)
            COS_LOG_W("Notepad: save FAIL %s (empty)", s_cur_path);
        else
            cos_fs_close(fp);
        return;
    }
    cos_result_t r = cos_storage_write_file_immediate(s_cur_path, s_text, len);
    if (r != COS_OK)
        COS_LOG_W("Notepad: save FAIL %s (%d)", s_cur_path, (int)r);
}

static void np_autosave_cb(lv_timer_t *t)
{
    (void)t;
    const char *live = cos_input_page_get_active_text();
    if (live)
        np_set_text(live);   /* capture in-progress edits before saving */
    np_store_current();
}

static bool np_open_path(const char *path)
{
    if (!path || !path[0] || !cos_storage_is_file(path))
        return false;
    /* Only NP_MAX_TEXT bytes can ever be shown/edited: read just that prefix
     * instead of loading an arbitrarily large file into RAM. */
    char *buf = cos_storage_read_file_prefix(path, NP_MAX_TEXT);
    if (!buf)
    {
        cos_file_t fp = cos_fs_open_read(path);
        if (fp == COS_FILE_INVALID)
            return false;
        uint32_t size = 0;
        cos_fs_size(fp, &size);
        cos_fs_close(fp);
        if (size != 0)
            return false;
    }
    snprintf(s_cur_path, sizeof(s_cur_path), "%s", path);
    np_set_text(buf ? buf : "");
    if (buf)
        cos_free(buf);
    return true;
}

static void np_input_cb(const char *text, cos_input_result_t result, void *user_data)
{
    (void)user_data;
    if (result != COS_INPUT_RESULT_OK || !text)
        return;
    np_set_text(text);
    np_store_current();
}

static void np_start_edit(void)
{
    if (!s_cur_path[0] || !s_hidden_text || !lv_obj_is_valid(s_hidden_text))
        return;
    lv_label_set_text(s_hidden_text, s_text);
    if (cos_input_page_open_with_callback(s_hidden_text, np_input_cb, NULL) != COS_OK)
        COS_LOG_W("Notepad: input page open FAIL");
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
static void np_fm_render(void);

static void np_fm_create_cb(lv_event_t *e)
{
    (void)e;
    for (int i = 1; i <= 9999; i++)
    {
        char name[32];
        snprintf(name, sizeof(name), "note_%04d.txt", i);
        char full[COS_FS_PATH_MAX];
        np_join(full, sizeof(full), s_fm_dir, name);
        if (cos_storage_is_file(full))
            continue;
        cos_file_t fp = cos_fs_open_write(full);
        if (fp == COS_FILE_INVALID)
            continue;
        cos_fs_close(fp);
        if (np_open_path(full))
        {
            np_fm_read(s_fm_dir);
            np_fm_render();
            np_start_edit();   /* new note opens straight into the keyboard */
        }
        return;
    }
}

static void np_fm_delete_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_fm_count || s_fm_items[i].is_dir)
        return;
    char full[COS_FS_PATH_MAX];
    np_join(full, sizeof(full), s_fm_dir, s_fm_items[i].name);
    if (cos_storage_file_remove(full) != COS_OK)
        return;
    if (s_cur_path[0] && strcmp(s_cur_path, full) == 0)
    {
        s_cur_path[0] = '\0';
        np_set_text("");
    }
    np_fm_read(s_fm_dir);
    np_fm_render();
}

static void np_fm_edit_cb(lv_event_t *e)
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
    if (np_open_path(full))
        np_start_edit();   /* keep the FM overlay underneath */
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
    np_fm_nav(NP_DIR);
}

static lv_obj_t *np_fm_icon_button(lv_obj_t *parent, int x,
                                   lv_event_cb_t cb, int index,
                                   const char *glyph)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, glyph ? 30 : 28, NP_FM_ROW_H);
    lv_obj_set_pos(btn, x, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(_UI_TEXT), 0);
    lv_obj_set_style_bg_opa(btn, 45, LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, SHAPE_SM, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

    if (glyph)
    {
        lv_obj_t *lbl = lv_label_create(btn);
        lv_obj_set_style_text_font(lbl, &COS_FONT_ICON, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(_UI_TEXT), 0);
        lv_label_set_text(lbl, glyph);
        lv_obj_center(lbl);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    }
    else
    {
        lv_obj_t *img = lv_image_create(btn);
        lv_image_set_src(img, &cos_icon_delete);
        lv_obj_center(img);
        lv_obj_remove_flag(img, LV_OBJ_FLAG_CLICKABLE);
    }
    return btn;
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
        lv_obj_set_style_radius(row, SHAPE_SM, 0);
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
        lv_obj_set_width(lbl, en->is_dir ? 128 : 110);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, en->is_dir ? 26 : 8, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_CLIP);
        lv_label_set_text(lbl, en->name);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

        if (!en->is_dir)
            np_fm_icon_button(row, 130, np_fm_delete_cb, i, NULL);
        np_fm_icon_button(row, en->is_dir ? 162 : 162, np_fm_edit_cb, i,
                          RI_ARROW_RIGHT_S_LINE);
    }
}

static void np_fm_nav(const char *dir)
{
    if (!dir || !dir[0])
        return;
    /* dir may point at s_fm_dir itself; copy via a temp to avoid overlap. */
    char tmp[COS_FS_PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    snprintf(s_fm_dir, sizeof(s_fm_dir), "%s", tmp);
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
    cos_storage_mkdir_recursive(NP_DIR);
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
    lv_obj_set_style_radius(s_fm_up_btn, SHAPE_SM, 0);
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
    lv_obj_set_style_radius(close, SHAPE_SM, 0);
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
    lv_obj_set_style_radius(s_fm_list, SHAPE_MD, 0);
    lv_obj_set_style_pad_all(s_fm_list, 0, 0);
    lv_obj_set_style_border_width(s_fm_list, 0, 0);
    lv_obj_add_flag(s_fm_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_fm_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_fm_list, LV_DIR_VER);
    lv_obj_set_style_pad_bottom(s_fm_list, 36, 0);

    s_fm_pos_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(s_fm_pos_btn);
    lv_obj_set_size(s_fm_pos_btn, 40, 30);
    lv_obj_set_pos(s_fm_pos_btn, 28, 172);
    lv_obj_set_style_bg_color(s_fm_pos_btn, lv_color_hex(_UI_PANEL), 0);
    lv_obj_set_style_bg_opa(s_fm_pos_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_fm_pos_btn, SHAPE_FULL, 0);
    lv_obj_add_event_cb(s_fm_pos_btn, np_fm_pos_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pos_ic = lv_image_create(s_fm_pos_btn);
    lv_image_set_src(pos_ic, &cos_icon_position);
    lv_obj_center(pos_ic);
    lv_obj_set_style_img_recolor_opa(pos_ic, LV_OPA_COVER, 0);
    lv_obj_set_style_img_recolor(pos_ic, lv_color_hex(_UI_TEXT), 0);
    lv_obj_remove_flag(pos_ic, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *create_btn = lv_button_create(s_fm_panel);
    lv_obj_remove_style_all(create_btn);
    lv_obj_set_size(create_btn, 40, 30);
    lv_obj_set_pos(create_btn, 86, 172);
    lv_obj_set_style_bg_color(create_btn, lv_color_hex(_UI_PANEL), 0);
    lv_obj_set_style_bg_opa(create_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(create_btn, SHAPE_FULL, 0);
    lv_obj_add_event_cb(create_btn, np_fm_create_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *create_ic = lv_image_create(create_btn);
    lv_image_set_src(create_ic, &cos_icon_create);
    lv_obj_center(create_ic);
    lv_obj_remove_flag(create_ic, LV_OBJ_FLAG_CLICKABLE);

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
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

static void np_build_ui(cos_activity_t *act)
{
    s_root = cos_activity_get_view(act);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(_UI_BG), 0);
    cos_round_clip(s_root);

    /* Hidden label: input-page text source/target only, never a read view. */
    s_hidden_text = lv_label_create(s_root);
    lv_label_set_text(s_hidden_text, s_text);
    lv_obj_add_flag(s_hidden_text, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_hidden_text, LV_OBJ_FLAG_CLICKABLE);
}

static bool np_on_swipe_back(cos_activity_t *self, lv_dir_t dir)
{
    (void)self;
    (void)dir;
    cos_activity_back();   /* FM swipe-back exits; edit-page back is handled by input page */
    return true;
}

static void np_on_enter(cos_activity_t *act)
{
    np_build_ui(act);
    s_autosave_timer = lv_timer_create(np_autosave_cb, NP_AUTOSAVE_MS, NULL);
    np_fm_open();
}

static void np_on_destroy(cos_activity_t *act)
{
    (void)act;
    if (s_autosave_timer)
    {
        lv_timer_delete(s_autosave_timer);
        s_autosave_timer = NULL;
    }
    np_fm_close();
    s_root = s_hidden_text = NULL;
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
