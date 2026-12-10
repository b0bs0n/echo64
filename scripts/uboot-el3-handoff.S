/* SPDX-License-Identifier: GPL-2.0-only
 * Minimal EL3 -> Non-Secure EL2 handoff for MT8519 BL2 USB RAM boot.
 *
 * When U-Boot is uploaded over BL2 USB (0e8d:2000), BL2 jumps directly to U-Boot
 * at EL3 without loading TF-A BL31. Stock U-Boot's armv8_switch_to_el2 drops to
 * Non-Secure EL2 with SCR_EL3.SMD=1 and leaves GICv3 interrupts in Secure Group 0.
 *
 * Hooked from armv8_switch_to_el2's EL3 branch (payload + 0x16e54, preserving
 * x0=dtb, x1=x2=x3=0, x4=kernel_entry, x5=1), this position-independent stub:
 *   1. Installs minimal EL3 SMC vectors (mov x0, #-1; eret) in reserved atf@43000000.
 *   2. Wakes GICR0 (0x0c040000) and moves all SGIs/PPIs/SPIs (0x0c000000) to Group 1NS.
 *   3. Enables GICv3 CPU interface system registers (ICC_SRE_EL3/EL2) for lower ELs.
 *   4. Enters the AArch64 kernel at Non-Secure EL2h with SCR_EL3 = 0x531 (SMD=0).
 */
.text
.global el3_handoff
el3_handoff:
    movz x6, #0x4300, lsl #16
    movz w7, #0x0000
    movk w7, #0x9280, lsl #16
    movz w8, #0x03e0
    movk w8, #0xd69f, lsl #16
    mov  x9, #0
1:
    add  x10, x6, x9
    stp  w7, w8, [x10]
    dc   cvau, x10
    add  x9, x9, #0x80
    cmp  x9, #0x800
    b.lt 1b
    dsb  sy
    ic   iallu
    dsb  sy
    isb
    msr  VBAR_EL3, x6
    msr  VBAR_EL2, xzr

    movz x6, #0x0c04, lsl #16
    ldr  w7, [x6, #0x14]
    bic  w7, w7, #2
    str  w7, [x6, #0x14]
    dsb  sy
2:
    ldr  w7, [x6, #0x14]
    tbnz w7, #2, 2b
    movz x6, #0x0c05, lsl #16
    mov  w7, #-1
    str  w7, [x6, #0x80]
    str  wzr, [x6, #0xd00]

    movz x6, #0x0c00, lsl #16
    mov  w8, #0x30
    str  w8, [x6]
    dsb  sy
    add  x8, x6, #0x84
    add  x9, x6, #0xd04
    mov  x10, #30
3:
    str  w7, [x8], #4
    str  wzr, [x9], #4
    subs x10, x10, #1
    b.ne 3b
    mov  w8, #0x37
    str  w8, [x6]
    dsb  sy

    mrs  x6, S3_6_C12_C12_5
    orr  x6, x6, #0xf
    msr  S3_6_C12_C12_5, x6
    isb
    mrs  x6, S3_4_C12_C9_5
    orr  x6, x6, #0xf
    msr  S3_4_C12_C9_5, x6
    isb
    mov  x6, #0xff
    msr  S3_0_C4_C6_0, x6
    mov  x6, #1
    msr  S3_6_C12_C12_7, x6
    mov  x6, #3
    msr  CNTHCTL_EL2, x6
    isb

    mov  x6, #0x531
    msr  SCR_EL3, x6
    mov  x6, #0x3c9
    msr  SPSR_EL3, x6
    msr  ELR_EL3, x4
    isb
    eret
