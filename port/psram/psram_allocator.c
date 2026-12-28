#include "psram_allocator.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if !defined(PSRAM_ALLOCATOR_TEST_HOOKS)
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/structs/qmi.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/sync.h"
#include "pico/platform.h"
#endif

#include <FreeRTOS.h>
#include <semphr.h>

#define PSRAM_CMD_QUAD_END 0xf5u
#define PSRAM_CMD_QUAD_ENABLE 0x35u
#define PSRAM_CMD_READ_ID 0x9fu
#define PSRAM_CMD_RSTEN 0x66u
#define PSRAM_CMD_RST 0x99u
#define PSRAM_CMD_QUAD_READ 0xebu
#define PSRAM_CMD_QUAD_WRITE 0x38u
#define PSRAM_CMD_NOOP 0xffu
#define PSRAM_CMD_LINEAR_TOGGLE 0xc0u
#define PSRAM_KGD_ID 0x5du

#define PSRAM_MAX_SCK_HZ 133000000u
#define PSRAM_ALIGNMENT 8u
#define PSRAM_MIN_SPLIT_SIZE 32u
#define PSRAM_BLOCK_MAGIC 0x5053524du
#define PSRAM_BLOCK_NOT_PENDING 0u
#define PSRAM_BLOCK_PENDING_FREE 1u
#define PSRAM_BLOCK_REALLOC_RESERVED 2u
#define PSRAM_LOCK_TIMEOUT_TICKS pdMS_TO_TICKS(10u)
/* Frees taken under the mutex are queued on the intrusive pending list and
 * merged into the address-ordered free list in sorted batches of at most
 * this many blocks (or earlier, by the next malloc/stats call).  One batch
 * costs O(k log k) plus a single free-list pass instead of k passes: tearing
 * down the OPC UA nodestore (tens of thousands of frees) took minutes with
 * per-free insertion.  Queued blocks stay arena-used until merged. */
#define PSRAM_FREE_BATCH 64u

#if defined(RP2_BOARD_PSRAM_CS_PIN)
#define PSRAM_CS_PIN RP2_BOARD_PSRAM_CS_PIN
#endif

#if defined(RP2_BOARD_PSRAM_SIZE_BYTES)
#define PSRAM_BOARD_SIZE_LIMIT RP2_BOARD_PSRAM_SIZE_BYTES
#else
#define PSRAM_BOARD_SIZE_LIMIT 0u
#endif

typedef struct psram_block
{
    size_t size;
    size_t requested_size;
    struct psram_block *next;
    uint32_t magic;
    uint32_t free;
    uint32_t pending_free;
} psram_block_t;

static psram_block_t *g_free_list;
static psram_block_t *g_pending_free_list;
static size_t g_pending_free_count;
/* Sum of block->size over g_free_list, maintained on every split, link and
 * coalesce so hot paths never walk the list for accounting. */
static size_t g_free_bytes;
#if defined(PSRAM_ALLOCATOR_TEST_HOOKS)
#include <assert.h>
static size_t g_walk_steps;
#define PSRAM_COUNT_WALK_STEP() (++g_walk_steps)
#else
#define PSRAM_COUNT_WALK_STEP() ((void)0)
#endif
#if defined(PSRAM_ALLOCATOR_TEST_HOOKS)
static uintptr_t g_psram_base = PSRAM_ALLOCATOR_BASE_ADDR;
#else
#define g_psram_base PSRAM_ALLOCATOR_BASE_ADDR
#endif
static size_t g_psram_total_size;
static bool g_psram_ready;
static bool g_psram_mutex_initialized;
static StaticSemaphore_t g_psram_mutex_storage;
static SemaphoreHandle_t g_psram_mutex;
static psram_allocator_stats_t g_stats;

static bool psram_is_interrupt_context(void);

static void psram_counter_increment(uint64_t *value, uint64_t *wrap_count)
{
    if (*value == UINT64_MAX)
    {
        *value = 0u;
        if (*wrap_count != UINT64_MAX)
        {
            ++*wrap_count;
        }
        return;
    }
    ++*value;
}

static uint64_t psram_uptime_ms(void)
{
    const TickType_t ticks = psram_is_interrupt_context()
                                 ? xTaskGetTickCountFromISR()
                                 : xTaskGetTickCount();
    return ((uint64_t)ticks * 1000u) / configTICK_RATE_HZ;
}

