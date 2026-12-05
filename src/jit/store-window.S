#include "store-window.h"

    .text
    .align 4
    .set push
    .set noreorder
    .set noat
    .globl store_window_refill
    .ent store_window_refill
store_window_refill:
    mfc0    $k0, $8
    lui     $k1, %hi(store_window_base)
    lw      $k1, %lo(store_window_base)($k1)
    subu    $k0, $k0, $k1
    srl     $k1, $k0, 21
    bnez    $k1, .Lprevious
    nop

    addiu   $sp, $sp, -64
    sq      $at, 0($sp)
    sq      $v0, 16($sp)
    sq      $v1, 32($sp)
    sq      $a0, 48($sp)

    /* Try largest clean dyadic pair first: 512 KiB, 128 KiB, 32 KiB, else 8 KiB. */
    srl     $v0, $k0, 19
    lui     $k1, %hi(store_window_clean_512k)
    addu    $k1, $k1, $v0
    lbu     $k1, %lo(store_window_clean_512k)($k1)
    beqz    $k1, .Ltry_128k
    nop
    sll     $v0, $v0, 19
    lui     $at, 0x0007
    ori     $at, $at, 0xe000
    b       .Linstall_clean
    ori     $k1, $zero, 4096

.Ltry_128k:
    srl     $v0, $k0, 17
    lui     $k1, %hi(store_window_clean_128k)
    addu    $k1, $k1, $v0
    lbu     $k1, %lo(store_window_clean_128k)($k1)
    beqz    $k1, .Ltry_32k
    nop
    sll     $v0, $v0, 17
    lui     $at, 0x0001
    ori     $at, $at, 0xe000
    b       .Linstall_clean
    ori     $k1, $zero, 1024

.Ltry_32k:
    srl     $v0, $k0, 15
    lui     $k1, %hi(store_window_clean_32k)
    addu    $k1, $k1, $v0
    lbu     $k1, %lo(store_window_clean_32k)($k1)
    beqz    $k1, .Ltry_8k
    nop
    sll     $v0, $v0, 15
    ori     $at, $zero, 0x6000
    b       .Linstall_clean
    ori     $k1, $zero, 256

.Linstall_clean:
    mfc0    $v1, $10
    lui     $k0, %hi(store_window_base)
    lw      $k0, %lo(store_window_base)($k0)
    or      $k0, $v0, $k0
    mtc0    $k0, $10
    mtc0    $at, $5
    lui     $a0, %hi(store_window_pfn)
    lw      $a0, %lo(store_window_pfn)($a0)
    srl     $v0, $v0, 6
    addu    $a0, $a0, $v0
    ori     $at, $a0, 31
    mtc0    $at, $2
    addu    $a0, $a0, $k1
    ori     $at, $a0, 31
    mtc0    $at, $3
    b       .Lwrite_tlb
    nop

.Ltry_8k:
    /* BadVAddr selects both halves of one canonical 8 KiB pair. */
    srl     $v0, $k0, 13
    lui     $k1, %hi(store_window_dirty)
    addu    $k1, $k1, $v0
    lbu     $k1, %lo(store_window_dirty)($k1)
    sll     $v0, $v0, 13
    mfc0    $v1, $10
    lui     $k0, %hi(store_window_base)
    lw      $k0, %lo(store_window_base)($k0)
    or      $k0, $v0, $k0
    mtc0    $k0, $10
    mtc0    $zero, $5

    /* Each PFN is shifted left by six in EntryLo. G, V and C are shared. */
    lui     $a0, %hi(store_window_pfn)
    lw      $a0, %lo(store_window_pfn)($a0)
    srl     $v0, $v0, 6
    addu    $a0, $a0, $v0
    andi    $at, $k1, 1
    sll     $at, $at, 2
    ori     $at, $at, 27
    or      $at, $at, $a0
    mtc0    $at, $2
    addiu   $a0, $a0, 64
    andi    $at, $k1, 2
    sll     $at, $at, 1
    ori     $at, $at, 27
    or      $at, $at, $a0
    mtc0    $at, $3

