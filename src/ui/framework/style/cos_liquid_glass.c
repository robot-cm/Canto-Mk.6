/**
 * @file cos_liquid_glass.c
 * @brief Simplified Liquid Glass style helpers.
 */
#include "cos_liquid_glass.h"
#include "cos_theme.h"
#include <lvgl.h>

void cos_liquid_glass_card(void *obj)
{
    lv_obj_t *o = (lv_obj_t *)obj;
    if (!o) return;
    lv_obj_set_style_bg_opa(o, 150, 0);
    lv_obj_set_style_bg_color(o, C_SURFACE_CONTAINER_HIGH, 0);
    lv_obj_set_style_radius(o, SHAPE_LG, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_opa(o, 120, 0);
    lv_obj_set_style_border_color(o, C_OUTLINE_VARIANT, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
}

void cos_liquid_glass_panel(void *obj)
{
    lv_obj_t *o = (lv_obj_t *)obj;
    if (!o) return;
    lv_obj_set_style_bg_opa(o, 110, 0);
    lv_obj_set_style_bg_color(o, C_SURFACE_CONTAINER, 0);
    lv_obj_set_style_radius(o, SHAPE_XL, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_opa(o, 60, 0);
    lv_obj_set_style_border_color(o, C_OUTLINE_VARIANT, 0);
}

void cos_liquid_glass_card_subtle(void *obj)
{
    lv_obj_t *o = (lv_obj_t *)obj;
    if (!o) return;
    lv_obj_set_style_bg_opa(o, 205, 0);
    lv_obj_set_style_radius(o, SHAPE_LG, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_opa(o, 45, 0);
    lv_obj_set_style_border_color(o, C_OUTLINE_VARIANT, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
}

void cos_app_icon_solid(void *obj)
{
    lv_obj_t *o = (lv_obj_t *)obj;
    if (!o) return;
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(o, C_SURFACE_CONTAINER_HIGH, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_shadow_width(o, 0, 0);
}
