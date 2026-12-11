// SPDX-License-Identifier: GPL-2.0-only
// Shared canonical MT8519 board layout and U-Boot FIT constants for host flasher and device OTA.
#ifndef ECHO64_BOARDS_H
#define ECHO64_BOARDS_H

#include <stdint.h>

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
    E64_CHURRO_B1 = 873264u       /* E64_PAYLOAD_OFF + 0xD5264 */
};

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
static const uint8_t UNLOCK_NEW[8] = {0x20, 0x00, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6};
static const uint8_t SA0[4] = {0x01, 0x02, 0x00, 0x54}, SA1[4] = {0x81, 0x01, 0x00, 0x54};
static const uint8_t SB0[4] = {0xa1, 0x00, 0x00, 0x54}, SB1[4] = {0x80, 0x01, 0x00, 0x54};
static const uint8_t ONLY1[4] = {0x1f, 0x20, 0x03, 0xd5};

#endif
