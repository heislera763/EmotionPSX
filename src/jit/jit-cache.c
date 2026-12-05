/*
 * jit-cache.c - Clean-room code cache, multi-range SMC tracking, and direct linking
 */
#include "jit.h"
#include "jit-publish.h"
#include "store-window.h"
#include <malloc.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 *  Global JIT Storage
 * ================================================================ */
uint32_t *code_buffer;
uint32_t *code_ptr;
BlockEntry *block_node_pool;
uint32_t block_node_pool_idx;
uint32_t blocks_compiled;
int jit_flush_pending;
int jit_inline_scratchpad;

jit_l2_t *jit_l1_ram[JIT_L1_RAM_PAGES];
jit_l2_t *jit_l1_bios[JIT_L1_BIOS_PAGES];
uint8_t jit_page_gen[JIT_L1_RAM_PAGES];
JitHTEntry jit_ht[JIT_HT_SIZE];

uint8_t jit_ram_code_words[PSX_RAM_SIZE / sizeof(uint32_t)];
static uint16_t store_window_watched_words[JIT_L1_RAM_PAGES];
static unsigned jit_max_guest_block_bytes;
static unsigned wrapped_ram_blocks;


/* ================================================================
 *  Speculative Base-Slot Deoptimization Registry
 * ================================================================ */
enum { JIT_DEOPT_MAX = 128 };
uint32_t jit_deopt_pc;
static uint32_t deopt_table[JIT_DEOPT_MAX];
static unsigned deopt_count;

void jit_clear_deopts(void)
{
    deopt_count = 0;
    jit_deopt_pc = 0;
}

int jit_is_deopted(uint32_t psx_pc)
{
    for (unsigned i = 0; i < deopt_count; ++i)
        if (deopt_table[i] == psx_pc)
            return 1;
    return 0;
}

void jit_mark_deopted(uint32_t psx_pc)
{
    if (jit_is_deopted(psx_pc))
        return;
    if (deopt_count < JIT_DEOPT_MAX)
        deopt_table[deopt_count++] = psx_pc;
    else
        deopt_table[psx_pc & (JIT_DEOPT_MAX - 1u)] = psx_pc;
}

/* Secondary-range tracking for multi-block traces and inlined leaf callees */
enum { JIT_MULTI_RANGE_MAX = 4096 };
static uint16_t multi_range_pool[JIT_MULTI_RANGE_MAX];
static uint32_t multi_range_count;

/* ================================================================
 *  Direct-Link Back-Patching Table (indexed by target PC bucket)
 * ================================================================ */
enum { PATCH_BUCKETS = 1024 };

typedef struct {
    uint32_t *site_word;
    uint32_t  target_psx_pc;
} JitPatchSite;

static JitPatchSite patch_sites[PATCH_SITE_MAX];
static uint16_t patch_heads[PATCH_BUCKETS];
static uint16_t patch_next[PATCH_SITE_MAX];
static uint16_t patch_free_head;
static unsigned patch_used_count;

static inline unsigned patch_bucket(uint32_t pc)
{
    return ((pc >> 12) ^ (pc >> 2)) & (PATCH_BUCKETS - 1u);
}

void jit_reset_pending_links(void)
{
    memset(patch_heads, 0, sizeof patch_heads);
    patch_free_head = 0;
    patch_used_count = 0;
}

void jit_reset_poll_state(void)
{
}

void jit_emit_direct_link(uint32_t target_psx_pc)
{
    uint32_t *native = lookup_block_native(target_psx_pc);
    if (native) {
        *code_ptr++ = ee_j((uintptr_t)native);
        *code_ptr++ = ee_nop();
        return;
    }

    unsigned id = 0;
    if (patch_free_head) {
        id = patch_free_head;
        patch_free_head = patch_next[id - 1];
    } else if (patch_used_count < PATCH_SITE_MAX) {
        id = ++patch_used_count;
    }

    if (id) {
        unsigned b = patch_bucket(target_psx_pc);
        patch_sites[id - 1].site_word = code_ptr;
        patch_sites[id - 1].target_psx_pc = target_psx_pc;
        patch_next[id - 1] = patch_heads[b];
        patch_heads[b] = (uint16_t)id;
    }

    *code_ptr++ = ee_j((uintptr_t)jit_abort_trampoline_addr);
    *code_ptr++ = ee_nop();
}

