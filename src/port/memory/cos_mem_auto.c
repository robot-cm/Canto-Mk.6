/**
 * @file cos_mem_auto.c
 * @brief Auto memory allocation
 */

#include "cos_config.h"

#if COS_MEM_ALLOC_PROVIDER == COS_MEM_PROVIDER_AUTO

#include "cos_mem_port.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cos_port.h"
#include "cos_core.h"
#define COS_LOG_TAG "MemAuto"
#include "cos_log.h"
#include "cos_config.h"
#include COS_MEM_PROVIDER_AUTO_INCLUDE
#if COS_PLATFORM_ESP32
#include "esp_debug_helpers.h"
#endif
/* Macros and Definitions -------------------------------------*/

typedef enum
{
    COS_MEM_POOL_FAST = 0,
    COS_MEM_POOL_LARGE = 1
} cos_mem_type_t;

/* 魔数:分配时写入 header,释放/realloc 时校验。外部分配器(heap_caps/cJSON/
   jerry/LVGL 等)的指针前 8 字节内容恰好等于该值概率 ~1/65536,可近乎
   100% 识别外来指针,避免对错位指针执行 free 而破坏系统堆(tlsf)。 */
#define COS_MEM_HEADER_MAGIC 0xE5A0u

typedef struct
{
    uint16_t magic; /**< 魔数(识别外来指针) */
    uint8_t type;   /**< Memory type */
    uint8_t pad;    /**< Memory alignment (总大小保持 8 字节 → 用户指针 8 对齐) */
    size_t size;    /**< User-requested size (header excluded), used by realloc fallback copy */
} cos_mem_header_t;

/* Variables --------------------------------------------------*/

/* Throttle fallback warnings: once DRAM is exhausted these would fire on
 * nearly every small allocation and flood the log / waste CPU on formatting. */
static uint32_t s_fallback_log_tick = 0;
#define COS_MEM_FALLBACK_LOG_INTERVAL_MS 2000

static void _log_psram_fallback(size_t total, bool is_calloc)
{
    uint32_t now = cos_tick_get();
    if (s_fallback_log_tick != 0
        && (uint32_t)(now - s_fallback_log_tick) < COS_MEM_FALLBACK_LOG_INTERVAL_MS)
    {
        return;
    }
    s_fallback_log_tick = now;
    COS_LOG_W("DRAM tight: %zuB %s fell back to PSRAM pool",
              total, is_calloc ? "calloc" : "malloc");
}

/* Function Implementations -----------------------------------*/

/* Pool choice for a requested size (below threshold -> internal DRAM FAST,
   >= threshold -> PSRAM LARGE). */
static cos_mem_type_t cos_mem_pool_for(size_t size)
{
    return (size < COS_MEM_POOL_ALLOC_THRESHOLD) ? COS_MEM_POOL_FAST : COS_MEM_POOL_LARGE;
}

void *cos_malloc_core(size_t size)
{
    size_t total = size + sizeof(cos_mem_header_t);
    cos_mem_header_t *hdr;
    cos_mem_type_t want = cos_mem_pool_for(size);
    cos_mem_type_t got = want;

    hdr = (want == COS_MEM_POOL_FAST) ? COS_MEM_ALLOC_FAST(total)
                                      : COS_MEM_ALLOC_LARGE(total);
    if (!hdr && want == COS_MEM_POOL_FAST)
    {
        /* Internal DRAM exhausted (steady state free is only ~12KB on device).
           Falling back to the PSRAM pool keeps the allocation alive instead of
           returning NULL - an unchecked NULL here propagates into LVGL/SNI and
           corrupts memory, which shows up as JerryScript assert fatal code=120. */
        hdr = COS_MEM_ALLOC_LARGE(total);
        if (hdr)
        {
            got = COS_MEM_POOL_LARGE;
            _log_psram_fallback(total, false);
        }
    }

    if (!hdr)
        return NULL;

    hdr->magic = COS_MEM_HEADER_MAGIC;
    hdr->type = got;
    hdr->size = size;

    return (void *)(hdr + 1);
}

void *cos_malloc_zeroed_core(size_t size)
{
    size_t total = size + sizeof(cos_mem_header_t);
    cos_mem_header_t *hdr;
    cos_mem_type_t want = cos_mem_pool_for(size);
    cos_mem_type_t got = want;

    hdr = (want == COS_MEM_POOL_FAST) ? COS_MEM_CALLOC_FAST(1, total)
                                      : COS_MEM_CALLOC_LARGE(1, total);
    if (!hdr && want == COS_MEM_POOL_FAST)
    {
        hdr = COS_MEM_CALLOC_LARGE(1, total);
        if (hdr)
        {
            got = COS_MEM_POOL_LARGE;
            memset(hdr, 0, total);
            _log_psram_fallback(total, true);
        }
    }

    if (!hdr)
        return NULL;

    hdr->magic = COS_MEM_HEADER_MAGIC;
    hdr->type = got;
    hdr->size = size;

    return (void *)(hdr + 1);
}

