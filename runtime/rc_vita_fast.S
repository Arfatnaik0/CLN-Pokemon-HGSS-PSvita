// Fast ARMv7 Thumb-2 implementations of Vita per-instruction, Layer 3 fastmem,
// and tail-call chunk chaining helpers.
    .syntax unified
    .arch armv7-a
    .fpu neon
    .thumb
    .text

    .equ OFF_CYCLES,        8
    .equ OFF_STOP,          12
    .equ OFF_CODECYCLES,    20
    .equ OFF_DATAREGION,    24
    .equ OFF_DATACYCLES,    28
    .equ OFF_REGS,          32
    .equ OFF_R15,           92
    .equ OFF_CPSR,          96
    .equ OFF_CURINSTR,      180
    .equ OFF_NEXTINSTR0,    184
    .equ OFF_NEXTINSTR1,    188
    .equ OFF_CODEMEM_MEM,   196
    .equ OFF_CODEMEM_MASK,  200
    .equ OFF_NDS,           204
    .equ OFF_RC_LEFT,       220
    .equ OFF_RC_BUDGET,     224
    .equ OFF_RC_EXIT,       228
    .equ OFF_RC_FAST_READ,  232
    .equ OFF_RC_FAST_WRITE, 236
    .equ OFF_RC_DIRECT_FN,  240
    .equ OFF_RC_FAST_CACHE, 244
    .equ OFF_RC_MAINRAM,    248
    .equ OFF_RC_MEM_EPOCH,  252
    .equ OFF_ITCM_SIZE,     276
    .equ OFF_DTCM_BASE,     280
    .equ OFF_DTCM_MASK,     284
    .equ OFF_REGION_CC,     288
    .equ OFF_ITCM,          292
    .equ OFF_DTCM_PTR,      0x8124
    .equ OFF_PU_MAP,        0x20a59c
    .equ OFF_MEMTIMINGS,    0x20a5a0
    .equ OFF_NDS_TS_HI4M,   0x400000
    .equ OFF_NDS_ARM9TS,    0x240
    .equ OFF_NDS_ARM9TGT,   0x248
    .equ OFF_NDS_MAINRAM,   0x405314

    .extern rc_vita_slow_coderead32
    .extern rc_vita_dirty_ram
    .extern rc_vita_dirty_itcm
    .extern rc_vita_slow_dr
    .extern rc_vita_slow_dw
    .extern rc_vita_slow_ldm
    .extern rc_vita_slow_stm
    .extern rc_vita_chain_slice_end
    .extern rc_vita_jump_fast
    .extern rc_vita_jump_cdi
    .extern rc_ram_page_active
    .extern rc_itcm_page_active

// ============================================================================
// Legacy step / post / read-write helpers (kept for --compat / fallback)
// ============================================================================

    .global _Z20rc_vita_t_shift_stepPN7melonDS5ARMv5Ejt
    .thumb_func
    .align 2
