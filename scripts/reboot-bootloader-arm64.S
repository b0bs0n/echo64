/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal static AArch64 helper that calls sync() and
 * reboot(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2, "bootloader").
 *
 * Build:
 *   aarch64-linux-gnu-gcc -nostdlib -static -s -o out/reboot-bootloader-arm64 scripts/reboot-bootloader-arm64.S
 */
.global _start
.text
_start:
    mov x8, #81              // __NR_sync
    svc #0
    movz x0, #0xdead
    movk x0, #0xfee1, lsl #16
    movz x1, #0x1969
    movk x1, #0x2812, lsl #16
    movz x2, #0xc3d4
    movk x2, #0xa1b2, lsl #16
    adr x3, arg_str
    mov x8, #142             // __NR_reboot
    svc #0
    mov x0, #1
    mov x8, #93              // __NR_exit
    svc #0
arg_str:
    .asciz "bootloader"
