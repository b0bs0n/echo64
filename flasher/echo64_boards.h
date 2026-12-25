// SPDX-License-Identifier: GPL-2.0-only
// Shared canonical board layout, U-Boot FIT, and Android boot.img v0 constants for host flasher and device OTA.
#ifndef ECHO64_BOARDS_H
#define ECHO64_BOARDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    E64_STORAGE_UBI = 0,
    E64_STORAGE_EMMC = 1
} e64_storage_t;

typedef enum {
    E64_BOOT_FIT = 0,
    E64_BOOT_ANDROID = 1
} e64_boot_fmt_t;

enum {
    E64_UBOOT_SIZE = 1032192u,
    E64_PAYLOAD_OFF = 204u,
    E64_UBOOT_LEB_SIZE = 258048u, /* 0x3F000 */
    E64_UBOOT_SLOT_LEB = 3u,
    E64_BOOT_LIMIT = 13676544u,   /* 0xD0B000 */
    E64_SYSTEM_MAX = 508u * 258048u,
    E64_UNLOCK_POFF = 84320u,     /* 0x14960 */

    E64_CANNOLI_PAYLOAD_LEN = 988520u,
    E64_CANNOLI_HASH_OFF = 0xF16BCu,
    E64_CANNOLI_B0 = 874240u,     /* E64_PAYLOAD_OFF + 0xD5634 */
    E64_CANNOLI_B1 = 874256u,     /* E64_PAYLOAD_OFF + 0xD5644 */

    E64_CHURRO_PAYLOAD_LEN = 982128u,
    E64_CHURRO_HASH_OFF = 0xEFDC4u,
    E64_CHURRO_B0 = 873248u,      /* E64_PAYLOAD_OFF + 0xD5254 */
    E64_CHURRO_B1 = 873264u,      /* E64_PAYLOAD_OFF + 0xD5264 */

    E64_CROWN_BOOT_LIMIT = 16u * 1024u * 1024u,
    E64_EMMC_SYSTEM_MAX = 512u * 1024u * 1024u,
    E64_CROWN_BL31_ADDR = 0x43000000u,
    E64_CROWN_RAMOOPS_ADDR = 0x44400000u,
    E64_CROWN_CMDLINE_MAX = 150u,
    E64_CROWN_FPGA_FW_LEN = 30964u
};

#define E64_CROWN_FPGA_FW_NAME   "i2s_to_spi_6ch_v183.bin"
#define E64_CROWN_FPGA_FW_SHA256 "58d6afad21d97e87f8d996aec9ea6293943ab9135d2f3dba719eebd047d854b8"

_Static_assert(E64_CANNOLI_B0 >= E64_UBOOT_SLOT_LEB * E64_UBOOT_LEB_SIZE &&
                   E64_CANNOLI_B1 + 4u <= (E64_UBOOT_SLOT_LEB + 1u) * E64_UBOOT_LEB_SIZE &&
                   E64_CANNOLI_HASH_OFF >= E64_UBOOT_SLOT_LEB * E64_UBOOT_LEB_SIZE &&
                   E64_CANNOLI_HASH_OFF + 32u <= (E64_UBOOT_SLOT_LEB + 1u) * E64_UBOOT_LEB_SIZE,
               "cannoli slot branches and hash-1 must reside inside UBI LEB 3");

_Static_assert(E64_CHURRO_B0 >= E64_UBOOT_SLOT_LEB * E64_UBOOT_LEB_SIZE &&
                   E64_CHURRO_B1 + 4u <= (E64_UBOOT_SLOT_LEB + 1u) * E64_UBOOT_LEB_SIZE &&
                   E64_CHURRO_HASH_OFF >= E64_UBOOT_SLOT_LEB * E64_UBOOT_LEB_SIZE &&
                   E64_CHURRO_HASH_OFF + 32u <= (E64_UBOOT_SLOT_LEB + 1u) * E64_UBOOT_LEB_SIZE,
               "churro slot branches and hash-1 must reside inside UBI LEB 3");

static const uint8_t FIT_MAGIC[4] = {0xd0, 0x0d, 0xfe, 0xed};
static const uint8_t SQFS_MAGIC[4] = {'h', 's', 'q', 's'};
static const uint8_t ANDROID_BOOT_MAGIC[8] = {'A', 'N', 'D', 'R', 'O', 'I', 'D', '!'};
static const uint8_t UNLOCK_NEW[8] = {0x20, 0x00, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6};
static const uint8_t SA0[4] = {0x01, 0x02, 0x00, 0x54}, SA1[4] = {0x81, 0x01, 0x00, 0x54};
static const uint8_t SB0[4] = {0xa1, 0x00, 0x00, 0x54}, SB1[4] = {0x80, 0x01, 0x00, 0x54};
static const uint8_t ONLY1[4] = {0x1f, 0x20, 0x03, 0xd5};