static void psram_record_failure(psram_allocator_failure_reason_t reason,
                                 size_t requested,
                                 bool allocation_failed)
{
    const bool interrupt_context = psram_is_interrupt_context();
    UBaseType_t interrupt_mask = 0u;
    if (interrupt_context)
    {
        interrupt_mask = taskENTER_CRITICAL_FROM_ISR();
    }
    else
    {
        taskENTER_CRITICAL();
    }

    if (allocation_failed)
    {
        psram_counter_increment(&g_stats.failed_allocations,
                                &g_stats.failed_allocations_wrap_count);
    }
    if (reason == PSRAM_ALLOCATOR_FAILURE_LOCK_TIMEOUT)
    {
        psram_counter_increment(&g_stats.lock_timeouts, &g_stats.lock_timeouts_wrap_count);
    }
    else if (reason == PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT)
    {
        psram_counter_increment(&g_stats.invalid_context_failures,
                                &g_stats.invalid_context_failures_wrap_count);
    }
    g_stats.last_failed_requested_bytes = requested;
    g_stats.last_failure_reason = reason;
    g_stats.last_failure_uptime_ms = psram_uptime_ms();
    g_stats.last_failure_timestamp_valid = false;
    g_stats.last_failure_timestamp_unix_us = 0u;

    if (interrupt_context)
    {
        taskEXIT_CRITICAL_FROM_ISR(interrupt_mask);
    }
    else
    {
        taskEXIT_CRITICAL();
    }
}

static bool psram_is_interrupt_context(void)
{
    return xPortIsInsideInterrupt() != pdFALSE;
}

static bool psram_lock(size_t requested, bool allocation_failed)
{
    if (!g_psram_mutex_initialized || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING)
    {
        return true;
    }
    if (xSemaphoreTake(g_psram_mutex, PSRAM_LOCK_TIMEOUT_TICKS) == pdTRUE)
    {
        return true;
    }
    psram_record_failure(PSRAM_ALLOCATOR_FAILURE_LOCK_TIMEOUT,
                         requested,
                         allocation_failed);
    return false;
}