.Lwrite_tlb:
    lui     $k0, %hi(store_window_next)
    lw      $v0, %lo(store_window_next)($k0)
    lui     $k1, %hi(store_window_slot_mask)
    lw      $k1, %lo(store_window_slot_mask)($k1)
    addiu   $at, $v0, 1
    sltu    $k1, $v0, $k1
    movz    $at, $zero, $k1
    sw      $at, %lo(store_window_next)($k0)
    lui     $k0, %hi(store_window_first)
    lw      $k0, %lo(store_window_first)($k0)
    addu    $v0, $v0, $k0
    mtc0    $v0, $0
    sync.p
    tlbwi
    sync.p
    mtc0    $v1, $10

    lui     $k0, %hi(store_window_refills)
    lw      $k1, %lo(store_window_refills)($k0)
    addiu   $k1, $k1, 1
    sw      $k1, %lo(store_window_refills)($k0)
    lq      $a0, 48($sp)
    lq      $v1, 32($sp)
    lq      $v0, 16($sp)
    lq      $at, 0($sp)
    addiu   $sp, $sp, 64
    sync.p
    eret
    nop

.Lprevious:
    lui     $k1, %hi(store_window_previous)
    lw      $k1, %lo(store_window_previous)($k1)
    jr      $k1
    nop
    .end store_window_refill

    .align 4
    .globl jit_load_window_refill
    .ent jit_load_window_refill
jit_load_window_refill:
    mfc0    $k0, $8
    lui     $k1, %hi(LOAD_WINDOW_BASE)
    subu    $k0, $k0, $k1
    srl     $k0, $k0, 29
    bnez    $k0, .Lload_previous
    nop
    mfc0    $k0, $13
    bltz    $k0, .Lload_previous
    nop
    mfc0    $k0, $14
    lui     $k1, %hi(jit_load_window_code)
    lw      $k1, %lo(jit_load_window_code)($k1)
    subu    $k0, $k0, $k1
    srl     $k1, $k0, JIT_LOAD_OFFSET_BITS
    bnez    $k1, .Lload_previous
    srl     $k0, $k0, 1
    lui     $k1, %hi(jit_load_window_fixups)
    lw      $k1, %lo(jit_load_window_fixups)($k1)
    addu    $k1, $k1, $k0
    lhu     $k1, 0($k1)
    beqz    $k1, .Lload_previous
    sll     $k1, $k1, 2
    /* Resume this access at the bus helper. Replace the LUI two words
     * before the load with JAL, giving the address guard the load PC
     * in RA. The native block saves its caller's RA in the prologue. */
    mfc0    $k0, $14
    addu    $k1, $k0, $k1
    mtc0    $k1, $14
    addiu   $sp, $sp, -16
    sq      $at, 0($sp)
    addiu   $k0, $k0, -8
    lw      $at, 0($k0)
    lui     $k1, 0x3c04             /* lui a0, LOAD_WINDOW_BASE >> 16 */
    ori     $k1, $k1, %hi(LOAD_WINDOW_BASE)
    bne     $at, $k1, .Lload_resume
    nop
    lui     $k1, %hi(jit_load_window_check_address)
    addiu   $k1, $k1, %lo(jit_load_window_check_address)
    sll     $k1, $k1, 4
    srl     $k1, $k1, 6
    lui     $at, 0x0c00
    or      $k1, $k1, $at
    sw      $k1, 0($k0)
    sync.l
    cache   0x18, 0($k0)
    sync.l
    sync.p
    cache   0x0b, 0($k0)
    sync.p
.Lload_resume:
    lq      $at, 0($sp)
    addiu   $sp, $sp, 16
    lui     $k0, %hi(jit_load_window_faults)
    lw      $k1, %lo(jit_load_window_faults)($k0)
    addiu   $k1, $k1, 1
    sw      $k1, %lo(jit_load_window_faults)($k0)
    sync.p
    eret
    nop

.Lload_previous:
    lui     $k1, %hi(jit_load_window_previous)
    lw      $k1, %lo(jit_load_window_previous)($k1)
    jr      $k1
    nop
    .end jit_load_window_refill

    .align 4
    .globl jit_load_window_check_address
    .ent jit_load_window_check_address
