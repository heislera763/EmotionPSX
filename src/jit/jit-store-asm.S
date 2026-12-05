#include "store-window.h"

    .text
    .align 4
    .set push
    .set noreorder
    .set noat
    .globl jit_store_modified
    .ent jit_store_modified
jit_store_modified:
    mfc0    $k0, $8
    lui     $k1, %hi(store_window_base)
    lw      $k1, %lo(store_window_base)($k1)
    subu    $k0, $k0, $k1
    srl     $k0, $k0, 21
    bnez    $k0, .Lprevious_mod
    nop
    mfc0    $k0, $13
    bltz    $k0, .Lprevious_mod
    nop

    lui     $k0, %hi(jit_store_fault_address)
    mfc0    $k1, $8
    sw      $k1, %lo(jit_store_fault_address)($k0)
    lui     $k0, %hi(jit_store_fault_pc)
    mfc0    $k1, $14
    sw      $k1, %lo(jit_store_fault_pc)($k0)
    lui     $k0, %hi(.Lresume_modified)
    addiu   $k0, $k0, %lo(.Lresume_modified)
    mtc0    $k0, $14
    sync.p
    eret
    nop

.Lprevious_mod:
    lui     $k1, %hi(jit_store_previous)
    lw      $k1, %lo(jit_store_previous)($k1)
    jr      $k1
    nop
    .end jit_store_modified

/* Regular user execution context resumed from TLB Modified exception.
 * Only AT is dead after an instrumented store. Save full caller-saved
 * 128-bit registers plus a 32-entry low-word GPR snapshot at 384($sp)
 * so jit_store_finish can decode any store source register rt. */
.Lresume_modified:
    addiu   $sp, $sp, -512
    sq      $v0, 48($sp)
    sq      $v1, 64($sp)
    sq      $a0, 80($sp)
    sq      $a1, 96($sp)
    sq      $a2, 112($sp)
    sq      $a3, 128($sp)
    sq      $8, 144($sp)
    sq      $9, 160($sp)
    sq      $10, 176($sp)
    sq      $11, 192($sp)
    sq      $12, 208($sp)
    sq      $13, 224($sp)
    sq      $14, 240($sp)
    sq      $15, 256($sp)
    sq      $24, 272($sp)
    sq      $25, 288($sp)
    sq      $ra, 304($sp)
    sq      $gp, 320($sp)

    sw      $zero, 384($sp)
    sw      $at, 388($sp)
    sw      $v0, 392($sp)
    sw      $v1, 396($sp)
    sw      $a0, 400($sp)
    sw      $a1, 404($sp)
    sw      $a2, 408($sp)
    sw      $a3, 412($sp)
    sw      $8,  416($sp)
    sw      $9,  420($sp)
    sw      $10, 424($sp)
    sw      $11, 428($sp)
    sw      $12, 432($sp)
    sw      $13, 436($sp)
    sw      $14, 440($sp)
    sw      $15, 444($sp)
    sw      $16, 448($sp)
    sw      $17, 452($sp)
    sw      $18, 456($sp)
    sw      $19, 460($sp)
    sw      $20, 464($sp)
    sw      $21, 468($sp)
    sw      $22, 472($sp)
    sw      $23, 476($sp)
    sw      $24, 480($sp)
    sw      $25, 484($sp)
    sw      $gp, 496($sp)
    sw      $fp, 504($sp)
    sw      $ra, 508($sp)

    mfhi    $8
    mflo    $9
    mfhi1   $10
    mflo1   $11
    mfsa    $12
    sd      $8, 336($sp)
    sd      $9, 344($sp)
    sd      $10, 352($sp)
    sd      $11, 360($sp)
    sw      $12, 368($sp)

    jal     jit_store_finish
    addiu   $a0, $sp, 384
    sd      $v0, 376($sp)

    ld      $8, 336($sp)
    ld      $9, 344($sp)
    ld      $10, 352($sp)
    ld      $11, 360($sp)
    lw      $12, 368($sp)
    mthi    $8
    mtlo    $9
    mthi1   $10
    mtlo1   $11
    mtsa    $12
    lq      $gp, 320($sp)
    lq      $ra, 304($sp)
    lq      $25, 288($sp)
    lq      $24, 272($sp)
    lq      $15, 256($sp)
    lq      $14, 240($sp)
    lq      $13, 224($sp)
    lq      $12, 208($sp)
    lq      $11, 192($sp)
    lq      $10, 176($sp)
    lq      $9, 160($sp)
    lq      $8, 144($sp)
    lq      $a3, 128($sp)
    lq      $a2, 112($sp)
    lq      $a1, 96($sp)
    lq      $a0, 80($sp)
    lq      $v1, 64($sp)
    lq      $v0, 48($sp)
    ld      $at, 376($sp)
    jr      $at
    addiu   $sp, $sp, 512
    .set pop
