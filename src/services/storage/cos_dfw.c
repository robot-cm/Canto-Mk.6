/**
 * @file cos_dfw.c
 * @brief Deferred File Writer
 */

#include "cos_config.h"

#if COS_DFW_ENABLE

#include "cos_dfw.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define COS_LOG_TAG "DFW"
#include "cos_log.h"
#include "cos_cqueue.h"
#include "cos_service_storage.h"
#include "cos_port.h"
#include "cos_mem.h"
/* Macros and Definitions -------------------------------------*/
typedef struct
{
    char path[COS_FS_PATH_MAX];
    size_t path_len;        /* 路径长度预筛选, 避免对不等长路径做 strcmp */
    uint8_t *data;
    size_t data_size;
} cos_dfw_cache_t;
/* Variables --------------------------------------------------*/
static cos_cqueue_t *cq = NULL;
/* Function Implementations -----------------------------------*/

static cos_dfw_cache_t *_find_cache(const char *path)
{
    size_t len = strlen(path);
    for (size_t i = 0; i < cos_cqueue_get_size(cq); i++)
    {
        cos_dfw_cache_t *cache = cos_cqueue_peek(cq, i);
        if (cache->path_len == len && strcmp(cache->path, path) == 0)
        {
            return cache;
        }
    }
    return NULL;
}

bool cos_dfw_write(const char *path, const uint8_t *data, size_t data_size)
{
    COS_CHECK_PTR_RETURN_VAL(path && data, false);
    if (data_size == 0)
    {
        COS_LOG_E("data_size == 0");
        return false;
    }
    if (data_size == (size_t)-1)
    {
        COS_LOG_E("data_size overflow");
        return false;
    }
    cos_dfw_cache_t *cache = _find_cache(path);
    if (cache)
    {
        COS_LOG_I("Cache found");
        uint8_t *new_data = cos_malloc(data_size + 1);
        if (!new_data)
        {
            COS_LOG_E("Failed to allocate cache data");
            return false;
        }
        memcpy(new_data, data, data_size);
        new_data[data_size] = '\0';
        if (cache->data)
            cos_free(cache->data);
        cache->data = new_data;
        cache->data_size = data_size;
        return true;
    }
    else
    {
        COS_LOG_I("Cache not found");
        cache = cos_malloc_zeroed(sizeof(cos_dfw_cache_t));
        COS_CHECK_PTR_RETURN_VAL(cache, false);
        strncpy(cache->path, path, COS_FS_PATH_MAX - 1);
        cache->path[COS_FS_PATH_MAX - 1] = '\0';
        cache->path_len = strlen(cache->path);
        cache->data = cos_malloc(data_size + 1);
        if (!cache->data)
        {
            COS_LOG_E("Failed to allocate cache data");
            cos_free(cache);
            return false;
        }
        memcpy(cache->data, data, data_size);
        cache->data[data_size] = '\0';
        cache->data_size = data_size;
        if (cos_cqueue_enqueue(cq, cache))
        {
            COS_LOG_I("Cache enqueued");
            return true;
        }
        else
        {
            COS_LOG_E("Failed to enqueue cache");
            cos_free(cache->data);
            cos_free(cache);
            return false;
        }
    }
}

uint8_t *cos_dfw_read(const char *path)
{
    COS_CHECK_PTR_RETURN_VAL(path, NULL);
    cos_dfw_cache_t *cache = _find_cache(path);
    if (cache)
    {
        COS_LOG_I("Cache found");
        /* Keep the NUL terminator contract of cos_storage_read_file().
         * Avoid zeroing the whole buffer before overwriting it with memcpy. */
        uint8_t *copy = cos_malloc(cache->data_size + 1);
        if (!copy)
        {
            COS_LOG_E("Failed to allocate read copy");
            return NULL;
        }
        memcpy(copy, cache->data, cache->data_size);
        copy[cache->data_size] = '\0';
        return copy;
    }
    else
    {
        return (uint8_t *)cos_storage_read_file_immediate(path);
    }
}

void cos_dfw_sync(void)
{
    while (cos_cqueue_get_size(cq) > 0)
    {
        cos_dfw_cache_t *cache = cos_cqueue_peek(cq, 0);
        if (!cache)
        {
            break;
        }
        if (cos_storage_write_file_immediate(cache->path, cache->data, cache->data_size) != COS_OK)
        {
            /* Keep the failed entry (and everything behind it) queued for a
               later retry instead of silently dropping the user's data. */
            COS_LOG_E("Write failed for %s, keeping cache for retry", cache->path);
            break;
        }
        COS_LOG_I("Write done");
        cos_cqueue_dequeue(cq);
        cos_free(cache->data);
        cos_free(cache);
    }
}

void cos_dfw_init(void)
{
    cq = cos_cqueue_create(4);
}

#endif /* COS_DFW_ENABLE */