_Z20rc_vita_t_shift_stepPN7melonDS5ARMv5Ejt:
    str     r1, [r0, #OFF_R15]
    ldrd    r3, r12, [r0, #OFF_NEXTINSTR0]
    movs    r1, #0
    strd    r3, r12, [r0, #OFF_CURINSTR]
    str     r1, [r0, #OFF_CODECYCLES]
    lsr     r12, r12, #16
    uxth    r3, r3
    str     r12, [r0, #OFF_NEXTINSTR1]
    subs    r0, r3, r2
    clz     r0, r0
    lsrs    r0, r0, #5
    bx      lr

    .global _Z18rc_vita_a_step_ramPN7melonDS5ARMv5Ejj
    .thumb_func
    .align 2
_Z18rc_vita_a_step_ramPN7melonDS5ARMv5Ejj:
    str     r1, [r0, #OFF_R15]
    ldrd    r3, r12, [r0, #OFF_NEXTINSTR0]
    strd    r3, r12, [r0, #OFF_CURINSTR]
    subs    r2, r3, r2
    clz     r2, r2
    lsrs    r2, r2, #5
.L_step_ram_fetch:
    ldr     r3, [r0, #OFF_REGION_CC]
    cmp     r3, #0xFF
    bne     .L_step_ram_ccok
    tst     r1, #0x1F
    ite     eq
    moveq   r3, #3
    movne   r3, #1
.L_step_ram_ccok:
    str     r3, [r0, #OFF_CODECYCLES]
    ldr     r3, [r0, #OFF_CODEMEM_MEM]
    cbz     r3, .L_step_slow
    ldr     r12, [r0, #OFF_CODEMEM_MASK]
    and     r1, r1, r12
    ldr     r3, [r3, r1]
    str     r3, [r0, #OFF_NEXTINSTR1]
    mov     r0, r2
    bx      lr
.L_step_slow:
    push    {r0, r2, r3, lr}
    bl      rc_vita_slow_coderead32
    mov     r3, r0
    pop     {r0, r2, r12, lr}
    str     r3, [r0, #OFF_NEXTINSTR1]
    mov     r0, r2
    bx      lr

    .global _Z23rc_vita_t_read_step_ramPN7melonDS5ARMv5Ejt
    .thumb_func
    .align 2
_Z23rc_vita_t_read_step_ramPN7melonDS5ARMv5Ejt:
    str     r1, [r0, #OFF_R15]
    ldrd    r3, r12, [r0, #OFF_NEXTINSTR0]
    strd    r3, r12, [r0, #OFF_CURINSTR]
    uxth    r3, r3
    subs    r2, r3, r2
    clz     r2, r2
    lsrs    r2, r2, #5
    b       .L_step_ram_fetch

    .global _Z14rc_vita_a_stepPN7melonDS5ARMv5Ejj
    .thumb_func
    .align 2
_Z14rc_vita_a_stepPN7melonDS5ARMv5Ejj:
    str     r1, [r0, #OFF_R15]
    ldrd    r3, r12, [r0, #OFF_NEXTINSTR0]
    strd    r3, r12, [r0, #OFF_CURINSTR]
    subs    r2, r3, r2
    clz     r2, r2
    lsrs    r2, r2, #5
    ldr     r3, [r0, #OFF_ITCM_SIZE]
    cmp     r1, r3
    bhs     .L_step_ram_fetch
.L_step_itcm:
    ubfx    r1, r1, #0, #15
    movs    r3, #1
    str     r3, [r0, #OFF_CODECYCLES]
    movw    r12, #OFF_ITCM
    add     r3, r0, r12
    ldr     r3, [r3, r1]
    str     r3, [r0, #OFF_NEXTINSTR1]
    mov     r0, r2
    bx      lr

    .global _Z19rc_vita_t_read_stepPN7melonDS5ARMv5Ejt
    .thumb_func
    .align 2
_Z19rc_vita_t_read_stepPN7melonDS5ARMv5Ejt:
    str     r1, [r0, #OFF_R15]
    ldrd    r3, r12, [r0, #OFF_NEXTINSTR0]
    strd    r3, r12, [r0, #OFF_CURINSTR]
    uxth    r3, r3
    subs    r2, r3, r2
    clz     r2, r2
    lsrs    r2, r2, #5
    ldr     r3, [r0, #OFF_ITCM_SIZE]
    cmp     r1, r3
    bhs     .L_step_ram_fetch
    b       .L_step_itcm

    .macro post_cycles finished, result
    ldr     r1, [r0, #OFF_NDS]
    ldr     r12, [r0, #OFF_CYCLES]
    add.w   r1, r1, #OFF_NDS_TS_HI4M
    ldrd    r2, r3, [r1, #OFF_NDS_ARM9TS]
    adds    r2, r2, r12
    adc.w   r3, r3, r12, asr #31
    ldr.w   r12, [r1, #OFF_NDS_ARM9TGT]
    cmp     r2, r12
    ldr.w   r12, [r1, #(OFF_NDS_ARM9TGT + 4)]
    sbcs.w  r12, r3, r12
    bcs     \finished
    strd    r2, r3, [r1, #OFF_NDS_ARM9TS]
    movs    r2, #0
    str     r2, [r0, #OFF_CYCLES]
    movs    r0, #\result
    bx      lr
    .endm

    .global _Z12rc_vita_postPN7melonDS5ARMv5Ej
    .thumb_func
    .align 2
_Z12rc_vita_postPN7melonDS5ARMv5Ej:
    ldr     r3, [r0, #OFF_R15]
    ldr     r2, [r0, #OFF_STOP]
    cmp     r3, r1
    bne.w   .L_post_hit
    cbnz    r2, .L_post_chk_stop
    .balign 4
    .global _Z17rc_vita_post_purePN7melonDS5ARMv5E
    .thumb_func
_Z17rc_vita_post_purePN7melonDS5ARMv5E:
.L_post_pure:
    post_cycles .L_post_hit, 0
.L_post_hit:
    movs    r0, #1
    bx      lr
.L_post_chk_stop:
    bics.w  r3, r2, #0xFF00
    bne     .L_post_hit
    ldr     r3, [r0, #OFF_CPSR]
    tst.w   r3, #0x80
    bne     .L_post_pure
    movs    r0, #1
    bx      lr

    .global _Z15rc_vita_post_brPN7melonDS5ARMv5Ejj
    .thumb_func
    .align 2
_Z15rc_vita_post_brPN7melonDS5ARMv5Ejj:
    ldr     r3, [r0, #OFF_STOP]
    cmp     r3, #0
    bne.w   .L_post_br_chk_stop
.L_post_br_ok:
    ldr     r3, [r0, #OFF_R15]
    cmp     r3, r2
    beq.w   .L_post_br_taken
    cmp     r3, r1
    bne.w   .L_post_br2
    post_cycles .L_post_br2, 0
.L_post_br_taken:
    post_cycles .L_post_br2, 1
.L_post_br2:
    movs    r0, #2
    bx      lr
.L_post_br_chk_stop:
    bics.w  r12, r3, #0xFF00
    bne     .L_post_br2
    ldr     r3, [r0, #OFF_CPSR]
    tst.w   r3, #0x80
    bne     .L_post_br_ok
    movs    r0, #2
    bx      lr

    .extern _ZN7melonDS5ARMv510DataRead32EjPj
    .extern _ZN7melonDS5ARMv510DataRead16EjPj
    .extern _ZN7melonDS5ARMv59DataRead8EjPj
    .extern _ZN7melonDS5ARMv511DataWrite32Ejj
    .extern _ZN7melonDS5ARMv511DataWrite16Ejt
    .extern _ZN7melonDS5ARMv510DataWrite8Ejh
    .extern _ZN7melonDS5ARMv511DataRead32SEjPj
    .extern _ZN7melonDS5ARMv512DataWrite32SEjj

    .macro do_load32_idx base, off, valp, tmp
    ldr     \tmp, [\base, \off]
    str     \tmp, [\valp]
    .endm
    .macro do_load16_idx base, off, valp, tmp
    ldrh    \tmp, [\base, \off]
    str     \tmp, [\valp]
    .endm
    .macro do_load8_idx base, off, valp, tmp
    ldrb    \tmp, [\base, \off]
    str     \tmp, [\valp]
    .endm
    .macro do_store32_idx base, off, val, tmp
    str     \val, [\base, \off]
    .endm
    .macro do_store16_idx base, off, val, tmp
    strh    \val, [\base, \off]
    .endm
    .macro do_store8_idx base, off, val, tmp
    strb    \val, [\base, \off]
    .endm

    .macro do_load32_itcm base, valp, tmp
    ldr     \tmp, [\base]
    str     \tmp, [\valp]
    .endm
    .macro do_load16_itcm base, valp, tmp
    ldrh    \tmp, [\base]
    str     \tmp, [\valp]
    .endm
    .macro do_load8_itcm base, valp, tmp
    ldrb    \tmp, [\base]
    str     \tmp, [\valp]
    .endm
    .macro do_store32_itcm base, val, tmp
    str     \val, [\base]
    .endm
    .macro do_store16_itcm base, val, tmp
    strh    \val, [\base]
    .endm
    .macro do_store8_itcm base, val, tmp
    strb    \val, [\base]
    .endm

    .macro rc_data_op perm, timing_off, align_mask, mem_idx, mem_itcm, slow_fn
    movw    r3, #(OFF_PU_MAP & 0xFFFF)
    movt    r3, #(OFF_PU_MAP >> 16)
    ldr     r3, [r0, r3]
    lsr     r12, r1, #12
    ldrb    r3, [r3, r12]
    tst     r3, #\perm
    beq     6f
    str     r1, [r0, #OFF_DATAREGION]
    .if \align_mask != 0
    bic     r1, r1, #\align_mask
    .endif
    ldr     r12, [r0, #OFF_ITCM_SIZE]
    cmp     r1, r12
    bcc     2f
    str     r4, [sp, #-4]!
    ldrd    r4, r12, [r0, #OFF_DTCM_BASE]
    and     r12, r1, r12
    cmp     r12, r4
    beq     3f
    lsr     r12, r1, #24
    cmp     r12, #2
    bne     4f
    tst     r3, #0x10
    beq     5f
    movs    r3, #3
1:
    str     r3, [r0, #OFF_DATACYCLES]
    movw    r4, #(OFF_NDS_MAINRAM & 0xFFFF)
    ldr     r12, [r0, #OFF_NDS]
    movt    r4, #(OFF_NDS_MAINRAM >> 16)
    add     r12, r12, r4
    ldrd    r4, r12, [r12]
    and     r12, r1, r12
    \mem_idx r4, r12, r2, r3
    ldr     r4, [sp], #4
    bx      lr
5:
    lsr     r12, r1, #12
    movw    r3, #((OFF_MEMTIMINGS + \timing_off) & 0xFFFF)
    movt    r3, #((OFF_MEMTIMINGS + \timing_off) >> 16)
    add     r3, r3, r12, lsl #2
    ldrb    r3, [r0, r3]
    b       1b
2:
    movs    r3, #1
    ubfx    r1, r1, #0, #15
    str     r3, [r0, #OFF_DATACYCLES]
    movw    r12, #OFF_ITCM
    add     r1, r1, r12
    add     r1, r1, r0
    \mem_itcm r1, r2, r3
    bx      lr
3:
    add.w   r12, r0, #(OFF_DTCM_PTR & ~0xFFF)
    ldr     r4, [r12, #(OFF_DTCM_PTR & 0xFFF)]
    ubfx    r1, r1, #0, #14
    movs    r3, #1
    str     r3, [r0, #OFF_DATACYCLES]
    \mem_idx r4, r1, r2, r3
    ldr     r4, [sp], #4
    bx      lr
4:
    ldr     r4, [sp], #4
    ldr     r1, [r0, #OFF_DATAREGION]
6:
    b.w     \slow_fn
    .endm

    .macro rc_data_seq_op mem_idx, mem_itcm, slow_fn
    bic     r1, r1, #3
    ldr     r12, [r0, #OFF_ITCM_SIZE]
    cmp     r1, r12
    bcc     2f
    str     r4, [sp, #-4]!
    ldrd    r4, r12, [r0, #OFF_DTCM_BASE]
    and     r12, r1, r12
    cmp     r12, r4
    beq     3f
    lsr     r12, r1, #24
    cmp     r12, #2
    bne     4f
    movw    r4, #(OFF_PU_MAP & 0xFFFF)
    movt    r4, #(OFF_PU_MAP >> 16)
    ldr     r4, [r0, r4]
    lsr     r12, r1, #12
    ldrb    r3, [r4, r12]
    tst     r3, #0x10
    beq     5f
    movs    r3, #1
1:
    ldr     r12, [r0, #OFF_DATACYCLES]
    add     r3, r12, r3
    str     r3, [r0, #OFF_DATACYCLES]
    movw    r4, #(OFF_NDS_MAINRAM & 0xFFFF)
    ldr     r12, [r0, #OFF_NDS]
    movt    r4, #(OFF_NDS_MAINRAM >> 16)
    add     r12, r12, r4
    ldrd    r4, r12, [r12]
    and     r12, r1, r12
    \mem_idx r4, r12, r2, r3
    ldr     r4, [sp], #4
    bx      lr
5:
    movw    r3, #((OFF_MEMTIMINGS + 3) & 0xFFFF)
    movt    r3, #((OFF_MEMTIMINGS + 3) >> 16)
    add     r3, r3, r12, lsl #2
    ldrb    r3, [r0, r3]
    b       1b
2:
    ldr     r3, [r0, #OFF_DATACYCLES]
    ubfx    r1, r1, #0, #15
    adds    r3, r3, #1
    movw    r12, #OFF_ITCM
    str     r3, [r0, #OFF_DATACYCLES]
    add     r1, r1, r12
    add     r1, r1, r0
    \mem_itcm r1, r2, r3
    bx      lr
3:
    ldr     r3, [r0, #OFF_DATACYCLES]
    add.w   r12, r0, #(OFF_DTCM_PTR & ~0xFFF)
    ldr     r4, [r12, #(OFF_DTCM_PTR & 0xFFF)]
    adds    r3, r3, #1
    ubfx    r1, r1, #0, #14
    str     r3, [r0, #OFF_DATACYCLES]
    \mem_idx r4, r1, r2, r3
    ldr     r4, [sp], #4
    bx      lr
4:
    ldr     r4, [sp], #4
    b.w     \slow_fn
    .endm

    .global _Z7rc_dr32PN7melonDS5ARMv5EjPj
    .thumb_func
    .align 2
_Z7rc_dr32PN7melonDS5ARMv5EjPj:
    rc_data_op 1, 2, 3, do_load32_idx, do_load32_itcm, _ZN7melonDS5ARMv510DataRead32EjPj

    .global _Z7rc_dr16PN7melonDS5ARMv5EjPj
    .thumb_func
    .align 2
_Z7rc_dr16PN7melonDS5ARMv5EjPj:
    rc_data_op 1, 1, 1, do_load16_idx, do_load16_itcm, _ZN7melonDS5ARMv510DataRead16EjPj

    .global _Z6rc_dr8PN7melonDS5ARMv5EjPj
    .thumb_func
    .align 2
_Z6rc_dr8PN7melonDS5ARMv5EjPj:
    rc_data_op 1, 1, 0, do_load8_idx, do_load8_itcm, _ZN7melonDS5ARMv59DataRead8EjPj

    .global _Z7rc_dw32PN7melonDS5ARMv5Ejj
    .thumb_func
    .align 2
_Z7rc_dw32PN7melonDS5ARMv5Ejj:
    rc_data_op 2, 2, 3, do_store32_idx, do_store32_itcm, _ZN7melonDS5ARMv511DataWrite32Ejj

    .global _Z7rc_dw16PN7melonDS5ARMv5Ejt
    .thumb_func
    .align 2
_Z7rc_dw16PN7melonDS5ARMv5Ejt:
    rc_data_op 2, 1, 1, do_store16_idx, do_store16_itcm, _ZN7melonDS5ARMv511DataWrite16Ejt

    .global _Z6rc_dw8PN7melonDS5ARMv5Ejh
    .thumb_func
    .align 2
_Z6rc_dw8PN7melonDS5ARMv5Ejh:
    rc_data_op 2, 1, 0, do_store8_idx, do_store8_itcm, _ZN7melonDS5ARMv510DataWrite8Ejh

    .global _Z8rc_dr32sPN7melonDS5ARMv5EjPj
    .thumb_func
    .align 2
_Z8rc_dr32sPN7melonDS5ARMv5EjPj:
    rc_data_seq_op do_load32_idx, do_load32_itcm, _ZN7melonDS5ARMv511DataRead32SEjPj

    .global _Z8rc_dw32sPN7melonDS5ARMv5Ejj
    .thumb_func
    .align 2
_Z8rc_dw32sPN7melonDS5ARMv5Ejj:
    rc_data_seq_op do_store32_idx, do_store32_itcm, _ZN7melonDS5ARMv512DataWrite32SEjj

// ============================================================================
// Layer 3 Fastmem + Fused Load / Store / LDM / STM (zero pushes on hot path!)
// ============================================================================

    .macro apply_cdi_cost staticC
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r2, [r0, #OFF_R15]
    tst     r2, #2
    ite     ne
    movne   r2, #0
    ldreq   r2, [r0, #OFF_CODECYCLES]
    add     r12, r2, r3
    subs    r12, r12, #6
    cmp     r2, r3
    it      gt
    movgt   r3, r2
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r2, [r0, #OFF_RC_LEFT]
    subs    r2, r2, r3
    str     r2, [r0, #OFF_RC_LEFT]
    .endm

// u32 rc_dr*(ARMv5* cpu, u32 addr) -> returns loaded value directly in r0.
// kind: 0=32, 1=32+ror, 2=16, 3=8. staticC: 1, 3, 0xFF.
    .macro rc_dr_fast kind, staticC, align_mask, timing_off
    // Layer 3 4KB page fastmem (Cortex-A9 load-use interleaved)
    ldr     r3, [r0, #OFF_RC_FAST_READ]
    sub     r2, r1, #0x02000000
    cmp     r2, #0x01000000
    bhs     20f
    lsr     r12, r2, #12
    cbz     r3, 20f
    ldr     r3, [r3, r12, lsl #2]
    .if \staticC != 0xFF
    ldr     r2, [r0, #OFF_RC_LEFT]
    .endif
    cbz     r3, 20f
    .if \kind <= 1
    and     r12, r3, #0x3F
    .else
    ubfx    r12, r3, #6, #5
    .endif
    bfc     r3, #0, #12
    .if \staticC == 3
    cmp     r12, #3
    it      lt
    movlt   r12, #3
    .elseif \staticC == 0xFF
    push    {r4}
    ldr     r2, [r0, #OFF_R15]
    tst     r2, #2
    ite     ne
    movne   r2, #0
    ldreq   r2, [r0, #OFF_CODECYCLES]
    add     r4, r2, r12
    subs    r4, r4, #6
    cmp     r2, r12
    it      gt
    movgt   r12, r2
    cmp     r4, r12
    it      gt
    movgt   r12, r4
    pop     {r4}
    ldr     r2, [r0, #OFF_RC_LEFT]
    .endif
    subs    r2, r2, r12
    .if \kind == 1
    ubfx    r12, r1, #2, #10
    str     r2, [r0, #OFF_RC_LEFT]
    ldr     r0, [r3, r12, lsl #2]
    ands    r1, r1, #3
    itt     ne
    lslne   r1, r1, #3
    rorne   r0, r0, r1
    .elseif \kind == 0
    ubfx    r12, r1, #2, #10
    str     r2, [r0, #OFF_RC_LEFT]
    ldr     r0, [r3, r12, lsl #2]
    .elseif \kind == 2
    ubfx    r12, r1, #1, #11
    str     r2, [r0, #OFF_RC_LEFT]
    ldrh    r0, [r3, r12, lsl #1]
    .else
    ubfx    r12, r1, #0, #12
    str     r2, [r0, #OFF_RC_LEFT]
    ldrb    r0, [r3, r12]
    .endif
    bx      lr

20: @ Fallback (ITCM, IO, VRAM, PU fault, uncached/unbuilt)
    movw    r3, #(OFF_PU_MAP & 0xFFFF)
    movt    r3, #(OFF_PU_MAP >> 16)
    ldr     r3, [r0, r3]
    lsr     r12, r1, #12
    ldrb    r3, [r3, r12]
    tst     r3, #1
    beq     7f
    str     r1, [r0, #OFF_DATAREGION]
    .if \align_mask != 0
    bic     r1, r1, #\align_mask
    .endif
    ldr     r12, [r0, #OFF_ITCM_SIZE]
    cmp     r1, r12
    bcc     2f
    ldrd    r2, r12, [r0, #OFF_DTCM_BASE]
    and     r12, r1, r12
    cmp     r12, r2
    beq     3f
    lsr     r12, r1, #24
    cmp     r12, #2
    bne     6f
    tst     r3, #0x10
    beq     5f
    movs    r3, #3
1:
    str     r3, [r0, #OFF_DATACYCLES]
    apply_cdi_cost \staticC
    movw    r2, #(OFF_NDS_MAINRAM & 0xFFFF)
    ldr     r12, [r0, #OFF_NDS]
    movt    r2, #(OFF_NDS_MAINRAM >> 16)
    add     r12, r12, r2
    ldrd    r2, r12, [r12]
    and     r12, r1, r12
    .if \kind == 1
    ldr     r1, [r0, #OFF_DATAREGION]
    ldr     r0, [r2, r12]
    ands    r1, r1, #3
    itt     ne
    lslne   r1, r1, #3
    rorne   r0, r0, r1
    .elseif \kind == 0
    ldr     r0, [r2, r12]
    .elseif \kind == 2
    ldrh    r0, [r2, r12]
    .else
    ldrb    r0, [r2, r12]
    .endif
    bx      lr
5:
    lsr     r12, r1, #12
    movw    r3, #((OFF_MEMTIMINGS + \timing_off) & 0xFFFF)
    movt    r3, #((OFF_MEMTIMINGS + \timing_off) >> 16)
    add     r3, r3, r12, lsl #2
    ldrb    r3, [r0, r3]
    b       1b
2:
    ubfx    r1, r1, #0, #15
    movw    r12, #OFF_ITCM
    add     r2, r0, r12
    b       4f
3:
    add.w   r12, r0, #(OFF_DTCM_PTR & ~0xFFF)
    ldr     r2, [r12, #(OFF_DTCM_PTR & 0xFFF)]
    ubfx    r1, r1, #0, #14
4:
    movs    r3, #1
    str     r3, [r0, #OFF_DATACYCLES]
    .if \staticC == 3
    movs    r3, #3
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    .elseif \staticC == 1
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, #1
    str     r12, [r0, #OFF_RC_LEFT]
    .else
    push    {r4}
    mov     r4, r2
    apply_cdi_cost \staticC
    mov     r2, r4
    pop     {r4}
    .endif
    .if \kind == 1
    ldr     r3, [r0, #OFF_DATAREGION]
    ldr     r0, [r2, r1]
    ands    r3, r3, #3
    itt     ne
    lslne   r3, r3, #3
    rorne   r0, r0, r3
    .elseif \kind == 0
    ldr     r0, [r2, r1]
    .elseif \kind == 2
    ldrh    r0, [r2, r1]
    .else
    ldrb    r0, [r2, r1]
    .endif
    bx      lr
6:
    ldr     r1, [r0, #OFF_DATAREGION]
7:
    movs    r2, #\kind
    movs    r3, #\staticC
    b.w     rc_vita_slow_dr
    .endm

    .global rc_dr32_ror_cdi1
    .thumb_func
    .align 2
rc_dr32_ror_cdi1:
    rc_dr_fast 1, 1, 3, 2

    .global rc_dr32_ror_cdi3
    .thumb_func
    .align 2
rc_dr32_ror_cdi3:
    rc_dr_fast 1, 3, 3, 2

    .global rc_dr32_ror_cdi
    .thumb_func
    .align 2
rc_dr32_ror_cdi:
    rc_dr_fast 1, 0xFF, 3, 2

    .global rc_dr32_cdi1
    .thumb_func
    .align 2
rc_dr32_cdi1:
    rc_dr_fast 0, 1, 3, 2

    .global rc_dr32_cdi3
    .thumb_func
    .align 2
rc_dr32_cdi3:
    rc_dr_fast 0, 3, 3, 2

    .global rc_dr32_cdi
    .thumb_func
    .align 2
rc_dr32_cdi:
    rc_dr_fast 0, 0xFF, 3, 2

    .global rc_dr16_cdi1
    .thumb_func
    .align 2
rc_dr16_cdi1:
    rc_dr_fast 2, 1, 1, 1

    .global rc_dr16_cdi3
    .thumb_func
    .align 2
rc_dr16_cdi3:
    rc_dr_fast 2, 3, 1, 1

    .global rc_dr16_cdi
    .thumb_func
    .align 2
rc_dr16_cdi:
    rc_dr_fast 2, 0xFF, 1, 1

    .global rc_dr8_cdi1
    .thumb_func
    .align 2
rc_dr8_cdi1:
    rc_dr_fast 3, 1, 0, 1

    .global rc_dr8_cdi3
    .thumb_func
    .align 2
rc_dr8_cdi3:
    rc_dr_fast 3, 3, 0, 1

    .global rc_dr8_cdi
    .thumb_func
    .align 2
rc_dr8_cdi:
    rc_dr_fast 3, 0xFF, 0, 1

// void rc_dw*(ARMv5* cpu, u32 addr, u32 val)
// kind: 0=32, 2=16, 3=8. staticC: 1, 3, 0xFF.
    .macro rc_dw_fast kind, staticC, align_mask, timing_off
    // Layer 3 4KB page fastmem (Cortex-A9 load-use interleaved, ZERO stack pushes!)
    ldr     r3, [r0, #OFF_RC_FAST_WRITE]
    sub     r12, r1, #0x02000000
    cmp     r12, #0x01000000
    bhs     20f
    lsr     r12, r12, #12
    cbz     r3, 20f
    ldr     r3, [r3, r12, lsl #2]
    cbz     r3, 20f
    .if \kind == 0
    and     r12, r3, #0x3F
    .else
    ubfx    r12, r3, #6, #5
    .endif
    bfc     r3, #0, #12
    .if \kind == 0
    ubfx    r1, r1, #2, #10
    str     r2, [r3, r1, lsl #2]
    .elseif \kind == 2
    ubfx    r1, r1, #1, #11
    strh    r2, [r3, r1, lsl #1]
    .else
    ubfx    r1, r1, #0, #12
    strb    r2, [r3, r1]
    .endif
    .if \staticC == 3
    ldr     r2, [r0, #OFF_RC_LEFT]
    cmp     r12, #3
    it      lt
    movlt   r12, #3
    subs    r2, r2, r12
    str     r2, [r0, #OFF_RC_LEFT]
    .elseif \staticC == 0xFF
    ldr     r2, [r0, #OFF_R15]
    tst     r2, #2
    ite     ne
    movne   r2, #0
    ldreq   r2, [r0, #OFF_CODECYCLES]
    add     r3, r2, r12
    subs    r3, r3, #6
    cmp     r2, r12
    it      gt
    movgt   r12, r2
    cmp     r3, r12
    it      gt
    movgt   r12, r3
    ldr     r2, [r0, #OFF_RC_LEFT]
    subs    r2, r2, r12
    str     r2, [r0, #OFF_RC_LEFT]
    .else
    ldr     r2, [r0, #OFF_RC_LEFT]
    subs    r2, r2, r12
    str     r2, [r0, #OFF_RC_LEFT]
    .endif
    bx      lr

20: @ Fallback (active code page, ITCM, IO, VRAM, PU fault)
    movw    r3, #(OFF_PU_MAP & 0xFFFF)
    movt    r3, #(OFF_PU_MAP >> 16)
    ldr     r3, [r0, r3]
    lsr     r12, r1, #12
    ldrb    r3, [r3, r12]
    tst     r3, #2
    beq     7f
    str     r1, [r0, #OFF_DATAREGION]
    .if \align_mask != 0
    bic     r1, r1, #\align_mask
    .endif
    ldr     r12, [r0, #OFF_ITCM_SIZE]
    cmp     r1, r12
    bcc     2f
    str     r4, [sp, #-4]!
    ldrd    r4, r12, [r0, #OFF_DTCM_BASE]
    and     r12, r1, r12
    cmp     r12, r4
    beq     3f
    lsr     r12, r1, #24
    cmp     r12, #2
    bne     6f
    tst     r3, #0x10
    beq     5f
    movs    r3, #3
1:
    str     r3, [r0, #OFF_DATACYCLES]
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    movw    r4, #(OFF_NDS_MAINRAM & 0xFFFF)
    ldr     r12, [r0, #OFF_NDS]
    movt    r4, #(OFF_NDS_MAINRAM >> 16)
    add     r12, r12, r4
    ldrd    r4, r12, [r12]
    and     r12, r1, r12
    .if \kind == 0
    str     r2, [r4, r12]
    .elseif \kind == 2
    strh    r2, [r4, r12]
    .else
    strb    r2, [r4, r12]
    .endif
    ldr     r4, [sp], #4
    ubfx    r3, r1, #12, #11
    movw    r12, #:lower16:rc_ram_page_active
    movt    r12, #:upper16:rc_ram_page_active
    ldrb    r3, [r12, r3]
    cbnz    r3, 8f
    bx      lr
8:
    b.w     rc_vita_dirty_ram
5:
    lsr     r12, r1, #12
    movw    r3, #((OFF_MEMTIMINGS + \timing_off) & 0xFFFF)
    movt    r3, #((OFF_MEMTIMINGS + \timing_off) >> 16)
    add     r3, r3, r12, lsl #2
    ldrb    r3, [r0, r3]
    b       1b
2:
    movs    r3, #1
    str     r3, [r0, #OFF_DATACYCLES]
    .if \staticC == 3
    movs    r3, #3
    .elseif \staticC == 0xFF
    ldr     r3, [r0, #OFF_R15]
    tst     r3, #2
    ite     ne
    movne   r3, #0
    ldreq   r3, [r0, #OFF_CODECYCLES]
    cmp     r3, #1
    it      lt
    movlt   r3, #1
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    ubfx    r12, r1, #0, #15
    movw    r3, #OFF_ITCM
    add     r3, r0, r3
    .if \kind == 0
    str     r2, [r3, r12]
    .elseif \kind == 2
    strh    r2, [r3, r12]
    .else
    strb    r2, [r3, r12]
    .endif
    ubfx    r12, r1, #12, #3
    movw    r3, #:lower16:rc_itcm_page_active
    movt    r3, #:upper16:rc_itcm_page_active
    ldrb    r3, [r3, r12]
    cbnz    r3, 9f
    bx      lr
9:
    b.w     rc_vita_dirty_itcm
3:
    add.w   r12, r0, #(OFF_DTCM_PTR & ~0xFFF)
    ldr     r4, [r12, #(OFF_DTCM_PTR & 0xFFF)]
    ubfx    r1, r1, #0, #14
    movs    r3, #1
    str     r3, [r0, #OFF_DATACYCLES]
    .if \kind == 0
    str     r2, [r4, r1]
    .elseif \kind == 2
    strh    r2, [r4, r1]
    .else
    strb    r2, [r4, r1]
    .endif
    ldr     r4, [sp], #4
    .if \staticC == 3
    movs    r3, #3
    .elseif \staticC == 0xFF
    ldr     r3, [r0, #OFF_R15]
    tst     r3, #2
    ite     ne
    movne   r3, #0
    ldreq   r3, [r0, #OFF_CODECYCLES]
    cmp     r3, #1
    it      lt
    movlt   r3, #1
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    bx      lr
6:
    ldr     r4, [sp], #4
    ldr     r1, [r0, #OFF_DATAREGION]
7:
    movw    r3, #((\staticC << 8) | \kind)
    b.w     rc_vita_slow_dw
    .endm

    .global rc_dw32_cd1
    .thumb_func
    .align 2
rc_dw32_cd1:
    rc_dw_fast 0, 1, 3, 2

    .global rc_dw32_cd3
    .thumb_func
    .align 2
rc_dw32_cd3:
    rc_dw_fast 0, 3, 3, 2

    .global rc_dw32_cd
    .thumb_func
    .align 2
rc_dw32_cd:
    rc_dw_fast 0, 0xFF, 3, 2

    .global rc_dw16_cd1
    .thumb_func
    .align 2
rc_dw16_cd1:
    rc_dw_fast 2, 1, 1, 1

    .global rc_dw16_cd3
    .thumb_func
    .align 2
rc_dw16_cd3:
    rc_dw_fast 2, 3, 1, 1

    .global rc_dw16_cd
    .thumb_func
    .align 2
rc_dw16_cd:
    rc_dw_fast 2, 0xFF, 1, 1

    .global rc_dw8_cd1
    .thumb_func
    .align 2
rc_dw8_cd1:
    rc_dw_fast 3, 1, 0, 1

    .global rc_dw8_cd3
    .thumb_func
    .align 2
rc_dw8_cd3:
    rc_dw_fast 3, 3, 0, 1

    .global rc_dw8_cd
    .thumb_func
    .align 2
rc_dw8_cd:
    rc_dw_fast 3, 0xFF, 0, 1

// Burst STM: void rc_stm*(ARMv5* cpu, u32 start_addr, u32 rlist)
    .macro rc_stm_fast staticC
    bic     r12, r1, #3
    add     r3, r12, #60
    eor     r3, r3, r12
    lsrs    r3, r3, #12
    bne.w   7f
    // Layer 3 fastmem burst STM (covers DTCM stack PUSH + cached MainRAM STM!)
    sub     r12, r1, #0x02000000
    cmp     r12, #0x01000000
    bhs.w   20f
    ldr     r3, [r0, #OFF_RC_FAST_WRITE]
    cmp     r3, #0
    beq.w   20f
    lsr     r12, r12, #12
    ldr     r3, [r3, r12, lsl #2]
    cmp     r3, #0
    beq.w   20f
    tst     r3, #0x800
    bne     21f
    and     r12, r3, #0x3F
    cmp     r12, #1
    bne.w   20f
21:
    push    {r4, r5, r6, r7}
    mov     r5, r3
    bfc     r5, #0, #12
    ubfx    r4, r1, #2, #10
    add     r4, r5, r4, lsl #2
    mov     r5, r4
    lsr     r3, r3, #10
    and     r3, r3, #2                  @ 2 for cached MainRAM, 0 for DTCM
    add     r6, r0, #OFF_REGS
22:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r6, r12, lsl #2]
    str     r7, [r4], #4
    cmp     r2, #0
    bne     22b
    sub     r7, r4, r5
    add     r3, r3, r7, lsr #2          @ d = n + (cached ? 2 : 0)
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    bx      lr

20: @ Fallback (active code page, uncached MainRAM, ITCM, IO, PU fault)
    movw    r3, #(OFF_PU_MAP & 0xFFFF)
    movt    r3, #(OFF_PU_MAP >> 16)
    ldr     r3, [r0, r3]
    lsr     r12, r1, #12
    ldrb    r3, [r3, r12]
    tst     r3, #2
    beq.w   7f
    str     r1, [r0, #OFF_DATAREGION]
    bic     r1, r1, #3
    push    {r4, r5, r6, r7}
    ldr     r4, [r0, #OFF_ITCM_SIZE]
    add     r12, r1, #60
    cmp     r12, r4
    bcc.w   2f
    ldrd    r4, r12, [r0, #OFF_DTCM_BASE]
    and     r12, r1, r12
    cmp     r12, r4
    beq.w   3f
    lsr     r12, r1, #24
    cmp     r12, #2
    bne.w   6f
    movw    r4, #(OFF_NDS_MAINRAM & 0xFFFF)
    ldr     r12, [r0, #OFF_NDS]
    movt    r4, #(OFF_NDS_MAINRAM >> 16)
    add     r12, r12, r4
    ldrd    r4, r12, [r12]
    and     r12, r1, r12
    add     r4, r4, r12
    mov     r5, r4
    add     r6, r0, #OFF_REGS
10:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r6, r12, lsl #2]
    str     r7, [r4], #4
    cmp     r2, #0
    bne     10b
    sub     r7, r4, r5
    lsr     r7, r7, #2
    tst     r3, #0x10
    beq     5f
    adds    r3, r7, #2
1:
    str     r3, [r0, #OFF_DATACYCLES]
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    ubfx    r3, r1, #12, #11
    movw    r12, #:lower16:rc_ram_page_active
    movt    r12, #:upper16:rc_ram_page_active
    ldrb    r3, [r12, r3]
    cbnz    r3, 8f
    bx      lr
8:
    b.w     rc_vita_dirty_ram
5:
    lsr     r12, r1, #12
    movw    r3, #(OFF_MEMTIMINGS & 0xFFFF)
    movt    r3, #(OFF_MEMTIMINGS >> 16)
    add     r3, r3, r12, lsl #2
    add     r3, r3, r0
    ldrb    r12, [r3, #2]
    ldrb    r3, [r3, #3]
    sub     r7, r7, #1
    mla     r3, r7, r3, r12
    b       1b
2:
    ubfx    r4, r1, #0, #15
    movw    r12, #OFF_ITCM
    add     r4, r4, r12
    add     r4, r4, r0
    mov     r5, r4
    add     r6, r0, #OFF_REGS
12:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r6, r12, lsl #2]
    str     r7, [r4], #4
    cmp     r2, #0
    bne     12b
    sub     r3, r4, r5
    lsr     r3, r3, #2
    str     r3, [r0, #OFF_DATACYCLES]
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    ubfx    r3, r1, #12, #3
    movw    r12, #:lower16:rc_itcm_page_active
    movt    r12, #:upper16:rc_itcm_page_active
    ldrb    r3, [r12, r3]
    cbnz    r3, 9f
    bx      lr
9:
    b.w     rc_vita_dirty_itcm
3:
    add.w   r12, r0, #(OFF_DTCM_PTR & ~0xFFF)
    ldr     r4, [r12, #(OFF_DTCM_PTR & 0xFFF)]
    ubfx    r1, r1, #0, #14
    add     r4, r4, r1
    mov     r5, r4
    add     r6, r0, #OFF_REGS
13:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r6, r12, lsl #2]
    str     r7, [r4], #4
    cmp     r2, #0
    bne     13b
    sub     r3, r4, r5
    lsr     r3, r3, #2
    str     r3, [r0, #OFF_DATACYCLES]
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    bx      lr
6:
    pop     {r4, r5, r6, r7}
    ldr     r1, [r0, #OFF_DATAREGION]
7:
    movs    r3, #\staticC
    b.w     rc_vita_slow_stm
    .endm

    .global rc_stm_cd1
    .thumb_func
    .align 2
rc_stm_cd1:
    rc_stm_fast 1

    .global rc_stm_cd3
    .thumb_func
    .align 2
rc_stm_cd3:
    rc_stm_fast 3

    .global rc_stm_cd
    .thumb_func
    .align 2
rc_stm_cd:
    rc_stm_fast 0xFF

// Burst LDM: void rc_ldm_cdi*(cpu, start_addr, rlist) or u32 rc_ldm_only(cpu, start_addr, rlist)
    .macro rc_ldm_fast staticC, returnPC
    bic     r12, r1, #3
    add     r3, r12, #60
    eor     r3, r3, r12
    lsrs    r3, r3, #12
    bne.w   7f
    // Layer 3 fastmem burst LDM (covers DTCM stack POP + cached MainRAM LDM!)
    sub     r12, r1, #0x02000000
    cmp     r12, #0x01000000
    bhs.w   20f
    ldr     r3, [r0, #OFF_RC_FAST_READ]
    cmp     r3, #0
    beq.w   20f
    lsr     r12, r12, #12
    ldr     r3, [r3, r12, lsl #2]
    cmp     r3, #0
    beq.w   20f
    tst     r3, #0x800
    bne     21f
    and     r12, r3, #0x3F
    cmp     r12, #1
    bne.w   20f
21:
    push    {r4, r5, r6, r7}
    mov     r5, r3
    bfc     r5, #0, #12
    ubfx    r4, r1, #2, #10
    add     r4, r5, r4, lsl #2
    mov     r5, r4
    lsr     r3, r3, #10
    and     r3, r3, #2                  @ 2 for cached MainRAM, 0 for DTCM
    add     r6, r0, #OFF_REGS
    .if \returnPC != 0
    bic     r2, r2, #0x8000
    cbz     r2, 23f
    .endif
22:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r4], #4
    str     r7, [r6, r12, lsl #2]
    cmp     r2, #0
    bne     22b
23:
    .if \returnPC != 0
    ldr     r2, [r4], #4
    .endif
    sub     r7, r4, r5
    add     r3, r3, r7, lsr #2          @ d = n + (cached ? 2 : 0)
    .if \returnPC != 0
    str     r3, [r0, #OFF_DATACYCLES]
    mov     r0, r2
    pop     {r4, r5, r6, r7}
    bx      lr
    .else
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    bx      lr
    .endif

20: @ Fallback (uncached MainRAM, ITCM, IO, PU fault)
    movw    r3, #(OFF_PU_MAP & 0xFFFF)
    movt    r3, #(OFF_PU_MAP >> 16)
    ldr     r3, [r0, r3]
    lsr     r12, r1, #12
    ldrb    r3, [r3, r12]
    tst     r3, #1
    beq.w   7f
    str     r1, [r0, #OFF_DATAREGION]
    bic     r1, r1, #3
    push    {r4, r5, r6, r7}
    ldr     r4, [r0, #OFF_ITCM_SIZE]
    add     r12, r1, #60
    cmp     r12, r4
    bcc.w   2f
    ldrd    r4, r12, [r0, #OFF_DTCM_BASE]
    and     r12, r1, r12
    cmp     r12, r4
    beq.w   3f
    lsr     r12, r1, #24
    cmp     r12, #2
    bne.w   6f
    movw    r4, #(OFF_NDS_MAINRAM & 0xFFFF)
    ldr     r12, [r0, #OFF_NDS]
    movt    r4, #(OFF_NDS_MAINRAM >> 16)
    add     r12, r12, r4
    ldrd    r4, r12, [r12]
    and     r12, r1, r12
    add     r4, r4, r12
14:
    mov     r5, r4
    add     r6, r0, #OFF_REGS
    .if \returnPC != 0
    bic     r2, r2, #0x8000
    cbz     r2, 15f
    .endif
10:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r4], #4
    str     r7, [r6, r12, lsl #2]
    cmp     r2, #0
    bne     10b
15:
    .if \returnPC != 0
    ldr     r2, [r4], #4
    .endif
    sub     r7, r4, r5
    lsr     r7, r7, #2
    tst     r3, #0x10
    beq     5f
    adds    r3, r7, #2
1:
    str     r3, [r0, #OFF_DATACYCLES]
    .if \returnPC != 0
    mov     r0, r2
    pop     {r4, r5, r6, r7}
    bx      lr
    .else
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    bx      lr
    .endif
5:
    lsr     r12, r1, #12
    movw    r3, #(OFF_MEMTIMINGS & 0xFFFF)
    movt    r3, #(OFF_MEMTIMINGS >> 16)
    add     r3, r3, r12, lsl #2
    add     r3, r3, r0
    ldrb    r12, [r3, #2]
    ldrb    r3, [r3, #3]
    sub     r7, r7, #1
    mla     r3, r7, r3, r12
    b       1b
2:
    ubfx    r4, r1, #0, #15
    movw    r12, #OFF_ITCM
    add     r4, r4, r12
    add     r4, r4, r0
    b       4f
3:
    add.w   r12, r0, #(OFF_DTCM_PTR & ~0xFFF)
    ldr     r4, [r12, #(OFF_DTCM_PTR & 0xFFF)]
    ubfx    r1, r1, #0, #14
    add     r4, r4, r1
4:
    mov     r5, r4
    add     r6, r0, #OFF_REGS
    .if \returnPC != 0
    bic     r2, r2, #0x8000
    cbz     r2, 16f
    .endif
12:
    rbit    r12, r2
    clz     r12, r12
    sub     r7, r2, #1
    and     r2, r2, r7
    ldr     r7, [r4], #4
    str     r7, [r6, r12, lsl #2]
    cmp     r2, #0
    bne     12b
16:
    .if \returnPC != 0
    ldr     r2, [r4], #4
    .endif
    sub     r3, r4, r5
    lsr     r3, r3, #2
    str     r3, [r0, #OFF_DATACYCLES]
    .if \returnPC != 0
    mov     r0, r2
    pop     {r4, r5, r6, r7}
    bx      lr
    .else
    .if \staticC == 3
    cmp     r3, #3
    it      lt
    movlt   r3, #3
    .elseif \staticC == 0xFF
    ldr     r4, [r0, #OFF_R15]
    tst     r4, #2
    ite     ne
    movne   r4, #0
    ldreq   r4, [r0, #OFF_CODECYCLES]
    add     r12, r4, r3
    subs    r12, r12, #6
    cmp     r4, r3
    it      gt
    movgt   r3, r4
    cmp     r12, r3
    it      gt
    movgt   r3, r12
    .endif
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r3
    str     r12, [r0, #OFF_RC_LEFT]
    pop     {r4, r5, r6, r7}
    bx      lr
    .endif
6:
    pop     {r4, r5, r6, r7}
    ldr     r1, [r0, #OFF_DATAREGION]
7:
    movw    r3, #((\returnPC << 8) | \staticC)
    b.w     rc_vita_slow_ldm
    .endm

    .global rc_ldm_cdi1
    .thumb_func
    .align 2
rc_ldm_cdi1:
    rc_ldm_fast 1, 0

    .global rc_ldm_cdi3
    .thumb_func
    .align 2
rc_ldm_cdi3:
    rc_ldm_fast 3, 0

    .global rc_ldm_cdi
    .thumb_func
    .align 2
rc_ldm_cdi:
    rc_ldm_fast 0xFF, 0

    .global rc_ldm_only
    .thumb_func
    .align 2
rc_ldm_only:
    rc_ldm_fast 1, 1

// ============================================================================
// Layer 3 Tail-Call Chunk Chaining (zero stack growth, zero RecompRun roundtrip)
// ============================================================================

// void rc_chain_direct(ARMv5* cpu, u32 target_thumb, u32 cid_and_cyc)
    .global rc_chain_direct
    .thumb_func
    .align 2
rc_chain_direct:
    ldr     r3, [r0, #OFF_RC_DIRECT_FN]
    lsr     r12, r2, #4
    and     r2, r2, #0xF
    cbz     r3, .L_cd_miss
    ldr     r3, [r3, r12, lsl #2]
    ldr     r12, [r0, #OFF_RC_LEFT]
    cbz     r3, .L_cd_miss
    subs    r12, r12, r2
    str     r12, [r0, #OFF_RC_LEFT]
    ble     .L_cd_slice_end
    bic     r1, r1, #1
    bx      r3
.L_cd_slice_end:
    b.w     rc_vita_chain_slice_end
.L_cd_miss:
    b.w     rc_vita_jump_fast

// void rc_chain_indirect_extra(ARMv5* cpu, u32 target_thumb, u32 extra_cyc)
    .global rc_chain_indirect_extra
    .thumb_func
    .align 2
rc_chain_indirect_extra:
    ldr     r3, [r0, #OFF_RC_LEFT]
    subs    r3, r3, r2
    str     r3, [r0, #OFF_RC_LEFT]
    // fallthrough into rc_chain_indirect

// void rc_chain_indirect(ARMv5* cpu, u32 target_thumb)
    .global rc_chain_indirect
    .thumb_func
    .align 2
rc_chain_indirect:
    ldr     r3, [r0, #OFF_RC_FAST_CACHE]
    cmp     r1, #0x04000000
    bhs     .L_ci_miss
    lsr     r2, r1, #1
    eor     r2, r2, r1, lsr #13
    ubfx    r2, r2, #0, #12
    cbz     r3, .L_ci_miss
    add     r3, r3, r2, lsl #3
    ldrd    r2, r3, [r3]
    bic     r12, r2, #0x7C000000
    eor     r12, r12, r1
    cmp     r12, #0x80000000
    bne     .L_ci_miss
    ldr     r12, [r0, #OFF_RC_LEFT]
    ubfx    r2, r2, #26, #3
    subs    r12, r12, r2
    str     r12, [r0, #OFF_RC_LEFT]
    ble     .L_ci_slice_end
    ldr     r2, [r0, #OFF_CPSR]
    tst     r1, #1
    bic     r1, r1, #1
    ite     ne
    orrne   r2, r2, #0x20
    biceq   r2, r2, #0x20
    str     r2, [r0, #OFF_CPSR]
    bx      r3
.L_ci_slice_end:
    b.w     rc_vita_chain_slice_end
.L_ci_miss:
    b.w     rc_vita_jump_fast

// void rc_chain_indirect_cdi(ARMv5* cpu, u32 target_thumb)
    .global rc_chain_indirect_cdi
    .thumb_func
    .align 2
rc_chain_indirect_cdi:
    ldr     r3, [r0, #OFF_RC_FAST_CACHE]
    cmp     r1, #0x04000000
    bhs     .L_cic_miss
    lsr     r2, r1, #1
    eor     r2, r2, r1, lsr #13
    ubfx    r2, r2, #0, #12
    cbz     r3, .L_cic_miss
    add     r3, r3, r2, lsl #3
    ldrd    r2, r3, [r3]
    bic     r12, r2, #0x7C000000
    eor     r12, r12, r1
    cmp     r12, #0x80000000
    bne     .L_cic_miss
    ldr     r12, [r0, #OFF_DATACYCLES]
    bic     r2, r2, #0x80000000
    cmp     r12, r2, lsr #29
    it      lt
    lsrlt   r12, r2, #29
    ubfx    r2, r2, #26, #3
    add     r2, r2, r12
    ldr     r12, [r0, #OFF_RC_LEFT]
    subs    r12, r12, r2
    str     r12, [r0, #OFF_RC_LEFT]
    ble     .L_cic_slice_end
    ldr     r2, [r0, #OFF_CPSR]
    tst     r1, #1
    bic     r1, r1, #1
    ite     ne
    orrne   r2, r2, #0x20
    biceq   r2, r2, #0x20
    str     r2, [r0, #OFF_CPSR]
    bx      r3
.L_cic_slice_end:
    b.w     rc_vita_chain_slice_end
.L_cic_miss:
    b.w     rc_vita_jump_cdi