static void psram_unlock(void)
{
    if (g_psram_mutex_initialized && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
    {
        (void)xSemaphoreGive(g_psram_mutex);
    }
}

static size_t psram_align_up(size_t value)
{
    return (value + (PSRAM_ALIGNMENT - 1u)) & ~(size_t)(PSRAM_ALIGNMENT - 1u);
}

static bool psram_ptr_is_in_range(const void *ptr)
{
    const uintptr_t address = (uintptr_t)ptr;
    return g_psram_total_size > 0u &&
           address >= g_psram_base + sizeof(psram_block_t) &&
           address < (g_psram_base + g_psram_total_size);
}

#if !defined(PSRAM_ALLOCATOR_TEST_HOOKS)
static void __no_inline_not_in_flash_func(psram_qmi_wait_busy)(void)
{
    while ((qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS) != 0u)
    {
        tight_loop_contents();
    }
}

static void __no_inline_not_in_flash_func(psram_direct_end)(void)
{
    qmi_hw->direct_csr &= ~(QMI_DIRECT_CSR_ASSERT_CS1N_BITS | QMI_DIRECT_CSR_EN_BITS);
}

static size_t __no_inline_not_in_flash_func(psram_detect_size)(uint8_t *out_kgd, uint8_t *out_eid)
{
    uint8_t kgd = 0u;
    uint8_t eid = 0u;
    uint32_t intr_stash = save_and_disable_interrupts();

    qmi_hw->direct_csr = (30u << QMI_DIRECT_CSR_CLKDIV_LSB) | QMI_DIRECT_CSR_EN_BITS;
    psram_qmi_wait_busy();

    qmi_hw->direct_csr |= QMI_DIRECT_CSR_ASSERT_CS1N_BITS;
    qmi_hw->direct_tx = QMI_DIRECT_TX_OE_BITS |
                        (QMI_DIRECT_TX_IWIDTH_VALUE_Q << QMI_DIRECT_TX_IWIDTH_LSB) |
                        PSRAM_CMD_QUAD_END;
    psram_qmi_wait_busy();
    (void)qmi_hw->direct_rx;
    qmi_hw->direct_csr &= ~QMI_DIRECT_CSR_ASSERT_CS1N_BITS;

    qmi_hw->direct_csr |= QMI_DIRECT_CSR_ASSERT_CS1N_BITS;
    for (size_t i = 0; i < 7u; ++i)
    {
        qmi_hw->direct_tx = (i == 0u) ? PSRAM_CMD_READ_ID : PSRAM_CMD_NOOP;

        while ((qmi_hw->direct_csr & QMI_DIRECT_CSR_TXEMPTY_BITS) == 0u)
        {
            tight_loop_contents();
        }
        psram_qmi_wait_busy();

        if (i == 5u)
        {
            kgd = (uint8_t)qmi_hw->direct_rx;
        }
        else if (i == 6u)
        {
            eid = (uint8_t)qmi_hw->direct_rx;
        }
        else
        {
            (void)qmi_hw->direct_rx;
        }
    }

    psram_direct_end();
    restore_interrupts(intr_stash);

    if (out_kgd != NULL)
    {
        *out_kgd = kgd;
    }
    if (out_eid != NULL)
    {
        *out_eid = eid;
    }

    if (kgd != PSRAM_KGD_ID)
    {
        return 0u;
    }

    size_t psram_size = 1024u * 1024u;
    const uint8_t size_id = (uint8_t)(eid >> 5u);
    if (eid == 0x26u || size_id == 2u)
    {
        psram_size *= 8u;
    }
    else if (size_id == 1u)
    {
        psram_size *= 4u;
    }
    else if (size_id == 0u)
    {
        psram_size *= 1u;
    }
    else
    {
        psram_size = 0u;
    }

    if (PSRAM_BOARD_SIZE_LIMIT != 0u && psram_size > PSRAM_BOARD_SIZE_LIMIT)
    {
        psram_size = PSRAM_BOARD_SIZE_LIMIT;
    }

    return psram_size;
}

static void __no_inline_not_in_flash_func(psram_configure_timing)(void)
{
    const uint32_t clock_hz = clock_get_hz(clk_sys);
    uint32_t clock_divider = (clock_hz + PSRAM_MAX_SCK_HZ - 1u) / PSRAM_MAX_SCK_HZ;
    if (clock_divider == 1u && clock_hz > 100000000u)
    {
        clock_divider = 2u;
    }

    uint32_t rxdelay = clock_divider;
    if ((clock_hz / clock_divider) > 100000000u)
    {
        rxdelay += 1u;
    }

    const uint32_t clock_period_fs = (uint32_t)(1000000000000000ull / clock_hz);
    const uint32_t max_select = (125u * 1000000u) / clock_period_fs;
    const uint32_t min_deselect =
        ((18u * 1000000u) + (clock_period_fs - 1u)) / clock_period_fs -
        ((clock_divider + 1u) / 2u);

    qmi_hw->m[1].timing =
        (QMI_M1_TIMING_PAGEBREAK_VALUE_1024 << QMI_M1_TIMING_PAGEBREAK_LSB) |
        (1u << QMI_M1_TIMING_COOLDOWN_LSB) |
        (rxdelay << QMI_M1_TIMING_RXDELAY_LSB) |
        (max_select << QMI_M1_TIMING_MAX_SELECT_LSB) |
        (min_deselect << QMI_M1_TIMING_MIN_DESELECT_LSB) |
        (clock_divider << QMI_M1_TIMING_CLKDIV_LSB);
}

static size_t __no_inline_not_in_flash_func(psram_setup)(uint32_t psram_cs_pin,
                                                         uint8_t *out_kgd,
                                                         uint8_t *out_eid)
{
    gpio_set_function(psram_cs_pin, GPIO_FUNC_XIP_CS1);

    const size_t psram_size = psram_detect_size(out_kgd, out_eid);
    if (psram_size == 0u)
    {
        return 0u;
    }

    uint32_t intr_stash = save_and_disable_interrupts();
    qmi_hw->direct_csr = (30u << QMI_DIRECT_CSR_CLKDIV_LSB) | QMI_DIRECT_CSR_EN_BITS;
    psram_qmi_wait_busy();

    for (uint8_t i = 0u; i < 4u; ++i)
    {
        qmi_hw->direct_csr |= QMI_DIRECT_CSR_ASSERT_CS1N_BITS;
        if (i == 0u)
        {
            qmi_hw->direct_tx = PSRAM_CMD_RSTEN;
        }
        else if (i == 1u)
        {
            qmi_hw->direct_tx = PSRAM_CMD_RST;
        }
        else if (i == 2u)
        {
            qmi_hw->direct_tx = PSRAM_CMD_QUAD_ENABLE;
        }
        else
        {
            qmi_hw->direct_tx = PSRAM_CMD_LINEAR_TOGGLE;
        }

        psram_qmi_wait_busy();
        qmi_hw->direct_csr &= ~QMI_DIRECT_CSR_ASSERT_CS1N_BITS;
        for (size_t j = 0u; j < 20u; ++j)
        {
            __asm volatile("nop");
        }
        (void)qmi_hw->direct_rx;
    }

    psram_direct_end();

    psram_configure_timing();

    qmi_hw->m[1].rfmt =
        (QMI_M1_RFMT_PREFIX_WIDTH_VALUE_Q << QMI_M1_RFMT_PREFIX_WIDTH_LSB) |
        (QMI_M1_RFMT_ADDR_WIDTH_VALUE_Q << QMI_M1_RFMT_ADDR_WIDTH_LSB) |
        (QMI_M1_RFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M1_RFMT_SUFFIX_WIDTH_LSB) |
        (QMI_M1_RFMT_DUMMY_WIDTH_VALUE_Q << QMI_M1_RFMT_DUMMY_WIDTH_LSB) |
        (QMI_M1_RFMT_DUMMY_LEN_VALUE_24 << QMI_M1_RFMT_DUMMY_LEN_LSB) |
        (QMI_M1_RFMT_DATA_WIDTH_VALUE_Q << QMI_M1_RFMT_DATA_WIDTH_LSB) |
        (QMI_M1_RFMT_PREFIX_LEN_VALUE_8 << QMI_M1_RFMT_PREFIX_LEN_LSB) |
        (QMI_M1_RFMT_SUFFIX_LEN_VALUE_NONE << QMI_M1_RFMT_SUFFIX_LEN_LSB);
    qmi_hw->m[1].rcmd = PSRAM_CMD_QUAD_READ;

    qmi_hw->m[1].wfmt =
        (QMI_M1_WFMT_PREFIX_WIDTH_VALUE_Q << QMI_M1_WFMT_PREFIX_WIDTH_LSB) |
        (QMI_M1_WFMT_ADDR_WIDTH_VALUE_Q << QMI_M1_WFMT_ADDR_WIDTH_LSB) |
        (QMI_M1_WFMT_SUFFIX_WIDTH_VALUE_Q << QMI_M1_WFMT_SUFFIX_WIDTH_LSB) |
        (QMI_M1_WFMT_DUMMY_WIDTH_VALUE_Q << QMI_M1_WFMT_DUMMY_WIDTH_LSB) |
        (QMI_M1_WFMT_DUMMY_LEN_VALUE_NONE << QMI_M1_WFMT_DUMMY_LEN_LSB) |
        (QMI_M1_WFMT_DATA_WIDTH_VALUE_Q << QMI_M1_WFMT_DATA_WIDTH_LSB) |
        (QMI_M1_WFMT_PREFIX_LEN_VALUE_8 << QMI_M1_WFMT_PREFIX_LEN_LSB) |
        (QMI_M1_WFMT_SUFFIX_LEN_VALUE_NONE << QMI_M1_WFMT_SUFFIX_LEN_LSB);
    qmi_hw->m[1].wcmd = PSRAM_CMD_QUAD_WRITE;

    xip_ctrl_hw->ctrl |= XIP_CTRL_WRITABLE_M1_BITS;
    restore_interrupts(intr_stash);

    return psram_size;
}
#endif

static void psram_heap_reset(size_t psram_size)
{
    g_free_list = (psram_block_t *)g_psram_base;
    g_free_list->size = psram_size - sizeof(psram_block_t);
    g_free_list->requested_size = 0u;
    g_free_list->next = NULL;
    g_free_list->magic = PSRAM_BLOCK_MAGIC;
    g_free_list->free = 1u;
    g_free_list->pending_free = 0u;
    g_pending_free_list = NULL;
    g_pending_free_count = 0u;
    g_free_bytes = g_free_list->size;
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.compiled = true;
    g_stats.ready = true;
    g_stats.total_bytes = psram_size;
}

static size_t psram_free_size_locked(void)
{
#if defined(PSRAM_ALLOCATOR_TEST_HOOKS)
    size_t total = 0u;
    for (psram_block_t *block = g_free_list; block != NULL; block = block->next)
    {
        total += block->size;
    }
    assert(total == g_free_bytes);
#endif
    return g_free_bytes;
}

/* Link @p block between @p prev and @p cur (prev < block < cur, both may be
 * NULL) and coalesce with either neighbour.  Returns the free block that now
 * contains @p block, so a sorted batch can continue from it. */
static psram_block_t *psram_link_free_block(psram_block_t *prev,
                                            psram_block_t *cur,
                                            psram_block_t *block)
{
    block->free = 1u;
    block->pending_free = 0u;
    block->requested_size = 0u;
    block->next = cur;
    g_free_bytes += block->size;
    if (prev == NULL)
    {
        g_free_list = block;
    }
    else
    {
        prev->next = block;
    }
    if (block->next != NULL &&
        ((uint8_t *)(block + 1) + block->size) == (uint8_t *)block->next)
    {
        block->size += sizeof(psram_block_t) + block->next->size;
        block->next = block->next->next;
        g_free_bytes += sizeof(psram_block_t);
    }
    if (prev != NULL && ((uint8_t *)(prev + 1) + prev->size) == (uint8_t *)block)
    {
        prev->size += sizeof(psram_block_t) + block->size;
        prev->next = block->next;
        g_free_bytes += sizeof(psram_block_t);
        return prev;
    }
    return block;
}

/* Stable merge sort of an intrusive singly linked list by address. */
static psram_block_t *psram_sort_by_address(psram_block_t *list)
{
    if (list == NULL || list->next == NULL)
    {
        return list;
    }
    psram_block_t *slow = list;
    psram_block_t *fast = list->next;
    while (fast != NULL && fast->next != NULL)
    {
        slow = slow->next;
        fast = fast->next->next;
    }
    psram_block_t *second = slow->next;
    slow->next = NULL;
    psram_block_t *a = psram_sort_by_address(list);
    psram_block_t *b = psram_sort_by_address(second);
    psram_block_t head = {0};
    psram_block_t *tail = &head;
    while (a != NULL && b != NULL)
    {
        if (a < b)
        {
            tail->next = a;
            a = a->next;
        }
        else
        {
            tail->next = b;
            b = b->next;
        }
        tail = tail->next;
    }
    tail->next = (a != NULL) ? a : b;
    return head.next;
}

static void psram_drain_pending_frees(void)
{
    psram_block_t *pending = NULL;

    /* Pending blocks come from timed-out psram_free() calls (enqueued while
     * another task owned the mutex) and from batched locked frees.  Detach
     * the intrusive list atomically, then merge it, sorted, in one pass over
     * the free list while still holding the allocator mutex. */
    taskENTER_CRITICAL();
    pending = g_pending_free_list;
    g_pending_free_list = NULL;
    g_pending_free_count = 0u;
    taskEXIT_CRITICAL();

    pending = psram_sort_by_address(pending);
    psram_block_t *prev = NULL;
    psram_block_t *cur = g_free_list;
    while (pending != NULL)
    {
        psram_block_t *block = pending;
        pending = block->next;
        while (cur != NULL && cur < block)
        {
            PSRAM_COUNT_WALK_STEP();
            prev = cur;
            cur = cur->next;
        }
        prev = psram_link_free_block(prev, cur, block);
        cur = prev->next;
    }
}

#if !defined(PSRAM_ALLOCATOR_TEST_HOOKS)
static bool psram_probe_words(uintptr_t address, size_t word_count)
{
    volatile uint32_t *words = (volatile uint32_t *)address;
    static const uint32_t patterns[] = {
        0x00000000u,
        0xffffffffu,
        0xa5a5a5a5u,
        0x5a5a5a5au,
        0x12345678u,
        0x87654321u,
    };

    for (size_t pattern_index = 0u;
         pattern_index < (sizeof(patterns) / sizeof(patterns[0]));
         ++pattern_index)
    {
        const uint32_t pattern = patterns[pattern_index];
        for (size_t i = 0u; i < word_count; ++i)
        {
            words[i] = pattern ^ (uint32_t)(address + (i * sizeof(uint32_t)));
        }

        for (size_t i = 0u; i < word_count; ++i)
        {
            const uint32_t expected = pattern ^ (uint32_t)(address + (i * sizeof(uint32_t)));
            if (words[i] != expected)
            {
                return false;
            }
        }
    }

    return true;
}

static bool psram_probe_mapped_memory(size_t psram_size)
{
    const size_t probe_bytes = 64u;
    const size_t word_count = probe_bytes / sizeof(uint32_t);
    const uintptr_t base = g_psram_base;
    const uintptr_t middle = base + ((psram_size / 2u) & ~(uintptr_t)(probe_bytes - 1u));
    const uintptr_t end = base + psram_size - probe_bytes;

    return psram_size >= (probe_bytes * 3u) &&
           psram_probe_words(base, word_count) &&
           psram_probe_words(middle, word_count) &&
           psram_probe_words(end, word_count);
}
#endif

bool psram_allocator_init(void)
{
    if (g_psram_ready)
    {
        return true;
    }

#if defined(PSRAM_ALLOCATOR_TEST_HOOKS)
    return false;
#elif defined(PSRAM_CS_PIN)
    /* Hardware probing changes the QMI mapping. Only boot may probe.
     * A failed probe must not be repeated by each lazy allocation. */
    static bool attempted;
    if (attempted)
        return false;
    attempted = true;
    if (!g_psram_mutex_initialized)
    {
        g_psram_mutex = xSemaphoreCreateMutexStatic(&g_psram_mutex_storage);
        if (g_psram_mutex == NULL)
        {
            return false;
        }
        g_psram_mutex_initialized = true;
    }
    uint8_t kgd = 0u;
    uint8_t eid = 0u;
    const size_t psram_size = psram_setup(PSRAM_CS_PIN, &kgd, &eid);
    if (psram_size <= sizeof(psram_block_t))
    {
        printf("[PSRAM]\t\tinit failed cs=%u id=0x%02x eid=0x%02x\n",
               (unsigned)PSRAM_CS_PIN,
               (unsigned)kgd,
               (unsigned)eid);
        g_psram_total_size = 0u;
        g_psram_ready = false;
        g_stats.compiled = true;
        g_stats.ready = false;
        return false;
    }

    if (!psram_probe_mapped_memory(psram_size))
    {
        printf("[PSRAM]\t\tself-test failed cs=%u id=0x%02x eid=0x%02x size=%u\n",
               (unsigned)PSRAM_CS_PIN,
               (unsigned)kgd,
               (unsigned)eid,
               (unsigned)psram_size);
        g_psram_total_size = 0u;
        g_psram_ready = false;
        g_stats.compiled = true;
        g_stats.ready = false;
        return false;
    }

    g_psram_total_size = psram_size;
    psram_heap_reset(psram_size);
    g_psram_ready = true;

    printf("[PSRAM]\t\tinit ok cs=%u id=0x%02x eid=0x%02x size=%u base=0x%08x self-test=ok\n",
           (unsigned)PSRAM_CS_PIN,
           (unsigned)kgd,
           (unsigned)eid,
           (unsigned)g_psram_total_size,
           (unsigned)g_psram_base);
    return true;
#else
    printf("[PSRAM]\t\tdisabled: no board PSRAM CS pin\n");
    g_stats.compiled = false;
    g_stats.ready = false;
    return false;
#endif
}

#if defined(PSRAM_ALLOCATOR_TEST_HOOKS)
bool psram_allocator_test_init(void *arena, size_t arena_size)
{
    if (arena == NULL || arena_size <= sizeof(psram_block_t) ||
        ((uintptr_t)arena & (PSRAM_ALIGNMENT - 1u)) != 0u)
    {
        return false;
    }

    g_psram_ready = false;
    g_psram_base = (uintptr_t)arena;
    g_psram_total_size = arena_size;
    g_pending_free_list = NULL;
    g_pending_free_count = 0u;
    g_walk_steps = 0u;
    g_psram_mutex = xSemaphoreCreateMutexStatic(&g_psram_mutex_storage);
    g_psram_mutex_initialized = g_psram_mutex != NULL;
    if (!g_psram_mutex_initialized)
    {
        g_psram_total_size = 0u;
        return false;
    }
    psram_heap_reset(arena_size);
    g_psram_ready = true;
    return true;
}
#endif

#if defined(PSRAM_ALLOCATOR_TEST_HOOKS)
size_t psram_allocator_test_walk_steps(void)
{
    return g_walk_steps;
}
#endif

bool psram_allocator_is_ready(void)
{
    return g_psram_ready;
}

bool psram_allocator_self_test(void)
{
    if (!g_psram_ready && !psram_allocator_init())
    {
        return false;
    }

    enum
    {
        TEST_SIZE = 512
    };

    uint8_t *buffer = (uint8_t *)psram_malloc(TEST_SIZE);
    if (buffer == NULL)
    {
        return false;
    }

    for (size_t i = 0u; i < TEST_SIZE; ++i)
    {
        buffer[i] = (uint8_t)(0xa5u ^ (uint8_t)i);
    }

    bool ok = true;
    for (size_t i = 0u; i < TEST_SIZE; ++i)
    {
        if (buffer[i] != (uint8_t)(0xa5u ^ (uint8_t)i))
        {
            ok = false;
            break;
        }
    }

    psram_free(buffer);
    return ok;
}

static void *psram_malloc_internal(size_t size, size_t replacing_requested_bytes)
{
    if (psram_is_interrupt_context())
    {
#ifndef NDEBUG
        configASSERT(!psram_is_interrupt_context());
#endif
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, size, true);
        return NULL;
    }

    if (!g_psram_ready && !psram_allocator_init())
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_OUT_OF_MEMORY, size, true);
        return NULL;
    }

    if (size == 0u)
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_OUT_OF_MEMORY, size, true);
        return NULL;
    }

    if (size > (SIZE_MAX - (PSRAM_ALIGNMENT - 1u)))
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_SIZE_OVERFLOW, size, true);
        return NULL;
    }

    const size_t aligned_size = psram_align_up(size);
    if (!psram_lock(size, true))
    {
        return NULL;
    }
    psram_drain_pending_frees();

    psram_block_t *prev = NULL;
    psram_block_t *block = g_free_list;
    while (block != NULL)
    {
        PSRAM_COUNT_WALK_STEP();
        if (block->free != 0u && block->size >= aligned_size)
        {
            const size_t remaining = block->size - aligned_size;
            g_free_bytes -= block->size;
            if (remaining >= (sizeof(psram_block_t) + PSRAM_MIN_SPLIT_SIZE))
            {
                psram_block_t *next =
                    (psram_block_t *)((uint8_t *)(block + 1) + aligned_size);
                next->size = remaining - sizeof(psram_block_t);
                next->requested_size = 0u;
                next->next = block->next;
                next->magic = PSRAM_BLOCK_MAGIC;
                next->free = 1u;
                next->pending_free = 0u;
                block->size = aligned_size;
                block->next = next;
                g_free_bytes += next->size;
            }

            if (prev == NULL)
            {
                g_free_list = block->next;
            }
            else
            {
                prev->next = block->next;
            }

            block->next = NULL;
            block->free = 0u;
            block->pending_free = 0u;
            block->requested_size = size;
            g_stats.requested_bytes_in_use += size;
            if (g_stats.requested_bytes_in_use >= replacing_requested_bytes)
            {
                g_stats.requested_bytes_in_use -= replacing_requested_bytes;
            }
            if (g_stats.requested_bytes_in_use > g_stats.peak_requested_bytes_in_use)
            {
                g_stats.peak_requested_bytes_in_use = g_stats.requested_bytes_in_use;
            }
            const size_t used = g_psram_total_size - g_free_bytes;
            g_stats.used_bytes = used;
            if (used > g_stats.peak_used_bytes)
            {
                g_stats.peak_used_bytes = used;
            }
            psram_counter_increment(&g_stats.successful_allocations,
                                    &g_stats.successful_allocations_wrap_count);
            psram_unlock();
            return (void *)(block + 1);
        }

        prev = block;
        block = block->next;
    }

    psram_record_failure(PSRAM_ALLOCATOR_FAILURE_OUT_OF_MEMORY, size, true);
    psram_unlock();
    return NULL;
}

