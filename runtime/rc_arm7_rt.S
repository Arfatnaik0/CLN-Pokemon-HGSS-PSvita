// Direct AOT ARMv5 -> ARMv7-A native assembly runtime (PS Vita Cortex-A9 Track A).
// Permanent register state while executing AOT .arm chunks:
//   r0..r7 = Guest R0..R7
//   r8     = RcLeft (signed remaining cycle budget in current slice)
//   r9     = melonDS::ARMv5* cpu
//   r10    = uint8_t* MainRAM (cpu->RcMainRAM, 4 MB base 0x02000000)
//   r11, r12, lr = scratch registers
//   sp     = host stack ([sp, #0] = 4-byte scratch slot, [sp, #4] = cached cpu->DTCM, 8-byte aligned)
//   APSR   = live Guest CPSR[31:28] (N, Z, C, V)

    .syntax unified
    .arch armv7-a
    .fpu neon
    .arm
    .text

    .equ OFF_CYCLES,        8
    .equ OFF_STOP,          12
    .equ OFF_IRQ,           13
    .equ OFF_CODECYCLES,    20
    .equ OFF_REGS,          32
    .equ OFF_R8,            64
    .equ OFF_R12,           80
    .equ OFF_R13,           84
    .equ OFF_R14,           88
    .equ OFF_R15,           92
    .equ OFF_CPSR,          96
    .equ OFF_R_FIQ_SPSR,    128
    .equ OFF_R_SVC_SPSR,    140
    .equ OFF_R_ABT_SPSR,    152
    .equ OFF_R_IRQ0,        156
    .equ OFF_R_IRQ1,        160
    .equ OFF_R_IRQ_SPSR,    164
    .equ OFF_R_UND_SPSR,    176
    .equ OFF_NDS,           204
    .equ OFF_RC_LEFT,       220
    .equ OFF_RC_BUDGET,     224
    .equ OFF_RC_EXIT,       228
    .equ OFF_RC_FAST_READ,  232
    .equ OFF_RC_FAST_WRITE, 236
    .equ OFF_RC_DIRECT_FN,  240
    .equ OFF_RC_MAINRAM,    248
    .equ OFF_DTCM_SETTING,  268
    .equ OFF_ITCM_SIZE,     276
    .equ OFF_DTCM_BASE,     280
    .equ OFF_DTCM_MASK,     284
    .equ OFF_ITCM,          292
    .equ OFF_DTCM_PTR,      0x8124
    .equ OFF_PU_MAP,        0x20a59c
    .equ NDS_OFF_CONSOLE_TYPE, 8
    .equ NDS_OFF_ARM9_TS_HI,   0x400000
    .equ NDS_OFF_ARM9_TS_LO,   0x240
    .equ NDS_OFF_IME0_HI,   0x400000
    .equ NDS_OFF_IME0_LO,   0x264
    .equ NDS_OFF_DMA3_SRC,  0x01ED5D44
    .equ NDS_OFF_MATH_BASE, 0x01ED6448
    .equ NDS_OFF_VCOUNT,    0x01AFDBE4
    .equ NDS_OFF_DISPSTAT0, 0x01AFDBE8

    .extern rc_asm_flat_ok
    .extern rc_asm_allow_cache
    .extern rc_asm_fast_cache
    .extern rc_asm_c_record_ephemeral
    .extern rc_asm_c_lookup
    .extern rc_asm_c_exit_at
    .extern rc_asm_c_exit_slice
    .extern rc_asm_c_slow_op
    .extern rc_asm_c_sync_loop
    .extern rc_asm_c_skipcard
    .extern rc_asm_c_cp_save
    .extern rc_asm_c_cp_restore
    .extern rc_asm_c_uldiv
    .extern rc_asm_c_ulmod
    .extern rc_dr32_ror_cdi1
    .extern rc_dr32_cdi1
    .extern rc_dr16_cdi1
    .extern rc_dr8_cdi1
    .extern rc_dw32_cd1
    .extern rc_dw16_cd1
    .extern rc_dw8_cd1
    .extern rc_ldm_cdi1
    .extern rc_ldm_only
    .extern rc_stm_cd1
    .extern rc_stm_user
    .extern rc_ldm_user
    .extern rc_ram_page_active
    .extern rc_itcm_page_active
    .extern rc_mcr_p15
    .extern rc_asm_c_mrc_p15
    .extern rc_asm_c_mrs_spsr
    .extern rc_asm_c_alu_pc_s
    .extern rc_asm_c_send32_gxfifo
    .extern rc_asm_c_g3d_send
    .extern rc_asm_c_copy16_oam
    .extern rc_asm_c_copy_gpu
    .extern rc_asm_c_fill16_gpu
    .extern rc_asm_c_fill32_gpu
    .extern rc_asm_c_dma3_gxfifo
    .extern rc_asm_c_gxfifo_word
    .extern rc_async_g3d_active
    .extern rc_async_g3d_irqmode
    .extern rc_async_g3d_fast_gxstat
    .extern rc_hle_c_gxi_burst_prefix
    .extern rc_hle_c_dma_set_params
    .extern rc_hle_c_dma_set_params_wait
    .extern rc_hle_c_send_gx_async
    .extern rc_hle_c_uncompress_lz8
    .extern rc_hle_c_os_save_context
    .extern rc_hle_c_os_load_context
    .extern rc_msr_op
    .extern _ZN7melonDS14ARMInterpreter5A_SWPEPNS_3ARME
    .extern _ZN7melonDS14ARMInterpreter6A_SWPBEPNS_3ARME