jit_load_window_check_address:
    /* T8 is the aligned guest address and RA points at the native load.
     * Rebuild T9 after the old OR executed in the JAL delay slot.
     * The first 8 MiB contains four hardware-mapped PS1 RAM mirrors. */
    and     $t9, $t8, $s3
    srl     $v0, $t9, 23
    beqz    $v0, .Lload_mapped
    lui     $a1, 0x1f80
    subu    $v0, $t9, $a1
    sltiu   $v0, $v0, 0x1000
    bnez    $v0, .Lload_mapped
    ori     $a0, $a1, 0x1070
    beq     $t9, $a0, .Lload_istat
    ori     $a0, $a1, 0x1074
    beq     $t9, $a0, .Lload_imask
    ori     $a0, $a1, 0x1814
    beq     $t9, $a0, .Lload_gpustat
    ori     $a0, $a1, 0x1110
    beq     $t9, $a0, .Lload_t1_count
    ori     $a0, $a1, 0x1124
    beq     $t9, $a0, .Lload_t2_mode
    lui     $a1, 0x1fc0
    subu    $v0, $t9, $a1
    srl     $v0, $v0, 19
    bnez    $v0, .Lload_helper
    lui     $a1, %hi(jit_load_window_bios_mapped)
    lw      $v0, %lo(jit_load_window_bios_mapped)($a1)
    bnez    $v0, .Lload_mapped
    nop
.Lload_helper:
    lui     $a0, %hi(jit_load_window_code)
    lw      $a0, %lo(jit_load_window_code)($a0)
    subu    $v0, $ra, $a0
    srl     $v0, $v0, 1
    lui     $a0, %hi(jit_load_window_fixups)
    lw      $a0, %lo(jit_load_window_fixups)($a0)
    addu    $a0, $a0, $v0
    lhu     $a0, 0($a0)
    sll     $a0, $a0, 2
    addu    $a0, $ra, $a0
    jr      $a0
    nop
.Lload_istat:
    jr      $ra
    addiu   $t9, $s0, 16            /* &cpu.i_stat (CPU_I_STAT = 0x10) */
.Lload_imask:
    jr      $ra
    addiu   $t9, $s0, 20            /* &cpu.i_mask (CPU_I_MASK = 0x14) */
.Lload_gpustat:
    lui     $a0, %hi(gpu_stat)
    lw      $v0, %lo(gpu_stat)($a0)
    srl     $a0, $v0, 29
    andi    $a0, $a0, 3
    srl     $a1, $v0, 24
    andi    $a1, $a1, 8
    ori     $a1, $a1, 6
    srlv    $a0, $a1, $a0
    andi    $a0, $a0, 1
    sll     $a0, $a0, 25
    lui     $a1, 0x1400
    ori     $a1, $a1, 0x2000
    or      $a1, $a1, $a0
    or      $v0, $v0, $a1
    lui     $t9, %hi(ee_mmio_load_scratch)
    addiu   $t9, $t9, %lo(ee_mmio_load_scratch)
    jr      $ra
    sw      $v0, 0($t9)
.Lload_t1_count:
    lw      $v0, 48($s0)            /* cpu.cycles_left_correction (0x30) */
    bnez    $v0, .Lload_helper
    lui     $a0, %hi(jit_chain_origin_cycle)
    ld      $v0, %lo(jit_chain_origin_cycle)($a0)
    beqz    $v0, .Lload_helper
    dsubu   $v0, $v0, $s2
    lui     $a0, %hi(timer1_fast_safe_until)
    ld      $a1, %lo(timer1_fast_safe_until)($a0)
    sltu    $a1, $v0, $a1
    beqz    $a1, .Lload_helper
    lui     $t9, %hi(timer1_fast_val)
    jr      $ra
    addiu   $t9, $t9, %lo(timer1_fast_val)
.Lload_t2_mode:
    lw      $v0, 48($s0)            /* cpu.cycles_left_correction (0x30) */
    bnez    $v0, .Lload_helper
    lui     $a0, %hi(jit_chain_origin_cycle)
    ld      $v0, %lo(jit_chain_origin_cycle)($a0)
    beqz    $v0, .Lload_helper
    dsubu   $v0, $v0, $s2
    lui     $a0, %hi(timer2_mode_fast_safe_until)
    ld      $a1, %lo(timer2_mode_fast_safe_until)($a0)
    sltu    $a1, $v0, $a1
    beqz    $a1, .Lload_helper
    lui     $t9, %hi(timer2_mode_fast_val)
    jr      $ra
    addiu   $t9, $t9, %lo(timer2_mode_fast_val)
.Lload_mapped:
    lui     $a1, %hi(LOAD_WINDOW_BASE)
    jr      $ra
    or      $t9, $t9, $a1
    .end jit_load_window_check_address
    .set pop