void *psram_malloc(size_t size)
{
    return psram_malloc_internal(size, 0u);
}

void *psram_calloc(size_t count, size_t size)
{
    if (psram_is_interrupt_context())
    {
#ifndef NDEBUG
        configASSERT(!psram_is_interrupt_context());
#endif
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT,
                             count == 0u || size == 0u
                                 ? 0u
                                 : (size <= (SIZE_MAX / count)
                                        ? count * size
                                        : SIZE_MAX),
                             true);
        return NULL;
    }
    if (count == 0u || size == 0u || size > (SIZE_MAX / count))
    {
        const bool overflow =
            count != 0u && size != 0u && size > (SIZE_MAX / count);
        psram_record_failure(overflow ? PSRAM_ALLOCATOR_FAILURE_SIZE_OVERFLOW
                                      : PSRAM_ALLOCATOR_FAILURE_OUT_OF_MEMORY,
                             overflow ? SIZE_MAX : 0u,
                             true);
        return NULL;
    }

    const size_t total_size = count * size;
    void *ptr = psram_malloc(total_size);
    if (ptr != NULL)
    {
        memset(ptr, 0, total_size);
    }
    return ptr;
}

static void psram_free_internal(void *ptr,
                                bool count_public_operation,
                                bool adjust_requested_bytes,
                                bool realloc_reserved)
{
    if (ptr == NULL)
    {
        return;
    }

    if (!psram_ptr_is_in_range(ptr))
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, 0u, false);
        return;
    }

    if (psram_is_interrupt_context())
    {
#ifndef NDEBUG
        configASSERT(!psram_is_interrupt_context());
#endif
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, 0u, false);
        return;
    }

    psram_block_t *block = ((psram_block_t *)ptr) - 1;
    const uint32_t expected_pending = realloc_reserved
                                          ? PSRAM_BLOCK_REALLOC_RESERVED
                                          : PSRAM_BLOCK_NOT_PENDING;
    if (!psram_lock(0u, false))
    {
        bool invalid_block = false;
        /* Void compatibility API: transfer ownership to the bounded,
         * intrusive pending list.  The block remains arena-used until a
         * subsequent locked operation drains it. */
        taskENTER_CRITICAL();
        if (block->magic == PSRAM_BLOCK_MAGIC &&
            block->free == 0u &&
            block->pending_free == expected_pending)
        {
            if (adjust_requested_bytes &&
                g_stats.requested_bytes_in_use >= block->requested_size)
            {
                g_stats.requested_bytes_in_use -= block->requested_size;
            }
            block->pending_free = PSRAM_BLOCK_PENDING_FREE;
            block->next = g_pending_free_list;
            g_pending_free_list = block;
            ++g_pending_free_count;
            if (count_public_operation)
            {
                psram_counter_increment(&g_stats.successful_frees,
                                        &g_stats.successful_frees_wrap_count);
            }
        }
        else
        {
            invalid_block = true;
        }
        taskEXIT_CRITICAL();
        if (invalid_block)
        {
            psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT,
                                 0u,
                                 false);
        }
        return;
    }

    bool valid_block = false;
    taskENTER_CRITICAL();
    if (block->magic == PSRAM_BLOCK_MAGIC &&
        block->free == 0u &&
        block->pending_free == expected_pending)
    {
        block->pending_free = PSRAM_BLOCK_PENDING_FREE;
        valid_block = true;
    }
    taskEXIT_CRITICAL();
    if (!valid_block)
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, 0u, false);
        psram_unlock();
        return;
    }

    if (adjust_requested_bytes &&
        g_stats.requested_bytes_in_use >= block->requested_size)
    {
        g_stats.requested_bytes_in_use -= block->requested_size;
    }
    bool drain = false;
    taskENTER_CRITICAL();
    block->next = g_pending_free_list;
    g_pending_free_list = block;
    drain = ++g_pending_free_count >= PSRAM_FREE_BATCH;
    taskEXIT_CRITICAL();
    if (drain)
    {
        psram_drain_pending_frees();
    }
    if (count_public_operation)
    {
        psram_counter_increment(&g_stats.successful_frees,
                                &g_stats.successful_frees_wrap_count);
    }
    g_stats.used_bytes = g_psram_total_size - g_free_bytes;
    psram_unlock();
}

