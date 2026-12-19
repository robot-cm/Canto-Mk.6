/**
 * @file cos_theme.h
 * @brief Theme colors
 */

#ifndef COS_THEME_H
#define COS_THEME_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ---------------------------------------------------*/
#include <stdint.h>
#include <stdbool.h>
#include "lvgl.h"
#include "cos_font.h"
/* Public macros ----------------------------------------------*/

#define COS_COLOR_RED lv_color_hex(0xFF3B30)
#define COS_COLOR_ORANGE lv_color_hex(0xFF9500)
#define COS_COLOR_YELLOW lv_color_hex(0xFFE620)
#define COS_COLOR_GREEN lv_color_hex(0x04DE71)
#define COS_COLOR_MINT lv_color_hex(0x00F5EA)
#define COS_COLOR_TEAL_BLUE lv_color_hex(0x5AC8FA)
#define COS_COLOR_BLUE lv_color_hex(0x2094FA)
#define COS_COLOR_PURPLE lv_color_hex(0x787AFF)
#define COS_COLOR_PINK lv_color_hex(0xFA114F)
#define COS_COLOR_WHITE lv_color_hex(0xFFFFFF)
#define COS_COLOR_BLACK lv_color_hex(0x000000)
#define COS_COLOR_DARK_GREY_2 lv_color_hex(0x242424)
#define COS_COLOR_DARK_GREY_1 lv_color_hex(0x48494B)
#define COS_COLOR_GREY lv_color_hex(0x9BA0AA)
#define COS_COLOR_GREY_1 lv_color_hex(0x727272)
#define COS_COLOR_TEXT_GREY lv_color_hex(0xAEB4BF)

/* ============================================================
 * Material Design 3 design tokens
 * Seed color: 0x2094FA (COS_COLOR_BLUE) — single brand seed.
 * Tonal palettes were generated offline by scripts/gen_m3_palette.py;
 * the firmware ships static role values with zero runtime color math.
 * Active scheme: M3 dark (OLED watch UI).
 * ============================================================ */

/* ---- M3 color roles (dark scheme: 26 standard roles + inverse) ---- */
#define C_PRIMARY                       lv_color_hex(0xAAC7FF)
#define C_ON_PRIMARY                    lv_color_hex(0x00315B)
#define C_PRIMARY_CONTAINER             lv_color_hex(0x004880)
#define C_ON_PRIMARY_CONTAINER          lv_color_hex(0xD6E3FF)
#define C_SECONDARY                     lv_color_hex(0xB5C7ED)
#define C_ON_SECONDARY                  lv_color_hex(0x1B314F)
#define C_SECONDARY_CONTAINER           lv_color_hex(0x344767)
#define C_ON_SECONDARY_CONTAINER        lv_color_hex(0xD6E3FF)
#define C_TERTIARY                      lv_color_hex(0xFDADE7)
#define C_ON_TERTIARY                   lv_color_hex(0x58114A)
#define C_TERTIARY_CONTAINER            lv_color_hex(0x722C62)
#define C_ON_TERTIARY_CONTAINER         lv_color_hex(0xFFD7F3)
#define C_ERROR                         lv_color_hex(0xFFB3B0)
#define C_ON_ERROR                      lv_color_hex(0x680016)
#define C_ERROR_CONTAINER               lv_color_hex(0x920023)
#define C_ON_ERROR_CONTAINER            lv_color_hex(0xFFDAD8)
#define C_SURFACE                       lv_color_hex(0x111319)
#define C_ON_SURFACE                    lv_color_hex(0xDFE2EA)
#define C_SURFACE_VARIANT               lv_color_hex(0x414753)
#define C_ON_SURFACE_VARIANT            lv_color_hex(0xC0C6D5)
#define C_OUTLINE                       lv_color_hex(0x8B919E)
#define C_OUTLINE_VARIANT               lv_color_hex(0x414753)
#define C_SURFACE_CONTAINER_LOWEST      lv_color_hex(0x0B0E15)
#define C_SURFACE_CONTAINER_LOW         lv_color_hex(0x191C21)
#define C_SURFACE_CONTAINER             lv_color_hex(0x1D2025)
#define C_SURFACE_CONTAINER_HIGH        lv_color_hex(0x282A30)
#define C_SURFACE_CONTAINER_HIGHEST     lv_color_hex(0x32353A)
#define C_INVERSE_SURFACE               lv_color_hex(0xDFE2EA)
#define C_INVERSE_ON_SURFACE            lv_color_hex(0x2E3036)
#define C_INVERSE_PRIMARY               lv_color_hex(0x0060A8)

/* ---- M3 shape scale ---- */
#define SHAPE_XS                        4
#define SHAPE_SM                        8
#define SHAPE_MD                        12
#define SHAPE_LG                        16
#define SHAPE_XL                        28
#define SHAPE_FULL                      LV_RADIUS_CIRCLE

/* ---- M3 type scale (mapped onto existing JBM + Han Sans stack) ---- */
#define T_DISPLAY                       COS_FONT_SIZE_LARGE      /* 30px */
#define T_HEADLINE                      COS_FONT_SIZE_MEDIUM     /* 26px */
#define T_TITLE                         COS_FONT_SIZE_SMALL      /* 20px */
#define T_BODY                          COS_FONT_SIZE_EXTRA_SMALL/* 16px */
#define T_LABEL                         COS_FONT_SIZE_MICRO      /* 13px */

/* ---- M3 motion tokens (standard scheme, duration in ms) ---- */
#define MOTION_STATE                    100
#define MOTION_CONTROL                  150
#define MOTION_SHORT                    100
#define MOTION_MEDIUM                   200
#define MOTION_LONG                     300
#ifndef COS_MOTION_DISABLE
#define COS_MOTION_DISABLE              0
#endif

/* ---- Legacy aliases (migrated toward M3 tokens) ---- */
#define COS_THEME_PRIMARY_COLOR         C_PRIMARY
#define COS_THEME_SECONDARY_COLOR       C_SECONDARY_CONTAINER
#define COS_THEME_DANGEROS_COLOR        COS_COLOR_RED
#define COS_THEME_LOGO_PRIMARY_COLOR    lv_color_hex(0xDE2A00)

#define COS_THEME_BUTTON_COLOR          C_SECONDARY_CONTAINER

#define COS_THEME_BUTTON_HEIGHT         100

/* Public typedefs --------------------------------------------*/

/* Public function prototypes --------------------------------*/

/**
 * @brief Set system theme colors
 * @param primary_color Primary color
 * @param secondary_color Secondary color
 * @param font Font
 */
void cos_theme_set(lv_color_t primary_color, lv_color_t secondary_color, lv_font_t *font);

/**
 * @brief Get current View style object
 * @return lv_style_t*
 */
lv_style_t *cos_theme_get_view_style(void);

/**
 * @brief Get current Label style object
 * @return lv_style_t*
 */
lv_style_t *cos_theme_get_label_style(void);
#ifdef __cplusplus
}
#endif

#endif /* COS_THEME_H */
