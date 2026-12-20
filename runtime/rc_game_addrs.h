// Canonical ARM9 NitroSDK / BSS addresses for static AOT runtime HLEs.
// Shared between C++ (runtime/recomp_hle.cpp) and ARMv7 assembly (runtime/rc_arm7_rt.S).
// Default (no SSR_GAME_PLATINUM): Pokemon HeartGold / SoulSilver (IPKE / IPGE).
// With -DSSR_GAME_PLATINUM=1:     Pokemon Platinum (CPUE Rev 1 canonical; EU shifts via
//                                 VITA_MAIN_SHIFT, VITA_BSS_SHIFT, VITA_EARLY_SHIFT).
#pragma once

#ifndef VITA_MAIN_SHIFT
#define VITA_MAIN_SHIFT 0
#endif
#ifndef VITA_FIELD_SHIFT
#define VITA_FIELD_SHIFT 0
#endif
#ifndef VITA_BSS_SHIFT
#define VITA_BSS_SHIFT VITA_FIELD_SHIFT
#endif
#ifndef VITA_EARLY_SHIFT
#define VITA_EARLY_SHIFT 0
#endif

#ifdef SSR_GAME_PLATINUM

// ITCM (fixed across all Platinum regions)
#define RC_ADDR_OS_IRQ_THREAD_SWITCH    0x01FF8068

// NitroSDK OS / MI / G3D main functions (CPUE Rev 1; +VITA_MAIN_SHIFT for EU)
#define RC_ADDR_OS_SET_IRQ_FUNC         0x020C144C
#define RC_ADDR_OS_GET_IRQ_FUNC         0x020C14D4
#define RC_ADDR_OS_WAKEUP_THREAD        0x020C2268
#define RC_ADDR_OS_SAVE_CTX             0x020C2698
#define RC_ADDR_OS_SAVE_CTX_BXLR        0x020C26DC
#define RC_ADDR_OS_SAVE_CTX_RESUME      0x020C26E0
#define RC_ADDR_OS_LOAD_CTX             0x020C26E4
#define RC_ADDR_OS_ENABLE_IRQ           0x020C3D84
#define RC_ADDR_OS_DISABLE_IRQ          0x020C3D98
#define RC_ADDR_OS_RESTORE_IRQ          0x020C3DAC
#define RC_ADDR_OS_DISABLE_IRQ_FIQ      0x020C3DC4
#define RC_ADDR_OS_RESTORE_IRQ_FIQ      0x020C3DD8
#define RC_ADDR_MI_SEND_GX_ASYNC        0x020C4808
#define RC_ADDR_MI_FIFO_CB              0x020C4900
#define RC_ADDR_MI_SEND_GX_ASYNC_FAST   0x020C4A0C
#define RC_ADDR_MI_CPU_FILL16           0x020C4AF0
#define RC_ADDR_MI_CPU_FILL16_LOOP      0x020C4AF4
#define RC_ADDR_MI_CPU_COPY16           0x020C4B18
#define RC_ADDR_MI_CPU_COPY16_LOOP      0x020C4B1C
#define RC_ADDR_MI_CPU_FILL32           0x020C4B4C
#define RC_ADDR_MI_CPU_FILL32_LOOP      0x020C4B50
#define RC_ADDR_MI_CPU_COPY32           0x020C4B68
#define RC_ADDR_MI_CPU_COPY32_LOOP      0x020C4B6C
#define RC_ADDR_MI_SEND32               0x020C4B90
#define RC_ADDR_MI_CPU_FILL_FAST        0x020C4BB8
#define RC_ADDR_MI_CPU_COPY_FAST        0x020C4C14
#define RC_ADDR_MI_COPY32B              0x020C4C6C
#define RC_ADDR_MI_COPY36B              0x020C4C88
#define RC_ADDR_MI_COPY48B              0x020C4CA4
#define RC_ADDR_MI_COPY64B              0x020C4CC8
#define RC_ADDR_MI_CPU_FILL8            0x020C4CF4
#define RC_ADDR_MI_CPU_COPY8            0x020C4DB0
#define RC_ADDR_NNS_G3D_BUF             0x020B275C

// Early-main Thumb Pokemon crypto & HBlank functions (CPUE Rev 1; +VITA_EARLY_SHIFT for EU)
#define RC_ADDR_CALC_MON_CHECKSUM       0x0201D5B8
#define RC_ADDR_CRYPT_MON_DATA          0x0201D5D4
#define RC_ADDR_CRYPT_MON_BL_RET        0x0201D5E9
#define RC_ADDR_HBLANK_INTR             0x020177F4

// NitroSDK CARD_Read burst loop & OS_Halt / OS_WaitIrq HBlank-skip addresses (+VITA_MAIN_SHIFT)
#define RC_ADDR_CARD_READ_LOOP          0x020CD488
#define RC_ADDR_OS_HALT_MCR             0x020C42BC
#define RC_ADDR_OS_WAIT_IRQ_BL          0x020C130C
#define RC_OP_OS_WAIT_IRQ_BL            0xEB0003C1u
#define RC_ADDR_OS_THREAD_CTX           0x020C1D84
#define RC_ADDR_OS_SLEEP_RET            0x020C2258

// Field overlay (OVY_5) empty HBlank dispatcher (+VITA_FIELD_SHIFT)
#define RC_ADDR_FIELD_HBLANK_CB         0x021EF47C
#define RC_ADDR_FIELD_HBLANK_DUMMY      0x021EF499
#define RC_ADDR_FIELD_HBLANK_RET        0x021EF48D