// Helper macro: store live guest r0..r7, r8 (RcLeft), and APSR[31:28] -> cpu->CPSR
    .macro asm_spill_state
    mrs     r11, cpsr
    str     r8, [r9, #OFF_RC_LEFT]
    add     lr, r9, #OFF_REGS
    stmia   lr, {r0-r7}
    ldr     lr, [r9, #OFF_CPSR]
    lsr     r11, r11, #28
    bfi     lr, r11, #28, #4
    str     lr, [r9, #OFF_CPSR]
    .endm

// Helper macro: reload live guest r0..r7, r8 (RcLeft), r10 (MainRAM), and APSR[31:28]
    .macro asm_reload_state
    ldr     r8, [r9, #OFF_RC_LEFT]
    ldr     r10, [r9, #OFF_RC_MAINRAM]
    ldr     r11, [r9, #OFF_CPSR]
    msr     cpsr_f, r11
    add     lr, r9, #OFF_REGS
    ldmia   lr, {r0-r7}
    .endm

// Dead-flags spill/reload macros (zero MRS / MSR cpsr_f stalls!)
    .macro asm_spill_state_nof
    str     r8, [r9, #OFF_RC_LEFT]
    add     lr, r9, #OFF_REGS
    stmia   lr, {r0-r7}
    .endm

    .macro asm_reload_state_nof
    ldr     r8, [r9, #OFF_RC_LEFT]
    ldr     r10, [r9, #OFF_RC_MAINRAM]
    add     lr, r9, #OFF_REGS
    ldmia   lr, {r0-r7}
    .endm

// Reject pure-ASM HLE only when ARM9 is truly stopped (Halted/IdleLoop/unmasked IRQ).
// Allows StopExecution == 0x00000100 (pending IRQ while CPSR.I == 1, e.g. AsyncGeom IRQ_GXFIFO).
// Clobbers r11, r12.
    .macro asm_hle_check_stop
    ldr     r12, [r9, #OFF_STOP]
    cmp     r12, #0
    beq     99f
    bics    r11, r12, #0xFF00
    bxne    lr
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    bxeq    lr
99:
    .endm

// Same stop/unmasked-IRQ guard, but exits cleanly to RecompRun at \addr via rc_asm_exit_at
// instead of falling back to slow guest loops (which thrash rc_asm_try_loop when IRQ_GXFIFO
// is pending with CPSR.I == 0!). Clobbers r11, r12.
#include "rc_game_addrs.h"

    .macro asm_mov_main_pc reg, addr
    movw    \reg, #((\addr + (VITA_MAIN_SHIFT)) & 0xFFFF)
    movt    \reg, #(((\addr + (VITA_MAIN_SHIFT)) >> 16) & 0xFFFF)
    .endm

    .macro asm_mov_early_pc reg, addr
    movw    \reg, #((\addr + (VITA_EARLY_SHIFT)) & 0xFFFF)
    movt    \reg, #(((\addr + (VITA_EARLY_SHIFT)) >> 16) & 0xFFFF)
    .endm

    .macro asm_mov_bss reg, addr
    movw    \reg, #((\addr + (VITA_BSS_SHIFT)) & 0xFFFF)
    movt    \reg, #(((\addr + (VITA_BSS_SHIFT)) >> 16) & 0xFFFF)
    .endm

    .macro asm_mov_field_pc reg, addr
    movw    \reg, #((\addr + (VITA_FIELD_SHIFT)) & 0xFFFF)
    movt    \reg, #(((\addr + (VITA_FIELD_SHIFT)) >> 16) & 0xFFFF)
    .endm

    .macro asm_hle_check_stop_exit addr
    ldr     r12, [r9, #OFF_STOP]
    cmp     r12, #0
    beq     99f
    bics    r11, r12, #0xFF00
    bne     98f
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    bne     99f
98:
    asm_mov_main_pc r12, \addr
    b       rc_asm_exit_at
99:
    .endm

// ============================================================================
// C-callable chunk entry trampoline:
//   r0 = ARMv5* cpu, r1 = guest addr, r2 = chunk entry table header:
//     [0] = start, [4] = count, [8] = thumb (0 or 1), [12 + idx*4] = offset from hdr
// ============================================================================
    .global rc_asm_dispatch_entry
    .align 2
rc_asm_dispatch_entry:
    movw    r3, #:lower16:rc_asm_flat_ok
    movt    r3, #:upper16:rc_asm_flat_ok
    ldr     r3, [r3]
    cmp     r3, #0
    beq     .L_ent_fallback_interp

    ldr     r3, [r2, #0]            @ start
    ldr     r12, [r2, #8]           @ thumb (0 or 1)
    sub     r3, r1, r3              @ addr - start
    cmp     r12, #0
    lsreq   r3, r3, #2
    lsrne   r3, r3, #1
    ldr     r12, [r2, #4]           @ count
    cmp     r3, r12
    bhs     .L_ent_bad_offset
    add     r3, r2, r3, lsl #1
    ldrh    r3, [r3, #12]           @ word offset from hdr (in 4-byte units)
    cmp     r3, #0
    beq     .L_ent_bad_offset
    add     r12, r2, r3, lsl #2     @ target host_pc in .arm code

    @ Populate rc_asm_fast_cache if allowed by RecompRun (probeKind == 0)
    push    {r4-r11, lr}
    sub     sp, sp, #12             @ 8-byte aligned: [sp,#0]=scratch, [sp,#4]=cached cpu->DTCM
    mov     r9, r0                  @ r9 = cpu
    mov     r4, r1                  @ r4 = addr
    mov     r5, r12                 @ r5 = target_pc
    ldr     r6, [r2, #8]            @ r6 = thumb
    orr     r4, r4, r6              @ key = addr | thumb

    movw    r3, #:lower16:rc_asm_allow_cache
    movt    r3, #:upper16:rc_asm_allow_cache
    ldr     r7, [r3]
    cmp     r7, #0
    beq     .L_ent_go
    eor     r3, r4, r4, lsr #12
    ubfx    r3, r3, #1, #12         @ set = ((key >> 1) ^ (key >> 13)) & 0x0FFF
    movw    r11, #:lower16:rc_asm_fast_cache
    movt    r11, #:upper16:rc_asm_fast_cache
    add     r11, r11, r3, lsl #5    @ 32 bytes per 4-way set (1 Cortex-A9 cache line)
    ldr     r12, [r11, #0]
    cmp     r12, #0
    beq     .L_ent_store0
    cmp     r12, r4
    beq     .L_ent_store0
    ldr     r6, [r11, #16]          @ demote way 2 -> way 3
    str     r6, [r11, #24]
    ldr     r6, [r11, #20]
    str     r6, [r11, #28]
    ldr     r6, [r11, #8]           @ demote way 1 -> way 2
    str     r6, [r11, #16]
    ldr     r6, [r11, #12]
    str     r6, [r11, #20]
    ldr     r6, [r11, #4]           @ demote way 0 -> way 1
    str     r12, [r11, #8]
    str     r6, [r11, #12]
.L_ent_store0:
    str     r4, [r11, #0]
    str     r5, [r11, #4]
    cmp     r7, #2
    bne     .L_ent_go
    mov     r0, r3
    blx     rc_asm_c_record_ephemeral

.L_ent_go:
    add     r11, r9, #0x8100
    ldr     r11, [r11, #0x24]
    str     r11, [sp, #4]           @ cache cpu->DTCM pointer for 1-insn DTCM fastmem
    mov     r12, r5
    asm_reload_state
    bx      r12

.L_ent_fallback_interp:
    mov     r3, #2
    str     r3, [r0, #OFF_RC_EXIT]
    bx      lr

.L_ent_bad_offset:
    push    {r4, lr}
    ldr     r2, [r2, #8]            @ thumb
    blx     rc_asm_c_exit_slice
    pop     {r4, pc}

// ============================================================================
// Exit to RecompRun at next_addr | thumb (in r12):
// ============================================================================
    .global rc_asm_exit_at
    .align 2
rc_asm_exit_at:
    asm_spill_state
    mov     r0, r9
    bic     r1, r12, #1
    and     r2, r12, #1
    blx     rc_asm_c_exit_at
    add     sp, sp, #12
    pop     {r4-r11, pc}

    .global rc_asm_exit_slice
    .align 2
rc_asm_exit_slice:
    asm_spill_state
    mov     r0, r9
    bic     r1, r12, #1
    and     r2, r12, #1
    blx     rc_asm_c_exit_slice
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Fast indirect jump / return (BX LR, POP {pc}, BLX Rm, cross-section BL):
//   r12 = target_addr | thumb; r8 already decremented.
//   Preserves live r0..r7, r8, r9, r10, and APSR on cache hit!
// ============================================================================
    .global rc_asm_indirect
    .align 2
rc_asm_indirect:
    mrs     lr, cpsr
    ldr     r11, [r9, #OFF_STOP]    @ hoist OFF_STOP load ahead of ALU/branch to hide 3-cycle load-use stall
    str     lr, [sp]
    tst     r12, #1
    biceq   r12, r12, #3
    cmp     r8, #0
    ble     .L_ind_exit_at
    cmp     r11, #0
    bne     .L_ind_check_stop

.L_ind_lookup:
    eor     r11, r12, r12, lsr #12
    movw    lr, #:lower16:rc_asm_fast_cache
    ubfx    r11, r11, #1, #12
    movt    lr, #:upper16:rc_asm_fast_cache
    add     lr, lr, r11, lsl #5
    ldr     r11, [lr, #0]
    cmp     r11, r12
    beq     .L_ind_hit
    ldr     r11, [lr, #8]
    cmp     r11, r12
    addeq   lr, lr, #8
    beq     .L_ind_hit
    ldr     r11, [lr, #16]
    cmp     r11, r12
    addeq   lr, lr, #16
    beq     .L_ind_hit
    ldr     r11, [lr, #24]
    cmp     r11, r12
    bne     .L_ind_miss
    add     lr, lr, #24
.L_ind_hit:
    @ Cache hit! Dual-issue CPSR & target loads before ALU to eliminate Cortex-A9 load-use stalls!
    ldr     r11, [r9, #OFF_CPSR]
    ldr     lr, [lr, #4]
    eor     r12, r11, r12, lsl #5
    tst     r12, #0x20
    mov     r12, lr
    eorne   r11, r11, #0x20
    strne   r11, [r9, #OFF_CPSR]
    ldr     lr, [sp]
    msr     cpsr_f, lr
    bx      r12

.L_ind_check_stop:
    bics    r11, r11, #0xFF00
    bne     .L_ind_exit_at
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    bne     .L_ind_lookup
.L_ind_exit_at:
    ldr     lr, [sp]
    msr     cpsr_f, lr
    b       rc_asm_exit_at

.L_ind_miss:
    @ Restore saved APSR before spilling so exact guest NZCV is preserved!
    ldr     lr, [sp]
    msr     cpsr_f, lr
    asm_spill_state
    mov     r0, r9
    mov     r1, r12
    blx     rc_asm_c_lookup
    cmp     r0, #0
    beq     .L_ind_exit
    mov     r12, r0
    asm_reload_state
    bx      r12
.L_ind_exit:
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Dead-flags fast indirect jump / return (zero MRS / MSR cpsr_f stalls!):
//   Used when inter-procedural 4-bit liveness proves target/return does not read NZCV.
//   r12 = target_addr | thumb; r8 already decremented.
// ============================================================================
    .global rc_asm_indirect_nof
    .align 2
rc_asm_indirect_nof:
    ldr     r11, [r9, #OFF_STOP]    @ hoist OFF_STOP load ahead of ALU/branch to hide 3-cycle load-use stall
    tst     r12, #1
    biceq   r12, r12, #3
    cmp     r8, #0
    ble     rc_asm_exit_at
    cmp     r11, #0
    bne     .L_ind_nof_check_stop

.L_ind_nof_lookup:
    eor     r11, r12, r12, lsr #12
    movw    lr, #:lower16:rc_asm_fast_cache
    ubfx    r11, r11, #1, #12
    movt    lr, #:upper16:rc_asm_fast_cache
    add     lr, lr, r11, lsl #5
    ldr     r11, [lr, #0]
    cmp     r11, r12
    beq     .L_ind_nof_hit
    ldr     r11, [lr, #8]
    cmp     r11, r12
    addeq   lr, lr, #8
    beq     .L_ind_nof_hit
    ldr     r11, [lr, #16]
    cmp     r11, r12
    addeq   lr, lr, #16
    beq     .L_ind_nof_hit
    ldr     r11, [lr, #24]
    cmp     r11, r12
    bne     .L_ind_nof_miss
    add     lr, lr, #24
.L_ind_nof_hit:
    ldr     r11, [r9, #OFF_CPSR]
    ldr     lr, [lr, #4]            @ dual-issue target load right after CPSR load to hide both load-use stalls
    eor     r12, r11, r12, lsl #5
    tst     r12, #0x20
    eorne   r11, r11, #0x20
    strne   r11, [r9, #OFF_CPSR]
    bx      lr

.L_ind_nof_check_stop:
    bics    r11, r11, #0xFF00
    bne     rc_asm_exit_at
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    bne     .L_ind_nof_lookup
    b       rc_asm_exit_at

.L_ind_nof_miss:
    asm_spill_state
    mov     r0, r9
    mov     r1, r12
    blx     rc_asm_c_lookup
    cmp     r0, #0
    beq     .L_ind_exit
    mov     r12, r0
    asm_reload_state
    bx      r12

// ============================================================================
// Pure-ASM inline HLE for hot NitroSDK CPSR/interrupt helpers (zero C call,
// zero r0..r7 spill/reload, zero MRS/MSR cpsr_f!). Falls back via bx lr.
// ============================================================================
    .global rc_asm_hle_OS_DisableInterrupts
    .align 2
rc_asm_hle_OS_DisableInterrupts:
    cmp     r8, #10
    bxle    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r12, r11, #0x1F
    cmp     r12, #0x10
    bxeq    lr
    orr     r1, r11, #0x80
    str     r1, [r9, #OFF_CPSR]
    and     r0, r11, #0x80
    sub     r8, r8, #5
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_EnableInterrupts
    .align 2
rc_asm_hle_OS_EnableInterrupts:
    cmp     r8, #10
    bxle    lr
    asm_hle_check_stop_exit RC_ADDR_OS_ENABLE_IRQ
    ldr     r11, [r9, #OFF_CPSR]
    and     r12, r11, #0x1F
    cmp     r12, #0x10
    bxeq    lr
    bic     r1, r11, #0x80
    str     r1, [r9, #OFF_CPSR]
    and     r0, r11, #0x80
    sub     r8, r8, #5
    ldr     r11, [r9, #OFF_STOP]
    ldr     r12, [r9, #OFF_R14]
    cmp     r11, #0
    bne     rc_asm_exit_at
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_RestoreInterrupts
    .align 2
rc_asm_hle_OS_RestoreInterrupts:
    cmp     r8, #12
    bxle    lr
    asm_hle_check_stop_exit RC_ADDR_OS_RESTORE_IRQ
    bics    r12, r0, #0x80
    bxne    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r12, r11, #0x1F
    cmp     r12, #0x10
    bxeq    lr
    mov     r1, r11
    bic     r2, r11, #0x80
    orr     r2, r2, r0
    str     r2, [r9, #OFF_CPSR]
    and     r0, r11, #0x80
    sub     r8, r8, #6
    ldr     r11, [r9, #OFF_STOP]
    ldr     r12, [r9, #OFF_R14]
    cmp     r11, #0
    beq     rc_asm_indirect_nof
    tst     r2, #0x80
    beq     rc_asm_exit_at
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_DisableInterrupts_IrqAndFiq
    .align 2
rc_asm_hle_OS_DisableInterrupts_IrqAndFiq:
    cmp     r8, #10
    bxle    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r12, r11, #0x1F
    cmp     r12, #0x10
    bxeq    lr
    orr     r1, r11, #0xC0
    str     r1, [r9, #OFF_CPSR]
    and     r0, r11, #0xC0
    sub     r8, r8, #5
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_RestoreInterrupts_IrqAndFiq
    .align 2
rc_asm_hle_OS_RestoreInterrupts_IrqAndFiq:
    cmp     r8, #12
    bxle    lr
    asm_hle_check_stop_exit RC_ADDR_OS_RESTORE_IRQ_FIQ
    bics    r12, r0, #0xC0
    bxne    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r12, r11, #0x1F
    cmp     r12, #0x10
    bxeq    lr
    mov     r1, r11
    bic     r2, r11, #0xC0
    orr     r2, r2, r0
    str     r2, [r9, #OFF_CPSR]
    and     r0, r11, #0xC0
    sub     r8, r8, #6
    ldr     r11, [r9, #OFF_STOP]
    ldr     r12, [r9, #OFF_R14]
    cmp     r11, #0
    beq     rc_asm_indirect_nof
    tst     r2, #0x80
    beq     rc_asm_exit_at
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_GetCpsrIrq
    .align 2
rc_asm_hle_OS_GetCpsrIrq:
    cmp     r8, #6
    bxle    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r0, r11, #0x80
    sub     r8, r8, #3
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_GetProcMode
    .align 2
rc_asm_hle_OS_GetProcMode:
    cmp     r8, #6
    bxle    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r0, r11, #0x1F
    sub     r8, r8, #3
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// Pure-ASM VFP u32_div (__aeabi_uidivmod, 0x020F2BA4): exact 53-bit double quotient
// for all 32-bit unsigned pairs (error <= 2^-21 of 1/d), zero spill, zero MRS/MSR!
    .global rc_asm_hle_u32_div
    .align 2
rc_asm_hle_u32_div:
    cmp     r8, #44
    bxle    lr
    cmp     r1, #0
    bxeq    lr
    asm_hle_check_stop
    mov     r12, r0
    vmov    s0, r0
    vmov    s2, r1
    vcvt.f64.u32 d0, s0
    vcvt.f64.u32 d1, s2
    vdiv.f64 d0, d0, d1
    vcvt.u32.f64 s0, d0
    vmov    r0, s0
    mls     r3, r0, r1, r12
    mov     r1, r3
    mov     r2, #0
    sub     r8, r8, #28
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// Pure-ASM VFP s32_div (__aeabi_idivmod, 0x020F2998): exact 53-bit double signed
// quotient (vcvt.s32.f64 always truncates toward zero), zero spill, zero MRS/MSR!
    .global rc_asm_hle_s32_div
    .align 2
rc_asm_hle_s32_div:
    cmp     r8, #48
    bxle    lr
    cmp     r1, #0
    bxeq    lr
    asm_hle_check_stop
    cmn     r1, #1
    bne     1f
    cmp     r0, #0x80000000
    bxeq    lr
1:  mov     r12, r0
    vmov    s0, r0
    vmov    s2, r1
    vcvt.f64.s32 d0, s0
    vcvt.f64.s32 d1, s2
    vdiv.f64 d0, d0, d1
    vcvt.s32.f64 s0, d0
    vmov    r0, s0
    mls     r3, r0, r1, r12
    mov     r1, r3
    mov     r2, #0
    sub     r8, r8, #32
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// Pure-ASM + AAPCS 64-bit unsigned div/mod (0x020F2900 _u64_div_f / 0x020F290C _u64_mod_f):
// 32-bit inputs use exact VFP 53-bit double division (~18 cyc); true 64-bit inputs call
// AAPCS rc_asm_c_uldiv/rc_asm_c_ulmod directly with zero stack spills (r4..r10 preserved!).
    .global rc_asm_hle_uldiv
    .align 2
rc_asm_hle_uldiv:
    orrs    r12, r2, r3
    bxeq    lr
    asm_hle_check_stop
    orrs    r12, r1, r3
    bne     .L_uldiv_64
    cmp     r8, #44
    bxle    lr
    cmp     r0, r2
    blo     .L_uldiv_32_lt
    vmov    s0, r0
    vmov    s2, r2
    vcvt.f64.u32 d0, s0
    vcvt.f64.u32 d1, s2
    vdiv.f64 d0, d0, d1
    vcvt.u32.f64 s0, d0
    vmov    r0, s0
    mov     r1, #0
    sub     r8, r8, #36
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_uldiv_32_lt:
    mov     r0, #0
    mov     r1, #0
    sub     r8, r8, #24
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_uldiv_64:
    cmp     r8, #140
    bxle    lr
    blx     rc_asm_c_uldiv
    sub     r8, r8, #120
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_ulmod
    .align 2
rc_asm_hle_ulmod:
    orrs    r12, r2, r3
    bxeq    lr
    asm_hle_check_stop
    orrs    r12, r1, r3
    bne     .L_ulmod_64
    cmp     r8, #44
    bxle    lr
    cmp     r0, r2
    blo     .L_ulmod_32_lt
    vmov    s0, r0
    vmov    s2, r2
    vcvt.f64.u32 d0, s0
    vcvt.f64.u32 d1, s2
    vdiv.f64 d0, d0, d1
    vcvt.u32.f64 s0, d0
    vmov    r12, s0
    mls     r0, r12, r2, r0
    mov     r1, #0
    sub     r8, r8, #36
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_ulmod_32_lt:
    mov     r1, #0
    sub     r8, r8, #24
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_ulmod_64:
    cmp     r8, #140
    bxle    lr
    blx     rc_asm_c_ulmod
    sub     r8, r8, #120
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// Pure-ASM NEON MI_Copy{32,36,48,64}B (MainRAM non-overlapping inactive-page fast path):
// Zero spill, zero C++ call, zero MRS/MSR; falls back cleanly via bx lr on any guard fail.
    .macro asm_hle_mi_copy name, bytes, cost, addr
    .global \name
    .align 2
\name:
    cmp     r8, #(\cost + 8)
    bxle    lr
    asm_hle_check_stop_exit \addr
    orr     r12, r0, r1
    tst     r12, #3
    bxne    lr
    sub     r12, r0, #0x02000000
    movw    r11, #((0x00400000 - \bytes) & 0xFFFF)
    movt    r11, #((0x00400000 - \bytes) >> 16)
    cmp     r12, r11
    bxhs    lr
    sub     r12, r1, #0x02000000
    cmp     r12, r11
    bxhs    lr
    sub     r11, r1, r0
    add     r11, r11, #(\bytes - 1)
    cmp     r11, #(2 * \bytes - 1)
    bxlo    lr
    add     r11, r12, #(\bytes - 1)
    eor     r11, r11, r12
    lsrs    r11, r11, #12
    bxne    lr
    movw    r11, #:lower16:rc_ram_page_active
    movt    r11, #:upper16:rc_ram_page_active
    ldrb    r11, [r11, r12, lsr #12]
    cmp     r11, #0
    bxne    lr
    @ Committed! r12 = dst_off; compute host pointers
    add     r11, r10, r12           @ r11 = host dst
    sub     r12, r0, #0x02000000
    add     r12, r10, r12           @ r12 = host src
    .if \bytes == 32
    vld1.32 {q0, q1}, [r12]
    vst1.32 {q0, q1}, [r11]
    ldr     lr, [r12, #20]
    ldr     r2, [r12, #24]
    ldr     r3, [r12, #28]
    str     lr, [r9, #OFF_R12]
    add     r0, r0, #32
    add     r1, r1, #32
    .elseif \bytes == 36
    vld1.32 {q0, q1}, [r12]!
    vst1.32 {q0, q1}, [r11]!
    ldr     lr, [r12]
    str     lr, [r11]
    str     lr, [r9, #OFF_R12]
    ldmdb   r12, {r2, r3}
    add     r0, r0, #36
    add     r1, r1, #36
    .elseif \bytes == 48
    vld1.32 {q0, q1}, [r12]!
    vld1.32 {q2}, [r12]
    vst1.32 {q0, q1}, [r11]!
    vst1.32 {q2}, [r11]
    add     r12, r12, #4
    ldmia   r12, {r2, r3, lr}
    str     lr, [r9, #OFF_R12]
    add     r0, r0, #48
    add     r1, r1, #48
    .elseif \bytes == 64
    vld1.32 {q0, q1}, [r12]!
    vld1.32 {q2, q3}, [r12]
    vst1.32 {q0, q1}, [r11]!
    vst1.32 {q2, q3}, [r11]
    add     r12, r12, #16
    ldmia   r12, {r0, r2, r3, lr}
    str     lr, [r9, #OFF_R12]
    add     r1, r1, #64
    .endif
    sub     r8, r8, #\cost
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
    .endm

    asm_hle_mi_copy rc_asm_hle_MI_Copy32B, 32, 24, RC_ADDR_MI_COPY32B
    asm_hle_mi_copy rc_asm_hle_MI_Copy36B, 36, 26, RC_ADDR_MI_COPY36B
    asm_hle_mi_copy rc_asm_hle_MI_Copy48B, 48, 32, RC_ADDR_MI_COPY48B
    asm_hle_mi_copy rc_asm_hle_MI_Copy64B, 64, 40, RC_ADDR_MI_COPY64B

// ============================================================================
// Pure-ASM NEON/GPU HLEs with exact partial-slice progress for MI_CpuFill16,
// MI_CpuCopy16, MI_CpuFill32, MI_CpuCopy32, MI_Send32, MI_CpuFill8, MI_CpuCopy8.
// Eliminates rc_asm_try_loop spills on MainRAM/DTCM AND Palette/VRAM/OAM bursts!
// ============================================================================
    @ Helper: validate guest write range [r4, r4 + r6) in MainRAM (inactive pages) or DTCM.
    @ Input:  r4 = guest dst, r6 = size (>0, <=0x40000), r9 = cpu, r10 = MainRAM
    @ Output: r4 = host dst ptr (or 0 on reject). Clobbers r7, r11, r12.
    .align 2
.L_hle_resolve_dst_range:
    sub     r11, r4, #0x02000000
    add     r7, r11, r6
    cmp     r11, #0x00400000
    bhs     .L_hle_dr_dtcm
    cmp     r7, #0x00400000
    bhi     .L_hle_dr_fail
    push    {r5, lr}
    lsr     r4, r11, #12
    sub     r7, r7, #1
    lsr     r7, r7, #12
    movw    r12, #:lower16:rc_ram_page_active
    movt    r12, #:upper16:rc_ram_page_active
.L_hle_dr_pg:
    ldrb    r5, [r12, r4]
    cmp     r5, #0
    bne     .L_hle_dr_pg_fail
    add     r4, r4, #1
    cmp     r4, r7
    bls     .L_hle_dr_pg
    add     r4, r10, r11
    pop     {r5, pc}
.L_hle_dr_pg_fail:
    mov     r4, #0
    pop     {r5, pc}
.L_hle_dr_dtcm:
    sub     r11, r11, #0x007E0000
    add     r7, r11, r6
    cmp     r11, #0x4000
    bhs     .L_hle_dr_fail
    cmp     r7, #0x4000
    bhi     .L_hle_dr_fail
    add     r12, r9, #0x8100
    ldr     r12, [r12, #0x24]       @ DTCM ptr
    add     r4, r12, r11
    bx      lr
.L_hle_dr_fail:
    mov     r4, #0
    bx      lr

    @ Compatibility wrapper: r1 = guest dst, r2 = size -> r4 = host dst (or 0)
    .align 2
.L_hle_resolve_dst:
    mov     r4, r1
    mov     r6, r2
    b       .L_hle_resolve_dst_range

    @ Helper: validate guest read range [r5, r5 + r6) in MainRAM or DTCM.
    @ Input:  r5 = guest src, r6 = size (>0, <=0x40000), r9 = cpu, r10 = MainRAM
    @ Output: r5 = host src ptr (or 0 on reject). Clobbers r7, r11, r12.
    .align 2
.L_hle_resolve_src_range:
    sub     r11, r5, #0x02000000
    add     r7, r11, r6
    cmp     r11, #0x00400000
    bhs     .L_hle_sr_dtcm
    cmp     r7, #0x00400000
    bhi     .L_hle_sr_fail
    add     r5, r10, r11
    bx      lr
.L_hle_sr_dtcm:
    sub     r11, r11, #0x007E0000
    add     r7, r11, r6
    cmp     r11, #0x4000
    bhs     .L_hle_sr_fail
    cmp     r7, #0x4000
    bhi     .L_hle_sr_fail
    add     r12, r9, #0x8100
    ldr     r12, [r12, #0x24]
    add     r5, r12, r11
    bx      lr
.L_hle_sr_fail:
    mov     r5, #0
    bx      lr

    @ Compatibility wrapper: r0 = guest src, r2 = size -> r5 = host src (or 0)
    .align 2
.L_hle_resolve_src:
    mov     r5, r0
    mov     r6, r2
    b       .L_hle_resolve_src_range

    .global rc_asm_hle_MI_CpuFill16
    .align 2
rc_asm_hle_MI_CpuFill16:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_FILL16
    cmp     r2, #0
    bxlt    lr
    beq     .L_f16_zero
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r1, r2
    tst     r12, #1
    bxne    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL16
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    mov     r5, #0                  @ cur_off = 0
    mov     r6, r2                  @ rem = size
    mov     r7, #16                 @ entry overhead
    b       .L_f16_common

    .global rc_asm_hle_MI_CpuFill16_Loop
    .align 2
rc_asm_hle_MI_CpuFill16_Loop:
    asm_hle_check_stop
    cmp     r3, #0
    bxlt    lr
    cmp     r3, r2
    bge     .L_f16_lp_done
    sub     r11, r2, r3
    cmp     r11, #0x40000
    bxhi    lr
    orr     r12, r1, r2
    orr     r12, r12, r3
    tst     r12, #1
    bxne    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL16_LOOP
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    mov     r5, r3                  @ cur_off = r3
    mov     r6, r11                 @ rem = r2 - r3
    mov     r7, #12                 @ loop overhead
.L_f16_common:
    lsr     r11, r6, #1             @ n = rem >> 1
    add     r12, r11, r11, lsl #4   @ n * 17
    add     r12, r12, r7            @ full_cost
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_f16_full_setup
    add     r4, r8, #16
    movw    r7, #0x0F10
    movt    r7, #0x0F0F
    umull   r7, r4, r4, r7          @ k = (RcLeft + 16) / 17 >= 1
    cmp     r4, r11
    bhs     .L_f16_full_setup
    lsl     r6, r4, #1              @ bytes_k = k * 2 < rem
    add     r12, r4, r4, lsl #4     @ cost = k * 17
    mov     r7, #1                  @ is_partial = 1
    b       .L_f16_exec
.L_f16_full_setup:
    mov     r7, #0                  @ is_partial = 0
.L_f16_exec:
    push    {r7, r12}               @ +8B = 32B, 8B aligned ([sp,#0]=partial, [sp,#4]=cost)
    add     r4, r1, r5              @ guest dst = r1 + cur_off
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_f16_gpu
    mov     r11, r6
    uxth    r7, r0
    orr     r7, r7, r7, lsl #16
    cmp     r11, #16
    blo     .L_f16_w4
    vdup.32 q0, r7
.L_f16_q16:
    vst1.8  {q0}, [r4]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_f16_q16
.L_f16_w4:
    cmp     r11, #4
    blo     .L_f16_h2
.L_f16_w4_lp:
    str     r7, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_f16_w4_lp
.L_f16_h2:
    cmp     r11, #2
    strhhs  r0, [r4]
    b       .L_f16_commit
.L_f16_gpu:
    add     r11, r1, r5
    lsr     r12, r11, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_f16_fail_pop2
    push    {r0-r3}                 @ +16B = 48B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r11                 @ dstAddr
    uxth    r1, r0                  @ val16
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_fill16_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_f16_fail_pop2
.L_f16_commit:
    pop     {r7, r12}
    add     r3, r5, r6              @ new r3 = cur_off + bytes_filled
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_f16_partial_exit
    pop     {r4-r7, r11, lr}
    cmp     r0, r0                  @ APSR = EQ (0x60000000)
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_f16_partial_exit:
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL16_LOOP
    b       rc_asm_exit_at
.L_f16_fail_pop2:
    add     sp, sp, #8
    pop     {r4-r7, r11, pc}
.L_f16_lp_done:
    cmp     r8, #20
    bxle    lr
    cmp     r3, r2
    sub     r8, r8, #12
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_f16_zero:
    cmp     r8, #24
    bxle    lr
    mov     r3, #0
    sub     r8, r8, #16
    cmp     r0, r0
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MI_CpuCopy16
    .align 2
rc_asm_hle_MI_CpuCopy16:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_COPY16
    cmp     r2, #0
    bxlt    lr
    beq     .L_c16_zero
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r0, r1
    orr     r12, r12, r2
    tst     r12, #1
    bxne    lr
    sub     r11, r1, r0
    cmp     r11, r2
    bxlo    lr
    sub     r11, r0, r1
    cmp     r11, r2
    bxlo    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY16
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    mov     r5, #0                  @ cur_off = 0
    mov     r6, r2                  @ rem = size
    mov     r7, #18                 @ entry overhead
    b       .L_c16_common

    .global rc_asm_hle_MI_CpuCopy16_Loop
    .align 2
rc_asm_hle_MI_CpuCopy16_Loop:
    asm_hle_check_stop
    ldr     r12, [r9, #OFF_R12]     @ cur_off = guest ip
    cmp     r12, #0
    bxlt    lr
    cmp     r12, r2
    bge     .L_c16_lp_done
    sub     r11, r2, r12            @ rem = r2 - cur_off
    cmp     r11, #0x40000
    bxhi    lr
    orr     r12, r12, r0
    orr     r12, r12, r1
    orr     r12, r12, r2
    tst     r12, #1
    bxne    lr
    sub     r12, r1, r0
    cmp     r12, r11
    bxlo    lr
    sub     r12, r0, r1
    cmp     r12, r11
    bxlo    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY16_LOOP
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    ldr     r5, [r9, #OFF_R12]      @ cur_off
    mov     r6, r11                 @ rem
    mov     r7, #12                 @ loop overhead
.L_c16_common:
    lsr     r11, r6, #1             @ n = rem >> 1
    add     r12, r11, r11, lsl #1   @ n * 3
    lsl     r12, r12, #3            @ n * 24
    add     r12, r12, r7            @ full_cost
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_c16_full_setup
    add     r4, r8, #23
    movw    r7, #0xAAAB
    movt    r7, #0x0AAA
    umull   r7, r4, r4, r7          @ k = (RcLeft + 23) / 24 >= 1
    cmp     r4, r11
    bhs     .L_c16_full_setup
    lsl     r6, r4, #1              @ bytes_k = k * 2 < rem
    add     r12, r4, r4, lsl #1
    lsl     r12, r12, #3            @ cost = k * 24
    mov     r7, #1                  @ is_partial = 1
    b       .L_c16_exec
.L_c16_full_setup:
    mov     r7, #0
.L_c16_exec:
    push    {r5, r7, r11, r12}      @ +16B = 40B, 8B aligned ([sp,#0]=cur_off,[sp,#4]=partial,[sp,#12]=cost)
    add     r5, r0, r5              @ guest src = r0 + cur_off
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_c16_fail_pop4
    ldr     r11, [sp, #0]           @ cur_off
    add     r4, r1, r11             @ guest dst = r1 + cur_off
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_c16_gpu
    sub     r11, r6, #2
    ldrh    r3, [r5, r11]           @ exit/progress R3 = last copied halfword
    mov     r11, r6
    cmp     r11, #16
    blo     .L_c16_w4
.L_c16_q16:
    vld1.8  {q0}, [r5]!
    vst1.8  {q0}, [r4]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_c16_q16
.L_c16_w4:
    cmp     r11, #4
    blo     .L_c16_h2
.L_c16_w4_lp:
    ldr     r7, [r5], #4
    str     r7, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_c16_w4_lp
.L_c16_h2:
    cmp     r11, #2
    ldrhhs  r7, [r5]
    strhhs  r7, [r4]
    b       .L_c16_commit
.L_c16_gpu:
    ldr     r11, [sp, #0]           @ cur_off
    add     r11, r1, r11            @ guest dst
    lsr     r12, r11, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_c16_fail_pop4
    push    {r0-r3}                 @ +16B = 56B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r11                 @ dstAddr
    mov     r1, r5                  @ host src ptr
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_copy_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_c16_fail_pop4
    sub     r11, r6, #2
    ldrh    r3, [r5, r11]           @ exit/progress R3 = last copied halfword
.L_c16_commit:
    pop     {r5, r7, r11, r12}      @ r5=cur_off, r7=is_partial, r12=cost
    add     r5, r5, r6              @ new cur_off
    str     r5, [r9, #OFF_R12]      @ guest ip = new cur_off
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_c16_partial_exit
    pop     {r4-r7, r11, lr}
    cmp     r0, r0                  @ APSR = EQ
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_c16_partial_exit:
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY16_LOOP
    b       rc_asm_exit_at
.L_c16_fail_pop4:
    add     sp, sp, #16
    pop     {r4-r7, r11, pc}
.L_c16_lp_done:
    cmp     r8, #20
    bxle    lr
    ldr     r12, [r9, #OFF_R12]
    cmp     r12, r2
    sub     r8, r8, #12
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_c16_zero:
    cmp     r8, #26
    bxle    lr
    mov     r12, #0
    str     r12, [r9, #OFF_R12]
    sub     r8, r8, #18
    cmp     r0, r0
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MI_CpuFill32
    .align 2
rc_asm_hle_MI_CpuFill32:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_FILL32
    cmp     r2, #0
    bxlt    lr
    beq     .L_f32_zero
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r1, r2
    tst     r12, #3
    bxne    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL32
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r5, r1, r2              @ end_dst
    mov     r6, r2                  @ rem
    mov     r7, #14                 @ entry overhead
    b       .L_f32_common

    .global rc_asm_hle_MI_CpuFill32_Loop
    .align 2
rc_asm_hle_MI_CpuFill32_Loop:
    asm_hle_check_stop
    ldr     r12, [r9, #OFF_R12]     @ end_dst
    cmp     r1, r12
    bge     .L_f32_lp_done
    sub     r11, r12, r1            @ rem
    cmp     r11, #0x40000
    bxhi    lr
    orr     r12, r1, r11
    tst     r12, #3
    bxne    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL32_LOOP
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    ldr     r5, [r9, #OFF_R12]      @ end_dst
    mov     r6, r11                 @ rem
    mov     r7, #10                 @ loop overhead
.L_f32_common:
    lsr     r11, r6, #2             @ n = rem >> 2
    add     r12, r11, r11, lsl #1   @ n * 3
    lsl     r12, r12, #2            @ n * 12
    add     r12, r12, r7            @ full_cost
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_f32_full_setup
    add     r4, r8, #11
    movw    r7, #0x5556
    movt    r7, #0x1555
    umull   r7, r4, r4, r7          @ k = (RcLeft + 11) / 12 >= 1
    cmp     r4, r11
    bhs     .L_f32_full_setup
    lsl     r6, r4, #2              @ bytes_k = k * 4 < rem
    add     r12, r4, r4, lsl #1
    lsl     r12, r12, #2            @ cost = k * 12
    mov     r7, #1
    b       .L_f32_exec
.L_f32_full_setup:
    mov     r7, #0
.L_f32_exec:
    push    {r7, r12}               @ +8B = 32B, 8B aligned
    mov     r4, r1
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_f32_gpu
    mov     r11, r6
    cmp     r11, #16
    blo     .L_f32_w4
    vdup.32 q0, r0
.L_f32_q16:
    vst1.32 {q0}, [r4]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_f32_q16
.L_f32_w4:
    cmp     r11, #4
    blo     .L_f32_commit
.L_f32_w4_lp:
    str     r0, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_f32_w4_lp
    b       .L_f32_commit
.L_f32_gpu:
    lsr     r12, r1, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_f32_fail_pop2
    push    {r0-r3}                 @ +16B = 48B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r1                  @ dstAddr
    mov     r1, r0                  @ val32
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_fill32_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_f32_fail_pop2
.L_f32_commit:
    pop     {r7, r12}
    add     r1, r1, r6              @ advance dst (r2 untouched!)
    str     r5, [r9, #OFF_R12]      @ guest ip = end_dst
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_f32_partial_exit
    pop     {r4-r7, r11, lr}
    cmp     r0, r0                  @ APSR = EQ
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_f32_partial_exit:
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL32_LOOP
    b       rc_asm_exit_at
.L_f32_fail_pop2:
    add     sp, sp, #8
    pop     {r4-r7, r11, pc}
.L_f32_lp_done:
    cmp     r8, #18
    bxle    lr
    cmp     r1, r12
    sub     r8, r8, #10
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_f32_zero:
    cmp     r8, #22
    bxle    lr
    str     r1, [r9, #OFF_R12]
    sub     r8, r8, #14
    cmp     r0, r0
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MI_CpuCopy32
    .align 2
rc_asm_hle_MI_CpuCopy32:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_COPY32
    cmp     r2, #0
    bxlt    lr
    beq     .L_c32_zero
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r0, r1
    orr     r12, r12, r2
    tst     r12, #3
    bxne    lr
    sub     r11, r1, r0
    cmp     r11, r2
    bxlo    lr
    sub     r11, r0, r1
    cmp     r11, r2
    bxlo    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY32
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r4, r1, r2              @ end_dst
    mov     r6, r2                  @ rem
    mov     r7, #16                 @ entry overhead
    b       .L_c32_common

    .global rc_asm_hle_MI_CpuCopy32_Loop
    .align 2
rc_asm_hle_MI_CpuCopy32_Loop:
    asm_hle_check_stop
    ldr     r12, [r9, #OFF_R12]     @ end_dst
    cmp     r1, r12
    bge     .L_c32_lp_done
    sub     r11, r12, r1            @ rem
    cmp     r11, #0x40000
    bxhi    lr
    orr     r12, r0, r1
    orr     r12, r12, r11
    tst     r12, #3
    bxne    lr
    sub     r12, r1, r0
    cmp     r12, r11
    bxlo    lr
    sub     r12, r0, r1
    cmp     r12, r11
    bxlo    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY32_LOOP
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    ldr     r4, [r9, #OFF_R12]      @ end_dst
    mov     r6, r11                 @ rem
    mov     r7, #12                 @ loop overhead
.L_c32_common:
    lsr     r11, r6, #2             @ n = rem >> 2
    add     r12, r11, r11, lsl #1   @ n * 3
    add     r12, r12, r11, lsl #4   @ n * 19
    add     r12, r12, r7            @ full_cost
    add     r5, r12, #8
    cmp     r8, r5
    bgt     .L_c32_full_setup
    add     r5, r8, #18
    movw    r7, #0x435F
    movt    r7, #0x0D79
    umull   r7, r5, r5, r7          @ k = (RcLeft + 18) / 19 >= 1
    cmp     r5, r11
    bhs     .L_c32_full_setup
    lsl     r6, r5, #2              @ bytes_k = k * 4 < rem
    add     r12, r5, r5, lsl #1
    add     r12, r12, r5, lsl #4    @ cost = k * 19
    mov     r7, #1
    b       .L_c32_exec
.L_c32_full_setup:
    mov     r7, #0
.L_c32_exec:
    push    {r4, r7, r11, r12}      @ +16B = 40B, 8B aligned ([sp,#0]=end_dst,[sp,#4]=partial,[sp,#12]=cost)
    mov     r5, r0
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_c32_fail_pop4
    mov     r4, r1
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_c32_gpu
    sub     r11, r6, #4
    ldr     r2, [r5, r11]           @ exit/progress R2 = last copied word
    mov     r11, r6
    cmp     r11, #16
    blo     .L_c32_w4
.L_c32_q16:
    vld1.32 {q0}, [r5]!
    vst1.32 {q0}, [r4]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_c32_q16
.L_c32_w4:
    cmp     r11, #4
    blo     .L_c32_commit
.L_c32_w4_lp:
    ldr     r7, [r5], #4
    str     r7, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_c32_w4_lp
    b       .L_c32_commit
.L_c32_gpu:
    lsr     r12, r1, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_c32_fail_pop4
    push    {r0-r3}                 @ +16B = 56B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r1                  @ dstAddr
    mov     r1, r5                  @ host src ptr
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_copy_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_c32_fail_pop4
    sub     r11, r6, #4
    ldr     r2, [r5, r11]
.L_c32_commit:
    pop     {r4, r7, r11, r12}      @ r4=end_dst, r7=partial, r12=cost
    add     r0, r0, r6
    add     r1, r1, r6
    str     r4, [r9, #OFF_R12]
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_c32_partial_exit
    pop     {r4-r7, r11, lr}
    cmp     r0, r0                  @ APSR = EQ
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_c32_partial_exit:
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY32_LOOP
    b       rc_asm_exit_at
.L_c32_fail_pop4:
    add     sp, sp, #16
    pop     {r4-r7, r11, pc}
.L_c32_lp_done:
    cmp     r8, #20
    bxle    lr
    cmp     r1, r12
    sub     r8, r8, #12
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_c32_zero:
    cmp     r8, #24
    bxle    lr
    str     r1, [r9, #OFF_R12]
    sub     r8, r8, #16
    cmp     r0, r0
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// ============================================================================
// Pure-ASM inline HLEs for MI_Send32 (0x020D4830), MI_CpuFill8 (0x020D4994),
// MI_CpuCopy8 (0x020D4A50), and NNS_G3dGeBufferData_N (0x020C2528).
// Eliminates full register spill/reload & rc_asm_try_loop overhead on hot paths.
// ============================================================================
    .global rc_asm_hle_MI_Send32
    .align 2
rc_asm_hle_MI_Send32:
    asm_hle_check_stop_exit RC_ADDR_MI_SEND32
    movw    r12, #0x0400
    movt    r12, #0x0400
    cmp     r1, r12
    bxne    lr
    cmp     r2, #0
    beq     .L_s32_zero
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r0, r2
    tst     r12, #3
    bxne    lr
    lsr     r11, r2, #2             @ words = size >> 2
    lsl     r12, r11, #4            @ words * 16
    sub     r12, r12, r11, lsl #1   @ words * 14
    add     r12, r12, #12           @ cost = words * 14 + 12
    cmp     r8, r12
    ble     .L_s32_partial
    push    {r4-r7, r12, lr}        @ [sp,#16]=cost, [sp,#20]=fallback_lr (24B, 8B aligned)
    bl      .L_hle_resolve_src
    cmp     r5, #0
    beq     .L_s32_fail
.L_s32_do_full:
    push    {r0-r3}                 @ +16B = 40B, 8B aligned
    mov     r0, r9
    mov     r1, r5
    lsr     r2, r2, #2
    blx     rc_asm_c_send32_gxfifo
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_s32_fail
    sub     r6, r2, #4
    ldr     r11, [r5, r6]           @ last sent word
    add     r0, r0, r2              @ exit R0 = src + size
    mov     r2, r11                 @ exit R2 = last word
    pop     {r4-r7, r12, lr}
    str     r0, [r9, #OFF_R12]      @ exit R12 = src + size
    sub     r8, r8, r12
    ldr     r11, [r9, #OFF_STOP]
    ldr     r12, [r9, #OFF_R14]
    cmp     r11, #0
    beq     1f
    bics    r11, r11, #0xFF00
    bne     2f
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    bne     1f
2:  cmp     r0, r0                  @ APSR = EQ
    b       rc_asm_exit_at
1:  cmp     r0, r0                  @ APSR = EQ
    b       rc_asm_indirect_nof
.L_s32_partial:
    @ Yield cleanly at entry if RcLeft <= 0 (eliminates 0x020D4834 loop trap!)
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_SEND32
    b       rc_asm_exit_at
1:  push    {r4-r7, r12, lr}        @ [sp,#16]=cost, [sp,#20]=fallback_lr (24B, 8B aligned)
    bl      .L_hle_resolve_src
    cmp     r5, #0
    beq     .L_s32_fail
    add     r4, r8, #13
    movw    r12, #0x2493
    movt    r12, #0x9249
    umull   r7, r6, r4, r12
    lsr     r6, r6, #3              @ k = (RcLeft + 13) / 14 >= 1, RcLeft - k*14 <= 0
    lsr     r11, r2, #2             @ recompute words (clobbered by .L_hle_resolve_src)
    cmp     r6, r11                 @ k >= words -> finish entire burst and exit at R14
    bhs     .L_s32_do_full
    push    {r0-r3}                 @ +16B = 40B, 8B aligned
    mov     r0, r9
    mov     r1, r5
    mov     r2, r6
    blx     rc_asm_c_send32_gxfifo
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_s32_fail
    lsl     r4, r6, #2              @ bytes_k = k * 4
    add     r0, r0, r4              @ advance src
    sub     r2, r2, r4              @ remaining size (>= 4)
    lsl     r7, r6, #4
    sub     r7, r7, r6, lsl #1      @ k * 14
    sub     r8, r8, r7              @ RcLeft <= 0
    pop     {r4-r7, r12, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_SEND32            @ resume cleanly at MI_Send32 entry next slice
    b       rc_asm_exit_at
.L_s32_fail:
    pop     {r4-r7, r12, pc}
.L_s32_zero:
    cmp     r8, #12
    bxle    lr
    str     r0, [r9, #OFF_R12]
    sub     r8, r8, #8
    cmp     r0, r0
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MI_CpuFill8
    .align 2
rc_asm_hle_MI_CpuFill8:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_FILL8
    cmp     r2, #0
    bxeq    lr
    cmp     r2, #0x40000
    bxhi    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL8
    b       rc_asm_exit_at
1:  lsr     r11, r2, #2
    rsb     r12, r11, r11, lsl #3   @ (size >> 2) * 7
    add     r12, r12, #24           @ full_cost
    push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_f8_full_setup
    cmp     r2, #4
    blo     .L_f8_full_setup
    add     r4, r8, #6
    movw    r7, #0x4925
    movt    r7, #0x2492
    umull   r7, r4, r4, r7          @ k_words = (RcLeft + 6) / 7 >= 1
    lsl     r6, r4, #2              @ bytes_k = k_words * 4
    cmp     r6, r2
    bhs     .L_f8_full_setup
    rsb     r12, r4, r4, lsl #3     @ cost = k_words * 7
    mov     r7, #1                  @ is_partial = 1
    b       .L_f8_exec
.L_f8_full_setup:
    mov     r6, r2
    mov     r7, #0
.L_f8_exec:
    push    {r7, r12}               @ +8B = 32B, 8B aligned
    mov     r4, r0
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_f8_gpu
    uxtb    r7, r1
    orr     r7, r7, r7, lsl #8
    orr     r7, r7, r7, lsl #16
    mov     r11, r6
    cmp     r11, #16
    blo     .L_f8_w4
    vdup.32 q0, r7
.L_f8_q16:
    vst1.8  {q0}, [r4]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_f8_q16
.L_f8_w4:
    cmp     r11, #4
    blo     .L_f8_b1
.L_f8_w4_lp:
    str     r7, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_f8_w4_lp
.L_f8_b1:
    cmp     r11, #0
    beq     .L_f8_commit
.L_f8_b1_lp:
    strb    r1, [r4], #1
    subs    r11, r11, #1
    bne     .L_f8_b1_lp
    b       .L_f8_commit
.L_f8_gpu:
    orr     r12, r0, r6
    tst     r12, #3
    bne     .L_f8_fail_pop2
    lsr     r12, r0, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_f8_fail_pop2
    uxtb    r7, r1
    orr     r7, r7, r7, lsl #8
    orr     r7, r7, r7, lsl #16
    push    {r0-r3}                 @ +16B = 48B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r0                  @ dstAddr
    mov     r1, r7                  @ val32
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_fill32_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_f8_fail_pop2
.L_f8_commit:
    pop     {r7, r12}
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_f8_partial_exit
    bic     r6, r2, #1
    add     r0, r0, r6              @ exit R0 = dst + (size & ~1)
    and     r2, r2, #1              @ exit R2 = size & 1
    pop     {r4-r7, r11, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_f8_partial_exit:
    add     r0, r0, r6
    sub     r2, r2, r6
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL8
    b       rc_asm_exit_at
.L_f8_fail_pop2:
    add     sp, sp, #8
    pop     {r4-r7, r11, pc}

    .global rc_asm_hle_MI_CpuCopy8
    .align 2
rc_asm_hle_MI_CpuCopy8:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_COPY8
    cmp     r2, #0
    bxeq    lr
    cmp     r2, #0x40000
    bxhi    lr
    sub     r11, r1, r0
    cmp     r11, r2
    bxlo    lr
    sub     r11, r0, r1
    cmp     r11, r2
    bxlo    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY8
    b       rc_asm_exit_at
1:  lsr     r11, r2, #2
    add     r12, r11, r11, lsl #2   @ (size >> 2) * 5
    lsl     r12, r12, #1            @ (size >> 2) * 10
    add     r12, r12, #28
    push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_c8_full_setup
    cmp     r2, #4
    blo     .L_c8_full_setup
    add     r4, r8, #9
    movw    r7, #0x999A
    movt    r7, #0x1999
    umull   r7, r4, r4, r7          @ k_words = (RcLeft + 9) / 10 >= 1
    lsl     r6, r4, #2              @ bytes_k = k_words * 4
    cmp     r6, r2
    bhs     .L_c8_full_setup
    add     r12, r4, r4, lsl #2
    lsl     r12, r12, #1            @ cost = k_words * 10
    mov     r7, #1
    b       .L_c8_exec
.L_c8_full_setup:
    mov     r6, r2
    mov     r7, #0
.L_c8_exec:
    push    {r7, r12}               @ +8B = 32B, 8B aligned
    mov     r5, r0
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_c8_fail_pop2
    mov     r4, r1
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_c8_gpu
    mov     r11, r6
    cmp     r11, #16
    blo     .L_c8_w4
.L_c8_q16:
    vld1.8  {q0}, [r5]!
    vst1.8  {q0}, [r4]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_c8_q16
.L_c8_w4:
    cmp     r11, #4
    blo     .L_c8_b1
.L_c8_w4_lp:
    ldr     r7, [r5], #4
    str     r7, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_c8_w4_lp
.L_c8_b1:
    cmp     r11, #0
    beq     .L_c8_commit
.L_c8_b1_lp:
    ldrb    r7, [r5], #1
    strb    r7, [r4], #1
    subs    r11, r11, #1
    bne     .L_c8_b1_lp
    b       .L_c8_commit
.L_c8_gpu:
    orr     r12, r0, r1
    orr     r12, r12, r6
    tst     r12, #3
    bne     .L_c8_fail_pop2
    lsr     r12, r1, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_c8_fail_pop2
    push    {r0-r3}                 @ +16B = 48B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r1                  @ dstAddr
    mov     r1, r5                  @ host src ptr
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_copy_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_c8_fail_pop2
.L_c8_commit:
    pop     {r7, r12}
    sub     r8, r8, r12
    add     r0, r0, r6
    add     r1, r1, r6
    cmp     r7, #0
    bne     .L_c8_partial_exit
    mov     r2, #0
    pop     {r4-r7, r11, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_c8_partial_exit:
    sub     r2, r2, r6
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY8
    b       rc_asm_exit_at
.L_c8_fail_pop2:
    add     sp, sp, #8
    pop     {r4-r7, r11, pc}

    .global rc_asm_hle_NNS_G3dGeBufferData_N
    .align 2
rc_asm_hle_NNS_G3dGeBufferData_N:
    asm_hle_check_stop_exit RC_ADDR_NNS_G3D_BUF
    asm_mov_bss r11, RC_BSS_G3D_STATE_OFF
    add     r11, r10, r11           @ MainRAM + 0x1DD404 + VITA_BSS_SHIFT (NNS_G3dGeBuffer globals)
    ldr     r12, [r11, #0]          @ bufPtr
    ldr     r11, [r11, #4]          @ flag
    orr     r12, r12, #0
    cmp     r12, #0
    beq     .L_g3d_maybe_dir
    cmp     r11, #0
    bxeq    lr
    tst     r12, #3
    bxne    lr
    cmp     r2, #192
    bxhs    lr
    push    {r4-r7, r12, lr}        @ 24B (8B aligned); must not clobber r0..r3!
    sub     r6, r12, #0x02000000
    movw    r7, #0xFCFC
    movt    r7, #0x003F             @ 0x400000 - 772 = 0x3FFCFC
    cmp     r6, r7
    bhi     .L_g3d_buf_dtcm
    movw    r4, #:lower16:rc_ram_page_active
    movt    r4, #:upper16:rc_ram_page_active
    ldrb    r5, [r4, r6, lsr #12]
    cmp     r5, #0
    bne     .L_g3d_fail
    add     r7, r6, #768
    add     r7, r7, #3
    ldrb    r5, [r4, r7, lsr #12]
    cmp     r5, #0
    bne     .L_g3d_fail
    add     r4, r10, r6
    b       .L_g3d_buf_ok
.L_g3d_buf_dtcm:
    sub     r6, r6, #0x007E0000
    movw    r7, #(0x4000 - 772)
    cmp     r6, r7
    bhi     .L_g3d_fail
    add     r4, r9, #0x8100
    ldr     r4, [r4, #0x24]
    add     r4, r4, r6
.L_g3d_buf_ok:
    ldr     r6, [r4, #0]            @ idx = buf[0]
    add     r7, r6, #1
    add     r7, r7, r2
    cmp     r7, #192
    bhi     .L_g3d_fail
    add     r12, r2, r2, lsl #2     @ num * 5
    add     r12, r12, #28           @ cost = num * 5 + 28
    add     r11, r12, #8
    cmp     r8, r11
    ble     .L_g3d_fail
    cmp     r2, #0
    beq     .L_g3d_buf_store
    tst     r1, #3
    bne     .L_g3d_fail
    lsl     r11, r2, #2             @ bytes = num * 4
    sub     r5, r1, #0x02000000
    add     r7, r5, r11
    cmp     r5, #0x00400000
    bhs     .L_g3d_arg_dtcm
    cmp     r7, #0x00400000
    bhi     .L_g3d_fail
    add     r5, r10, r5
    b       .L_g3d_arg_ok
.L_g3d_arg_dtcm:
    sub     r5, r5, #0x007E0000
    add     r7, r5, r11
    cmp     r5, #0x4000
    bhs     .L_g3d_fail
    cmp     r7, #0x4000
    bhi     .L_g3d_fail
    add     r7, r9, #0x8100
    ldr     r7, [r7, #0x24]
    add     r5, r7, r5
.L_g3d_arg_ok:
    add     r7, r4, r6, lsl #2
    add     r7, r7, #8              @ &buf[2 + idx]
    cmp     r11, #16
    blo     .L_g3d_cp_w4
.L_g3d_cp_q16:
    vld1.32 {q0}, [r5]!
    vst1.32 {q0}, [r7]!
    sub     r11, r11, #16
    cmp     r11, #16
    bhs     .L_g3d_cp_q16
.L_g3d_cp_w4:
    cmp     r11, #4
    blo     .L_g3d_buf_store
.L_g3d_cp_w4_lp:
    ldr     lr, [r5], #4
    str     lr, [r7], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_g3d_cp_w4_lp
.L_g3d_buf_store:
    add     r7, r4, r6, lsl #2
    str     r0, [r7, #4]            @ buf[1 + idx] = cmd
    add     r6, r6, #1
    add     r6, r6, r2
    str     r6, [r4, #0]            @ buf[0] = idx + 1 + num
    sub     r8, r8, r12
    pop     {r4-r7, r12, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

.L_g3d_maybe_dir:
    cmp     r11, #0
    bxne    lr
    cmp     r2, #256
    bxhi    lr
    add     r11, r2, #1             @ num + 1
    lsl     r12, r11, #4
    sub     r12, r12, r11, lsl #1   @ (num + 1) * 14
    add     r12, r12, #24           @ cost
    add     r11, r12, #8
    cmp     r8, r11
    bxle    lr
    push    {r4-r7, r12, lr}        @ [sp,#16]=cost
    mov     r5, #0
    cmp     r2, #0
    beq     .L_g3d_dir_call
    tst     r1, #3
    bne     .L_g3d_fail
    lsl     r11, r2, #2
    sub     r5, r1, #0x02000000
    add     r7, r5, r11
    cmp     r5, #0x00400000
    bhs     .L_g3d_dir_dtcm
    cmp     r7, #0x00400000
    bhi     .L_g3d_fail
    add     r5, r10, r5
    b       .L_g3d_dir_call
.L_g3d_dir_dtcm:
    sub     r5, r5, #0x007E0000
    add     r7, r5, r11
    cmp     r5, #0x4000
    bhs     .L_g3d_fail
    cmp     r7, #0x4000
    bhi     .L_g3d_fail
    add     r7, r9, #0x8100
    ldr     r7, [r7, #0x24]
    add     r5, r7, r5
.L_g3d_dir_call:
    push    {r0-r3}                 @ +16B, 8B aligned
    mov     r3, r2                  @ num
    mov     r2, r5                  @ args ptr
    mov     r1, r0                  @ cmd
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_g3d_send
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_g3d_fail
    pop     {r4-r7, r12, lr}
    sub     r8, r8, r12
    ldr     r11, [r9, #OFF_STOP]
    ldr     r12, [r9, #OFF_R14]
    cmp     r11, #0
    beq     rc_asm_indirect_nof
    bics    r11, r11, #0xFF00
    bne     rc_asm_exit_at
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    beq     rc_asm_exit_at
    b       rc_asm_indirect_nof
.L_g3d_fail:
    pop     {r4-r7, r12, pc}

// ============================================================================
// Pure-ASM inline HLE for bios9 IRQ entry (0xFFFF06DC..0xFFFF06F0):
//   STMDB SP!, {R0-R3, R12, LR}; MRC p15,0,R0,c9,c1,0; BIC R0,#0xFF; ADD R0,#0x4000;
//   MOV LR, PC; LDR PC, [R0, #-4] -> OS_IrqHandler (0x01FF8000).
//   Eliminates C++ rc_asm_c_mrc_p15 + slow_dr32_ror + 2x MRS/MSR on every IRQ!
// ============================================================================
    .global rc_asm_hle_BIOS_IrqHandler
    .align 2
rc_asm_hle_BIOS_IrqHandler:
    cmp     r8, #30
    bxle    lr
    str     lr, [sp]
    ldr     r11, [r9, #OFF_DTCM_BASE]
    movw    r12, #0x0000
    movt    r12, #0x027E
    cmp     r11, r12
    bne     .L_birq_fb
    ldr     r11, [r9, #OFF_DTCM_SETTING]
    bic     r11, r11, #0xFF
    cmp     r11, r12
    bne     .L_birq_fb
    ldr     r11, [r9, #OFF_DTCM_MASK]
    movw    r12, #0xC000
    movt    r12, #0xFFFF
    cmp     r11, r12
    bne     .L_birq_fb
    ldr     lr, [r9, #OFF_R13]
    sub     lr, lr, #0x18
    sub     r11, lr, #0x02000000
    sub     r11, r11, #0x007E0000
    ror     r11, r11, #2
    movw    r12, #0xFFA
    cmp     r11, r12
    bhi     .L_birq_fb
    ldr     r12, [sp, #4]           @ cached cpu->DTCM
    movw    lr, #0x3FFC
    ldr     lr, [r12, lr]           @ *(u32*)(DTCM + 0x3FFC)
    movw    r12, #0x8000
    movt    r12, #0x01FF
    cmp     lr, r12                 @ only fast-path when pointing at OS_IrqHandler (0x01FF8000)
    bne     .L_birq_fb
    @ --- COMMIT POINT (all guards passed!) ---
    ldr     r12, [r9, #OFF_R13]
    sub     r12, r12, #0x18
    str     r12, [r9, #OFF_R13]
    ldr     lr, [sp, #4]            @ cached cpu->DTCM
    add     r11, lr, r11, lsl #2
    stmia   r11!, {r0, r1, r2, r3}
    ldr     lr, [r9, #OFF_R12]
    str     lr, [r11], #4
    ldr     lr, [r9, #OFF_R14]
    str     lr, [r11]
    movw    r0, #0x4000
    movt    r0, #0x027E             @ R[0] = (DTCMSetting & ~0xFF) + 0x4000
    movw    lr, #0x06F4
    movt    lr, #0xFFFF
    str     lr, [r9, #OFF_R14]      @ R[14] = 0xFFFF06F4
    sub     r8, r8, #19
    movw    r12, #0x8000
    movt    r12, #0x01FF            @ target = 0x01FF8000 (OS_IrqHandler)
    b       rc_asm_indirect_nof
.L_birq_fb:
    ldr     pc, [sp]

// ============================================================================
// Pure-ASM inline HLE for OS_IrqHandler (0x01FF8000) and
// OS_IrqHandler_ThreadSwitch (0x01FF8058). Eliminates ~744 C++ spill/reload
// calls/frame on HBlank/VBlank IRQs; falls back cleanly via [sp] on any guard fail.
// ============================================================================
    .global rc_asm_hle_OS_IrqHandler
    .align 2
rc_asm_hle_OS_IrqHandler:
    cmp     r8, #40
    bxle    lr
    str     lr, [sp]
    @ Verify stack push target (R13 - 4) is aligned & inside DTCM (0x027E0000..0x027E3FFC)
    ldr     r11, [r9, #OFF_R13]
    sub     r11, r11, #4
    sub     r12, r11, #0x02000000
    sub     r12, r12, #0x007E0000
    ror     r12, r12, #2
    cmp     r12, #0x00001000
    bhs     .L_irqh_fb
    @ Load &NDS.IME[0] and check IME[0] != 0 and (IE[0] & IF[0]) != 0
    ldr     r12, [r9, #OFF_NDS]
    add     r12, r12, #NDS_OFF_IME0_HI
    add     r12, r12, #NDS_OFF_IME0_LO
    ldr     r11, [r12, #0]          @ IME[0]
    cmp     r11, #0
    beq     .L_irqh_fb
    ldr     r11, [r12, #8]          @ IE[0]
    ldr     lr, [r12, #16]          @ IF[0]
    ands    lr, r11, lr             @ pending = IE[0] & IF[0]
    beq     .L_irqh_fb
    rbit    lr, lr
    clz     lr, lr                  @ lr = lowest set bit (0..31)
    cmp     lr, #21                 @ IRQ_GXFIFO needs CheckFIFOIRQ() (fast-pathed when async G3D active)
    bne     .L_irqh_bit_ok
    movw    r11, #:lower16:rc_async_g3d_active
    movt    r11, #:upper16:rc_async_g3d_active
    ldr     r11, [r11]
    tst     r11, #1
    beq     .L_irqh_fb
.L_irqh_bit_ok:
    @ Load handler = DTCM[bit]; fall back if 0
    ldr     r11, [sp, #4]           @ cached DTCM ptr
    ldr     r11, [r11, lr, lsl #2]  @ handler
    cmp     r11, #0
    beq     .L_irqh_fb
    @ --- COMMIT POINT (all guards passed; safe to overwrite r0..r3) ---
    mov     r0, r11                 @ R[0] = handler
    ldr     r1, [r9, #OFF_R13]
    sub     r1, r1, #4
    str     r1, [r9, #OFF_R13]
    ubfx    r2, r1, #0, #14
    ldr     r3, [sp, #4]            @ cached DTCM ptr
    ldr     r1, [r9, #OFF_R14]
    str     r1, [r3, r2]            @ push old R[14] onto DTCM stack
    @ Clear IF[0] bit and update ARM9.IRQ (NDS::UpdateIRQ(0))
    mov     r3, #1
    lsl     r3, r3, lr
    ldr     r2, [r12, #16]          @ IF[0]
    bic     r2, r2, r3              @ R[2] = new IF[0]
    cmp     lr, #21
    bne     .L_irqh_if_done
    movw    r1, #:lower16:rc_async_g3d_irqmode
    movt    r1, #:upper16:rc_async_g3d_irqmode
    ldr     r1, [r1]
    lsr     r1, r1, #30
    sub     r1, r1, #1
    cmp     r1, #1                  @ mode 1 or 2 -> CheckFIFOIRQ() re-asserts bit 21
    orrls   r2, r2, #(1 << 21)
.L_irqh_if_done:
    str     r2, [r12, #16]
    ldr     r1, [r12, #0]           @ IME[0]
    tst     r1, #1
    ldrne   r3, [r12, #8]           @ IE[0]
    andne   r3, r3, r2
    moveq   r3, #0
    cmp     r3, #0
    movne   r3, #1
    strb    r3, [r9, #OFF_IRQ]
    @ Match exact guest register outputs of rc_hle_OS_IrqHandler
    movw    r1, #0x0000
    movt    r1, #0x027E             @ R[1] = 0x027E0000
    mov     r3, #0x80000000         @ R[3] = 0x80000000
    movw    r11, #0x0210
    movt    r11, #0x0400
    str     r11, [r9, #OFF_R12]     @ R[12] = 0x04000210
    movw    r11, #(RC_ADDR_OS_IRQ_THREAD_SWITCH & 0xFFFF)
    movt    r11, #((RC_ADDR_OS_IRQ_THREAD_SWITCH >> 16) & 0xFFFF)
    str     r11, [r9, #OFF_R14]     @ R[14] = OS_IrqHandler_ThreadSwitch
    sub     r8, r8, #28
    mov     r12, r0                 @ target = handler (ARM or Thumb)
    b       rc_asm_indirect_nof
.L_irqh_fb:
    ldr     pc, [sp]

    .global rc_asm_hle_OS_IrqHandler_ThreadSwitch
    .align 2
rc_asm_hle_OS_IrqHandler_ThreadSwitch:
    cmp     r8, #36
    bxle    lr
    str     lr, [sp]
    @ Check *(u32*)(DTCM + 0x60) == 0 (no pending IRQ thread wakeup)
    ldr     r12, [sp, #4]           @ cached DTCM ptr
    ldr     r11, [r12, #0x60]
    cmp     r11, #0
    bne     .L_irqts_fb
    @ Check *(u16*)(MainRAM + 0x1E16A0 + VITA_BSS_SHIFT) == 0 (no pending reschedule)
    asm_mov_bss r11, RC_BSS_NEED_RESCHED_OFF
    ldrh    r11, [r10, r11]
    cmp     r11, #0
    bne     .L_irqts_fb
    @ Check R[13] is aligned & inside DTCM (0x027E0000..0x027E3FFC)
    ldr     lr, [r9, #OFF_R13]
    sub     r11, lr, #0x02000000
    sub     r11, r11, #0x007E0000
    ror     r11, r11, #2
    cmp     r11, #0x00001000
    bhs     .L_irqts_fb
    @ --- COMMIT POINT ---
    ldr     r12, [r12, r11, lsl #2] @ r12 = retPc popped from DTCM stack
    add     lr, lr, #4
    str     lr, [r9, #OFF_R13]
    mov     r1, #0
    mov     r2, #1
    mov     r3, #0
    asm_mov_bss r11, RC_BSS_NEED_RESCHED_ADDR
    str     r11, [r9, #OFF_R12]
    sub     r8, r8, #16
    cmp     r12, r12                @ NZCV = 0x60000000 (SetCPSR_CMP_Eq, 1 cycle!)
    b       rc_asm_indirect
.L_irqts_fb:
    ldr     pc, [sp]

// ============================================================================
// Pure-ASM inline HLEs (Pass 21):
//   - OS_WakeupThread (0x020D1ECC): empty-queue fast path (~209/f, zero stack/spill)
//   - MI_CpuFillFast (0x020D4858) & MI_CpuCopyFast (0x020D48B4): NEON 32B/iter
//   - CP_SaveContext (0x020D9BF4) & CP_RestoreContext (0x020D9C34): ~702/f zero-spill
//     math context save/restore preserving host APSR (KEEPF)
// ============================================================================
    .global rc_asm_hle_OS_WakeupThread
    .align 2
rc_asm_hle_OS_WakeupThread:
    asm_hle_check_stop_exit RC_ADDR_OS_WAKEUP_THREAD
    cmp     r8, #36
    bxle    lr
    tst     r0, #3
    bxne    lr
    ldr     r11, [r9, #OFF_CPSR]
    and     r12, r11, #0x1F
    cmp     r12, #0x10
    bxeq    lr
    sub     r12, r0, #0x02000000
    cmp     r12, #0x00400000
    bhs     .L_wut_dtcm
    add     r12, r12, #8
    cmp     r12, #0x00400000
    bxhi    lr
    sub     r12, r12, #8
    ldr     r12, [r10, r12]
    b       .L_wut_chk
.L_wut_dtcm:
    sub     r12, r12, #0x007E0000
    cmp     r12, #0x4000
    bxhs    lr
    add     r11, r12, #8
    cmp     r11, #0x4000
    bxhi    lr
    ldr     r11, [sp, #4]           @ cached DTCM ptr
    ldr     r12, [r11, r12]
    ldr     r11, [r9, #OFF_CPSR]
.L_wut_chk:
    cmp     r12, #0
    bxne    lr
    and     r0, r11, #0x80
    mov     r1, r11
    mov     r2, r11
    sub     r8, r8, #24
    cmp     r0, r0                  @ APSR = EQ (SetCPSR_CMP_Eq)
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MI_CpuFillFast
    .align 2
rc_asm_hle_MI_CpuFillFast:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_FILL_FAST
    cmp     r2, #0
    bxeq    lr
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r1, r2
    tst     r12, #3
    bxne    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL_FAST
    b       rc_asm_exit_at
1:  lsr     r11, r2, #2             @ words = size >> 2
    bic     r12, r11, #7
    lsl     r12, r12, #1            @ (words >> 3) * 16
    and     r11, r11, #7
    add     r12, r12, r11, lsl #3   @ + (words & 7) * 8
    add     r12, r12, #30           @ full_cost
    push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_ffast_full_setup
    cmp     r2, #32
    blo     .L_ffast_full_setup
    add     r4, r8, #15
    lsr     r4, r4, #4              @ k_blk = (RcLeft + 15) / 16 >= 1
    lsl     r6, r4, #5              @ bytes_k = k_blk * 32
    cmp     r6, r2
    bhs     .L_ffast_full_setup
    lsl     r12, r4, #4             @ cost = k_blk * 16
    mov     r7, #1                  @ is_partial = 1
    b       .L_ffast_exec
.L_ffast_full_setup:
    mov     r6, r2
    mov     r7, #0
.L_ffast_exec:
    push    {r7, r12}               @ +8B = 32B, 8B aligned
    mov     r4, r1
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_ffast_gpu
    mov     r11, r6
    cmp     r11, #32
    blo     .L_ffast_w4
    vdup.32 q0, r0
    vmov    q1, q0
.L_ffast_q32:
    vst1.32 {q0, q1}, [r4]!
    sub     r11, r11, #32
    cmp     r11, #32
    bhs     .L_ffast_q32
.L_ffast_w4:
    cmp     r11, #4
    blo     .L_ffast_commit
.L_ffast_w4_lp:
    str     r0, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_ffast_w4_lp
    b       .L_ffast_commit
.L_ffast_gpu:
    lsr     r12, r1, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_ffast_fail_pop2
    push    {r0-r3}                 @ +16B = 48B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r1                  @ dstAddr
    mov     r1, r0                  @ val32
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_fill32_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_ffast_fail_pop2
.L_ffast_commit:
    pop     {r7, r12}
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_ffast_partial_exit
    bic     r11, r2, #31
    add     r11, r1, r11
    str     r11, [r9, #OFF_R12]
    add     r1, r1, r2
    mov     r2, r0
    mov     r3, r0
    pop     {r4-r7, r11, lr}
    cmp     r0, r0                  @ APSR = EQ (SetCPSR_CMP_Eq)
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_ffast_partial_exit:
    add     r1, r1, r6
    sub     r2, r2, r6
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_FILL_FAST
    b       rc_asm_exit_at
.L_ffast_fail_pop2:
    add     sp, sp, #8
    pop     {r4-r7, r11, pc}

    .global rc_asm_hle_MI_CpuCopyFast
    .align 2
rc_asm_hle_MI_CpuCopyFast:
    asm_hle_check_stop_exit RC_ADDR_MI_CPU_COPY_FAST
    cmp     r2, #0
    bxeq    lr
    cmp     r2, #0x40000
    bxhi    lr
    orr     r12, r0, r1
    orr     r12, r12, r2
    tst     r12, #3
    bxne    lr
    sub     r11, r1, r0
    cmp     r11, r2
    bxlo    lr
    sub     r11, r0, r1
    cmp     r11, r2
    bxlo    lr
    cmp     r8, #1
    bge     1f
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY_FAST
    b       rc_asm_exit_at
1:  lsr     r11, r2, #2             @ words = size >> 2
    lsr     r12, r11, #3            @ words >> 3
    rsb     r12, r12, r12, lsl #3   @ * 7
    lsl     r12, r12, #2            @ * 28
    and     r11, r11, #7            @ words & 7
    add     r11, r11, r11, lsl #1   @ * 3
    add     r12, r12, r11, lsl #2   @ + (words & 7) * 12
    add     r12, r12, #34           @ full_cost
    push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_cfast_full_setup
    cmp     r2, #32
    blo     .L_cfast_full_setup
    add     r4, r8, #27
    movw    r7, #0x924A
    movt    r7, #0x0924
    umull   r7, r4, r4, r7          @ k_blk = (RcLeft + 27) / 28 >= 1
    lsl     r6, r4, #5              @ bytes_k = k_blk * 32
    cmp     r6, r2
    bhs     .L_cfast_full_setup
    rsb     r12, r4, r4, lsl #3     @ k_blk * 7
    lsl     r12, r12, #2            @ cost = k_blk * 28
    mov     r7, #1
    b       .L_cfast_exec
.L_cfast_full_setup:
    mov     r6, r2
    mov     r7, #0
.L_cfast_exec:
    push    {r7, r12}               @ +8B = 32B, 8B aligned ([sp,#0]=partial,[sp,#4]=cost)
    mov     r5, r0
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_cfast_fail_pop2
    mov     r4, r1
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_cfast_gpu
    ldr     r7, [sp, #0]            @ is_partial
    cmp     r7, #0
    bne     .L_cfast_copy_body
    tst     r6, #31
    beq     .L_cfast_tail_blk
    sub     r7, r6, #4
    ldr     r7, [r5, r7]            @ exit R2 = sp[words - 1]
    mov     r11, r3                 @ exit R3 unchanged
    b       .L_cfast_copy_save_tail
.L_cfast_tail_blk:
    add     r11, r5, r6
    ldr     r7, [r11, #-32]         @ exit R2 = sp[words - 8]
    ldr     r11, [r11, #-28]        @ exit R3 = sp[words - 7]
.L_cfast_copy_save_tail:
    push    {r7, r11}               @ +8B = 40B, 8B aligned
    mov     r11, r6
    cmp     r11, #32
    blo     .L_cfast_w4_f
.L_cfast_q32_f:
    vld1.32 {q0, q1}, [r5]!
    vst1.32 {q0, q1}, [r4]!
    sub     r11, r11, #32
    cmp     r11, #32
    bhs     .L_cfast_q32_f
.L_cfast_w4_f:
    cmp     r11, #4
    blo     .L_cfast_full_pop_tail
.L_cfast_w4_f_lp:
    ldr     r12, [r5], #4
    str     r12, [r4], #4
    sub     r11, r11, #4
    cmp     r11, #4
    bhs     .L_cfast_w4_f_lp
.L_cfast_full_pop_tail:
    pop     {r6, r7}                @ r6=exit R2, r7=exit R3
    pop     {r11, r12}              @ r11=0, r12=cost
    bic     r11, r2, #31
    add     r11, r1, r11
    str     r11, [r9, #OFF_R12]
    add     r0, r0, r2
    add     r1, r1, r2
    mov     r2, r6
    mov     r3, r7
    pop     {r4-r7, r11, lr}
    sub     r8, r8, r12
    cmp     r0, r0                  @ APSR = EQ (SetCPSR_CMP_Eq)
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_cfast_copy_body:
    @ Partial slice: r6 is a positive multiple of 32 bytes (< r2)
    mov     r11, r6
.L_cfast_q32_p:
    vld1.32 {q0, q1}, [r5]!
    vst1.32 {q0, q1}, [r4]!
    sub     r11, r11, #32
    cmp     r11, #32
    bhs     .L_cfast_q32_p
    pop     {r7, r12}               @ r7=1, r12=cost
    sub     r8, r8, r12
    add     r0, r0, r6
    add     r1, r1, r6
    sub     r2, r2, r6
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY_FAST
    b       rc_asm_exit_at
.L_cfast_gpu:
    lsr     r12, r1, #24
    sub     r12, r12, #5
    cmp     r12, #2
    bhi     .L_cfast_fail_pop2
    push    {r0-r3}                 @ +16B = 48B, 8B aligned
    mov     r3, r6                  @ size
    mov     r2, r1                  @ dstAddr
    mov     r1, r5                  @ host src ptr
    mov     r0, r9                  @ cpu
    blx     rc_asm_c_copy_gpu
    cmp     r0, #0
    pop     {r0-r3}
    beq     .L_cfast_fail_pop2
    pop     {r7, r12}               @ r7=is_partial, r12=cost
    sub     r8, r8, r12
    cmp     r7, #0
    bne     .L_cfast_gpu_partial
    tst     r6, #31
    beq     .L_cfast_gpu_tail_blk
    sub     r7, r6, #4
    ldr     r6, [r5, r7]            @ exit R2 = sp[words - 1]
    mov     r7, r3                  @ exit R3 unchanged
    b       .L_cfast_gpu_done
.L_cfast_gpu_tail_blk:
    add     r11, r5, r6
    ldr     r6, [r11, #-32]         @ exit R2 = sp[words - 8]
    ldr     r7, [r11, #-28]         @ exit R3 = sp[words - 7]
.L_cfast_gpu_done:
    bic     r11, r2, #31
    add     r11, r1, r11
    str     r11, [r9, #OFF_R12]
    add     r0, r0, r2
    add     r1, r1, r2
    mov     r2, r6
    mov     r3, r7
    pop     {r4-r7, r11, lr}
    cmp     r0, r0
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_cfast_gpu_partial:
    add     r0, r0, r6
    add     r1, r1, r6
    sub     r2, r2, r6
    pop     {r4-r7, r11, lr}
    asm_mov_main_pc r12, RC_ADDR_MI_CPU_COPY_FAST
    b       rc_asm_exit_at
.L_cfast_fail_pop2:
    add     sp, sp, #8
    pop     {r4-r7, r11, pc}

// ============================================================================
// Pure-ASM Pass 25 Goldenrod Hot HLEs (HG == SS 100% byte-identical):
//   - CalcMonChecksum    (0x0201FF28, Thumb, NEON 16B/step — 7.54% Goldenrod CPU)
//   - CryptMonData       (0x0201FF44, Thumb, inline LCRNG + partial-slice — 9.70%)
//   - LCRNG_Next         (0x0201FF78, Thumb, zero-spill inline)
//   - NNS_G2dMtxConcat32 (0x020BAB58, ARM, NEON 3x2 fixed-point — 1.29%)
//   - OS_SetIrqFunction  (0x020D1004, ARM, O(popcnt) rbit+clz — 1.08%)
//   - OS_GetIrqFunction  (0x020D108C, ARM, O(1) rbit+clz — 1.19%)
// ============================================================================
    .global rc_asm_hle_CalcMonChecksum
    .align 2
rc_asm_hle_CalcMonChecksum:
    asm_hle_check_stop
    cmp     r1, #0
    beq     .L_cmc_zero
    cmp     r1, #0x4000
    bxhi    lr
    cmp     r8, #1
    bge     1f
    asm_mov_early_pc r12, (RC_ADDR_CALC_MON_CHECKSUM | 1)
    b       rc_asm_exit_at
1:  add     r12, r1, r1, lsl #3     @ len * 9
    add     r12, r12, #18           @ cost = len * 9 + 18
    cmp     r1, #256
    bls     2f
    add     r11, r12, #8
    cmp     r8, r11
    bxle    lr
2:  push    {r4-r7, r12, lr}        @ 24B, 8B aligned ([sp,#16]=cost)
    mov     r5, r0
    mov     r6, r1
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_cmc_fail
    sub     r7, r1, #1
    ldrb    r2, [r5, r7]            @ exact exit R2 = last byte
    mov     r7, r1
    cmp     r7, #16
    blo     .L_cmc_b1_init
    vmov.u32 q0, #0
.L_cmc_q16:
    vld1.8  {q1}, [r5]!
    vpaddl.u8 q1, q1
    vpadal.u16 q0, q1
    sub     r7, r7, #16
    cmp     r7, #16
    bhs     .L_cmc_q16
    vpadd.u32 d0, d0, d1
    vpadd.u32 d0, d0, d0
    vmov.32 r0, d0[0]
    b       .L_cmc_b1
.L_cmc_b1_init:
    mov     r0, #0
.L_cmc_b1:
    cmp     r7, #0
    beq     .L_cmc_done
.L_cmc_b1_lp:
    ldrb    r11, [r5], #1
    add     r0, r0, r11
    subs    r7, r7, #1
    bne     .L_cmc_b1_lp
.L_cmc_done:
    pop     {r4-r7, r12, lr}
    adds    r0, r0, #0              @ exact APSR = adds r0, r3, #0
    sub     r8, r8, r12
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_cmc_fail:
    pop     {r4-r7, r12, pc}
.L_cmc_zero:
    cmp     r8, #26
    bxle    lr
    movs    r0, #0
    sub     r8, r8, #18
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_CryptMonData
    .align 2
rc_asm_hle_CryptMonData:
    asm_hle_check_stop
    tst     r0, #1
    bxne    lr
    lsrs    r11, r1, #1             @ count = len >> 1
    beq     .L_cmd_zero
    cmp     r11, #0x2000
    bxhi    lr
    cmp     r8, #1
    bge     1f
    asm_mov_early_pc r12, (RC_ADDR_CRYPT_MON_DATA | 1)
    b       rc_asm_exit_at
1:  push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    add     r12, r11, r11, lsl #2   @ count * 5
    lsl     r12, r12, #3            @ count * 40
    add     r12, r12, #28           @ full_cost
    add     r4, r12, #8
    cmp     r8, r4
    bgt     .L_cmd_full_setup
    add     r4, r8, #39
    movw    r7, #0x6667
    movt    r7, #0x0666
    umull   r7, r4, r4, r7          @ k = (RcLeft + 39) / 40 >= 1
    cmp     r4, r11
    bhs     .L_cmd_full_setup
    mov     r5, r4                  @ k (< count)
    add     r12, r4, r4, lsl #2
    lsl     r12, r12, #3            @ cost = k * 40
    mov     r7, #1                  @ is_partial = 1
    b       .L_cmd_exec
.L_cmd_full_setup:
    mov     r5, r11                 @ k = count
    mov     r7, #0                  @ is_partial = 0
.L_cmd_exec:
    push    {r5, r7, r11, r12}      @ +16B = 40B, 8B aligned ([sp,#0]=k,[sp,#4]=partial,[sp,#12]=cost)
    mov     r4, r0
    lsl     r6, r5, #1              @ bytes_k = k * 2
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_cmd_fail_pop4
    ldr     r5, [sp, #0]            @ k (>= 1)
    mov     r11, r2                 @ seed
    movw    r6, #0x4E6D
    movt    r6, #0x41C6             @ LCRNG mult = 0x41C64E6D
    movw    r7, #0x6073             @ LCRNG add  = 0x00006073
.L_cmd_lp:
    mov     r2, r11                 @ prev_seed
    mla     r11, r11, r6, r7        @ seed = seed * 0x41C64E6D + 0x6073
    ldrh    r12, [r4]               @ old_hw
    eor     lr, r12, r11, lsr #16
    strh    lr, [r4], #2
    subs    r5, r5, #1
    bne     .L_cmd_lp
    pop     {r4, r5, r6, r7}        @ r4=k, r5=partial, r6=count, r7=cost
    sub     r8, r8, r7
    cmp     r5, #0
    bne     .L_cmd_partial_exit
    mov     r0, lr                  @ last xored halfword (0..0xFFFF)
    mov     r1, r12                 @ last old halfword
    ldr     r3, [r9, #OFF_R14]      @ exact exit R3 = caller LR (bx r3)
    asm_mov_early_pc r11, RC_ADDR_CRYPT_MON_BL_RET
    str     r11, [r9, #OFF_R14]     @ exact R14 left by bl LCRNG_Next
    pop     {r4-r7, r11, lr}
    mov     r12, r3
    b       rc_asm_indirect_nof
.L_cmd_partial_exit:
    add     r0, r0, r4, lsl #1      @ advance data ptr
    sub     r1, r1, r4, lsl #1      @ remaining byte count
    mov     r2, r11                 @ updated seed
    pop     {r4-r7, r11, lr}
    asm_mov_early_pc r12, (RC_ADDR_CRYPT_MON_DATA | 1)            @ resume at CryptMonData entry (Thumb)
    b       rc_asm_exit_at
.L_cmd_fail_pop4:
    add     sp, sp, #16
    pop     {r4-r7, r11, pc}
.L_cmd_zero:
    cmp     r8, #28
    bxle    lr
    ldr     r3, [r9, #OFF_R14]
    sub     r8, r8, #20
    mov     r12, r3
    b       rc_asm_indirect_nof

    .global rc_asm_hle_LCRNG_Next
    .align 2
rc_asm_hle_LCRNG_Next:
    asm_hle_check_stop
    cmp     r8, #28
    bxle    lr
    tst     r0, #3
    bxne    lr
    sub     r11, r0, #0x02000000
    cmp     r11, #0x00400000
    bhs     .L_rng_dtcm
    movw    r12, #:lower16:rc_ram_page_active
    movt    r12, #:upper16:rc_ram_page_active
    ldrb    r12, [r12, r11, lsr #12]
    cmp     r12, #0
    bxne    lr
    add     r12, r10, r11
    b       .L_rng_do
.L_rng_dtcm:
    sub     r11, r11, #0x007E0000
    cmp     r11, #0x4000
    bxhs    lr
    add     r12, r9, #0x8100
    ldr     r12, [r12, #0x24]
    add     r12, r12, r11
.L_rng_do:
    ldr     r2, [r12]               @ old_seed
    movw    r11, #0x4E6D
    movt    r11, #0x41C6
    mul     r3, r2, r11
    movw    r11, #0x6073
    adds    r1, r3, r11
    str     r1, [r12]
    lsrs    r0, r1, #16
    sub     r8, r8, #20
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_NNS_G2dMtxConcat32
    .align 2
rc_asm_hle_NNS_G2dMtxConcat32:
    asm_hle_check_stop
    cmp     r8, #118
    bxle    lr
    orr     r12, r0, r1
    orr     r12, r12, r2
    tst     r12, #3
    bxne    lr
    push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    mov     r6, #24
    mov     r4, r2
    bl      .L_hle_resolve_dst_range
    cmp     r4, #0
    beq     .L_mtx_fail
    mov     r5, r1
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_mtx_fail
    push    {r4, r5}                @ save host ab (r4) and host b (r5) across 2nd src resolve
    mov     r5, r0
    bl      .L_hle_resolve_src_range
    pop     {r4, r11}               @ r4 = host ab, r11 = host b
    cmp     r5, #0
    beq     .L_mtx_fail             @ r5 = host a
    vld1.32   {d0, d1, d2}, [r5]    @ a[0..5]
    vld1.32   {d3, d4, d5}, [r11]   @ b[0..5]
    vmull.s32 q8, d3, d0[0]
    vmlal.s32 q8, d4, d0[1]
    vshrn.i64 d16, q8, #12          @ ab[0], ab[1]
    vmull.s32 q9, d3, d1[0]
    vmlal.s32 q9, d4, d1[1]
    vshrn.i64 d17, q9, #12          @ ab[2], ab[3]
    vmull.s32 q10, d3, d2[0]
    vmlal.s32 q10, d4, d2[1]
    vshrn.i64 d18, q10, #12
    vadd.i32  d18, d18, d5          @ ab[4], ab[5]
    vst1.32   {d16, d17, d18}, [r4]
    pop     {r4-r7, r11, lr}
    sub     r8, r8, #110
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_mtx_fail:
    pop     {r4-r7, r11, pc}

    .global rc_asm_hle_OS_SetIrqFunction
    .align 2
rc_asm_hle_OS_SetIrqFunction:
    asm_hle_check_stop_exit RC_ADDR_OS_SET_IRQ_FUNC
    cmp     r8, #130
    bxle    lr
    movw    r12, #:lower16:rc_ram_page_active
    movt    r12, #:upper16:rc_ram_page_active
    ldrb    r11, [r12, #((RC_BSS_IRQ_CB_INFO_OFF + (VITA_BSS_SHIFT)) >> 12)]
    cmp     r11, #0
    bxne    lr
    push    {r4-r7, r11, lr}        @ 24B, 8B aligned
    movw    r4, #0xFFFF
    movt    r4, #0x003F
    and     r4, r0, r4              @ mask & 0x3FFFFF
    add     r5, r9, #0x8100
    ldr     r5, [r5, #0x24]         @ DTCM ptr (0x027E0000)
    asm_mov_bss r6, RC_BSS_IRQ_CB_INFO_OFF
    add     r6, r10, r6             @ MainRAM + 0x1E1618 + VITA_BSS_SHIFT (OSi_IrqCallbackInfo)
    mov     r2, #1
    mov     r3, #0
.L_sif_lp:
    cmp     r4, #0
    beq     .L_sif_done
    rbit    r7, r4
    clz     r7, r7                  @ bit = 0..21
    sub     r11, r4, #1
    and     r4, r4, r11             @ clear lowest set bit
    sub     r11, r7, #8
    cmp     r11, #3
    bls     .L_sif_cb               @ bits 8..11 -> idx = bit - 8
    sub     r11, r7, #3
    cmp     r11, #3
    bhi     .L_sif_dtcm
    add     r11, r7, #1             @ bits 3..6 -> idx = bit + 1
.L_sif_cb:
    add     r11, r11, r11, lsl #1   @ idx * 3
    add     r12, r6, r11, lsl #2    @ r6 + idx * 12
    stmia   r12, {r1, r2, r3}       @ {fn, 1, 0}
    b       .L_sif_lp
.L_sif_dtcm:
    str     r1, [r5, r7, lsl #2]
    b       .L_sif_lp
.L_sif_done:
    lsr     r0, r0, #22
    mov     r11, #1
    str     r11, [r9, #OFF_R12]
    pop     {r4-r7, r11, lr}
    sub     r8, r8, #120
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_GetIrqFunction
    .align 2
rc_asm_hle_OS_GetIrqFunction:
    asm_hle_check_stop_exit RC_ADDR_OS_GET_IRQ_FUNC
    cmp     r8, #80
    bxle    lr
    movw    r11, #0xFFFF
    movt    r11, #0x003F
    ands    r11, r0, r11
    beq     .L_gif_none
    rbit    r12, r11
    clz     r12, r12                @ lowest set bit (0..21)
    sub     r11, r12, #8
    cmp     r11, #3
    bls     .L_gif_cb               @ bits 8..11 -> idx = bit - 8
    sub     r11, r12, #3
    cmp     r11, #3
    bhi     .L_gif_dtcm
    add     r11, r12, #1            @ bits 3..6 -> idx = bit + 1
.L_gif_cb:
    add     r11, r11, r11, lsl #1   @ idx * 3
    asm_mov_bss r12, RC_BSS_IRQ_CB_INFO_OFF
    add     r12, r10, r12
    ldr     r0, [r12, r11, lsl #2]
    sub     r8, r8, #40
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_gif_dtcm:
    add     r11, r9, #0x8100
    ldr     r11, [r11, #0x24]
    ldr     r0, [r11, r12, lsl #2]
    sub     r8, r8, #40
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_gif_none:
    mov     r0, #0
    sub     r8, r8, #70
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// ============================================================================
// Pass 28 Pure-ASM HLEs:
//   - rc_asm_hle_GXi_DmaCopy32Async_ISR (0x020D45A0): burst-drains multi-chunk
//     GXFIFO prefix into Core 1 AsyncGeomState ring, then falls through to
//     guest code for the single final <= 472-byte DMA + completion callback.
//   - rc_asm_hle_MIi_DmaSetParams (0x01FF8448, ITCM, address-independent)
//   - rc_asm_hle_MIi_DmaSetParams_wait (0x01FF8488, ITCM, address-independent)
// ============================================================================
    .global rc_asm_hle_GXi_DmaCopy32Async_ISR
    .align 2
rc_asm_hle_GXi_DmaCopy32Async_ISR:
    movw    r11, #:lower16:rc_async_g3d_active
    movt    r11, #:upper16:rc_async_g3d_active
    ldr     r11, [r11]
    tst     r11, #1
    bxeq    lr
    asm_mov_bss r11, RC_BSS_GX_ASYNC_OFF
    add     r11, r10, r11           @ MainRAM + 0x1E1A20 + VITA_BSS_SHIFT (GXi_DmaCopy32Async state)
    ldr     r12, [r11, #12]         @ rem
    cmp     r12, #472
    bxls    lr                      @ <= 472 bytes: run final chunk normally
    push    {r0-r3, r12, lr}        @ 24 bytes (8-byte aligned), preserves all guest regs
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r0, r9
    blx     rc_hle_c_gxi_burst_prefix
    ldr     r8, [r9, #OFF_RC_LEFT]
    pop     {r0-r3, r12, pc}        @ fall through into 0x020D45A0 for final <= 472B chunk

    .global rc_asm_hle_MIi_DmaSetParams
    .align 2
rc_asm_hle_MIi_DmaSetParams:
    asm_hle_check_stop
    cmp     r8, #40
    bxle    lr
    cmp     r0, #3
    bxhi    lr
    str     r8, [r9, #OFF_RC_LEFT]
    sub     sp, sp, #8              @ keep sp 8-byte aligned; [sp,#0] = 5th arg (cnt)
    str     r3, [sp, #0]
    mov     r3, r2                  @ dst
    mov     r2, r1                  @ src
    mov     r1, r0                  @ ch
    mov     r0, r9                  @ cpu
    blx     rc_hle_c_dma_set_params
    add     sp, sp, #8
    ldr     r8, [r9, #OFF_RC_LEFT]
    sub     r8, r8, #28
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MIi_DmaSetParams_wait
    .align 2
rc_asm_hle_MIi_DmaSetParams_wait:
    asm_hle_check_stop
    cmp     r8, #44
    bxle    lr
    cmp     r0, #0                  @ ch == 0 needs guest DMA0 completion before dummy clear
    bxeq    lr
    cmp     r0, #3
    bxhi    lr
    str     r8, [r9, #OFF_RC_LEFT]
    sub     sp, sp, #8
    str     r3, [sp, #0]
    mov     r3, r2                  @ dst
    mov     r2, r1                  @ src
    mov     r1, r0                  @ ch
    mov     r0, r9                  @ cpu
    blx     rc_hle_c_dma_set_params_wait
    add     sp, sp, #8
    ldr     r8, [r9, #OFF_RC_LEFT]
    sub     r8, r8, #32
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

// ============================================================================
// Pass 29 Pure-ASM / Native HLEs:
//   - rc_asm_hle_MI_SendGXCommandAsync (0x020D44A8 & 0x020D46AC): synchronous
//     full-burst into Core 1 64K AsyncGeomState ring -> sets r2=0 and falls
//     through to guest synchronous callback completion (0 DMA3, 0 IRQ_GXFIFO!).
//   - rc_asm_hle_OS_EnableIrqMask / OS_DisableIrqMask / OS_ResetRequestIrqMask
//   - rc_asm_hle_Sum16 (0x020725E8, Thumb NEON u16 horizontal checksum)
//   - rc_asm_hle_MI_UncompressLZ8 (0x020D4BE8, native LZ10/LZ11 burst)
//   - rc_asm_hle_OS_SaveContext (0x020D22D8) & OS_LoadContext (0x020D2324)
// ============================================================================
    .global rc_asm_hle_MI_SendGXCommandAsync
    .align 2
rc_asm_hle_MI_SendGXCommandAsync:
    movw    r11, #:lower16:rc_async_g3d_active
    movt    r11, #:upper16:rc_async_g3d_active
    ldr     r11, [r11]
    tst     r11, #1
    bxeq    lr
    cmp     r0, #3
    bxhi    lr
    cmp     r2, #0
    bxeq    lr
    orr     r11, r1, r2
    tst     r11, #3
    bxne    lr
    asm_mov_bss r11, RC_BSS_GX_ASYNC_OFF
    ldr     r12, [r10, r11]         @ g[0] = GXi_DmaCopy32Async busy flag
    cmp     r12, #0
    bxne    lr
    push    {r0-r3, r11, lr}        @ 24B, 8-byte aligned
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r3, r2                  @ len
    mov     r2, r1                  @ src
    mov     r1, r0                  @ dmaNo
    mov     r0, r9                  @ cpu
    blx     rc_hle_c_send_gx_async
    mov     r12, r0
    ldr     r8, [r9, #OFF_RC_LEFT]
    pop     {r0-r3, r11, lr}
    cmp     r12, #0
    movne   r2, #0                  @ fall through to guest r2==0 synchronous callback!
    bx      lr

    .global rc_asm_hle_OS_EnableIrqMask
    .align 2
rc_asm_hle_OS_EnableIrqMask:
    asm_hle_check_stop
    cmp     r8, #20
    bxle    lr
    ldr     r11, [r9, #OFF_NDS]
    add     r11, r11, #NDS_OFF_IME0_HI
    add     r11, r11, #NDS_OFF_IME0_LO
    ldr     r2, [r11, #0]           @ IME[0]
    ldr     r1, [r11, #8]           @ old IE[0]
    ldr     r12, [r11, #16]         @ IF[0]
    orr     r3, r1, r0              @ new IE[0]
    tst     r2, #1
    tstne   r3, r12
    bxne    lr                      @ IRQ pending -> let guest deliver UpdateIRQ cleanly
    str     r3, [r11, #8]
    mov     r0, r1                  @ return old IE[0]
    sub     r8, r8, #14
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_DisableIrqMask
    .align 2
rc_asm_hle_OS_DisableIrqMask:
    asm_hle_check_stop
    cmp     r8, #20
    bxle    lr
    ldr     r11, [r9, #OFF_NDS]
    add     r11, r11, #NDS_OFF_IME0_HI
    add     r11, r11, #NDS_OFF_IME0_LO
    ldr     r2, [r11, #0]           @ IME[0]
    ldr     r1, [r11, #8]           @ old IE[0]
    ldr     r12, [r11, #16]         @ IF[0]
    bic     r3, r1, r0              @ new IE[0]
    str     r3, [r11, #8]
    mov     r0, r1                  @ return old IE[0]
    mov     r1, #0
    tst     r2, #1
    tstne   r3, r12
    movne   r1, #1
    strb    r1, [r9, #OFF_IRQ]
    sub     r8, r8, #14
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_OS_ResetRequestIrqMask
    .align 2
rc_asm_hle_OS_ResetRequestIrqMask:
    asm_hle_check_stop
    cmp     r8, #20
    bxle    lr
    tst     r0, #0x00200000         @ bit 21 (IRQ_GXFIFO) needs GPU3D.CheckFIFOIRQ()
    bxne    lr
    ldr     r11, [r9, #OFF_NDS]
    add     r11, r11, #NDS_OFF_IME0_HI
    add     r11, r11, #NDS_OFF_IME0_LO
    ldr     r2, [r11, #0]           @ IME[0]
    ldr     r1, [r11, #8]           @ IE[0]
    ldr     r12, [r11, #16]         @ old IF[0]
    bic     r3, r12, r0             @ new IF[0] (write-1-to-clear)
    str     r3, [r11, #16]
    mov     r0, r12                 @ return old IF[0]
    mov     r12, #0
    tst     r2, #1
    tstne   r1, r3
    movne   r12, #1
    strb    r12, [r9, #OFF_IRQ]
    sub     r8, r8, #14
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_Sum16
    .align 2
rc_asm_hle_Sum16:
    asm_hle_check_stop
    lsrs    r11, r1, #1             @ n = byteLen >> 1
    beq     .L_s16_zero
    tst     r0, #1
    bxne    lr
    cmp     r11, #0x8000
    bxhi    lr
    cmp     r8, #1
    bxlt    lr
    add     r12, r11, r11, lsl #2   @ n * 5
    lsl     r12, r12, #1            @ n * 10
    add     r12, r12, #14           @ cost = n * 10 + 14
    cmp     r11, #256
    bls     1f
    add     r12, r12, #8
    cmp     r8, r12
    bxle    lr
    sub     r12, r12, #8
1:  push    {r4-r7, r12, lr}        @ 24B, 8-byte aligned ([sp,#16]=cost)
    mov     r5, r0
    lsl     r6, r11, #1             @ byteLen & ~1
    bl      .L_hle_resolve_src_range
    cmp     r5, #0
    beq     .L_s16_fail
    lsr     r2, r1, #1              @ exact exit r2 = n
    mov     r7, r2
    cmp     r7, #8
    blo     .L_s16_h1_init
    vmov.i16 q0, #0
.L_s16_q8:
    vld1.16 {q1}, [r5]!
    vadd.i16 q0, q0, q1
    sub     r7, r7, #8
    cmp     r7, #8
    bhs     .L_s16_q8
    vadd.i16 d0, d0, d1
    vpaddl.u16 d0, d0
    vpadd.u32 d0, d0, d0
    vmov.32 r0, d0[0]
    b       .L_s16_h1
.L_s16_h1_init:
    mov     r0, #0
.L_s16_h1:
    cmp     r7, #0
    beq     .L_s16_done
.L_s16_h1_lp:
    ldrh    r11, [r5], #2
    add     r0, r0, r11
    subs    r7, r7, #1
    bne     .L_s16_h1_lp
.L_s16_done:
    uxth    r0, r0
    mov     r1, r0
    pop     {r4-r7, r12, lr}
    sub     r8, r8, r12
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_s16_fail:
    pop     {r4-r7, r12, pc}
.L_s16_zero:
    cmp     r8, #16
    bxle    lr
    mov     r0, #0
    mov     r2, #0
    sub     r8, r8, #10
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof

    .global rc_asm_hle_MI_UncompressLZ8
    .align 2
rc_asm_hle_MI_UncompressLZ8:
    asm_hle_check_stop
    cmp     r8, #40
    bxle    lr
    push    {r0-r3, r11, lr}        @ 24B, 8-byte aligned
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r2, r1                  @ dst
    mov     r1, r0                  @ src
    mov     r0, r9                  @ cpu
    blx     rc_hle_c_uncompress_lz8
    cmp     r0, #0
    beq     .L_lz8_fail
    ldr     r8, [r9, #OFF_RC_LEFT]
    add     sp, sp, #24
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect_nof
.L_lz8_fail:
    pop     {r0-r3, r11, pc}

    .global rc_asm_hle_OS_SaveContext
    .align 2
rc_asm_hle_OS_SaveContext:
    mrs     r11, cpsr               @ preserve live APSR (KEEPF)
    push    {r11, lr}               @ 8B aligned ([sp,#0]=cpsr, [sp,#4]=fallback_lr)
    ldrb    r12, [r9, #OFF_STOP]
    cmp     r12, #0
    bne     .L_osc_fail
    cmp     r8, #64
    ble     .L_osc_fail
    tst     r0, #3
    bne     .L_osc_fail
    msr     cpsr_f, r11             @ restore exact live APSR before asm_spill_state
    asm_spill_state
    mov     r1, r0                  @ ctxAddr
    mov     r0, r9                  @ cpu
    asm_mov_main_pc r2, RC_ADDR_OS_SAVE_CTX_RESUME  @ resumePc = OS_SaveContext+0x48 + VITA_MAIN_SHIFT
    blx     rc_hle_c_os_save_context
    cmp     r0, #0
    beq     .L_osc_fail_reload
    asm_reload_state
    add     sp, sp, #8
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect
.L_osc_fail_reload:
    asm_reload_state
    add     sp, sp, #4
    pop     {pc}
.L_osc_fail:
    pop     {r11, lr}
    msr     cpsr_f, r11
    bx      lr

    .global rc_asm_hle_OS_LoadContext
    .align 2
rc_asm_hle_OS_LoadContext:
    mrs     r11, cpsr               @ preserve live APSR (KEEPF)
    push    {r11, lr}               @ 8B aligned
    ldrb    r12, [r9, #OFF_STOP]
    cmp     r12, #0
    bne     .L_olc_fail
    cmp     r8, #64
    ble     .L_olc_fail
    tst     r0, #3
    bne     .L_olc_fail
    msr     cpsr_f, r11
    asm_spill_state
    mov     r1, r0                  @ ctxAddr
    mov     r0, r9                  @ cpu
    blx     rc_hle_c_os_load_context
    cmp     r0, #0
    beq     .L_olc_fail_reload
    mov     r12, r0                 @ targetPc | thumbBit
    ldr     r11, [r9, #OFF_CPSR]
    ldrb    r2, [r9, #OFF_IRQ]
    cmp     r2, #0
    beq     .L_olc_chain
    tst     r11, #0x80
    bne     .L_olc_chain
    add     sp, sp, #8
    ldr     r8, [r9, #OFF_RC_LEFT]
    ldr     r10, [r9, #OFF_RC_MAINRAM]
    add     lr, r9, #OFF_REGS
    ldmia   lr, {r0-r7}
    msr     cpsr_f, r11
    b       rc_asm_exit_at
.L_olc_chain:
    add     sp, sp, #8
    ldr     r8, [r9, #OFF_RC_LEFT]
    ldr     r10, [r9, #OFF_RC_MAINRAM]
    add     lr, r9, #OFF_REGS
    ldmia   lr, {r0-r7}
    msr     cpsr_f, r11
    b       rc_asm_indirect
.L_olc_fail_reload:
    asm_reload_state
    add     sp, sp, #4
    pop     {pc}
.L_olc_fail:
    pop     {r11, lr}
    msr     cpsr_f, r11
    bx      lr

    .global rc_asm_hle_CP_SaveContext
    .align 2
rc_asm_hle_CP_SaveContext:
    mrs     r11, cpsr               @ preserve exact caller NZCV (KEEPF)
    push    {r4-r7, r11, lr}        @ [sp,#16]=saved_cpsr, [sp,#20]=fallback_lr (24B, 8B aligned)
    cmp     r8, #48
    ble     .L_cps_fail
    tst     r0, #3
    bne     .L_cps_fail
    ldr     r5, [r9, #OFF_NDS]
    ldr     r6, [r5, #NDS_OFF_CONSOLE_TYPE]
    cmp     r6, #0
    bne     .L_cps_fail
    @ Resolve dst [r0, r0+28) in MainRAM (inactive pages) or DTCM
    sub     r6, r0, #0x02000000
    movw    r7, #0xFFE4
    movt    r7, #0x003F             @ 0x00400000 - 28 = 0x003FFFE4
    cmp     r6, r7
    bhi     .L_cps_dtcm
    movw    r4, #:lower16:rc_ram_page_active
    movt    r4, #:upper16:rc_ram_page_active
    ldrb    r12, [r4, r6, lsr #12]
    cmp     r12, #0
    bne     .L_cps_fail
    add     r7, r6, #24
    ldrb    r12, [r4, r7, lsr #12]
    cmp     r12, #0
    bne     .L_cps_fail
    add     r4, r10, r6
    b       .L_cps_dst_ok
.L_cps_dtcm:
    sub     r6, r6, #0x007E0000
    movw    r7, #(0x4000 - 28)
    cmp     r6, r7
    bhi     .L_cps_fail
    add     r4, r9, #0x8100
    ldr     r4, [r4, #0x24]
    add     r4, r4, r6
.L_cps_dst_ok:
    movw    r6, #(NDS_OFF_MATH_BASE & 0xFFFF)
    movt    r6, #(NDS_OFF_MATH_BASE >> 16)
    add     r5, r5, r6              @ r5 = &NDS.DivCnt
    ldr     r6, [r5, #0x70]         @ DivDoneTimestamp lo
    ldr     r7, [r5, #0x74]         @ DivDoneTimestamp hi
    and     r6, r6, r7
    ldr     r7, [r5, #0x78]         @ SqrtDoneTimestamp lo
    and     r6, r6, r7
    ldr     r7, [r5, #0x7C]         @ SqrtDoneTimestamp hi
    and     r6, r6, r7
    cmn     r6, #1
    bne     .L_cps_slow
    @ Pure-ASM fast path: both Div and Sqrt are idle (UINT64_MAX)
    ldrh    r6, [r5, #0x00]         @ DivCnt
    and     r6, r6, #3
    ldrh    r7, [r5, #0x28]         @ SqrtCnt
    and     r7, r7, #1
    orr     r12, r6, r7, lsl #16
    str     r12, [r4, #24]          @ out[6]
    ldr     r11, [r5, #0x08]        @ DivNumerator[0]
    ldr     r12, [r5, #0x0C]        @ DivNumerator[1]
    str     r11, [r4, #0]
    str     r12, [r4, #4]
    ldr     r11, [r5, #0x10]        @ DivDenominator[0]
    ldr     r12, [r5, #0x14]        @ DivDenominator[1]
    str     r11, [r4, #8]
    str     r12, [r4, #12]
    ldr     r11, [r5, #0x30]        @ SqrtVal[0]
    ldr     r3, [r5, #0x34]         @ SqrtVal[1] -> exit R3 = out[5]
    str     r11, [r4, #16]
    str     r3, [r4, #20]
    add     r0, r0, #24             @ exit R0 = dst + 24
    movw    r1, #0x02B8
    movt    r1, #0x0400             @ exit R1 = 0x040002B8
    mov     r2, r7                  @ exit R2 = out[6] >> 16
    str     r6, [r9, #OFF_R12]      @ exit R12 = out[6] & 3
    sub     r8, r8, #36
    ldr     r11, [sp, #16]
    msr     cpsr_f, r11
    pop     {r4-r7, r11, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect
.L_cps_slow:
    str     r8, [r9, #OFF_RC_LEFT]
    push    {r0-r3}                 @ +16B = 40B, 8B aligned
    mov     r0, r9
    mov     r1, r4
    blx     rc_asm_c_cp_save
    mov     r6, r0
    pop     {r0-r3}
    cmp     r6, #0
    blt     .L_cps_fail
    ldr     r7, [r4, #24]           @ out[6]
    add     r0, r0, #24
    movw    r1, #0x02B8
    movt    r1, #0x0400
    lsr     r2, r7, #16
    ldr     r3, [r4, #20]           @ out[5]
    and     r7, r7, #3
    str     r7, [r9, #OFF_R12]
    add     r6, r6, #36
    sub     r8, r8, r6
    ldr     r11, [sp, #16]
    msr     cpsr_f, r11
    pop     {r4-r7, r11, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect
.L_cps_fail:
    ldr     r11, [sp, #16]
    msr     cpsr_f, r11
    pop     {r4-r7, r11, pc}

    .global rc_asm_hle_CP_RestoreContext
    .align 2
rc_asm_hle_CP_RestoreContext:
    mrs     r11, cpsr               @ preserve exact caller NZCV (KEEPF)
    push    {r4-r7, r11, lr}        @ [sp,#16]=saved_cpsr, [sp,#20]=fallback_lr (24B, 8B aligned)
    cmp     r8, #48
    ble     .L_cpr_fail
    tst     r0, #3
    bne     .L_cpr_fail
    ldr     r5, [r9, #OFF_NDS]
    ldr     r6, [r5, #NDS_OFF_CONSOLE_TYPE]
    cmp     r6, #0
    bne     .L_cpr_fail
    @ Resolve src [r0, r0+28) in MainRAM or DTCM
    sub     r6, r0, #0x02000000
    movw    r7, #0xFFE4
    movt    r7, #0x003F             @ 0x00400000 - 28 = 0x003FFFE4
    cmp     r6, r7
    bhi     .L_cpr_dtcm
    add     r4, r10, r6
    b       .L_cpr_src_ok
.L_cpr_dtcm:
    sub     r6, r6, #0x007E0000
    movw    r7, #(0x4000 - 28)
    cmp     r6, r7
    bhi     .L_cpr_fail
    add     r4, r9, #0x8100
    ldr     r4, [r4, #0x24]
    add     r4, r4, r6
.L_cpr_src_ok:
    movw    r6, #(NDS_OFF_MATH_BASE & 0xFFFF)
    movt    r6, #(NDS_OFF_MATH_BASE >> 16)
    add     r5, r5, r6              @ r5 = &NDS.DivCnt
    ldr     r6, [r5, #0x70]
    ldr     r7, [r5, #0x74]
    and     r6, r6, r7
    ldr     r7, [r5, #0x78]
    and     r6, r6, r7
    ldr     r7, [r5, #0x7C]
    and     r6, r6, r7
    cmn     r6, #1
    bne     .L_cpr_slow
    @ Pure-ASM fast path (~100% of OS_SwitchThread after CP_SaveContext!):
    @ Compute nowSys = (ARM9Timestamp + max(0, RcBudget - RcLeft)) >> ARM9ClockShift
    ldr     r11, [r9, #OFF_NDS]
    add     r11, r11, #NDS_OFF_ARM9_TS_HI
    add     r11, r11, #NDS_OFF_ARM9_TS_LO
    ldr     r6, [r11, #0]           @ ARM9Timestamp lo
    ldr     r7, [r11, #4]           @ ARM9Timestamp hi
    ldr     r12, [r9, #OFF_RC_BUDGET]
    subs    r12, r12, r8
    movlt   r12, #0
    adds    r6, r6, r12
    adc     r7, r7, #0
    ldr     r12, [r11, #0x20]       @ ARM9ClockShift (0 or 1 on NDS)
    cmp     r12, #1
    bhi     .L_cpr_slow
    bne     .L_cpr_shift_ok
    lsrs    r7, r7, #1
    rrx     r6, r6
.L_cpr_shift_ok:
    ldr     r11, [r4, #0]
    ldr     r12, [r4, #4]
    str     r11, [r5, #0x08]        @ DivNumerator
    str     r12, [r5, #0x0C]
    ldr     r11, [r4, #8]
    ldr     r12, [r4, #12]
    str     r11, [r5, #0x10]        @ DivDenominator
    str     r12, [r5, #0x14]
    str     r12, [r9, #OFF_R12]     @ exit R12 = in[3]
    ldr     r2, [r4, #16]           @ exit R2 = in[4]
    ldr     r3, [r4, #20]           @ exit R3 = in[5]
    str     r2, [r5, #0x30]         @ SqrtVal
    str     r3, [r5, #0x34]
    ldr     r1, [r4, #24]           @ w6 = in[6]
    orr     r11, r1, #0x8000
    strh    r11, [r5, #0x00]        @ DivCnt = (u16)w6 | 0x8000
    tst     r1, #3
    moveq   r12, #18
    movne   r12, #34
    adds    r11, r6, r12
    adc     r12, r7, #0
    str     r11, [r5, #0x70]        @ DivDoneTimestamp = nowSys + (18 or 34)
    str     r12, [r5, #0x74]
    lsr     r11, r1, #16
    orr     r11, r11, #0x8000
    strh    r11, [r5, #0x28]        @ SqrtCnt = (u16)(w6 >> 16) | 0x8000
    adds    r11, r6, #13
    adc     r12, r7, #0
    str     r11, [r5, #0x78]        @ SqrtDoneTimestamp = nowSys + 13
    str     r12, [r5, #0x7C]
    add     r0, r0, #16             @ exit R0 = src + 16
    movw    r1, #0x02B8
    movt    r1, #0x0400             @ exit R1 = 0x040002B8
    sub     r8, r8, #36
    ldr     r11, [sp, #16]
    msr     cpsr_f, r11
    pop     {r4-r7, r11, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect
.L_cpr_slow:
    str     r8, [r9, #OFF_RC_LEFT]
    push    {r0-r3}                 @ +16B = 40B, 8B aligned
    mov     r0, r9
    mov     r1, r4
    blx     rc_asm_c_cp_restore
    pop     {r0-r3}
    add     r0, r0, #16
    movw    r1, #0x02B8
    movt    r1, #0x0400
    ldr     r2, [r4, #16]
    ldr     r3, [r4, #20]
    ldr     r12, [r4, #12]
    str     r12, [r9, #OFF_R12]
    sub     r8, r8, #36
    ldr     r11, [sp, #16]
    msr     cpsr_f, r11
    pop     {r4-r7, r11, lr}
    ldr     r12, [r9, #OFF_R14]
    b       rc_asm_indirect
.L_cpr_fail:
    ldr     r11, [sp, #16]
    msr     cpsr_f, r11
    pop     {r4-r7, r11, pc}

// ============================================================================
// Native C++ HLE trampoline:
//   r12 = rc_hle_* function pointer, lr = fallthrough return pc
//   rc_asm_try_hle:     preserves NZCV across HLE & chains via rc_asm_indirect
//   rc_asm_try_hle_nof: dead-flags path (zero MRS/MSR, chains via rc_asm_indirect_nof!)
// ============================================================================
    .global rc_asm_try_hle
    .align 2
rc_asm_try_hle:
    str     lr, [sp]
    asm_spill_state
    mov     r0, r9
    blx     r12
    mov     r12, r0                 @ save return value (0 or target|thumb)
    cmp     r12, #0
    bne     .L_hle_taken
    asm_reload_state
    ldr     pc, [sp]
.L_hle_taken:
    ldr     r11, [r9, #OFF_RC_EXIT]
    cmp     r11, #0
    bne     .L_hle_exit
    asm_reload_state
    b       rc_asm_indirect
.L_hle_exit:
    asm_reload_state
    b       rc_asm_exit_at

    .global rc_asm_try_hle_nof
    .align 2
rc_asm_try_hle_nof:
    str     lr, [sp]
    asm_spill_state_nof
    mov     r0, r9
    blx     r12
    mov     r12, r0
    cmp     r12, #0
    bne     .L_hle_nof_taken
    asm_reload_state_nof
    ldr     pc, [sp]
.L_hle_nof_taken:
    ldr     r11, [r9, #OFF_RC_EXIT]
    cmp     r11, #0
    bne     .L_hle_nof_exit
    asm_reload_state_nof
    b       rc_asm_indirect_nof
.L_hle_nof_exit:
    asm_reload_state_nof
    b       rc_asm_exit_at

// ============================================================================
// Universal 100%-exact fallback for rare / system instructions:
//   bl rc_asm_slow_op
//   .word cur_addr | thumb
//   .word ARMInterpreter_Handler_fn
// ============================================================================
    .global rc_asm_slow_op
    .align 2
rc_asm_slow_op:
    mov     r12, lr
    asm_spill_state
    mov     r0, r9                  @ cpu
    ldr     r1, [r12, #0]           @ cur_addr | thumb
    ldr     r2, [r12, #4]           @ handler fn ptr
    blx     rc_asm_c_slow_op
    cmp     r0, #0
    beq     .L_slow_op_exit
    mov     r12, r0
    asm_reload_state
    bx      r12
.L_slow_op_exit:
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Loop shortcut trampoline:
//   bl rc_asm_try_loop
//   .word cur_addr
//   .word chunk_end
//   .word loop_kind
// Returns to lr+12 if not handled; exits slice cleanly to RecompRun if handled!
// ============================================================================
    @ Fingerprinted HeartGold field HBlank dispatcher. Enter with the same
    @ live registers as the original chunk. A real callback, hook, narrow
    @ cycle budget, or nonstandard guest stack executes the original code.
    .global rc_asm_field_empty_hblank
    .align 2
rc_asm_field_empty_hblank:
    mrs     r11, cpsr
    push    {r11, lr}
    cmp     r8, #53
    ble     .L_hblank_fallback
    ldr     r11, [r9, #OFF_STOP]
    cmp     r11, #0
    beq     1f
    bics    lr, r11, #0xFF00
    bne     .L_hblank_fallback
    ldr     lr, [r9, #OFF_CPSR]
    tst     lr, #0x80
    beq     .L_hblank_fallback
1:  ldr     lr, [r9, #OFF_RC_DIRECT_FN] @ cleared on invalidation and probes
    cmp     lr, #0
    beq     .L_hblank_fallback
    ldr     lr, [lr, r12, lsl #2]
    cmp     lr, #0
    beq     .L_hblank_fallback

    sub     r12, r0, #0x02000000
    tst     r12, #3
    bne     .L_hblank_fallback
    cmp     r12, #0x003E0000
    bhs     .L_hblank_fallback
    add     r11, r12, #24
    cmp     r11, #0x003E0000
    bhs     .L_hblank_fallback
    add     r12, r10, r12
    asm_mov_field_pc lr, RC_ADDR_FIELD_HBLANK_DUMMY
    ldr     r11, [r12, #12]
    cmp     r11, lr
    ldreq   r11, [r12, #24]
    cmpeq   r11, lr
    bne     .L_hblank_fallback

    ldr     r11, [r9, #OFF_R13]
    sub     r11, r11, #16
    sub     r11, r11, #0x02000000
    sub     r11, r11, #0x007E0000
    ror     r11, r11, #2
    movw    lr, #0xFFC
    cmp     r11, lr
    bhi     .L_hblank_fallback

    @ Preserve the original PUSH's memory effects, both callback outputs,
    @ final link register, and the cycle charge of both calls and returns.
    ldr     r1, [r12, #20]
    ldr     r2, [r12, #24]
    add     r0, r0, #16
    add     lr, r9, #0x8100
    ldr     lr, [lr, #0x24]
    add     r11, lr, r11, lsl #2
    stmia   r11!, {r4-r6}
    ldr     r12, [r9, #OFF_R14]
    str     r12, [r11]
    asm_mov_field_pc lr, RC_ADDR_FIELD_HBLANK_RET
    str     lr, [r9, #OFF_R14]
    sub     r8, r8, #53
    add     sp, sp, #8
    b       rc_asm_indirect_nof
.L_hblank_fallback:
    pop     {r11, lr}
    msr     cpsr_f, r11
    bx      lr

    .global rc_asm_try_loop
    .align 2
rc_asm_try_loop:
    mrs     r12, cpsr
    ldr     r11, [r9, #OFF_STOP]
    cmp     r11, #0
    beq     .L_loop_nostop
    bics    r11, r11, #0xFF00
    bne     .L_loop_stop_exit
    ldr     r11, [r9, #OFF_CPSR]
    tst     r11, #0x80
    bne     .L_loop_nostop
.L_loop_stop_exit:
    ldr     r11, [r9, #OFF_CPSR]
    ubfx    r11, r11, #5, #1
    msr     cpsr_f, r12
    ldr     r12, [lr, #0]
    orr     r12, r12, r11
    b       rc_asm_exit_at
.L_loop_nostop:
    ldr     r11, [lr, #8]
    cmp     r11, #3                 @ PollRAM: skip a completed poll on flat MainRAM.
    bne     .L_loop_check_spin
    add     r11, r0, #4
    sub     r11, r11, #0x02000000
    ror     r11, r11, #2
    cmp     r11, #0x000F8000
    bhs     .L_loop_call
    ldr     r11, [r10, r11, lsl #2]
    cmp     r11, #0
    beq     .L_loop_skip
    b       .L_loop_call
.L_loop_check_spin:
    cmp     r11, #4                 @ SpinWait requires at least one four-count iteration.
    bne     .L_loop_check_copy
    cmp     r0, #4
    blo     .L_loop_skip
    b       .L_loop_call
.L_loop_check_copy:
    @ The SDK tests the limit again after its last copy or fill. At that
    @ point the C++ accelerator cannot handle an iteration. Run the
    @ original guest test/branch without a spill and pipeline refill.
    cmp     r11, #8
    bhi     .L_loop_check_bytes
    cmp     r11, #0                 @ Copy16: signed byte offset (guest r12) vs length.
    beq     .L_loop_copy16
    cmp     r11, #5                 @ Fill16: signed byte offset (guest r3) vs length.
    beq     .L_loop_fill16
    cmp     r11, #2                 @ Send32 advances its source, other word loops their destination.
    ldr     r11, [r9, #OFF_R12]
    beq     .L_loop_send32
    cmp     r1, r11
    bge     .L_loop_skip
    b       .L_loop_call
.L_loop_send32:
    cmp     r0, r11
    bge     .L_loop_skip
    b       .L_loop_call
.L_loop_copy16:
    ldr     r11, [r9, #OFF_R12]
    cmp     r11, r2
    bge     .L_loop_skip
    b       .L_loop_call
.L_loop_fill16:
    cmp     r3, r2
    bge     .L_loop_skip
    b       .L_loop_call
.L_loop_check_bytes:
    @ The byte-copy accelerators leave the last word/halfword to the SDK.
    @ Run that tail directly instead of spilling and reconstructing the CPU.
    cmp     r11, #12
    bhi     .L_loop_call
    bne     .L_loop_byte_aligned
    cmp     r2, #2                  @ unaligned copy requires signed length >= 2
    blt     .L_loop_skip
    b       .L_loop_call
.L_loop_byte_aligned:
    cmp     r11, #9
    ldr     r11, [r9, #OFF_R12]
    bne     .L_loop_byte_copy
    subs    r11, r11, r0           @ Fill8Word advances r0
    bls     .L_loop_skip
    cmp     r11, #4
    bls     .L_loop_skip
    b       .L_loop_call
.L_loop_byte_copy:
    subs    r11, r11, r1           @ Copy8Word and Copy8Half advance r1
    bls     .L_loop_skip
    cmp     r11, #2
    bls     .L_loop_skip
    cmp     r11, #4
    bhi     .L_loop_call
    ldr     r11, [lr, #8]
    cmp     r11, #10
    beq     .L_loop_skip
.L_loop_call:
    msr     cpsr_f, r12
    str     lr, [sp]
    asm_spill_state
    ldr     r12, [sp]
    mov     r0, r9
    ldr     r1, [r12, #0]           @ cur_addr
    ldr     r2, [r12, #4]           @ chunk_end
    ldr     r3, [r12, #8]           @ loop_kind
    blx     rc_asm_c_sync_loop
    cmp     r0, #1
    beq     .L_loop_not_handled
    cmp     r0, #0
    beq     .L_loop_done
    @ A completed batch often leaves too little budget for the next whole
    @ iteration. When the resolver points back to this exact BL, resume at
    @ its scalar loop body. All other targets retain normal dispatch.
    ldr     r12, [sp]
    sub     r12, r12, #4
    cmp     r0, r12
    beq     .L_loop_not_handled
    mov     r12, r0                 @ handled & resolved next host_pc -> chain directly!
    asm_reload_state
    bx      r12
.L_loop_not_handled:
    asm_reload_state
    ldr     lr, [sp]
    add     pc, lr, #12
.L_loop_skip:
    msr     cpsr_f, r12
    add     pc, lr, #12
.L_loop_done:
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Skipcard trampoline:
//   bl rc_asm_skipcard
//   .word cur_addr
// ============================================================================
    .global rc_asm_skipcard
    .align 2
rc_asm_skipcard:
    str     lr, [sp]
    asm_spill_state
    ldr     r12, [sp]
    mov     r0, r9
    ldr     r1, [r12, #0]
    blx     rc_asm_c_skipcard
    asm_reload_state
    ldr     lr, [sp]
    add     pc, lr, #4

// ============================================================================
// Register-preserving slow memory READ helpers:
//   Input:  r12 = guest_addr, lr = return_pc
//   Output: r12 = value (zero/sign extended, rotated for dr32_ror)
//   Preserves r0..r7, r9, r10, AND APSR! Updates r8 for data cycles!
// ============================================================================
    .macro asm_slow_read_helper name, cfn, size_bits, is_signed, save_flags
    .global \name
    .align 2
\name:
    .if \save_flags
    mrs     r11, cpsr
    str     r11, [sp]               @ save APSR
    .endif
    @ Fast DTCM check (0x027E0000..0x027E3FFF) for aligned reads
    sub     r11, r12, #0x02000000
    sub     r11, r11, #0x007E0000
    .if \size_bits == 32
    ror     r11, r11, #2
    cmp     r11, #0x00001000
    bhs     4f
    add     r12, r9, #0x8100
    ldr     r12, [r12, #0x24]
    ldr     r12, [r12, r11, lsl #2]
    .elseif \size_bits == 16
    ror     r11, r11, #1
    cmp     r11, #0x00002000
    bhs     4f
    add     r12, r9, #0x8100
    ldr     r12, [r12, #0x24]
    add     r12, r12, r11, lsl #1
    .if \is_signed
    ldrsh   r12, [r12]
    .else
    ldrh    r12, [r12]
    .endif
    .else
    cmp     r11, #0x00004000
    bhs     4f
    add     r12, r9, #0x8100
    ldr     r12, [r12, #0x24]
    .if \is_signed
    ldrsb   r12, [r12, r11]
    .else
    ldrb    r12, [r12, r11]
    .endif
    .endif
5:  sub     r8, r8, #1
7:
    .if \save_flags
    ldr     r11, [sp]
    msr     cpsr_f, r11
    .endif
    bx      lr

4:  @ ITCM's last 32 KB alias (the game's executable ITCM window).
    sub     r11, r12, #0x02000000
    cmn     r11, #0x8000
    bcc     6f
    ldr     r11, [r9, #OFF_ITCM_SIZE]
    cmp     r12, r11
    bhs     1f
    .if \size_bits == 32
    tst     r12, #3
    bne     1f
    .elseif \size_bits == 16
    tst     r12, #1
    bne     1f
    .endif
    movw    r11, #:lower16:OFF_PU_MAP
    movt    r11, #:upper16:OFF_PU_MAP
    ldr     r11, [r9, r11]
    ldrb    r11, [r11, r12, lsr #12]
    tst     r11, #1
    beq     1f
    ubfx    r11, r12, #0, #15
    add     r12, r9, #OFF_ITCM
    .if \size_bits == 32
    ldr     r12, [r12, r11]
    .elseif \size_bits == 16
    .if \is_signed
    ldrsh   r12, [r12, r11]
    .else
    ldrh    r12, [r12, r11]
    .endif
    .elseif \is_signed
    ldrsb   r12, [r12, r11]
    .else
    ldrb    r12, [r12, r11]
    .endif
    b       5b

6:  @ Use the protected MainRAM page table for accesses outside the inline path.
    lsr     r11, r12, #24
    cmp     r11, #2
    bne     9f
    .if \size_bits == 32
    tst     r12, #3
    bne     1f
    .elseif \size_bits == 16
    tst     r12, #1
    bne     1f
    .endif
    ldr     r11, [r9, #OFF_RC_FAST_READ]
    cmp     r11, #0
    beq     1f
    push    {r0, lr}
    ubfx    r0, r12, #12, #12
    ldr     r11, [r11, r0, lsl #2]
    cmp     r11, #0
    beq     8f
    ubfx    r0, r12, #0, #12
    lsr     lr, r11, #12
    add     r0, r0, lr, lsl #12
    .if \size_bits == 32
    ldr     r12, [r0]
    and     r11, r11, #63
    .elseif \size_bits == 16
    .if \is_signed
    ldrsh   r12, [r0]
    .else
    ldrh    r12, [r0]
    .endif
    ubfx    r11, r11, #6, #5
    .else
    .if \is_signed
    ldrsb   r12, [r0]
    .else
    ldrb    r12, [r0]
    .endif
    ubfx    r11, r11, #6, #5
    .endif
    sub     r8, r8, r11
    pop     {r0, lr}
    b       7b
8:
    pop     {r0, lr}
    b       1f

9:
    .if \size_bits == 32
    @ Pure-ASM fast IO read for IME (0x04000208), IE (0x04000210), IF (0x04000214),
    @ and DMA3CNT_H (0x040000DC).
    @ rc_asm_flat_ok guarantees PU_Map[0x04000] RW uncached & MemTimings[0x04000][2] == 8!
    sub     r11, r12, #0x04000000
    sub     r11, r11, #0x208
    cmp     r11, #12
    bhi     10f
    tst     r11, #3
    bne     1f
    cmp     r11, #4
    beq     1f
    cmp     r11, #12
    moveq   r11, #16                @ IME[0]=+0, IE[0]=+8, IF[0]=+16
    ldr     r12, [r9, #OFF_NDS]
    add     r12, r12, #NDS_OFF_IME0_HI
    add     r12, r12, #NDS_OFF_IME0_LO
    ldr     r12, [r12, r11]
    sub     r8, r8, #8
    b       7b
10: sub     r11, r12, #0x04000000
    cmp     r11, #0xDC
    bne     11f
    ldr     r12, [r9, #OFF_NDS]
    movw    r11, #(NDS_OFF_DMA3_SRC & 0xFFFF)
    movt    r11, #(NDS_OFF_DMA3_SRC >> 16)
    add     r12, r12, r11
    ldr     r12, [r12, #8]          @ DMAs[3].Cnt
    sub     r8, r8, #8
    b       7b
11: cmp     r11, #0x600
    bne     12f
    movw    r11, #:lower16:rc_async_g3d_fast_gxstat
    movt    r11, #:upper16:rc_async_g3d_fast_gxstat
    ldr     r11, [r11]
    cmn     r11, #1                 @ 0xFFFFFFFFu -> PendingTest or !async -> C fallback
    beq     1f
    mov     r12, r11
    sub     r8, r8, #8
    b       7b
12: cmp     r11, #4                 @ 0x04000004: DispStat[0] | (VCount << 16)
    bne     1f
    ldr     r12, [r9, #OFF_NDS]
    movw    r11, #(NDS_OFF_VCOUNT & 0xFFFF)
    movt    r11, #(NDS_OFF_VCOUNT >> 16)
    add     r11, r12, r11
    ldrh    r12, [r11, #4]          @ GPU.DispStat[0]
    ldrh    r11, [r11, #0]          @ GPU.VCount
    orr     r12, r12, r11, lsl #16
    sub     r8, r8, #8
    b       7b
    .elseif \size_bits == 16
    @ Pure-ASM fast 16-bit IO reads for DISPSTAT (0x04000004), VCOUNT (0x04000006),
    @ and IME (0x04000208) — avoids full C++ register spills on hot polling!
    @ rc_asm_flat_ok guarantees PU_Map[0x04000] RW uncached & MemTimings[0x04000][1] == 8.
    sub     r11, r12, #0x04000000
    cmp     r11, #4
    beq     13f
    cmp     r11, #6
    beq     14f
    sub     r11, r11, #0x208
    cmp     r11, #1
    bhi     1f
    ldr     r12, [r9, #OFF_NDS]
    add     r12, r12, #NDS_OFF_IME0_HI
    add     r12, r12, #NDS_OFF_IME0_LO
    ldr     r12, [r12, #0]          @ IME[0] is 0 or 1 (identical for ldrh & ldrsh)
    sub     r8, r8, #8
    b       7b
13: ldr     r12, [r9, #OFF_NDS]
    movw    r11, #(NDS_OFF_DISPSTAT0 & 0xFFFF)
    movt    r11, #(NDS_OFF_DISPSTAT0 >> 16)
    .if \is_signed
    ldrsh   r12, [r12, r11]
    .else
    ldrh    r12, [r12, r11]
    .endif
    sub     r8, r8, #8
    b       7b
14: ldr     r12, [r9, #OFF_NDS]
    movw    r11, #(NDS_OFF_VCOUNT & 0xFFFF)
    movt    r11, #(NDS_OFF_VCOUNT >> 16)
    .if \is_signed
    ldrsh   r12, [r12, r11]
    .else
    ldrh    r12, [r12, r11]
    .endif
    sub     r8, r8, #8
    b       7b
    .endif

1:  @ Slow C fallback (IO / VRAM / protected memory / unaligned / mirror)
    .if \save_flags
    ldr     r11, [sp]               @ r11 = saved APSR
    push    {r0-r3, r11, lr}        @ 6 regs = 24 bytes (keeps sp 8-byte aligned!)
    .else
    push    {r0-r3, r11, lr}        @ 6 regs = 24 bytes (8-byte aligned, no APSR save!)
    .endif
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r0, r9
    mov     r1, r12
    blx     \cfn
    .if \size_bits == 16 && \is_signed
    sxth    r12, r0
    .elseif \size_bits == 8 && \is_signed
    sxtb    r12, r0
    .else
    mov     r12, r0
    .endif
    ldr     r8, [r9, #OFF_RC_LEFT]
    pop     {r0-r3, r11, lr}
    .if \save_flags
    msr     cpsr_f, r11
    .endif
    bx      lr
    .endm

    asm_slow_read_helper rc_asm_slow_dr32_ror,     rc_dr32_ror_cdi1, 32, 0, 1
    asm_slow_read_helper rc_asm_slow_dr32,         rc_dr32_cdi1,     32, 0, 1
    asm_slow_read_helper rc_asm_slow_dr16,         rc_dr16_cdi1,     16, 0, 1
    asm_slow_read_helper rc_asm_slow_drs16,        rc_dr16_cdi1,     16, 1, 1
    asm_slow_read_helper rc_asm_slow_dr8,          rc_dr8_cdi1,      8,  0, 1
    asm_slow_read_helper rc_asm_slow_drs8,         rc_dr8_cdi1,      8,  1, 1
    asm_slow_read_helper rc_asm_slow_dr32_ror_nof, rc_dr32_ror_cdi1, 32, 0, 0
    asm_slow_read_helper rc_asm_slow_dr32_nof,     rc_dr32_cdi1,     32, 0, 0
    asm_slow_read_helper rc_asm_slow_dr16_nof,     rc_dr16_cdi1,     16, 0, 0
    asm_slow_read_helper rc_asm_slow_drs16_nof,    rc_dr16_cdi1,     16, 1, 0
    asm_slow_read_helper rc_asm_slow_dr8_nof,      rc_dr8_cdi1,      8,  0, 0
    asm_slow_read_helper rc_asm_slow_drs8_nof,     rc_dr8_cdi1,      8,  1, 0

// ============================================================================
// Register-preserving slow memory WRITE helpers:
//   Call site:
//     r12 = guest_addr, r11 = value
//     bl  rc_asm_slow_dw{32,16,8}[_nof]
//     .word next_pc | thumb
//   Preserves r0..r7, r9, r10 (and APSR when save_flags=1) on normal path (returns to lr+4).
//   If IO write triggered StopExecution / DMA / Halt / unmasked IRQ / SMC:
//     exits ASM slice immediately at next_pc | thumb!
// ============================================================================
    .macro asm_slow_write_helper name, cfn, size_bits, save_flags
    .global \name
    .align 2
\name:
    .if \save_flags
    push    {r0-r3, lr}
    mrs     r0, cpsr
    push    {r0}                    @ total 6 regs = 24 bytes (8-byte aligned!)
    .else
    push    {r0-r3, r12, lr}        @ 6 regs = 24 bytes (8-byte aligned, zero MRS/MSR!)
    .endif
    @ Fast DTCM check (0x027E0000..0x027E3FFF)
    sub     r1, r12, #0x02000000
    sub     r1, r1, #0x007E0000
    .if \size_bits == 32
    ror     r1, r1, #2
    cmp     r1, #0x00001000
    bhs     4f
    add     r2, r9, #0x8100
    ldr     r2, [r2, #0x24]
    str     r11, [r2, r1, lsl #2]
    .elseif \size_bits == 16
    ror     r1, r1, #1
    cmp     r1, #0x00002000
    bhs     4f
    add     r2, r9, #0x8100
    ldr     r2, [r2, #0x24]
    add     r2, r2, r1, lsl #1
    strh    r11, [r2]
    .else
    cmp     r1, #0x00004000
    bhs     4f
    add     r2, r9, #0x8100
    ldr     r2, [r2, #0x24]
    strb    r11, [r2, r1]
    .endif
5:  sub     r8, r8, #1
7:
    .if \save_flags
    pop     {r0}
    msr     cpsr_f, r0
    pop     {r0-r3, lr}
    .else
    pop     {r0-r3, r12, lr}
    .endif
    add     pc, lr, #4

4:  sub     r1, r12, #0x02000000
    cmn     r1, #0x8000
    bcc     6f
    ldr     r2, [r9, #OFF_ITCM_SIZE]
    cmp     r12, r2
    bhs     1f
    .if \size_bits == 32
    tst     r12, #3
    bne     1f
    .elseif \size_bits == 16
    tst     r12, #1
    bne     1f
    .endif
    movw    r2, #:lower16:OFF_PU_MAP
    movt    r2, #:upper16:OFF_PU_MAP
    ldr     r2, [r9, r2]
    ldrb    r2, [r2, r12, lsr #12]
    tst     r2, #2
    beq     1f
    ubfx    r1, r12, #0, #15
    movw    r2, #:lower16:rc_itcm_page_active
    movt    r2, #:upper16:rc_itcm_page_active
    ldrb    r2, [r2, r1, lsr #12]
    cmp     r2, #0
    bne     1f
    add     r2, r9, #OFF_ITCM
    .if \size_bits == 32
    str     r11, [r2, r1]
    .elseif \size_bits == 16
    strh    r11, [r2, r1]
    .else
    strb    r11, [r2, r1]
    .endif
    b       5b

6:  @ Active code pages have no write entry and must go through invalidation.
    sub     r1, r12, #0x02000000
    cmp     r1, #0x00400000
    bhs     9f
    .if \size_bits == 32
    tst     r1, #3
    bne     1f
    .elseif \size_bits == 16
    tst     r1, #1
    bne     1f
    .endif
    ldr     r2, [r9, #OFF_RC_FAST_WRITE]
    cmp     r2, #0
    beq     1f
    lsr     r1, r1, #12
    ldr     r2, [r2, r1, lsl #2]
    cmp     r2, #0
    beq     1f
    ubfx    r1, r12, #0, #12
    lsr     r3, r2, #12
    add     r3, r1, r3, lsl #12
    .if \size_bits == 32
    str     r11, [r3]
    and     r2, r2, #63
    .elseif \size_bits == 16
    strh    r11, [r3]
    ubfx    r2, r2, #6, #5
    .else
    strb    r11, [r3]
    ubfx    r2, r2, #6, #5
    .endif
    sub     r8, r8, r2
    b       7b

9:
    .if \size_bits == 32
    @ Pure-ASM fast IO write for IME/IE/IF (0x04000208/210/214) & DMA3 Src/Dst (0x040000D4/D8)
    sub     r0, r12, #0x04000000
    sub     r1, r0, #0x208
    cmp     r1, #12
    bhi     13f
    tst     r1, #3
    bne     1f
    cmp     r1, #4
    beq     1f
    ldr     r2, [r9, #OFF_NDS]
    add     r2, r2, #NDS_OFF_IME0_HI
    add     r2, r2, #NDS_OFF_IME0_LO
    cmp     r1, #0
    bne     10f
    and     r3, r11, #1
    str     r3, [r2, #0]            @ IME[0] = val & 1
    b       12f
10: cmp     r1, #8
    bne     11f
    str     r11, [r2, #8]           @ IE[0] = val
    b       12f
11: ldr     r3, [r2, #16]           @ IF[0]
    bic     r3, r3, r11             @ IF[0] &= ~val
    tst     r11, #(1 << 21)         @ clearing IRQ_GXFIFO needs CheckFIFOIRQ()
    beq     111f
    movw    r0, #:lower16:rc_async_g3d_active
    movt    r0, #:upper16:rc_async_g3d_active
    ldr     r0, [r0]
    tst     r0, #1
    beq     1f                      @ sync G3D -> C fallback (IF[0] untouched!)
    movw    r0, #:lower16:rc_async_g3d_irqmode
    movt    r0, #:upper16:rc_async_g3d_irqmode
    ldr     r0, [r0]
    lsr     r0, r0, #30
    sub     r0, r0, #1
    cmp     r0, #1
    orrls   r3, r3, #(1 << 21)      @ mode 1 or 2 -> re-assert bit 21
111:
    str     r3, [r2, #16]           @ store updated IF[0]
12: @ Inline NDS::UpdateIRQ(0): cpu->IRQ = (IME[0] & 1) ? !!(IE[0] & IF[0]) : 0
    ldr     r0, [r2, #0]
    tst     r0, #1
    ldrne   r1, [r2, #8]
    ldrne   r3, [r2, #16]
    andne   r1, r1, r3
    moveq   r1, #0
    cmp     r1, #0
    movne   r1, #1
    strb    r1, [r9, #OFF_IRQ]
    sub     r8, r8, #8
    cmp     r8, #0
    ble     2f
    cmp     r1, #0
    beq     7b
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    bne     7b
    b       2f
13: sub     r1, r0, #0xD4
    cmp     r1, #8
    bhi     14f
    tst     r1, #3
    bne     1f
    cmp     r1, #8
    beq     131f                    @ 0x040000DC (DMA3CNT_H)
    ldr     r2, [r9, #OFF_NDS]
    movw    r3, #(NDS_OFF_DMA3_SRC & 0xFFFF)
    movt    r3, #(NDS_OFF_DMA3_SRC >> 16)
    add     r2, r2, r3
    str     r11, [r2, r1]           @ DMAs[3].SrcAddr (+0) or DstAddr (+4)
    sub     r8, r8, #8
    cmp     r8, #0
    ble     2f
    b       7b
131: @ Fast Immediate 32-bit DMA3 MainRAM -> GXFIFO (0x8440xxxx / 0xC440xxxx)
    movw    r1, #0x0000
    movt    r1, #0xBFE0
    and     r1, r11, r1
    movw    r2, #0x0000
    movt    r2, #0x8440
    cmp     r1, r2
    bne     1f
    movw    r1, #:lower16:rc_async_g3d_active
    movt    r1, #:upper16:rc_async_g3d_active
    ldr     r1, [r1]
    cmp     r1, #3                  @ async active && GeometryEnabled
    bne     1f
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r0, r9
    mov     r1, r11
    blx     rc_asm_c_dma3_gxfifo
    cmp     r0, #0
    beq     132f
    ldr     r8, [r9, #OFF_RC_LEFT]
    cmp     r0, #1
    beq     7b
    b       2f
132:
    movw    r12, #0x00DC
    movt    r12, #0x0400
    b       1f
14: @ Fast single-word GXFIFO store (0x04000400..0x0400043C) when async G3D active
    sub     r1, r0, #0x400
    cmp     r1, #0x3C
    bhi     15f
    tst     r1, #3
    bne     1f
    movw    r1, #:lower16:rc_async_g3d_active
    movt    r1, #:upper16:rc_async_g3d_active
    ldr     r1, [r1]
    cmp     r1, #3
    bne     1f
    mov     r0, r9
    mov     r1, r11
    blx     rc_asm_c_gxfifo_word
    sub     r8, r8, #8
    cmp     r8, #0
    ble     2f
    ldr     r1, [r9, #OFF_STOP]
    cmp     r1, #0
    beq     7b
    bics    r2, r1, #0xFF00
    bne     2f
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    beq     2f
    b       7b
15: @ Pure-ASM GXSTAT IRQ-mode write (0x04000600, bit 15 clear) when async G3D active
    cmp     r0, #0x600
    bne     1f
    tst     r11, #0x8000
    bne     1f
    movw    r1, #:lower16:rc_async_g3d_active
    movt    r1, #:upper16:rc_async_g3d_active
    ldr     r1, [r1]
    cmp     r1, #3
    bne     1f
    and     r3, r11, #0xC0000000
    movw    r1, #:lower16:rc_async_g3d_irqmode
    movt    r1, #:upper16:rc_async_g3d_irqmode
    str     r3, [r1]
    movw    r1, #:lower16:rc_async_g3d_fast_gxstat
    movt    r1, #:upper16:rc_async_g3d_fast_gxstat
    ldr     r2, [r1]
    cmn     r2, #1
    bicne   r2, r2, #0xC0000000
    orrne   r2, r2, r3
    strne   r2, [r1]
    ldr     r2, [r9, #OFF_NDS]
    add     r2, r2, #NDS_OFF_IME0_HI
    add     r2, r2, #NDS_OFF_IME0_LO
    ldr     r1, [r2, #16]           @ IF[0]
    lsr     r3, r3, #30
    sub     r3, r3, #1
    cmp     r3, #1
    orrls   r1, r1, #(1 << 21)      @ mode 1 or 2 -> SetIRQ(0, IRQ_GXFIFO)
    bichi   r1, r1, #(1 << 21)      @ mode 0 or 3 -> ClearIRQ(0, IRQ_GXFIFO)
    str     r1, [r2, #16]
    b       12b
    .elseif \size_bits == 16
    @ Pure-ASM fast 16-bit IO write for IME (0x04000208) — ~416/f in HeartGold!
    sub     r1, r12, #0x04000000
    sub     r1, r1, #0x208
    cmp     r1, #1
    bhi     1f
    ldr     r2, [r9, #OFF_NDS]
    add     r2, r2, #NDS_OFF_IME0_HI
    add     r2, r2, #NDS_OFF_IME0_LO
    and     r3, r11, #1
    str     r3, [r2, #0]            @ IME[0] = val & 1
    tst     r3, #1
    ldrne   r1, [r2, #8]
    ldrne   r0, [r2, #16]
    andne   r1, r1, r0
    moveq   r1, #0
    cmp     r1, #0
    movne   r1, #1
    strb    r1, [r9, #OFF_IRQ]
    sub     r8, r8, #8
    cmp     r8, #0
    ble     2f
    cmp     r1, #0
    beq     7b
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    bne     7b
    b       2f
    .endif

1:  @ Slow C fallback (IO / VRAM / GXFIFO / DMA / active code page / unaligned)
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r0, r9
    mov     r1, r12
    mov     r2, r11
    blx     \cfn
    ldr     r8, [r9, #OFF_RC_LEFT]
    @ Check RcLeft <= 0 (SMC invalidation / slice end), RcExit, or StopExecution!
    cmp     r8, #0
    ble     2f
    ldr     r1, [r9, #OFF_RC_EXIT]
    cmp     r1, #0
    bne     2f
    ldr     r1, [r9, #OFF_STOP]
    bics    r2, r1, #0xFF00
    bne     2f
    cmp     r1, #0
    beq     3f
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    beq     2f
3:
    .if \save_flags
    pop     {r0}
    msr     cpsr_f, r0
    pop     {r0-r3, lr}
    .else
    pop     {r0-r3, r12, lr}
    .endif
    add     pc, lr, #4

2:  @ StopExecution or RcExit fired -> exit ASM slice immediately at [lr]!
    .if \save_flags
    pop     {r0}
    msr     cpsr_f, r0
    pop     {r0-r3, lr}
    .else
    pop     {r0-r3, r12, lr}
    .endif
    ldr     r12, [lr]
    b       rc_asm_exit_at
    .endm

    asm_slow_write_helper rc_asm_slow_dw32,     rc_dw32_cd1, 32, 1
    asm_slow_write_helper rc_asm_slow_dw16,     rc_dw16_cd1, 16, 1
    asm_slow_write_helper rc_asm_slow_dw8,      rc_dw8_cd1,  8,  1
    asm_slow_write_helper rc_asm_slow_dw32_nof, rc_dw32_cd1, 32, 0
    asm_slow_write_helper rc_asm_slow_dw16_nof, rc_dw16_cd1, 16, 0
    asm_slow_write_helper rc_asm_slow_dw8_nof,  rc_dw8_cd1,  8,  0

// ============================================================================
// Burst LDM / STM / LDM-with-PC helpers with pure-ASM DTCM + MainRAM fast path:
//   rc_asm_ldm[_nof]:    r12 = start_addr, r11 = rlist (bits 0..14)
//   rc_asm_ldm_pc[_nof]: r12 = start_addr, r11 = rlist (bit 15 set); returns loaded pc in r12
//   rc_asm_stm[_nof]:    r12 = start_addr, r11 = rlist; followed by .word next_pc|thumb
// Eliminates 95-140/f LDM & ~20/f STM C++ spills when non-SP hits DTCM or SP hits MainRAM.
// ============================================================================
    .macro asm_ldm_helper name, cfn, has_pc, save_flags
    .global \name
    .align 2
\name:
    .if \save_flags
    push    {r0-r7, r11, lr}        @ 10 regs = 40 bytes
    mrs     r0, cpsr
    push    {r0, r12}               @ +8 bytes = 48 bytes (8B aligned); [sp,#8]=r0..r7
    .else
    push    {r0-r7, r11, lr}        @ 10 regs = 40 bytes (8B aligned); [sp,#0]=r0..r7
    .endif
    tst     r12, #3
    bne     1f
    cmp     r11, #0
    beq     1f
    @ Fast DTCM check (0x027E0000..0x027E3FBF, guarantees <=16 words fit in DTCM)
    sub     r0, r12, #0x02000000
    sub     r0, r0, #0x007E0000
    cmp     r0, #(0x4000 - 64)
    bhi     2f
    add     r1, r9, #0x8100
    ldr     r1, [r1, #0x24]
    add     r0, r1, r0
    mov     r6, #0                  @ DTCM: +0 extra cycles
    b       3f
2:  @ Fast MainRAM check (0x02000000..0x023DFFBF)
    sub     r0, r12, #0x02000000
    movw    r1, #0xFFC0
    movt    r1, #0x003D
    cmp     r0, r1
    .if \has_pc == 0
    bhi     8f
    .else
    bhi     1f
    .endif
    add     r0, r10, r0
    mov     r6, #2                  @ MainRAM: +2 extra cycles
3:  @ r0 = host src, r11 = rlist, r6 = extra cycles
    mov     r4, #0
    .if \save_flags
    add     r5, sp, #8              @ &saved_r0
    .else
    mov     r5, sp                  @ &saved_r0
    .endif
    ands    r3, r11, #0xFF
    beq     4f
5:  rbit    r1, r3
    clz     r1, r1
    ldr     r7, [r0], #4
    str     r7, [r5, r1, lsl #2]
    add     r4, r4, #1
    sub     r7, r3, #1
    ands    r3, r3, r7
    bne     5b
4:  ubfx    r3, r11, #8, #7
    cmp     r3, #0
    beq     6f
    add     r5, r9, #OFF_R8
7:  rbit    r1, r3
    clz     r1, r1
    ldr     r7, [r0], #4
    str     r7, [r5, r1, lsl #2]
    add     r4, r4, #1
    sub     r7, r3, #1
    ands    r3, r3, r7
    bne     7b
6:
    .if \has_pc
    ldr     r12, [r0]
    add     r4, r4, #1
    .endif
    add     r4, r4, r6
    sub     r8, r8, r4
    .if \save_flags
    pop     {r0, r1}                @ r0 = saved APSR (do not touch r12!)
    msr     cpsr_f, r0
    .endif
    pop     {r0-r7, r11, pc}

    .if \has_pc == 0
8:  @ Fast 2-word LDMIA from 0x04000210 (NDS.IE[0] & NDS.IF[0])!
    @ rc_asm_flat_ok guarantees MemTimings[0x04000][2]==8, [3]==2 -> 10 cycles!
    sub     r0, r12, #0x04000000
    cmp     r0, #0x210
    bne     1f
    tst     r11, #0x8000
    bne     1f
    sub     r1, r11, #1
    ands    r3, r11, r1             @ r3 = rlist with lowest bit cleared
    beq     1f                      @ only 1 bit -> fallback
    sub     r7, r3, #1
    tst     r3, r7
    bne     1f                      @ > 2 bits -> fallback
    ldr     r0, [r9, #OFF_NDS]
    add     r0, r0, #NDS_OFF_IME0_HI
    add     r0, r0, #NDS_OFF_IME0_LO
    ldr     r4, [r0, #8]            @ IE[0]
    ldr     r5, [r0, #16]           @ IF[0]
    rbit    r1, r11
    clz     r1, r1
    cmp     r1, #8
    .if \save_flags
    addlo   r6, sp, #8
    .else
    movlo   r6, sp
    .endif
    strlo   r4, [r6, r1, lsl #2]
    addhs   r6, r9, #OFF_REGS
    strhs   r4, [r6, r1, lsl #2]
    rbit    r1, r3
    clz     r1, r1
    cmp     r1, #8
    .if \save_flags
    addlo   r6, sp, #8
    .else
    movlo   r6, sp
    .endif
    strlo   r5, [r6, r1, lsl #2]
    addhs   r6, r9, #OFF_REGS
    strhs   r5, [r6, r1, lsl #2]
    sub     r8, r8, #10
    .if \save_flags
    pop     {r0, r1}
    msr     cpsr_f, r0
    .endif
    pop     {r0-r7, r11, pc}
    .endif

1:  @ Slow C++ fallback (unaligned / VRAM / IO / boundary)
    .if \save_flags
    pop     {r0, r12}
    msr     cpsr_f, r0
    .endif
    pop     {r0-r7, r11, lr}
    push    {r11, lr}               @ [sp,#0]=rlist, [sp,#4]=ret_pc (8B aligned)
    .if \save_flags
    asm_spill_state
    .else
    asm_spill_state_nof
    .endif
    mov     r0, r9
    mov     r1, r12
    ldr     r2, [sp, #0]
    blx     \cfn
    .if \has_pc
    mov     r12, r0
    .endif
    .if \save_flags
    asm_reload_state
    .else
    asm_reload_state_nof
    .endif
    add     sp, sp, #4
    pop     {pc}
    .endm

    asm_ldm_helper rc_asm_ldm,        rc_ldm_cdi1, 0, 1
    asm_ldm_helper rc_asm_ldm_pc,     rc_ldm_only, 1, 1
    asm_ldm_helper rc_asm_ldm_nof,    rc_ldm_cdi1, 0, 0
    asm_ldm_helper rc_asm_ldm_pc_nof, rc_ldm_only, 1, 0

    .macro asm_stm_helper name, save_flags
    .global \name
    .align 2
\name:
    .if \save_flags
    push    {r0-r7, r11, lr}        @ 40 bytes
    mrs     r0, cpsr
    push    {r0, r12}               @ +8 = 48 bytes (8B aligned); [sp,#8]=r0..r7
    .else
    push    {r0-r7, r11, lr}        @ 40 bytes (8B aligned); [sp,#0]=r0..r7
    .endif
    tst     r12, #3
    bne     1f
    cmp     r11, #0
    beq     1f
    @ Fast DTCM check (0x027E0000..0x027E3FBF)
    sub     r0, r12, #0x02000000
    sub     r0, r0, #0x007E0000
    cmp     r0, #(0x4000 - 64)
    bhi     2f
    add     r1, r9, #0x8100
    ldr     r1, [r1, #0x24]
    add     r0, r1, r0
    mov     r6, #0
    b       3f
2:  @ Fast MainRAM check (0x02000000..0x023DFFBF, single 4KB page, inactive code page)
    sub     r0, r12, #0x02000000
    movw    r1, #0xFFC0
    movt    r1, #0x003D
    cmp     r0, r1
    bhi     1f
    ubfx    r1, r0, #0, #12
    cmp     r1, #(0x1000 - 64)
    bhi     1f
    movw    r1, #:lower16:rc_ram_page_active
    movt    r1, #:upper16:rc_ram_page_active
    ldrb    r1, [r1, r0, lsr #12]
    cmp     r1, #0
    bne     1f
    add     r0, r10, r0
    mov     r6, #2
3:  mov     r4, #0
    .if \save_flags
    add     r5, sp, #8
    .else
    mov     r5, sp
    .endif
    ands    r3, r11, #0xFF
    beq     4f
5:  rbit    r1, r3
    clz     r1, r1
    ldr     r7, [r5, r1, lsl #2]
    str     r7, [r0], #4
    add     r4, r4, #1
    sub     r7, r3, #1
    ands    r3, r3, r7
    bne     5b
4:  ubfx    r3, r11, #8, #7
    cmp     r3, #0
    beq     6f
    add     r5, r9, #OFF_R8
7:  rbit    r1, r3
    clz     r1, r1
    ldr     r7, [r5, r1, lsl #2]
    str     r7, [r0], #4
    add     r4, r4, #1
    sub     r7, r3, #1
    ands    r3, r3, r7
    bne     7b
6:  add     r4, r4, r6
    sub     r8, r8, r4
    .if \save_flags
    pop     {r0, r12}
    msr     cpsr_f, r0
    .endif
    pop     {r0-r7, r11, lr}
    add     pc, lr, #4

1:  @ Slow C++ fallback (GXFIFO / VRAM / IO / active code page / page crossing)
    .if \save_flags
    pop     {r0, r12}
    msr     cpsr_f, r0
    .endif
    pop     {r0-r7, r11, lr}
    push    {r11, lr}               @ [sp,#0]=rlist, [sp,#4]=ret_pc (8B aligned)
    .if \save_flags
    asm_spill_state
    .else
    asm_spill_state_nof
    .endif
    mov     r0, r9
    mov     r1, r12
    ldr     r2, [sp, #0]
    blx     rc_stm_cd1
    ldr     r1, [r9, #OFF_RC_LEFT]
    cmp     r1, #0
    ble     .L_stm_stop
    ldr     r1, [r9, #OFF_RC_EXIT]
    cmp     r1, #0
    bne     .L_stm_stop
    ldr     r1, [r9, #OFF_STOP]
    bics    r2, r1, #0xFF00
    bne     .L_stm_stop
    cmp     r1, #0
    beq     8f
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    beq     .L_stm_stop
8:
    .if \save_flags
    b       .L_stm_ok
    .else
    asm_reload_state_nof
    ldr     lr, [sp, #4]
    add     sp, sp, #8
    add     pc, lr, #4
    .endif
    .endm

    asm_stm_helper rc_asm_stm,     1
    asm_stm_helper rc_asm_stm_nof, 0

.L_stm_ok:
    asm_reload_state
    ldr     lr, [sp, #4]
    add     sp, sp, #8
    add     pc, lr, #4
.L_stm_stop:
    @ State is ALREADY spilled to cpu! Just call rc_asm_c_exit_at directly!
    ldr     lr, [sp, #4]
    add     sp, sp, #8
    ldr     r12, [lr]
    mov     r0, r9
    bic     r1, r12, #1
    and     r2, r12, #1
    blx     rc_asm_c_exit_at
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Native ARMv7 A_SWP / A_SWPB helpers (eliminates 28k slow_op/door & 146k/battle):
//   Input:  r12 = guest_addr (R[Rn]), r11 = store_val (R[Rm]), [lr] = cur_addr
//   Output: r12 = old value read; returns to lr+4 on fast path (MainRAM/DTCM).
//   Slow fallback (unaligned/active-code/IO/VRAM) calls rc_asm_c_slow_op atomically.
// ============================================================================
    .macro asm_swp_helper name, is_byte, save_flags, c_handler
    .global \name
    .align 2
\name:
    push    {r0, r1}                @ 8 bytes (stays 8B aligned!)
    .if \save_flags
    mrs     r0, cpsr
    str     r0, [sp, #8]            @ save APSR into caller's [sp] scratch slot
    .endif
    @ Fast MainRAM check (0x02000000..0x023DFFFF, aligned if 32-bit, inactive code page)
    sub     r0, r12, #0x02000000
    .if \is_byte == 0
    tst     r0, #3
    bne     1f
    .endif
    cmp     r0, #0x003E0000
    bhs     2f
    movw    r1, #:lower16:rc_ram_page_active
    movt    r1, #:upper16:rc_ram_page_active
    ldrb    r1, [r1, r0, lsr #12]
    cmp     r1, #0
    bne     1f
    .if \is_byte
    ldrb    r12, [r10, r0]
    strb    r11, [r10, r0]
    .else
    ldr     r12, [r10, r0]
    str     r11, [r10, r0]
    .endif
    sub     r8, r8, #5              @ +1 caller code cyc = 6 total (3R + 3W cached MainRAM)
    b       3f

2:  @ Fast DTCM check (0x027E0000..0x027E3FFF, aligned if 32-bit)
    sub     r0, r0, #0x007E0000
    cmp     r0, #0x4000
    bhs     1f
    add     r1, r9, #0x8100
    ldr     r1, [r1, #0x24]         @ DTCM ptr
    .if \is_byte
    ldrb    r12, [r1, r0]
    strb    r11, [r1, r0]
    .else
    ldr     r12, [r1, r0]
    str     r11, [r1, r0]
    .endif
    sub     r8, r8, #1              @ +1 caller code cyc = 2 total (1R + 1W DTCM)

3:  .if \save_flags
    ldr     r0, [sp, #8]
    msr     cpsr_f, r0
    .endif
    pop     {r0, r1}
    add     pc, lr, #4

1:  @ Slow fallback (unaligned / active code page / IO / VRAM / ITCM) -> atomic ARMInterpreter!
    .if \save_flags
    ldr     r0, [sp, #8]
    msr     cpsr_f, r0
    .endif
    pop     {r0, r1}
    ldr     r12, [lr]               @ cur_addr (ARM mode, thumb=0)
    str     r12, [sp]               @ save cur_addr across asm_spill_state
    asm_spill_state
    mov     r0, r9
    ldr     r1, [sp]                @ addr_thumb
    movw    r2, #:lower16:\c_handler
    movt    r2, #:upper16:\c_handler
    blx     rc_asm_c_slow_op
    cmp     r0, #0
    beq     .L_swp_exit
    mov     r12, r0
    asm_reload_state
    bx      r12
    .endm

    asm_swp_helper rc_asm_swp,      0, 1, _ZN7melonDS14ARMInterpreter5A_SWPEPNS_3ARME
    asm_swp_helper rc_asm_swp_nof,  0, 0, _ZN7melonDS14ARMInterpreter5A_SWPEPNS_3ARME
    asm_swp_helper rc_asm_swpb,     1, 1, _ZN7melonDS14ARMInterpreter6A_SWPBEPNS_3ARME
    asm_swp_helper rc_asm_swpb_nof, 1, 0, _ZN7melonDS14ARMInterpreter6A_SWPBEPNS_3ARME

.L_swp_exit:
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Fast CP15 MRC / MCR & MSR helpers (avoids full pipeline teardown / resolve_pc):
//   rc_asm_mrc_p15: r12 = reg_id -> returns CP15Read(reg_id) in r12; preserves r0..r7, r8, r9, r10, APSR.
//   rc_asm_mcr_p15: r12 = reg_id, r11 = val; followed by .word next_pc (ARM).
//   rc_asm_msr:     r12 = opc,    r11 = val; followed by .word next_pc (ARM).
// ============================================================================
    .global rc_asm_mrc_p15
    .align 2
rc_asm_mrc_p15:
    mrs     r11, cpsr
    push    {r0-r3, r11, lr}        @ 6 regs = 24 bytes (8-byte aligned!)
    mov     r0, r9
    mov     r1, r12
    blx     rc_asm_c_mrc_p15
    mov     r12, r0
    pop     {r0-r3, r11, lr}
    msr     cpsr_f, r11
    bx      lr

    .global rc_asm_mcr_p15
    .align 2
rc_asm_mcr_p15:
    push    {r0-r3, lr}
    mrs     r0, cpsr
    push    {r0}                    @ 6 regs = 24 bytes (8-byte aligned!)
    str     r8, [r9, #OFF_RC_LEFT]
    mov     r0, r9
    mov     r1, r12                 @ reg_id
    mov     r2, r11                 @ val
    mov     r3, #0                  @ code_cyc charged by caller
    blx     rc_mcr_p15
    ldr     r8, [r9, #OFF_RC_LEFT]
    cmp     r8, #0
    ble     2f
    ldr     r1, [r9, #OFF_RC_EXIT]
    cmp     r1, #0
    bne     2f
    ldr     r1, [r9, #OFF_STOP]
    bics    r2, r1, #0xFF00
    bne     2f
    cmp     r1, #0
    beq     3f
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    beq     2f
3:  add     r1, r9, #0x8100
    ldr     r1, [r1, #0x24]
    str     r1, [sp, #28]           @ refresh cached cpu->DTCM in dispatch frame [sp,#4]
    pop     {r0}
    msr     cpsr_f, r0
    pop     {r0-r3, lr}
    add     pc, lr, #4
2:  pop     {r0}
    msr     cpsr_f, r0
    pop     {r0-r3, lr}
    ldr     r12, [lr]
    b       rc_asm_exit_at

    .global rc_asm_msr
    .align 2
rc_asm_msr:
    push    {r11, lr}               @ [sp,#0]=val, [sp,#4]=ret_pc (8B aligned!)
    asm_spill_state                 @ spills r0..r7, r8, APSR -> cpu->CPSR
    mov     r0, r9
    mov     r1, r12                 @ opc
    ldr     r2, [sp, #0]            @ val
    mov     r3, #0                  @ code_cyc charged by caller
    blx     rc_msr_op
    ldr     r1, [r9, #OFF_RC_LEFT]
    cmp     r1, #0
    ble     .L_msr_stop
    ldr     r1, [r9, #OFF_RC_EXIT]
    cmp     r1, #0
    bne     .L_msr_stop
    ldr     r1, [r9, #OFF_STOP]
    bics    r2, r1, #0xFF00
    bne     .L_msr_stop
    cmp     r1, #0
    beq     .L_msr_ok
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    beq     .L_msr_stop
.L_msr_ok:
    asm_reload_state                @ reloads r0..r7, r8, r10, AND new CPSR[31:28] -> APSR!
    ldr     lr, [sp, #4]
    add     sp, sp, #8
    add     pc, lr, #4
.L_msr_stop:
    ldr     lr, [sp, #4]
    add     sp, sp, #8
    ldr     r12, [lr]
    mov     r0, r9
    mov     r1, r12
    mov     r2, #0                  @ MSR is ARM-only
    blx     rc_asm_c_exit_at
    add     sp, sp, #12
    pop     {r4-r11, pc}

// ============================================================================
// Fast SPSR read, User-Bank STM^ / LDM^, and ALU Rd=15 S=1 (SPSR restore):
// Eliminates all 1,400+/f slow_op calls in OS_SwitchThread, OS_LoadContext, bios9!
// ============================================================================
    .global rc_asm_mrs_spsr
    .align 2
rc_asm_mrs_spsr:
    mrs     r11, cpsr
    str     r11, [sp]
    ldr     r12, [r9, #OFF_CPSR]
    and     r11, r12, #0x1F
    cmp     r11, #0x12              @ IRQ (hottest)
    ldreq   r12, [r9, #OFF_R_IRQ_SPSR]
    beq     .L_mrs_spsr_done
    cmp     r11, #0x13              @ SVC
    ldreq   r12, [r9, #OFF_R_SVC_SPSR]
    beq     .L_mrs_spsr_done
    cmp     r11, #0x11              @ FIQ
    ldreq   r12, [r9, #OFF_R_FIQ_SPSR]
    beq     .L_mrs_spsr_done
    sub     r11, r11, #0x14
    cmp     r11, #3                 @ 0x14..0x17 ABT
    ldrls   r12, [r9, #OFF_R_ABT_SPSR]
    bls     .L_mrs_spsr_done
    cmp     r11, #7                 @ 0x18..0x1B UND
    ldrls   r12, [r9, #OFF_R_UND_SPSR]
.L_mrs_spsr_done:
    ldr     r11, [sp]
    msr     cpsr_f, r11
    bx      lr

    .global rc_asm_ldm_user
    .align 2
rc_asm_ldm_user:
    push    {r11, lr}               @ [sp,#0]=rlist, [sp,#4]=ret_pc (8B aligned)
    asm_spill_state
    mov     r0, r9
    mov     r1, r12                 @ start_addr
    ldr     r2, [sp, #0]            @ rlist
    mov     r3, #1                  @ code_cyc=1 (caller charges code cycles or 1)
    blx     rc_ldm_user
    asm_reload_state
    add     sp, sp, #4
    pop     {pc}

    .global rc_asm_stm_user
    .align 2
rc_asm_stm_user:
    push    {r11, lr}               @ [sp,#0]=rlist, [sp,#4]=ret_pc (8B aligned)
    asm_spill_state
    mov     r0, r9
    mov     r1, r12                 @ start_addr
    ldr     r2, [sp, #0]            @ rlist
    mov     r3, #1
    blx     rc_stm_user
    ldr     r1, [r9, #OFF_RC_LEFT]
    cmp     r1, #0
    ble     .L_stm_stop
    ldr     r1, [r9, #OFF_RC_EXIT]
    cmp     r1, #0
    bne     .L_stm_stop
    ldr     r1, [r9, #OFF_STOP]
    bics    r2, r1, #0xFF00
    bne     .L_stm_stop
    cmp     r1, #0
    beq     .L_stm_ok
    ldr     r2, [r9, #OFF_CPSR]
    tst     r2, #0x80
    beq     .L_stm_stop
    b       .L_stm_ok

    .global rc_asm_alu_pc_s
    .align 2
rc_asm_alu_pc_s:
    @ Pure-ASM fast path for IRQ (0x12) -> SYS (0x1F) return (372/f in bios9 0xFFFF06F4!).
    ldr     r11, [r9, #OFF_CPSR]
    and     r11, r11, #0x1F
    cmp     r11, #0x12
    bne     .L_alupcs_slow
    ldr     r11, [r9, #OFF_R_IRQ_SPSR]
    orr     r11, r11, #0x10
    and     lr, r11, #0x1F
    cmp     lr, #0x1F
    bne     .L_alupcs_slow
    str     r11, [r9, #OFF_CPSR]
    tst     r11, #0x20              @ restored Thumb bit?
    bicne   r12, r12, #1
    orrne   r12, r12, #1
    biceq   r12, r12, #3
    msr     cpsr_f, r11             @ restore guest NZCV into live host APSR!
    @ Swap banked R[13..14] <-> R_IRQ[0..1] (ldr/str do not modify APSR)
    ldr     r11, [r9, #OFF_R13]
    ldr     lr, [r9, #OFF_R_IRQ0]
    str     lr, [r9, #OFF_R13]
    str     r11, [r9, #OFF_R_IRQ0]
    ldr     r11, [r9, #OFF_R14]
    ldr     lr, [r9, #OFF_R_IRQ1]
    str     lr, [r9, #OFF_R14]
    str     r11, [r9, #OFF_R_IRQ1]
    b       rc_asm_indirect
.L_alupcs_slow:
    str     r12, [sp]               @ save computed target across asm_spill_state
    asm_spill_state
    mov     r0, r9
    ldr     r1, [sp]                @ target
    blx     rc_asm_c_alu_pc_s
    cmp     r0, #0
    beq     .L_alupcs_exit
    mov     r12, r0
    asm_reload_state
    bx      r12
.L_alupcs_exit:
    add     sp, sp, #12
    pop     {r4-r11, pc}