void jit_apply_pending_patches(uint32_t target_psx_pc, uint32_t *native_addr)
{
    uint16_t *link = &patch_heads[patch_bucket(target_psx_pc)];
    uint32_t jmp = ee_j((uintptr_t)native_addr);
    while (*link) {
        unsigned id = *link;
        JitPatchSite *ps = &patch_sites[id - 1];
        if (ps->target_psx_pc == target_psx_pc) {
            *link = patch_next[id - 1];
            patch_next[id - 1] = patch_free_head;
            patch_free_head = (uint16_t)id;
            *ps->site_word = jmp;
            jit_mark_code(ps->site_word, sizeof *ps->site_word);
        } else {
            link = &patch_next[id - 1];
        }
    }
}

/* ================================================================
 *  RAM Code Watching & Multi-Range SMC Invalidation
 * ================================================================ */
static unsigned ram_code_bytes(uint32_t pc, unsigned bytes)
{
    const unsigned phys = pc & 0x1FFFFFFFu;
    if (phys >= 4u * PSX_RAM_SIZE)
        return 0;
    const unsigned avail = 4u * PSX_RAM_SIZE - phys;
    return bytes < avail ? bytes : avail;
}

void jit_note_ram_code(unsigned pc, unsigned bytes)
{
    bytes = ram_code_bytes(pc, bytes);
    if (!bytes)
        return;
    const unsigned start = pc & (PSX_RAM_SIZE - 1u);
    if (start + bytes > PSX_RAM_SIZE)
        ++wrapped_ram_blocks;
    for (unsigned off = 0; off < bytes; off += 4) {
        const unsigned word = ((start + off) & (PSX_RAM_SIZE - 1u)) >> 2;
        uint8_t *cnt = &jit_ram_code_words[word];
        const unsigned page = word / JIT_L2_ENTRIES;
        if (*cnt == 0) {
            if (++store_window_watched_words[page] == 1 && jit_store_window_active)
                store_window_set_writable(page, 0);
        }
        if (*cnt < UINT8_MAX)
            ++*cnt;
    }
    if (bytes > jit_max_guest_block_bytes)
        jit_max_guest_block_bytes = bytes;
}

static void forget_ram_range(uint32_t pc, unsigned bytes)
{
    bytes = ram_code_bytes(pc, bytes);
    if (!bytes)
        return;
    const unsigned start = pc & (PSX_RAM_SIZE - 1u);
    if (start + bytes > PSX_RAM_SIZE && wrapped_ram_blocks)
        --wrapped_ram_blocks;
    for (unsigned off = 0; off < bytes; off += 4) {
        const unsigned word = ((start + off) & (PSX_RAM_SIZE - 1u)) >> 2;
        uint8_t *cnt = &jit_ram_code_words[word];
        const unsigned page = word / JIT_L2_ENTRIES;
        if (*cnt && *cnt < UINT8_MAX) {
            --*cnt;
            if (*cnt == 0) {
                if (store_window_watched_words[page] && --store_window_watched_words[page] == 0 &&
                    jit_store_window_active)
                    store_window_set_writable(page, 1);
            }
        }
    }
}

void jit_retire_block(BlockEntry *block)
{
    if (!block || !block->native)
        return;
    uint32_t *entry = block->native;
    entry[0] = ee_j((uintptr_t)jit_abort_trampoline_addr);
    entry[1] = ee_nop();
    jit_mark_code(entry, 2 * sizeof *entry);
    jit_ht_remove(block->psx_pc);
    micro_cache_flush();
    for (unsigned i = 0; i < block->range_count; ++i)
        forget_ram_range(block->ranges[i].psx_pc, (unsigned)block->ranges[i].words * 4u);
    block->native = NULL;
}

static bool range_overlaps(uint32_t pc, unsigned words, unsigned start, unsigned end)
{
    unsigned bytes = ram_code_bytes(pc, words * 4u);
    if (!bytes)
        return false;
    unsigned rstart = pc & (PSX_RAM_SIZE - 1u);
    unsigned rend = rstart + bytes;
    if (rend <= PSX_RAM_SIZE)
        return rstart < end && rend > start;
    /* Range wraps across 2 MiB boundary */
    return (rstart < end) || ((rend - PSX_RAM_SIZE) > start);
}