void psram_free(void *ptr)
{
    psram_free_internal(ptr, true, true, false);
}

void *psram_realloc(void *ptr, size_t size)
{
    if (ptr == NULL)
    {
        return psram_malloc(size);
    }

    if (size == 0u)
    {
        psram_free(ptr);
        return NULL;
    }

    if (!psram_ptr_is_in_range(ptr))
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, size, true);
        return NULL;
    }

    if (psram_is_interrupt_context())
    {
#ifndef NDEBUG
        configASSERT(!psram_is_interrupt_context());
#endif
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, size, true);
        return NULL;
    }

    psram_block_t *block = ((psram_block_t *)ptr) - 1;
    if (!psram_lock(size, true))
    {
        return NULL;
    }
    bool valid_block = false;
    taskENTER_CRITICAL();
    if (block->magic == PSRAM_BLOCK_MAGIC &&
        block->free == 0u &&
        block->pending_free == PSRAM_BLOCK_NOT_PENDING)
    {
        block->pending_free = PSRAM_BLOCK_REALLOC_RESERVED;
        valid_block = true;
    }
    taskEXIT_CRITICAL();
    if (!valid_block)
    {
        psram_record_failure(PSRAM_ALLOCATOR_FAILURE_INVALID_CONTEXT, size, true);
        psram_unlock();
        return NULL;
    }

    if (block->size >= size)
    {
        if (size >= block->requested_size)
        {
            g_stats.requested_bytes_in_use += size - block->requested_size;
        }
        else
        {
            g_stats.requested_bytes_in_use -= block->requested_size - size;
        }
        block->requested_size = size;
        if (g_stats.requested_bytes_in_use > g_stats.peak_requested_bytes_in_use)
        {
            g_stats.peak_requested_bytes_in_use = g_stats.requested_bytes_in_use;
        }
        psram_counter_increment(&g_stats.successful_allocations,
                                &g_stats.successful_allocations_wrap_count);
        taskENTER_CRITICAL();
        block->pending_free = PSRAM_BLOCK_NOT_PENDING;
        taskEXIT_CRITICAL();
        psram_unlock();
        return ptr;
    }

    const size_t old_requested_size = block->requested_size;
    psram_unlock();

    void *new_ptr = psram_malloc_internal(size, old_requested_size);
    if (new_ptr == NULL)
    {
        taskENTER_CRITICAL();
        if (block->magic == PSRAM_BLOCK_MAGIC &&
            block->free == 0u &&
            block->pending_free == PSRAM_BLOCK_REALLOC_RESERVED)
        {
            block->pending_free = PSRAM_BLOCK_NOT_PENDING;
        }
        taskEXIT_CRITICAL();
        return NULL;
    }

    memcpy(new_ptr, ptr, old_requested_size);
    psram_free_internal(ptr, false, false, true);
    return new_ptr;
}

