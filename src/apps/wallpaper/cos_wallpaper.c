/**
 * @file cos_wallpaper.c
 * @brief Wallpaper - native C app to pick a watchface image pack.
 *
 * Lists every folder under /sdcard/watchface (each folder is one image pack
 * containing manifest.json + 1:1 images). Tapping the "+" button on a row
 * selects that pack for the home-screen carousel; the choice is persisted in
 * config key `watchface_pack`. No image content is rendered here.
 *
 * SD card unavailable -> shows the empty state, never crashes.
 */

#include "cos_wallpaper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#include "cos_log.h"
#include "cos_mem.h"
#include "cos_activity.h"
#include "cos_service_storage.h"
#include "cos_service_config.h"
#include "cos_font.h"
#include "cos_theme.h"
#include "cos_icon.h"
#include "ui/system/cos_round_clip.h"
#include "lvgl.h"

#define COS_LOG_TAG "Wallpaper"

#define WP_DIR          "/sdcard/watchface"
#define WP_MAX_PACKS    32
#define WP_NAME_MAX     64
#define WP_ROW_H        28

#define _UI_BG          0x111319   /* C_SURFACE */
#define _UI_TEXT        0xDFE2EA   /* C_ON_SURFACE */
#define _UI_DIM         0xC0C6D5   /* C_ON_SURFACE_VARIANT */
#define _UI_ACCENT      0xAAC7FF   /* C_PRIMARY */

static lv_obj_t *s_root;
static lv_obj_t *s_list;
static char (*s_names)[WP_NAME_MAX];
static int s_count;
static char s_selected[WP_NAME_MAX];

static void wp_render(void);

static int wp_name_cmp(const void *a, const void *b)
{
    return strcasecmp((const char *)a, (const char *)b);
}

static void wp_load_packs(void)
{
    s_count = 0;
    if (!s_names)
        return;

    cos_dir_t d = cos_storage_dir_open(WP_DIR);
    if (d)
    {
        char name[COS_FS_NAME_MAX];
        while (cos_storage_dir_read(d, name, sizeof(name)) == COS_OK)
        {
            if (!name[0] || name[0] == '.')
                continue;
            if (s_count >= WP_MAX_PACKS)
                break;
            char full[COS_FS_PATH_MAX];
            int n = snprintf(full, sizeof(full), "%s/%s", WP_DIR, name);
            if (n <= 0 || (size_t)n >= sizeof(full))
                continue;
            if (!cos_storage_is_dir(full))
                continue;
            snprintf(s_names[s_count], WP_NAME_MAX, "%s", name);
            s_count++;
        }
        cos_storage_dir_close(d);
    }

    if (s_count > 1)
        qsort(s_names, (size_t)s_count, WP_NAME_MAX, wp_name_cmp);

    s_selected[0] = '\0';
    char *sel = cos_config_get_string(COS_CONFIG_KEY_WATCHFACE_PACK_STR, "");
    if (sel)
    {
        snprintf(s_selected, sizeof(s_selected), "%s", sel);
        cos_free(sel);
    }
}

static void wp_select_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_count || !s_names)
        return;

    /* 再次点击已选中的包则取消选用(关闭轮播) */
    if (strcmp(s_selected, s_names[i]) == 0)
        s_selected[0] = '\0';
    else
        snprintf(s_selected, sizeof(s_selected), "%s", s_names[i]);

    cos_config_set_string(COS_CONFIG_KEY_WATCHFACE_PACK_STR, s_selected);
    wp_render();
}