// MainRAM BSS offsets (relative to 0x02000000; +VITA_BSS_SHIFT for EU)
#define RC_BSS_HBLANK_SYS_OFF           0x001BF67C
#define RC_BSS_G3D_STATE_OFF            0x001C89F4
#define RC_BSS_IRQ_CB_INFO_OFF          0x001CCBF8
#define RC_BSS_NEED_RESCHED_OFF         0x001CCC80
#define RC_BSS_GX_ASYNC_OFF             0x001CD000

#else // HeartGold / SoulSilver (canonical IPGE / IPKE)

// ITCM
#define RC_ADDR_OS_IRQ_THREAD_SWITCH    0x01FF8058

// NitroSDK OS / MI / G3D main functions (+VITA_MAIN_SHIFT for ES/FR)
#define RC_ADDR_OS_SET_IRQ_FUNC         0x020D1004
#define RC_ADDR_OS_GET_IRQ_FUNC         0x020D108C
#define RC_ADDR_OS_WAKEUP_THREAD        0x020D1ECC
#define RC_ADDR_OS_SAVE_CTX             0x020D22D8
#define RC_ADDR_OS_SAVE_CTX_BXLR        0x020D231C
#define RC_ADDR_OS_SAVE_CTX_RESUME      0x020D2320
#define RC_ADDR_OS_LOAD_CTX             0x020D2324
#define RC_ADDR_OS_ENABLE_IRQ           0x020D3A24
#define RC_ADDR_OS_DISABLE_IRQ          0x020D3A38
#define RC_ADDR_OS_RESTORE_IRQ          0x020D3A4C
#define RC_ADDR_OS_DISABLE_IRQ_FIQ      0x020D3A64
#define RC_ADDR_OS_RESTORE_IRQ_FIQ      0x020D3A78
#define RC_ADDR_MI_SEND_GX_ASYNC        0x020D44A8
#define RC_ADDR_MI_FIFO_CB              0x020D45A0
#define RC_ADDR_MI_SEND_GX_ASYNC_FAST   0x020D46AC
#define RC_ADDR_MI_CPU_FILL16           0x020D4790
#define RC_ADDR_MI_CPU_FILL16_LOOP      0x020D4794
#define RC_ADDR_MI_CPU_COPY16           0x020D47B8
#define RC_ADDR_MI_CPU_COPY16_LOOP      0x020D47BC
#define RC_ADDR_MI_CPU_FILL32           0x020D47EC
#define RC_ADDR_MI_CPU_FILL32_LOOP      0x020D47F0
#define RC_ADDR_MI_CPU_COPY32           0x020D4808
#define RC_ADDR_MI_CPU_COPY32_LOOP      0x020D480C
#define RC_ADDR_MI_SEND32               0x020D4830
#define RC_ADDR_MI_CPU_FILL_FAST        0x020D4858
#define RC_ADDR_MI_CPU_COPY_FAST        0x020D48B4
#define RC_ADDR_MI_COPY32B              0x020D490C
#define RC_ADDR_MI_COPY36B              0x020D4928
#define RC_ADDR_MI_COPY48B              0x020D4944
#define RC_ADDR_MI_COPY64B              0x020D4968
#define RC_ADDR_MI_CPU_FILL8            0x020D4994
#define RC_ADDR_MI_CPU_COPY8            0x020D4A50
#define RC_ADDR_NNS_G3D_BUF             0x020C2528

// Early-main Thumb Pokemon crypto & HBlank functions
#define RC_ADDR_CALC_MON_CHECKSUM       0x0201FF28
#define RC_ADDR_CRYPT_MON_DATA          0x0201FF44
#define RC_ADDR_CRYPT_MON_BL_RET        0x0201FF59
#define RC_ADDR_HBLANK_INTR             0x0201A158

// NitroSDK CARD_Read burst loop & OS_Halt / OS_WaitIrq HBlank-skip addresses (+VITA_MAIN_SHIFT)
#define RC_ADDR_CARD_READ_LOOP          0x020DD5DC
#define RC_ADDR_OS_HALT_MCR             0x020D3F5C
#define RC_ADDR_OS_WAIT_IRQ_BL          0x020D0EC4
#define RC_OP_OS_WAIT_IRQ_BL            0xEB0003ECu
#define RC_ADDR_OS_THREAD_CTX           0x020D1920
#define RC_ADDR_OS_SLEEP_RET            0x020D1EBC

// Field overlay empty HBlank dispatcher (+VITA_FIELD_SHIFT)
#define RC_ADDR_FIELD_HBLANK_CB         0x021FB594
#define RC_ADDR_FIELD_HBLANK_DUMMY      0x021FB5B1
#define RC_ADDR_FIELD_HBLANK_RET        0x021FB5A5

// MainRAM BSS offsets (relative to 0x02000000; +VITA_BSS_SHIFT for ES/FR)
#define RC_BSS_HBLANK_SYS_OFF           0x001D110C
#define RC_BSS_G3D_STATE_OFF            0x001DD404
#define RC_BSS_IRQ_CB_INFO_OFF          0x001E1618
#define RC_BSS_NEED_RESCHED_OFF         0x001E16A0
#define RC_BSS_GX_ASYNC_OFF             0x001E1A20

#endif

#define RC_BSS_G3D_STATE_ADDR           (0x02000000 + RC_BSS_G3D_STATE_OFF)
#define RC_BSS_IRQ_CB_INFO_ADDR         (0x02000000 + RC_BSS_IRQ_CB_INFO_OFF)
#define RC_BSS_NEED_RESCHED_ADDR        (0x02000000 + RC_BSS_NEED_RESCHED_OFF)
#define RC_BSS_GX_ASYNC_ADDR            (0x02000000 + RC_BSS_GX_ASYNC_OFF)