static int retire_overlapping_primary(unsigned start, unsigned end)
{
    const unsigned before = start > jit_max_guest_block_bytes ? start - jit_max_guest_block_bytes : 0;
    int retired = 0;
    for (unsigned page = before >> 12; page < JIT_L1_RAM_PAGES && page <= (end - 1u) >> 12; ++page) {
        if (!jit_l1_ram[page])
            continue;
        BlockEntry **entries = *jit_l1_ram[page];
        for (unsigned word = 0; word < JIT_L2_ENTRIES; ++word) {
            const unsigned pc = (page << 12) + word * 4u;
            if (pc >= end)
                break;
            for (BlockEntry *b = entries[word]; b; b = b->next) {
                if (b->native && b->range_count > 0 &&
                    pc + ram_code_bytes(b->ranges[0].psx_pc, (unsigned)b->ranges[0].words * 4u) > start) {
                    jit_retire_block(b);
                    retired = 1;
                }
            }
        }
    }
    return retired;
}

void jit_invalidate_ram_range(unsigned start, unsigned bytes)
{
    if (!bytes || start >= PSX_RAM_SIZE)
        return;
    const unsigned end = start + (bytes < PSX_RAM_SIZE - start ? bytes : PSX_RAM_SIZE - start);
    unsigned any_code = 0;
    for (unsigned p = start >> 12; p <= (end - 1u) >> 12; ++p) {
        if (store_window_watched_words[p]) {
            any_code = 1;
            break;
        }
    }
    if (!any_code)
        return;
    int retired = retire_overlapping_primary(start, end);
    if (wrapped_ram_blocks && start < jit_max_guest_block_bytes)
        retired |= retire_overlapping_primary(PSX_RAM_SIZE + start, PSX_RAM_SIZE + end);

    /* Retire any multi-range trace/inlined block whose secondary ranges overlap */
    if (multi_range_count) {
        uint32_t keep = 0;
        for (uint32_t i = 0; i < multi_range_count; ++i) {
            BlockEntry *b = &block_node_pool[multi_range_pool[i]];
            if (!b->native)
                continue;
            bool hit = false;
            for (unsigned r = 1; r < b->range_count; ++r) {
                if (range_overlaps(b->ranges[r].psx_pc, b->ranges[r].words, start, end)) {
                    hit = true;
                    break;
                }
            }
            if (hit) {
                jit_retire_block(b);
                retired = 1;
            } else {
                multi_range_pool[keep++] = multi_range_pool[i];
            }
        }
        multi_range_count = keep;
    }

    if (retired)
        jit_sync_code();
}

void jit_smc_handler(uint32_t phys_addr)
{
    if (phys_addr >= PSX_RAM_SIZE || !jit_ram_code_words[phys_addr >> 2])
        return;
    jit_page_gen[phys_addr >> 12]++;
    jit_invalidate_ram_range(phys_addr & ~3u, 4);
}

/* ================================================================
 *  Guest Instruction Fetching
 * ================================================================ */
uint32_t *jit_fetch_code(uint32_t psx_pc, uint32_t edge_words[JIT_FETCH_WORDS])
{
    if ((psx_pc & 3u) || psx_fetch_bus_error(psx_pc))
        return NULL;

    uint32_t phys = psx_backing_address(psx_pc);
    if (phys < PSX_RAM_SIZE || (phys >= 0x1FC00000u && phys - 0x1FC00000u < PSX_BIOS_SIZE)) {
        const unsigned rem = phys < PSX_RAM_SIZE ? PSX_RAM_SIZE - phys
                                                 : PSX_BIOS_SIZE - (phys - 0x1FC00000u);
        if (rem >= JIT_FETCH_WORDS * sizeof(uint32_t)) {
            return phys < PSX_RAM_SIZE ? (uint32_t *)(psx_ram + phys)
                                       : (uint32_t *)(psx_bios + (phys - 0x1FC00000u));
        }
        for (unsigned i = 0; i < JIT_FETCH_WORDS; ++i)
            edge_words[i] = ReadWord(psx_pc + i * 4u);
        return edge_words;
    }

    /* Executable I/O windows (DMA and SPU registers) */
    if ((phys >= 0x1F801080u && phys < 0x1F801100u) ||
        (phys >= 0x1F801C00u && phys < 0x1F802000u)) {
        memset(edge_words, 0, sizeof(uint32_t) * JIT_FETCH_WORDS);
        for (unsigned i = 0; i < 64; ++i) {
            uint32_t addr = psx_pc + i * 4u;
            uint32_t a_phys = addr & 0x1FFFFFFFu;
            if (!((a_phys >= 0x1F801080u && a_phys < 0x1F801100u) ||
                  (a_phys >= 0x1F801C00u && a_phys < 0x1F802000u)))
                break;
            edge_words[i] = ReadWord(addr);
        }
        return edge_words;
    }

    return NULL;
}