bool psram_contains_ptr(const void *ptr)
{
    return psram_ptr_is_in_range(ptr);
}

size_t psram_total_size(void)
{
    return g_psram_total_size;
}

size_t psram_free_size(void)
{
    if (!g_psram_ready || !psram_lock(0u, false))
    {
        return 0u;
    }
    psram_drain_pending_frees();
    const size_t total = psram_free_size_locked();
    psram_unlock();
    return total;
}

size_t psram_largest_free_block(void)
{
    size_t largest = 0u;
    if (!g_psram_ready || !psram_lock(0u, false))
    {
        return 0u;
    }
    psram_drain_pending_frees();
    for (psram_block_t *block = g_free_list; block != NULL; block = block->next)
    {
        if (block->size > largest)
        {
            largest = block->size;
        }
    }
    psram_unlock();
    return largest;
}

bool psram_allocator_get_stats(psram_allocator_stats_t *out_stats)
{
    if (out_stats == NULL)
    {
        return false;
    }
    if (!g_psram_ready)
    {
        taskENTER_CRITICAL();
        *out_stats = g_stats;
        taskEXIT_CRITICAL();
        return false;
    }
    if (!psram_lock(0u, false))
    {
        return false;
    }
    psram_drain_pending_frees();
    g_stats.total_bytes = g_psram_total_size;
    g_stats.free_bytes = psram_free_size_locked();
    g_stats.used_bytes = g_stats.total_bytes - g_stats.free_bytes;
    g_stats.largest_free_block_bytes = 0u;
    for (psram_block_t *block = g_free_list; block != NULL; block = block->next)
    {
        if (block->size > g_stats.largest_free_block_bytes)
        {
            g_stats.largest_free_block_bytes = block->size;
        }
    }
    taskENTER_CRITICAL();
    *out_stats = g_stats;
    taskEXIT_CRITICAL();
    psram_unlock();
    return true;
}