static void wp_render(void)
{
    if (!s_list)
        return;

    lv_obj_clean(s_list);

    if (s_count == 0)
    {
        lv_obj_t *empty = lv_label_create(s_list);
        lv_label_set_text(empty, "No image packs");
        lv_obj_set_style_text_color(empty, lv_color_hex(_UI_DIM), 0);
        cos_label_set_font_size(empty, COS_FONT_SIZE_EXTRA_SMALL);
        lv_obj_center(empty);
        lv_obj_remove_flag(empty, LV_OBJ_FLAG_CLICKABLE);
        return;
    }

    for (int i = 0; i < s_count; i++)
    {
        bool sel = (strcmp(s_selected, s_names[i]) == 0);

        lv_obj_t *row = lv_button_create(s_list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 196, WP_ROW_H);
        lv_obj_set_pos(row, 2, i * WP_ROW_H);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(row, lv_color_hex(sel ? _UI_ACCENT : _UI_TEXT), 0);
        lv_obj_set_style_bg_opa(row, sel ? 40 : (i % 2 ? 12 : 0), 0);
        lv_obj_set_style_radius(row, SHAPE_SM, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);

        lv_obj_t *ic = lv_label_create(row);
        lv_obj_set_style_text_font(ic, &COS_FONT_ICON, 0);
        lv_obj_set_style_text_color(ic, lv_color_hex(sel ? _UI_ACCENT : _UI_DIM), 0);
        lv_label_set_text(ic, RI_FOLDER_3_LINE);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 6, 0);
        lv_obj_remove_flag(ic, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *lbl = lv_label_create(row);
        cos_label_set_font_size(lbl, COS_FONT_SIZE_MICRO);
        lv_obj_set_style_text_color(lbl, lv_color_hex(sel ? _UI_ACCENT : _UI_TEXT), 0);
        lv_obj_set_width(lbl, 130);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 26, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_MODE_CLIP);
        lv_label_set_text(lbl, s_names[i]);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *add = lv_button_create(row);
        lv_obj_remove_style_all(add);
        lv_obj_set_size(add, 30, WP_ROW_H);
        lv_obj_set_pos(add, 164, 0);
        lv_obj_clear_flag(add, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(add, lv_color_hex(_UI_ACCENT), 0);
        lv_obj_set_style_bg_opa(add, sel ? 255 : 40, 0);
        lv_obj_set_style_bg_opa(add, sel ? 200 : 90, LV_STATE_PRESSED);
        lv_obj_set_style_radius(add, SHAPE_SM, 0);
        lv_obj_add_event_cb(add, wp_select_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *plus = lv_label_create(add);
        cos_label_set_font_size(plus, COS_FONT_SIZE_SMALL);
        lv_obj_set_style_text_color(plus, lv_color_hex(sel ? _UI_BG : _UI_TEXT), 0);
        lv_label_set_text(plus, "+");
        lv_obj_center(plus);
        lv_obj_remove_flag(plus, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void wp_build_ui(cos_activity_t *act)
{
    s_root = cos_activity_get_view(act);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(_UI_BG), 0);
    cos_round_clip(s_root);

    lv_obj_t *title = lv_label_create(s_root);
    lv_label_set_text(title, "Wallpaper");
    lv_obj_set_style_text_color(title, lv_color_hex(_UI_TEXT), 0);
    cos_label_set_font_size(title, COS_FONT_SIZE_SMALL);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 16);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE);

    s_list = lv_obj_create(s_root);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, 200, 176);
    lv_obj_set_pos(s_list, 20, 44);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_add_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_style_pad_bottom(s_list, 24, 0);
}

static bool wp_on_swipe_back(cos_activity_t *self, lv_dir_t dir)
{
    (void)self;
    (void)dir;
    cos_activity_back();
    return true;
}

static void wp_on_enter(cos_activity_t *act)
{
    wp_build_ui(act);
    if (!s_names)
        s_names = (char (*)[WP_NAME_MAX])cos_malloc_zeroed(sizeof(*s_names) * WP_MAX_PACKS);
    wp_load_packs();
    wp_render();
}

static void wp_on_destroy(cos_activity_t *act)
{
    (void)act;
    if (s_names)
    {
        cos_free(s_names);
        s_names = NULL;
    }
    s_root = NULL;
    s_list = NULL;
    s_count = 0;
    s_selected[0] = '\0';
}

static const cos_activity_lifecycle_t s_lifecycle = {
    .on_enter = wp_on_enter,
    .on_destroy = wp_on_destroy,
    .on_swipe_back = wp_on_swipe_back,
};

void cos_wallpaper_enter(void)
{
    COS_LOG_I("Wallpaper: enter");
    cos_activity_t *act = cos_activity_create(&s_lifecycle);
    if (!act)
        return;
    cos_activity_set_type(act, COS_ACTIVITY_TYPE_APP);
    cos_activity_set_app_header_visible(act, false);
    cos_activity_set_title(act, "Wallpaper");
    cos_activity_enter(act);
}