uint32_t *get_psx_code_ptr(uint32_t psx_pc)
{
    static uint32_t edge_words[JIT_FETCH_WORDS];
    return jit_fetch_code(psx_pc, edge_words);
}

/* ================================================================
 *  Block Cache Insertion & Full Reset
 * ================================================================ */
BlockEntry *jit_cache_insert(uint32_t psx_pc, uint32_t *native,
                             const JitCodeRange *ranges, unsigned range_count)
{
    uint32_t phys = psx_backing_address(psx_pc);
    jit_l2_t **l1_table = NULL;
    uint32_t l1_idx = 0;

    if (phys < PSX_RAM_SIZE) {
        l1_table = jit_l1_ram;
        l1_idx = phys >> 12;
    } else if (phys >= 0x1FC00000u && phys < 0x1FC00000u + PSX_BIOS_SIZE) {
        l1_table = jit_l1_bios;
        l1_idx = (phys - 0x1FC00000u) >> 12;
    }
    if (!l1_table)
        return NULL;

    if (!l1_table[l1_idx]) {
        l1_table[l1_idx] = calloc(1, sizeof(jit_l2_t));
        if (!l1_table[l1_idx])
            return NULL;
    }

    uint32_t l2_idx = (phys >> 2) & (JIT_L2_ENTRIES - 1u);
    BlockEntry **head = &(*l1_table[l1_idx])[l2_idx];
    BlockEntry *be = find_block_alias(*head, psx_pc);
    if (be && be->native && be->native != native)
        jit_retire_block(be);
    if (!be) {
        if (block_node_pool_idx >= BLOCK_NODE_POOL_SIZE)
            return NULL;
        be = &block_node_pool[block_node_pool_idx++];
        memset(be, 0, sizeof *be);
        be->next = *head;
        *head = be;
    }

    be->psx_pc = psx_pc;
    be->native = native;
    be->page_gen = jit_get_page_gen(phys);
    if (range_count > JIT_MAX_RANGES)
        range_count = JIT_MAX_RANGES;
    be->range_count = (uint8_t)range_count;
    for (unsigned i = 0; i < range_count; ++i) {
        be->ranges[i] = ranges[i];
        be->ranges[i].page_gen = jit_get_page_gen(psx_backing_address(ranges[i].psx_pc));
        jit_note_ram_code(ranges[i].psx_pc, (unsigned)ranges[i].words * 4u);
    }
    if (range_count > 1 && multi_range_count < JIT_MULTI_RANGE_MAX) {
        uint32_t pool_id = (uint32_t)(be - block_node_pool);
        multi_range_pool[multi_range_count++] = (uint16_t)pool_id;
    }
    return be;
}

void Free_PageTable(void)
{
    jit_max_guest_block_bytes = 0;
    wrapped_ram_blocks = 0;
    multi_range_count = 0;
    memset(jit_ram_code_words, 0, sizeof jit_ram_code_words);
    memset(store_window_watched_words, 0, sizeof store_window_watched_words);
    if (jit_store_window_active)
        store_window_reset();
    for (unsigned i = 0; i < JIT_L1_RAM_PAGES; ++i) {
        free(jit_l1_ram[i]);
        jit_l1_ram[i] = NULL;
    }
    for (unsigned i = 0; i < JIT_L1_BIOS_PAGES; ++i) {
        free(jit_l1_bios[i]);
        jit_l1_bios[i] = NULL;
    }
}

void jit_flush_code_cache(void)
{
    code_ptr = code_buffer + JIT_BLOCK_START;
    jit_load_window_reset(code_buffer);
    Free_PageTable();
    memset(block_node_pool, 0, BLOCK_NODE_POOL_SIZE * sizeof(BlockEntry));
    block_node_pool_idx = 0;
    jit_reset_pending_links();
    blocks_compiled = 0;
    for (unsigned i = 0; i < JIT_HT_SIZE; ++i) {
        jit_ht[i].psx_pc[0] = jit_empty_tag(i);
        jit_ht[i].psx_pc[1] = jit_empty_tag(i);
        jit_ht[i].native[0] = NULL;
        jit_ht[i].native[1] = NULL;
    }
    micro_cache_flush();
    jit_clear_deopts();
    jit_flush_pending = 1;
}