void cos_free_core(void *ptr)
{
    COS_CHECK_PTR_RETURN(ptr);

    cos_mem_header_t *hdr = (cos_mem_header_t *)ptr - 1;

    /* 外来指针防护:非本池魔数一律不碰(泄漏+日志),绝不 free 错位地址 */
    if (hdr->magic != COS_MEM_HEADER_MAGIC)
    {
        COS_LOG_E("Free: foreign pointer %p magic=0x%04x - ignored(leak) caller=%p",
                  (void *)ptr, (unsigned)hdr->magic, __builtin_return_address(0));
#if COS_PLATFORM_ESP32
        COS_LOG_E("Foreign pointer backtrace (PC stack):");
        esp_backtrace_print(6);
#else
        for (int i = 1; i <= 5; i++)
        {
            void *ra = __builtin_return_address(i);
            if (!ra)
                break;
            COS_LOG_E("  caller[%d]=%p", i, ra);
        }
#endif
        return;
    }

    switch (hdr->type)
    {
        case COS_MEM_POOL_FAST:
            COS_MEM_FREE_FAST(hdr);
            break;
        case COS_MEM_POOL_LARGE:
            COS_MEM_FREE_LARGE(hdr);
            break;
        default:
            COS_LOG_E("Unknown memory type hdr->type=%d ptr=%p caller=%p",
                      (int)hdr->type, (void *)ptr, __builtin_return_address(0));
            break;
    }
}

void *cos_realloc_core(void *ptr, size_t new_size)
{
    if (!ptr)
        return cos_malloc_core(new_size); /* realloc(NULL,n) 合法 */

    // Get original memory block info
    cos_mem_header_t *old_hdr = (cos_mem_header_t *)ptr - 1;

    /* Foreign-pointer guard: only blocks allocated by cos_mem_auto may
       be realloc'd here.  A pointer from another allocator (heap_caps
       via --wrap malloc, jerry context heap, cJSON, LVGL stdlib ...)
       has no cos magic in front - trust the magic over the type byte,
       which an external block header can coincidentally equal (0/1).
       Allocate fresh instead - leaks the old block but keeps both
       pools intact - and report the caller. */
    if (old_hdr->magic != COS_MEM_HEADER_MAGIC ||
        (old_hdr->type != COS_MEM_POOL_FAST && old_hdr->type != COS_MEM_POOL_LARGE))
    {
        COS_LOG_E("Realloc: foreign pointer %p magic=0x%04x type=%d caller=%p - alloc new, leak old",
                  (void *)ptr, (unsigned)old_hdr->magic, (int)old_hdr->type,
                  __builtin_return_address(0));
        return cos_malloc_core(new_size);
    }

    cos_mem_type_t original_type = old_hdr->type; // Keep original memory type
    size_t old_size = old_hdr->size;

    // Always realloc in the original memory pool
    size_t total = new_size + sizeof(cos_mem_header_t);
    cos_mem_header_t *new_hdr = (original_type == COS_MEM_POOL_FAST)
                                    ? COS_MEM_REALLOC_FAST(old_hdr, total)
                                    : COS_MEM_REALLOC_LARGE(old_hdr, total);

    if (!new_hdr)
    {
        /* In-place realloc failed (internal DRAM fragmented/exhausted).
           Fall back to alloc+copy+free, trying the same pool first and the
           PSRAM pool when DRAM is out - never return NULL silently, since an
           unchecked NULL corrupts memory upstream (jerry assert fatal 120). */
        new_hdr = COS_MEM_ALLOC_FAST(total);
        cos_mem_type_t new_type = COS_MEM_POOL_FAST;
        if (!new_hdr)
        {
            new_hdr = COS_MEM_ALLOC_LARGE(total);
            new_type = COS_MEM_POOL_LARGE;
        }
        if (new_hdr)
        {
            size_t copy = (old_size < new_size) ? old_size : new_size;
            if (copy)
                memcpy((void *)(new_hdr + 1), ptr, copy);
            if (original_type == COS_MEM_POOL_FAST)
                COS_MEM_FREE_FAST(old_hdr);
            else
                COS_MEM_FREE_LARGE(old_hdr);
            COS_LOG_W("Realloc %zu->%zu: in-place failed, moved to %s pool",
                      old_size, new_size,
                      new_type == COS_MEM_POOL_FAST ? "FAST" : "PSRAM(LARGE)");
            new_hdr->magic = COS_MEM_HEADER_MAGIC;
            new_hdr->type = new_type;
            new_hdr->size = new_size;
            return (void *)(new_hdr + 1);
        }
        COS_LOG_E("Realloc failed for pool: %s",
                  original_type == COS_MEM_POOL_FAST ? "COS_MEM_POOL_FAST" : "COS_MEM_POOL_LARGE");
        return NULL;
    }

    // Keep the original memory type
    new_hdr->magic = COS_MEM_HEADER_MAGIC;
    new_hdr->type = original_type;
    new_hdr->size = new_size;

    return (void *)(new_hdr + 1);
}

#endif /* COS_MEM_ALLOC_PROVIDER */