typedef struct {
    uint32_t kernel_size;
    uint32_t kernel_addr;
    uint32_t ramdisk_size;
    uint32_t ramdisk_addr;
    uint32_t second_size;
    uint32_t second_addr;
    uint32_t tags_addr;
    uint32_t page_size;
    uint32_t header_version;
    uint32_t os_version;
    uint64_t total_size;
    char name[17];
    char cmdline[513];
} e64_aboot_info_t;

static inline uint32_t e64_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t e64_align_up_u64(uint64_t n, uint64_t ps) {
    return n == 0u ? 0u : ((n + (ps - 1u)) / ps) * ps;
}

/* Parse and validate an Android boot.img v0 header.
 * Only inspects header bytes [0..1631] of buf while verifying total padded image
 * size against len (full image byte count) and max_bytes. */
static inline bool e64_aboot_parse_hdr(const uint8_t *buf, size_t len, uint32_t max_bytes,
                                       e64_aboot_info_t *out) {
    if (!buf || len < 2048u || memcmp(buf, ANDROID_BOOT_MAGIC, 8u) != 0)
        return false;

    uint32_t ksize = e64_le32(buf + 0x08u);
    uint32_t kaddr = e64_le32(buf + 0x0cu);
    uint32_t rsize = e64_le32(buf + 0x10u);
    uint32_t raddr = e64_le32(buf + 0x14u);
    uint32_t ssize = e64_le32(buf + 0x18u);
    uint32_t saddr = e64_le32(buf + 0x1cu);
    uint32_t taddr = e64_le32(buf + 0x20u);
    uint32_t psize = e64_le32(buf + 0x24u);
    uint32_t hver = e64_le32(buf + 0x28u);
    uint32_t osver = e64_le32(buf + 0x2cu);

    if (psize < 2048u || psize > 16384u || (psize & (psize - 1u)) != 0u)
        return false;
    if (hver != 0u || ksize == 0u)
        return false;
    if (buf[0x23fu] != 0u)
        return false;
    for (size_t i = 0x260u; i < 0x660u; i++) {
        if (buf[i] != 0u)
            return false;
    }

    uint64_t ps = (uint64_t)psize;
    uint64_t total = ps + e64_align_up_u64((uint64_t)ksize, ps) +
                     e64_align_up_u64((uint64_t)rsize, ps) +
                     e64_align_up_u64((uint64_t)ssize, ps);
    if (total > (uint64_t)len || total > (uint64_t)max_bytes)
        return false;

    if (kaddr >= E64_CROWN_BL31_ADDR ||
        (uint64_t)kaddr + (uint64_t)ksize > (uint64_t)E64_CROWN_BL31_ADDR)
        return false;

    if (rsize > 0u) {
        uint64_t rlo = (uint64_t)raddr;
        uint64_t rhi = rlo + (uint64_t)rsize;
        uint64_t bl31_lo = (uint64_t)E64_CROWN_BL31_ADDR;
        uint64_t bl31_hi = bl31_lo + 0x30000ULL;
        uint64_t ram_lo = (uint64_t)E64_CROWN_RAMOOPS_ADDR;
        uint64_t ram_hi = ram_lo + 0x100000ULL;
        if (rhi > 0x100000000ULL)
            return false;
        if (rlo < bl31_hi && bl31_lo < rhi)
            return false;
        if (rlo < ram_hi && ram_lo < rhi)
            return false;
    }

    if (out) {
        out->kernel_size = ksize;
        out->kernel_addr = kaddr;
        out->ramdisk_size = rsize;
        out->ramdisk_addr = raddr;
        out->second_size = ssize;
        out->second_addr = saddr;
        out->tags_addr = taddr;
        out->page_size = psize;
        out->header_version = hver;
        out->os_version = osver;
        out->total_size = total;
        memcpy(out->name, buf + 0x30u, 16u);
        out->name[16] = '\0';
        memcpy(out->cmdline, buf + 0x40u, 512u);
        out->cmdline[512] = '\0';
    }
    return true;
}

#endif
