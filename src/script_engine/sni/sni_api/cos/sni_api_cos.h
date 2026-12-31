/**
 * @file sni_api_cos.h
 * @brief Canto Mk.6 API
 */

#ifndef SNI_API_COS_H
#define SNI_API_COS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ---------------------------------------------------*/
#include <stdint.h>
#include <stdbool.h>
#include "jerryscript.h"
#include "sni_context.h"
/* Public macros ----------------------------------------------*/

/* Public typedefs --------------------------------------------*/

/* Public function prototypes --------------------------------*/

/**
 * @brief Initialize Canto Mk.6 API
 */
void sni_api_cos_init(void);

/**
 * @brief Mount Canto Mk.6 API to specified Realm
 * @param realm Target Realm value
 */
void sni_api_cos_mount(jerry_value_t realm);

/**
 * @brief Cancel pending cos.ime.open() callbacks owned by a script context
 * @param ctx Script context being torn down
 */
void sni_api_cos_ime_cancel_for_ctx(sni_context_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* SNI_API_COS_H */
