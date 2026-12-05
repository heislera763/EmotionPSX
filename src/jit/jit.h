/*
 * jit.h - EmotionPSX clean-room PS2-native Loop/Trace JIT
 */
#ifndef EMOTION_JIT_H
#define EMOTION_JIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "emotion.h"
#include "scheduler.h"
#include "jit-r5900.h"

/* ================================================================
 *  Guest MIPS-I Field Decoding Helpers
 * ================================================================ */
static inline unsigned psx_op(uint32_t w)    { return (w >> 26) & 0x3Fu; }
static inline unsigned psx_rs(uint32_t w)    { return (w >> 21) & 0x1Fu; }
static inline unsigned psx_rt(uint32_t w)    { return (w >> 16) & 0x1Fu; }
static inline unsigned psx_rd(uint32_t w)    { return (w >> 11) & 0x1Fu; }
static inline unsigned psx_sa(uint32_t w)    { return (w >> 6)  & 0x1Fu; }
static inline unsigned psx_fn(uint32_t w)    { return w & 0x3Fu; }
static inline uint16_t psx_uimm(uint32_t w)  { return (uint16_t)(w & 0xFFFFu); }
static inline int16_t  psx_simm(uint32_t w)  { return (int16_t)(w & 0xFFFFu); }
static inline uint32_t psx_jtgt(uint32_t pc, uint32_t w)
{
    return ((pc + 4u) & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
}

/* ================================================================
 *  Code Cache, Page Table & Region Metadata
 * ================================================================ */
enum {
    CODE_BUFFER_SIZE     = 4 * 1024 * 1024,
    JIT_BLOCK_START      = 320,   /* words reserved for shared trampolines */
    BLOCK_NODE_POOL_SIZE = 32768,
    PATCH_SITE_MAX       = 8192,
    JIT_HT_SIZE          = 4096,
    JIT_HT_MASK          = JIT_HT_SIZE - 1,
    JIT_L1_RAM_PAGES     = PSX_RAM_SIZE / 4096,
    JIT_L1_BIOS_PAGES    = PSX_BIOS_SIZE / 4096,
    JIT_L2_ENTRIES       = 1024,
    JIT_MAX_RANGES       = 4,
    JIT_MAX_REGION_INSNS = 160,
    JIT_MAX_REGION_BLKS  = 8,
    JIT_FETCH_WORDS      = 224
};

typedef struct {
    uint32_t psx_pc;
    uint16_t words;
    uint8_t  page_gen;
    uint8_t  reserved;
} JitCodeRange;

typedef struct BlockEntry {
    uint32_t psx_pc;
    uint32_t *native;
    uint32_t instr_count;
    uint32_t native_count;
    uint32_t cycle_count;
    uint32_t code_hash;
    struct BlockEntry *next;
    JitCodeRange ranges[JIT_MAX_RANGES];
    uint8_t  range_count;
    uint8_t  is_idle;        /* 1=uncond self-loop, 2=cond self-loop, 3=countdown */
    uint8_t  timeout_reg;
    uint8_t  block_pattern;
    uint8_t  pure_idle_skip;
    uint8_t  page_gen;
    uint16_t pure_idle_cost;
} BlockEntry;

typedef struct {
    uint32_t psx_pc[2];
    uint32_t *native[2];
} JitHTEntry;

typedef BlockEntry *jit_l2_t[JIT_L2_ENTRIES];

/* ================================================================
 *  Shared Global State (defined in jit-cache.c / jit-run.c)
 * ================================================================ */
extern uint32_t *code_buffer;
extern uint32_t *code_ptr;
extern BlockEntry *block_node_pool;
extern uint32_t block_node_pool_idx;
extern uint32_t blocks_compiled;

extern jit_l2_t *jit_l1_ram[JIT_L1_RAM_PAGES];
extern jit_l2_t *jit_l1_bios[JIT_L1_BIOS_PAGES];
extern uint8_t jit_page_gen[JIT_L1_RAM_PAGES];
extern JitHTEntry jit_ht[JIT_HT_SIZE];

extern uint32_t *jit_enter_trampoline_addr;
extern uint32_t *jit_abort_trampoline_addr;
extern uint32_t *jit_call_c_trampoline_addr;
extern uint32_t *jit_call_c_lite_trampoline_addr;
extern uint32_t *jit_jr_dispatch_addr;
extern uint32_t *jit_load_chain_dispatch_addr;
extern uint32_t *jit_memory_entry_addr;

extern uint32_t partial_block_cycles;
extern uint64_t jit_chain_origin_cycle;
extern uint32_t replay_stop_pc;
extern uint32_t jit_register_branch_condition;
extern uint64_t hblank_frame_start_cycle;
extern uint64_t hblank_slip_cycles, max_hblank_slip;
extern uint32_t hblank_slips, jit_negative_cycle_deltas;
extern int binary_loaded;

/* ================================================================
 *  Fast Inline Dispatch & Lookup Helpers
 * ================================================================ */
extern uint32_t jit_deopt_pc;
int32_t jit_handle_deopt(R3000CPU *c, uint8_t *ram, int32_t remaining);
int jit_is_deopted(uint32_t psx_pc);
void jit_mark_deopted(uint32_t psx_pc);
void jit_clear_deopts(void);

static inline int32_t jit_call_block(uint32_t *native, R3000CPU *c,
                                     uint8_t *ram, uint8_t *bios, int32_t cycles)
{
    typedef int32_t (*jit_enter_fn)(R3000CPU *, uint8_t *, uint32_t *, int32_t);
    (void)bios;
    int32_t rem = ((jit_enter_fn)(uintptr_t)jit_enter_trampoline_addr)(c, ram, native, cycles);
    if (__builtin_expect(jit_deopt_pc != 0, 0))
        rem = jit_handle_deopt(c, ram, rem);
    return rem;
}

static inline uint32_t jit_ht_hash(uint32_t pc)
{
    return ((pc >> 12) ^ (pc >> 2)) & JIT_HT_MASK;
}

static inline uint32_t jit_empty_tag(uint32_t row)
{
    return row == jit_ht_hash(UINT32_MAX) ? UINT32_MAX - 4u : UINT32_MAX;
}

static inline void jit_ht_add(uint32_t psx_pc, uint32_t *native)
{
    uint32_t h = jit_ht_hash(psx_pc);
    if (jit_ht[h].psx_pc[0] == psx_pc) {
        jit_ht[h].native[0] = native;
        return;
    }
    if (jit_ht[h].psx_pc[1] == psx_pc) {
        jit_ht[h].psx_pc[1] = jit_ht[h].psx_pc[0];
        jit_ht[h].native[1] = jit_ht[h].native[0];
        jit_ht[h].psx_pc[0] = psx_pc;
        jit_ht[h].native[0] = native;
        return;
    }
    jit_ht[h].psx_pc[1] = jit_ht[h].psx_pc[0];
    jit_ht[h].native[1] = jit_ht[h].native[0];
    jit_ht[h].psx_pc[0] = psx_pc;
    jit_ht[h].native[0] = native;
}

static inline void jit_ht_remove(uint32_t psx_pc)
{
    uint32_t h = jit_ht_hash(psx_pc);
    if (jit_ht[h].psx_pc[0] == psx_pc) {
        jit_ht[h].psx_pc[0] = jit_ht[h].psx_pc[1];
        jit_ht[h].native[0] = jit_ht[h].native[1];
        jit_ht[h].psx_pc[1] = jit_empty_tag(h);
        jit_ht[h].native[1] = NULL;
    } else if (jit_ht[h].psx_pc[1] == psx_pc) {
        jit_ht[h].psx_pc[1] = jit_empty_tag(h);
        jit_ht[h].native[1] = NULL;
    }
}

static inline uint8_t jit_get_page_gen(uint32_t phys)
{
    return (phys < PSX_RAM_SIZE) ? jit_page_gen[phys >> 12] : 0;
}

static inline BlockEntry *find_block_alias(BlockEntry *entry, uint32_t pc)
{
    while (entry && entry->psx_pc != pc)
        entry = entry->next;
    return entry;
}

static inline BlockEntry *lookup_block(uint32_t psx_pc)
{
    uint32_t phys = psx_backing_address(psx_pc);
    BlockEntry *be = NULL;
    if (phys < PSX_RAM_SIZE) {
        uint32_t l1 = phys >> 12;
        if (__builtin_expect(jit_l1_ram[l1] != NULL, 1))
            be = (*jit_l1_ram[l1])[(phys >> 2) & (JIT_L2_ENTRIES - 1)];
    } else if (phys >= 0x1FC00000u && phys < 0x1FC00000u + PSX_BIOS_SIZE) {
        uint32_t l1 = (phys - 0x1FC00000u) >> 12;
        if (__builtin_expect(jit_l1_bios[l1] != NULL, 1))
            be = (*jit_l1_bios[l1])[(phys >> 2) & (JIT_L2_ENTRIES - 1)];
    }
    return find_block_alias(be, psx_pc);
}

static inline uint32_t *lookup_block_native(uint32_t psx_pc)
{
    BlockEntry *be = lookup_block(psx_pc);
    return be ? be->native : NULL;
}

/* ================================================================
 *  Region IR Types (shared between jit-ir.c and jit-emit.c)
 * ================================================================ */
enum {
    IR_TERM_FALL    = 0,  /* fall through to next_pc */
    IR_TERM_JUMP    = 1,  /* unconditional J / JAL */
    IR_TERM_JR      = 2,  /* indirect JR / JALR */
    IR_TERM_BRANCH  = 3,  /* conditional branch */
    IR_TERM_TRAP    = 4,  /* SYSCALL / BREAK */
    IR_TERM_STOP    = 5   /* replay_stop_pc boundary */
};

typedef enum {
    IR_MEM_NONE = 0,
    IR_MEM_LOAD,
    IR_MEM_STORE,
    IR_MEM_LWX,
    IR_MEM_SWX,
    IR_MEM_LWC2,
    IR_MEM_SWC2
} IrMemKind;

typedef struct {
    uint32_t pc;
    uint32_t word;
    uint16_t cycle_before;     /* cycles accrued in this block before this insn */
    uint16_t cycle_cost;       /* R3000A cycles including GTE stall */
    uint8_t  blk_id;
    uint8_t  flags;            /* IR_INSN_* */
    uint8_t  load_commit_reg;  /* pending load from previous insn to commit before this insn */
    uint8_t  load_out_reg;     /* load delay started by this insn (0 if none or immediate) */
    uint8_t  base_slot;        /* 0..3 = hoisted/cached host base slot, 0xFF = none */
    int8_t   fwd_src_reg;      /* >= 0: store-to-load forward from guest reg instead of load */
    uint8_t  min_sb_rs;        /* known leading sign bits of rs at this point */
    uint8_t  min_sb_rt;        /* known leading sign bits of rt at this point */
    uint32_t const_rs;         /* valid when IR_INSN_RS_CONST set */
    uint32_t const_rt;         /* valid when IR_INSN_RT_CONST set */
    uint32_t const_res;        /* valid when IR_INSN_FOLDED set */
} IrInsn;

enum {
    IR_INSN_DEAD       = 1u << 0,
    IR_INSN_NO_OVF     = 1u << 1, /* ADD/SUB/ADDI mathematically proven overflow-free */
    IR_INSN_DELAY_SLOT = 1u << 2, /* executes in a branch/jump delay slot */
    IR_INSN_INLINED    = 1u << 3, /* part of an inlined leaf JAL callee */
    IR_INSN_RS_CONST   = 1u << 4,
    IR_INSN_RT_CONST   = 1u << 5,
    IR_INSN_FOLDED     = 1u << 6, /* pure result is compile-time constant const_res */
    IR_INSN_SKIP_ALIGN = 1u << 7  /* alignment statically proven */
};

typedef struct {
    uint32_t start_pc;
    uint32_t end_pc;           /* exclusive end PC */
    uint32_t target_pc;        /* branch/jump target PC */
    uint32_t fall_pc;          /* fall-through PC (for BRANCH/FALL/STOP) */
    uint16_t first_insn;
    uint16_t insn_count;
    uint16_t cycle_count;      /* total cycles in this basic block */
    uint8_t  term_kind;        /* IR_TERM_* */
    uint8_t  branch_op;        /* opcode of branch instruction */
    uint8_t  branch_rt;        /* rt field (for REGIMM) */
    uint8_t  branch_rs;        /* rs field */
    int8_t   taken_blk;        /* >= 0: internal block index in region, -1 = external */
    int8_t   fall_blk;         /* >= 0: internal block index in region, -1 = external */
    uint8_t  exit_load_reg;    /* unresolved load delay from delay slot (0 if none) */
    uint8_t  is_loop_header;
    uint8_t  is_back_edge;     /* taken_blk or fall_blk jumps back to header */
    uint8_t  jr_reg;           /* rs for JR/JALR */
    uint32_t jr_pred_pc;       /* compile-time constant JR prediction if valid */
    uint8_t  jr_has_pred;
    uint8_t  is_merge;         /* 1 = diamond merge latch block */
} IrBlock;

/* Hoisted / per-span cached host memory base slot (up to 6 simultaneous live bases!) */
enum { JIT_MAX_BASE_SLOTS = 6 };

typedef struct {
    uint8_t  active;
    uint8_t  psx_base;         /* guest base GPR (0 = constant RAM address) */
    uint8_t  is_store;         /* 1 = store_window (stores ONLY!), 0 = load_window/ram */
    uint8_t  is_const_addr;    /* 1 = constant RAM/scratchpad address */
    uint8_t  ee_reg;           /* allocated EE register holding validated host base */
    uint8_t  align_req;        /* 1, 2, or 4 */
    uint8_t  hoisted_preheader;/* 1 = invariant across region, validated in pre-header */
    uint8_t  speculative;      /* 1 = validated once with deopt guard -> 1-insn loads/stores! */
    uint8_t  in_scratchpad;    /* 1 = constant scratchpad address */
    uint8_t  span_blk;         /* block index for non-hoisted per-span base */
    uint16_t first_idx;        /* first IR insn index in span (when !hoisted_preheader) */
    uint16_t last_idx;         /* last IR insn index in span (when !hoisted_preheader) */
    int32_t  min_off;          /* minimum signed offset from psx_base */
    int32_t  max_end;          /* maximum signed (offset + size) from psx_base */
    uint32_t const_phys;       /* physical address when is_const_addr == 1 */
} JitBaseSlot;

/* Borrowed EE register assignment (reallocated from unused globally pinned regs!) */
enum { JIT_MAX_BORROWED = 10 };

typedef struct {
    uint8_t  ee_reg;           /* EE register borrowed from global pinned set */
    uint8_t  orig_psx;         /* original globally pinned PS1 reg saved/restored */
    uint8_t  kind;             /* 1 = local unpinned guest GPR, 2 = host base pointer */
    uint8_t  local_psx;        /* guest GPR (kind==1) or base slot index (kind==2) */
    uint8_t  wbr;              /* write-before-read (skip initial load for kind==1) */
    uint8_t  written;          /* modified in region (needs flush on exit for kind==1) */
} JitBorrow;

typedef struct {
    uint32_t entry_pc;
    IrBlock  blocks[JIT_MAX_REGION_BLKS];
    IrInsn   insns[JIT_MAX_REGION_INSNS];
    uint16_t num_blocks;
    uint16_t num_insns;

    JitCodeRange ranges[JIT_MAX_RANGES];
    uint8_t  range_count;

    uint8_t  is_loop;          /* 1 = region contains a native back-edge to block 0 */
    uint8_t  has_mtc0_sr;
    uint8_t  has_isc_write;
    uint8_t  has_c_calls;      /* region may call C helpers that affect irq_pending_fast */
    uint8_t  has_gte_calls;
    uint8_t  isc_skip;         /* 1 = SR.IsC known 0 at compile time & no MTC0 SR */
    uint8_t  bios_hook;        /* 0, 0xA0, 0xB0, or 0xC0 */
    uint8_t  is_idle;
    uint8_t  timeout_reg;

    uint32_t regs_read;
    uint32_t regs_written;
    uint32_t regs_wbr;
    uint32_t indep_load_mask;  /* stored at native[-1] for load-delay chaining */

    JitBaseSlot bases[JIT_MAX_BASE_SLOTS];
    uint8_t  num_bases;

    JitBorrow borrows[JIT_MAX_BORROWED];
    uint8_t  num_borrows;
    uint8_t  psx_ee_map[32];   /* effective EE reg for PS1 reg inside region (0 = memory) */
    uint32_t borrowed_local_mask; /* bit r=1 -> PS1 reg r is mapped via a borrow */
    uint32_t borrowed_orig_mask;  /* bit r=1 -> global pinned PS1 reg r was borrowed */
} JitRegionIR;

/* ================================================================
 *  Module Functions
 * ================================================================ */
/* jit-cache.c */
void jit_reset_pending_links(void);
void jit_cache_reset_all(void);
void jit_emit_direct_link(uint32_t target_psx_pc);
void jit_apply_pending_patches(uint32_t target_psx_pc, uint32_t *native_addr);
uint32_t *jit_fetch_code(uint32_t psx_pc, uint32_t edge_words[JIT_FETCH_WORDS]);
uint32_t *get_psx_code_ptr(uint32_t psx_pc);
BlockEntry *jit_cache_insert(uint32_t psx_pc, uint32_t *native,
                             const JitCodeRange *ranges, unsigned range_count);
void jit_smc_handler(uint32_t phys_addr);
void jit_retire_block(BlockEntry *block);
void jit_note_ram_code(unsigned pc, unsigned bytes);
void jit_invalidate_ram_range(unsigned start, unsigned bytes);
void jit_flush_code_cache(void);
void Free_PageTable(void);
void micro_cache_flush(void);

/* jit-run.c */
void Init_Dynarec(void);
void Run_CPU(void);
void dynarec_print_stats(void);
uint32_t *dynarec_ensure_block(uint32_t pc, BlockEntry **out_be);
int run_jit_chain(uint64_t deadline);
void sync_hardware_and_interrupts(void);
int jit_mtc0_sr_helper(uint32_t val);
int jit_bios_hle(uint32_t vec);

/* jit-ir.c */
uint32_t jit_r3000a_cycle_cost(uint32_t opcode);
int instruction_writes_gpr(uint32_t opcode, int reg);
uint32_t jit_independent_load_regs(uint32_t opcode);
bool jit_load_observer_independent(uint32_t opcode, unsigned reg);
bool jit_build_region(uint32_t entry_pc, JitRegionIR *ir);
void jit_optimize_region(JitRegionIR *ir);

/* jit-emit.c */
uint32_t *compile_block(uint32_t psx_pc);
uint32_t *jit_emit_region(JitRegionIR *ir);

#endif /* EMOTION_JIT_H */
