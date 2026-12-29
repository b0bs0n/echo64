// SPDX-License-Identifier: GPL-2.0-only
// echo64 — Zero-dependency C11 cross-platform unity flasher for MT8519 Echo devices.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#else
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#include <setupapi.h>
#include <winusb.h>
#ifdef _MSC_VER
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#endif
typedef HANDLE ser_t;
typedef struct _stat64 e64_stat_t;
#define E64_STAT _stat64
#define SER_BAD  INVALID_HANDLE_VALUE
#define MKDIR(p) _mkdir(p)
#define strtok_r strtok_s
static void sleep_ms(int ms) {
    Sleep((DWORD)ms);
}

static uint64_t now_ms(void) {
    return GetTickCount64();
}
#else
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
typedef int ser_t;
typedef struct stat e64_stat_t;
#define E64_STAT stat
#define SER_BAD  (-1)
#define MKDIR(p) mkdir((p), 0755)
static void sleep_ms(int ms) {
    usleep((useconds_t)ms * 1000u);
}

static uint64_t now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)(tv.tv_usec / 1000);
}
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <IOKit/serial/ioss.h>
#include <IOKit/usb/IOUSBLib.h>
#elif defined(__linux__)
#include <linux/usbdevice_fs.h>
#endif

#define E64_VERSION     "0.3.1"
#define E64_RELEASE_URL "https://github.com/b0bs0n/echo64/releases/download/rolling"
#include "echo64_boards.h"

enum {
    E64_FASTBOOT_VID = 0x1949u,
    E64_BL2_VID = 0x0e8du,
    E64_BL2_PID = 0x2000u,
    E64_GADGET_VID = 0x0525u,
    E64_GADGET_PID1 = 0xa4a7u,
    E64_GADGET_PID2 = 0xa4a6u
};

typedef enum {
    E64_MOCK_NONE = 0,
    E64_MOCK_ON = 1,
    E64_MOCK_UBOOT_FAIL = 2,
    E64_MOCK_BAD_SERIAL = 3,
    E64_MOCK_CORRUPT_UBOOT = 4
} e64_mock_mode_t;

typedef struct {
    const char *name, *model, *compatible;
    e64_storage_t storage;
    e64_boot_fmt_t boot_fmt;
    uint16_t fastboot_vid, fastboot_pid;
    const char *boot_release_file;
    uint32_t boot_limit, system_max;
    uint32_t payload_len, hash_off, branch_offs[2];
    uint8_t unlock_old[8];
    uint32_t bootdelay_poff, mtk_boot_poff, tee_size;
    const char *tee_sha256, *ota_filename, *ota_url;
    uint64_t uboot_xz_off, uboot_xz_len, tee_xz_off, tee_xz_len;
    const char *stock_uboot_sha256, *stock_payload_sha256, *nand_uboot_sha256, *ram_uboot_sha256;
    const char *i2c_node, *pinctrl_sub, *i2c_group, *i2c_pins;
    size_t i2c_pins_len;
    uint32_t hook_call_off, hook_off, hook_slot_len;
    uint8_t hook_call_old[4], hook_call_new[4];
    const char *hook_blob_hex;
} e64_board_t;

static const e64_board_t E64_BOARDS[] = {
    {"cannoli",
     "Echo Dot 5th Gen",
     "amazon,cannoli",
     E64_STORAGE_UBI,
     E64_BOOT_FIT,
     E64_FASTBOOT_VID,
     0x0660,
     "cannoli-618-boot-a.itb",
     E64_BOOT_LIMIT,
     E64_SYSTEM_MAX,
     E64_CANNOLI_PAYLOAD_LEN,
     E64_CANNOLI_HASH_OFF,
     {E64_CANNOLI_B0, E64_CANNOLI_B1},
     {0xfd, 0x7b, 0xbf, 0xa9, 0xa0, 0x07, 0x00, 0xf0},
     682270,
     682283,
     647168,
     "b3be918bb0e3dd74e5e7b436809bfd83b9667e9ce58c0081e29aa8d78e7199d6",
     "update-kindle-cannoli-NS6575_user_8349_0013323246980.bin",
     "https://d1s31zyz7dcc2d.cloudfront.net/2026/10/27/921388e7-b419-4ab1-a6ab-0aabcfe68e2e/update-kindle-cannoli-NS6575_user_8349_0013323246980.bin",
     132845364ull,
     343468ull,
     133188961ull,
     604040ull,
     "1cb2c2eecfb1a6c2c154b9bf67abb763beb64138600762136bfd175c6bf0daa6",
     "2390fc70c7a3cd634d0cae720d53cb693cabd4ede232c677f2aab2e217244b79",
     "db1eb75b7d9e4d2ad10deb80ae03d49bff6289fb676987e2ad3c0b94c15042f3",
     "c34677b79061dcd5c6e83e1e953f5a016a8f99aaccaae8f420c976c21f9c57d0",
     "/i2c@11008000",
     "cannoli-button-i2c4",
     "i2c4",
     "SDA4\0SCL4",
     10,
     0x17c74,
     0xd5530,
     1834,
     {0x39, 0xa6, 0xff, 0x97},
     {0x43, 0xf6, 0x02, 0x94},
     "6664743a2068656c70206f6d697474656420696e2043616e6e6f6c6920627574746f6e2d74657374"
     "206275696c6400000000000000000000000000000000000000000000000000000000000000000000"
     "fd7bbca9f35301a9f55b02a9f3031daafd030091f1affc97f403002a750a0070a0088052a0020039"
     "607640b9e0060035800080520101805222008052e3c300917f0000f9fcc4fd9760050035e01b40f9"
     "200500b4011e8052e2e3009123008052d3c3fd9780040035f6e34039e003162aa10700302b000094"
     "00c489d233f7fe97e01b40f9011e8052e2e3009123008052c7c3fd9700030035e0e3403961060010"
     "20000094c0098052a0020039c0061e121f20007101020054e0e3403900041e121f20007181010054"
     "a00a8052a0020039e004003001050050693cfd97c00100353400805220008052607a00b921ef1d10"
     "20000039e003142af35341a9f55b42a9fd7bc4a8c0035fd6000a8052a0020039f9ffff17a0088052"
     "a0020039f6ffff1743010010021c04536268623822000039020c00126268623822040039c0035fd6"
     "c000001089a6fd173031323334353637383961626364656663616e6e6f6c692d6b6579732d3f3f2d"
     "3f3f2d3f006d746b5f626f6f74006d772e6c20247b6c6f6164616464727d203020313b7562692072"
     "65616420247b6c6f6164616464727d20626f6f745f623b626f6f746d20247b6c6f6164616464727d"
     "3b726573657400"},
    {"churro",
     "Echo Pop 1st Gen",
     "amazon,churro",
     E64_STORAGE_UBI,
     E64_BOOT_FIT,
     E64_FASTBOOT_VID,
     0x0690,
     "churro-618-boot-a.itb",
     E64_BOOT_LIMIT,
     E64_SYSTEM_MAX,
     E64_CHURRO_PAYLOAD_LEN,
     E64_CHURRO_HASH_OFF,
     {E64_CHURRO_B0, E64_CHURRO_B1},
     {0xfd, 0x7b, 0xbf, 0xa9, 0xa0, 0x07, 0x00, 0xb0},
     681037,
     681050,
     647168,
     "064d2aa419f807e3b242e97be63cdd76fb0beeca4f104aa9c19db8e6777047f4",
     "update-kindle-churro-NS6575_user_8349_0013323246980.bin",
     "https://d1s31zyz7dcc2d.cloudfront.net/2026/10/27/80efe80e-8e0b-4378-9d68-9fe17ff61f68/update-kindle-churro-NS6575_user_8349_0013323246980.bin",
     127159660ull,
     342596ull,
     127502385ull,
     604028ull,
     "1d521557b10e7dec02e15938f43ecb1531569c58c6239b823aa48f6ad9565f96",
     "049031e1284c5d3a3b6a8df7c6e5a3e2428263004116ad0e8ac58f59cdfdc313",
     "bb7e97564ef207e96f090a005e88bb839ece7b06109c76da7195cf3701212bc6",
     "8e6c93463ae2da0e61d11708c887755ad694bbce6e97da2ed05637a74c28286b",
     "/i2c@11007000",
     "churro-button-i2c3",
     "i2c3",
     "SDA3\0SCL3",
     10,
     0x17c74,
     0xd5150,
     1834,
     {0x39, 0xa6, 0xff, 0x97},
     {0x4b, 0xf5, 0x02, 0x94},
     "6664743a2068656c70206f6d697474656420696e2043687572726f20627574746f6e2d7465737420"
     "6275696c640000000000000000000000000000000000000000000000000000000000000000000000"
     "fd7bbca9f35301a9f55b02a9f3031daafd030091e9b0fc97f403002a750a0050a0088052a0020039"
     "607640b9e0060035600080520101805222008052e3c300917f0000f9cfc4fd9760050035e01b40f9"
     "200500b4011e8052e2e3009123008052a6c3fd9780040035f6e34039e003162aa10700102b000094"
     "00c489d2e8f6fe97e01b40f9011e8052e2e30091230080529ac3fd9700030035e0e3403941060070"
     "20000094c0098052a0020039c0061e121f20007101020054e0e3403900041e121f20007181010054"
     "a00a8052a0020039e004001001050030e13cfd97c00100353400805220008052607a00b921c91c10"
     "20000039e003142af35341a9f55b42a9fd7bc4a8c0035fd6000a8052a0020039f9ffff17a0088052"
     "a0020039f6ffff1743010010021c04536268623822000039020c00126268623822040039c0035fd6"
     "c00000105ca6fd173031323334353637383961626364656663687572726f2d6b6579732d3f3f2d3f"
     "3f2d3f006d746b5f626f6f74006d772e6c20247b6c6f6164616464727d203020313b756269207265"
     "616420247b6c6f6164616464727d20626f6f745f623b626f6f746d20247b6c6f6164616464727d3b"
     "726573657400"},
    {"crown",
     "Echo Show 8 1st Gen",
     "amazon,crown",
     E64_STORAGE_EMMC,
     E64_BOOT_ANDROID,
     0x0BB4u,
     0x0C01u,
     "crown-618-boot.img",
     E64_CROWN_BOOT_LIMIT,
     E64_EMMC_SYSTEM_MAX,
     0,
     0,
     {0, 0},
     {0},
     0,
     0,
     0,
     NULL,
     NULL,
     NULL,
     0,
     0,
     0,
     0,
     NULL,
     NULL,
     NULL,
     NULL,
     NULL,
     NULL,
     NULL,
     NULL,
     0,
     0,
     0,
     0,
     {0},
     {0},
     NULL}};
#define E64_NUM_BOARDS (sizeof(E64_BOARDS) / sizeof(E64_BOARDS[0]))
static const e64_board_t *e64_find_board(const char *nm) {
    if (!nm)
        return NULL;
    for (size_t i = 0; i < E64_NUM_BOARDS; i++)
        if (!strcmp(nm, E64_BOARDS[i].name))
            return &E64_BOARDS[i];
    return NULL;
}

// --- Section 1: Primitives, SHA-256, RSA-4096 (e=65537), and LZMA2/XZ ---
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void e64_wipe(void *buf, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)buf;
    while (len--)
        *p++ = 0;
}

static int e64_err(char *err, size_t cap, const char *fmt, ...) {
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

static int e64_os_random(uint8_t *out, size_t len) {
#ifdef _WIN32
    return BCryptGenRandom(NULL, out, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0)
        return -1;
    for (size_t g = 0; g < len;) {
        ssize_t n = read(fd, out + g, len - g);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        g += (size_t)n;
    }
    close(fd);
    return 0;
#endif
}

static void e64_hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = H[in[i] >> 4];
        out[i * 2 + 1] = H[in[i] & 15];
    }
    out[len * 2] = '\0';
}

static int hex_nib(char c) {
    return (c >= '0' && c <= '9')   ? c - '0'
           : (c >= 'a' && c <= 'f') ? c - 'a' + 10
           : (c >= 'A' && c <= 'F') ? c - 'A' + 10
                                    : -1;
}

static int e64_hex_decode(const char *hex, uint8_t *out, size_t max_out) {
    size_t n = strlen(hex);
    if ((n & 1) || n / 2 > max_out)
        return -1;
    for (size_t i = 0; i < n / 2; i++) {
        int h = hex_nib(hex[i * 2]), l = hex_nib(hex[i * 2 + 1]);
        if (h < 0 || l < 0)
            return -1;
        out[i] = (uint8_t)((h << 4) | l);
    }
    return (int)(n / 2);
}

static int b64_v(char c) {
    return (c >= 'A' && c <= 'Z')   ? c - 'A'
           : (c >= 'a' && c <= 'z') ? c - 'a' + 26
           : (c >= '0' && c <= '9') ? c - '0' + 52
           : c == '+'               ? 62
           : c == '/'               ? 63
                                    : -1;
}

static int e64_b64_decode(const char *in, uint8_t *out, size_t max_out) {
    size_t len = strlen(in), o = 0;
    if (!len || (len & 3))
        return -1;
    for (size_t i = 0; i < len; i += 4) {
        int a = b64_v(in[i]), b = b64_v(in[i + 1]), c = in[i + 2] == '=' ? -2 : b64_v(in[i + 2]),
            d = in[i + 3] == '=' ? -2 : b64_v(in[i + 3]);
        if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && (d != -2 || i + 4 != len)) ||
            o >= max_out)
            return -1;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)(c > 0 ? c : 0) << 6) |
                     (uint32_t)(d > 0 ? d : 0);
        out[o++] = (uint8_t)(v >> 16);
        if (c != -2) {
            if (o >= max_out)
                return -1;
            out[o++] = (uint8_t)(v >> 8);
        }
        if (d != -2) {
            if (o >= max_out)
                return -1;
            out[o++] = (uint8_t)v;
        }
    }
    return (int)o;
}

static void e64_b64_encode32(const uint8_t in[32], char out[45]) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < 30; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = T[(v >> 6) & 63];
        out[o++] = T[v & 63];
    }
    uint32_t t = ((uint32_t)in[30] << 16) | ((uint32_t)in[31] << 8);
    out[o++] = T[(t >> 18) & 63];
    out[o++] = T[(t >> 12) & 63];
    out[o++] = T[(t >> 6) & 63];
    out[o++] = '=';
    out[o] = '\0';
}

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_blk(uint32_t h[8], const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
        0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
        0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
        0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
        0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
        0xc67178f2u};
    uint32_t w[64], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 16; i++)
        w[i] = be32(blk + i * 4);
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               w[i - 7] + (ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10));
    for (int i = 0; i < 64; i++) {
        uint32_t t1 =
            hh + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ ((~e) & g)) + K[i] + w[i];
        uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

static void e64_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    size_t off = 0;
    while (len - off >= 64) {
        sha256_blk(h, data + off);
        off += 64;
    }
    uint8_t pad[128] = {0};
    size_t rem = len - off, plen = rem < 56 ? 64 : 128;
    if (rem)
        memcpy(pad, data + off, rem);
    pad[rem] = 0x80;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++)
        pad[plen - 1 - i] = (uint8_t)(bits >> (i * 8));
    sha256_blk(h, pad);
    if (plen == 128)
        sha256_blk(h, pad + 64);
    for (int i = 0; i < 8; i++)
        put_be32(out + i * 4, h[i]);
}

static void e64_sha256_hex(const uint8_t *data, size_t len, char out[65]) {
    uint8_t d[32];
    e64_sha256(data, len, d);
    e64_hex_encode(d, 32, out);
}

static const uint8_t E64_RSA4096_MOD[512] = {
    0x86, 0xa9, 0x17, 0xff, 0x5d, 0xb8, 0xd4, 0x02, 0x13, 0x66, 0x05, 0x52, 0xd5, 0xc1, 0x91, 0xb8,
    0xea, 0xd2, 0x43, 0x9c, 0x06, 0x2a, 0xbf, 0xaa, 0xcc, 0xc5, 0xb5, 0x03, 0x3d, 0x8b, 0x7a, 0x74,
    0x63, 0xb3, 0x49, 0x03, 0x9e, 0x93, 0xf6, 0xed, 0xd7, 0xd1, 0x4e, 0xc5, 0x80, 0x5a, 0x51, 0x2a,
    0x7d, 0xad, 0x13, 0xe8, 0x47, 0x34, 0x95, 0xa4, 0xf5, 0x41, 0x26, 0xd6, 0x7e, 0x44, 0xc1, 0xbb,
    0x97, 0x55, 0x34, 0x23, 0x9a, 0x84, 0x72, 0xf2, 0xfc, 0x15, 0x93, 0x3a, 0xf2, 0xb1, 0xfa, 0xc7,
    0x64, 0x2c, 0xa6, 0xc3, 0x09, 0x99, 0x97, 0x84, 0x09, 0xce, 0xf5, 0xcf, 0x6f, 0x09, 0x03, 0x46,
    0x0a, 0x7f, 0x19, 0x1a, 0xeb, 0x77, 0xb0, 0x0c, 0xca, 0x78, 0x87, 0x0b, 0x2d, 0xb0, 0x76, 0xc7,
    0xc5, 0x73, 0x6a, 0xab, 0xac, 0x26, 0x34, 0x20, 0x15, 0x1e, 0x93, 0xe0, 0x5e, 0x36, 0x93, 0x53,
    0x75, 0xf5, 0x95, 0xe2, 0x7a, 0xbe, 0x3c, 0xed, 0x5d, 0xa8, 0xc5, 0xa2, 0x01, 0x70, 0x74, 0x15,
    0x12, 0x9c, 0x0f, 0xdb, 0xfb, 0x82, 0x5b, 0xe7, 0x99, 0x6e, 0xe9, 0x7f, 0x00, 0xfa, 0xf5, 0x38,
    0x7b, 0x53, 0xe0, 0x16, 0x10, 0x81, 0xa9, 0xf7, 0x7e, 0x99, 0xb4, 0x43, 0xd9, 0x49, 0xf8, 0x4b,
    0xf5, 0xa6, 0x8c, 0x0f, 0xaa, 0x4c, 0xea, 0x91, 0xf9, 0xea, 0xf8, 0x91, 0x44, 0x94, 0xa1, 0x4d,
    0x8a, 0xb6, 0x7a, 0x89, 0x11, 0x1e, 0x8c, 0x2d, 0xb4, 0xa6, 0xb4, 0xb3, 0x9e, 0xdc, 0x43, 0x61,
    0xd4, 0xeb, 0x5d, 0x22, 0x8a, 0x7d, 0xd6, 0x81, 0x34, 0x2d, 0x2a, 0xe6, 0x6a, 0x63, 0x71, 0xd7,
    0xbf, 0x96, 0x8d, 0xc7, 0x05, 0x53, 0xd7, 0x08, 0x19, 0x99, 0x4a, 0xfa, 0xf8, 0x4e, 0x1d, 0x98,
    0x0a, 0x24, 0xbd, 0xb4, 0x44, 0x85, 0x75, 0xc2, 0x6d, 0x31, 0x27, 0xcc, 0x20, 0x4c, 0x72, 0x8a,
    0x8c, 0x72, 0x9e, 0x4d, 0x95, 0x48, 0x32, 0xb5, 0x52, 0x35, 0xae, 0x35, 0x66, 0xfd, 0x86, 0x88,
    0x9b, 0xab, 0xd9, 0x52, 0xab, 0x49, 0x23, 0xcd, 0x6f, 0xa1, 0x41, 0x03, 0xb9, 0xfd, 0x1c, 0x1b,
    0x57, 0xee, 0xa1, 0x66, 0xc4, 0xe5, 0xd1, 0xe8, 0x56, 0x24, 0xc8, 0x22, 0x2c, 0x2b, 0xf3, 0x87,
    0x0f, 0xe8, 0xfc, 0xe8, 0x17, 0x5c, 0x58, 0xc6, 0x82, 0x76, 0x0d, 0x32, 0xa7, 0x77, 0xa9, 0x31,
    0x4d, 0x4f, 0x3f, 0xe5, 0xf5, 0x98, 0xc1, 0x2b, 0xb7, 0xf1, 0x1e, 0x25, 0x83, 0x44, 0xa5, 0x52,
    0x77, 0x77, 0x53, 0xf7, 0x1d, 0x53, 0x52, 0x4f, 0x9c, 0x10, 0x02, 0x20, 0x7a, 0x5c, 0xc6, 0xa8,
    0xb7, 0xe0, 0xac, 0x4c, 0xec, 0x1c, 0xca, 0xc5, 0x9a, 0xce, 0xe5, 0x9e, 0xc0, 0x3e, 0x3a, 0x95,
    0x8d, 0xf2, 0xaf, 0x69, 0xb1, 0xea, 0x45, 0xf5, 0xc9, 0xaf, 0xe6, 0x60, 0xc4, 0x03, 0xe2, 0x71,
    0x8f, 0x9f, 0xe7, 0xe3, 0x9e, 0xbd, 0x5d, 0x05, 0x3a, 0xe9, 0x61, 0x62, 0x75, 0xf6, 0xf9, 0xca,
    0x85, 0xcc, 0x90, 0xae, 0x18, 0x8c, 0x2a, 0x1a, 0x6b, 0xec, 0xf4, 0xb2, 0x4d, 0xb1, 0x65, 0x71,
    0x07, 0x30, 0xe3, 0xfb, 0x17, 0x3d, 0x4f, 0x00, 0x28, 0x18, 0x46, 0xde, 0x7c, 0x9b, 0x3a, 0x05,
    0x27, 0x86, 0xd3, 0x9c, 0x5f, 0x1a, 0x73, 0xf5, 0xa9, 0x67, 0xe4, 0x19, 0xce, 0x66, 0xf6, 0x8f,
    0xc5, 0xc9, 0xf0, 0x2b, 0xe5, 0x6d, 0xf0, 0xd2, 0xc2, 0x76, 0x7f, 0xe3, 0xd2, 0xd7, 0xb4, 0x40,
    0xeb, 0x76, 0x72, 0xbf, 0xf4, 0x6b, 0xb9, 0xa9, 0x28, 0xf5, 0x5a, 0x54, 0x1d, 0x83, 0x60, 0x34,
    0xb9, 0xae, 0xc9, 0x8f, 0xf3, 0x1d, 0x59, 0xce, 0x04, 0xd7, 0xf9, 0xb4, 0xe3, 0x79, 0xac, 0x38,
    0x24, 0x33, 0xa2, 0x3d, 0xeb, 0x1d, 0x0b, 0x7e, 0x12, 0xb9, 0xdb, 0xea, 0xa6, 0xb2, 0x41, 0x79};

static int cmp4k(const uint32_t a[128], const uint32_t b[128]) {
    for (int i = 127; i >= 0; i--)
        if (a[i] != b[i])
            return a[i] > b[i] ? 1 : -1;
    return 0;
}

static void add_mod4k(uint32_t r[128], const uint32_t a[128], const uint32_t b[128],
                      const uint32_t n[128]) {
    uint64_t c = 0, br = 0;
    for (int i = 0; i < 128; i++) {
        uint64_t s = (uint64_t)a[i] + b[i] + c;
        r[i] = (uint32_t)s;
        c = s >> 32;
    }
    if (c || cmp4k(r, n) >= 0)
        for (int i = 0; i < 128; i++) {
            uint64_t sb = (uint64_t)n[i] + br;
            uint32_t ri = r[i];
            r[i] = (uint32_t)(ri - sb);
            br = ri < sb;
        }
}

static void mul_mod4k(uint32_t out[128], const uint32_t a[128], const uint32_t b[128],
                      const uint32_t n[128]) {
    uint32_t acc[128] = {0};
    for (int bit = 4095; bit >= 0; bit--) {
        add_mod4k(acc, acc, acc, n);
        if ((a[bit >> 5] >> (bit & 31)) & 1u)
            add_mod4k(acc, acc, b, n);
    }
    memcpy(out, acc, sizeof(acc));
}

static bool rsa4096_verify_mod(const uint8_t mod[512], const uint8_t *msg, size_t msg_len,
                               const uint8_t *sig, size_t sig_len) {
    if (sig_len != 512)
        return false;
    uint32_t s[128], n[128], t[128];
    uint8_t em[512], dig[32];
    for (int i = 0; i < 128; i++) {
        s[127 - i] = be32(sig + i * 4);
        n[127 - i] = be32(mod + i * 4);
    }
    if (cmp4k(s, n) >= 0)
        return false;
    memcpy(t, s, sizeof(t));
    for (int i = 0; i < 16; i++)
        mul_mod4k(t, t, t, n);
    mul_mod4k(t, t, s, n);
    for (int i = 0; i < 128; i++)
        put_be32(em + i * 4, t[127 - i]);
    static const uint8_t DER[19] = {0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                    0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20};
    e64_sha256(msg, msg_len, dig);
    uint8_t diff = em[0] | (em[1] ^ 0x01u) | em[460];
    for (int i = 2; i < 460; i++)
        diff |= (uint8_t)(em[i] ^ 0xffu);
    for (int i = 0; i < 19; i++)
        diff |= (uint8_t)(em[461 + i] ^ DER[i]);
    for (int i = 0; i < 32; i++)
        diff |= (uint8_t)(em[480 + i] ^ dig[i]);
    return diff == 0;
}

static bool e64_rsa4096_verify_sha256(const uint8_t *msg, size_t msg_len, const uint8_t *sig,
                                      size_t sig_len) {
    return rsa4096_verify_mod(E64_RSA4096_MOD, msg, msg_len, sig, sig_len);
}

typedef struct {
    const uint8_t *buf;
    size_t len, pos;
    uint32_t range, code;
    int err;
} rc_t;

typedef struct {
    uint16_t choice, choice2, low[16][8], mid[16][8], high[256];
} lzma_len_t;

typedef struct {
    uint16_t is_match[12][16], is_rep[12], is_rep_g0[12], is_rep_g1[12], is_rep_g2[12],
        is_rep0_long[12][16], pos_slot[4][64], spec_pos[115], align[16];
    lzma_len_t match_len, rep_len;
    uint16_t lit[16][0x300];
} lzma_probs_t;

static inline void rc_norm(rc_t *rc) {
    if (rc->range < 0x01000000u) {
        if (rc->pos >= rc->len)
            rc->err = 1;
        else {
            rc->range <<= 8;
            rc->code = (rc->code << 8) | rc->buf[rc->pos++];
        }
    }
}

static inline uint32_t rc_bit(rc_t *rc, uint16_t *p) {
    rc_norm(rc);
    if (rc->err)
        return 0;
    uint32_t b = (rc->range >> 11) * (*p);
    if (rc->code < b) {
        rc->range = b;
        *p = (uint16_t)(*p + ((2048u - *p) >> 5));
        return 0;
    }
    rc->range -= b;
    rc->code -= b;
    *p = (uint16_t)(*p - (*p >> 5));
    return 1;
}

static uint32_t rc_tree(rc_t *rc, uint16_t *pr, int bits) {
    uint32_t m = 1;
    for (int i = 0; i < bits; i++)
        m = (m << 1) | rc_bit(rc, &pr[m]);
    return m - (1u << bits);
}

static uint32_t rc_rev(rc_t *rc, uint16_t *pr, int bits) {
    uint32_t m = 1, s = 0;
    for (int i = 0; i < bits; i++) {
        uint32_t b = rc_bit(rc, &pr[m]);
        m = (m << 1) | b;
        s |= b << i;
    }
    return s;
}

static uint32_t rc_len(rc_t *rc, lzma_len_t *l, uint32_t ps) {
    return !rc_bit(rc, &l->choice)    ? 2u + rc_tree(rc, l->low[ps], 3)
           : !rc_bit(rc, &l->choice2) ? 10u + rc_tree(rc, l->mid[ps], 3)
                                      : 18u + rc_tree(rc, l->high, 8);
}

static int xz_vint(const uint8_t *b, size_t end, size_t *pos, uint64_t *val) {
    uint64_t v = 0;
    for (int i = 0; i < 9 && *pos < end; i++) {
        uint8_t c = b[(*pos)++];
        v |= (uint64_t)(c & 0x7fu) << (i * 7);
        if (!(c & 0x80u)) {
            *val = v;
            return 0;
        }
    }
    return -1;
}

static int e64_xz_decompress(const uint8_t *in, size_t in_len, uint8_t *out, size_t max_out,
                             size_t *out_len) {
    if (in_len < 24 ||
        memcmp(in,
               "\xfd"
               "7zXZ\0",
               6) ||
        in[6] || in[in_len - 2] != 'Y' || in[in_len - 1] != 'Z')
        return -1;
    static const uint8_t CSZ[16] = {0, 4, 4, 4, 8, 8, 8, 16, 16, 16, 32, 32, 32, 64, 64, 64};
    size_t csz = CSZ[in[7] & 15], pos = 12, opos = 0;
    lzma_probs_t *pr = (lzma_probs_t *)malloc(sizeof(*pr));
    if (!pr)
        return -1;
    while (pos < in_len - 12) {
        if (!in[pos]) {
            pos++;
            break;
        }
        size_t bh = ((size_t)in[pos] + 1u) * 4u, hp = pos + 2;
        uint8_t fl = (pos + bh <= in_len) ? in[pos + 1] : 0xffu;
        uint64_t dm, fid = 0, psz = 0;
        if ((fl & 0x3fu) || ((fl & 0x40u) && xz_vint(in, pos + bh - 4, &hp, &dm) < 0) ||
            ((fl & 0x80u) && xz_vint(in, pos + bh - 4, &hp, &dm) < 0) ||
            xz_vint(in, pos + bh - 4, &hp, &fid) < 0 || fid != 0x21u ||
            xz_vint(in, pos + bh - 4, &hp, &psz) < 0 || psz != 1 || hp >= pos + bh - 4)
            goto fail;
        pos += bh;
        size_t dbase = opos, p0 = pos;
        uint32_t lc = 0, lp = 0, pb = 0, st = 0, r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        bool hp_ok = false, hd_ok = false;
        for (;;) {
            if (pos >= in_len)
                goto fail;
            uint8_t ctrl = in[pos++];
            if (!ctrl)
                break;
            if (ctrl < 0x80u) {
                if ((ctrl != 1 && ctrl != 2) || (ctrl == 2 && !hd_ok) || pos + 2 > in_len)
                    goto fail;
                if (ctrl == 1) {
                    dbase = opos;
                    hd_ok = true;
                }
                size_t ul = (((size_t)in[pos] << 8) | in[pos + 1]) + 1u;
                pos += 2;
                if (pos + ul > in_len || opos + ul > max_out)
                    goto fail;
                memcpy(out + opos, in + pos, ul);
                pos += ul;
                opos += ul;
                continue;
            }
            uint32_t rm = (ctrl >> 5) & 3u;
            if (rm == 3) {
                dbase = opos;
                hd_ok = true;
            } else if (!hd_ok)
                goto fail;
            if (pos + 4 > in_len)
                goto fail;
            size_t ul =
                       (((size_t)(ctrl & 0x1fu) << 16) | ((size_t)in[pos] << 8) | in[pos + 1]) + 1u,
                   pl = (((size_t)in[pos + 2] << 8) | in[pos + 3]) + 1u;
            pos += 4;
            if (rm >= 2) {
                if (pos >= in_len || in[pos] >= 225u)
                    goto fail;
                uint8_t p = in[pos++];
                lc = p % 9u;
                p /= 9u;
                lp = p % 5u;
                pb = p / 5u;
                if (lc + lp > 4u)
                    goto fail;
                for (size_t i = 0; i < sizeof(*pr) / 2; i++)
                    ((uint16_t *)pr)[i] = 1024u;
                hp_ok = true;
            } else if (!hp_ok)
                goto fail;
            if (rm >= 1)
                st = r0 = r1 = r2 = r3 = 0;
            if (pl < 5 || pos + pl > in_len || opos + ul > max_out || in[pos])
                goto fail;
            rc_t rc = {in + pos, pl, 5, 0xFFFFFFFFu, be32(in + pos + 1), 0};
            pos += pl;
            for (size_t tgt = opos + ul; opos < tgt && !rc.err;) {
                uint32_t dp = (uint32_t)(opos - dbase), ps = dp & ((1u << pb) - 1u);
                if (!rc_bit(&rc, &pr->is_match[st][ps])) {
                    uint16_t *sub = pr->lit[((dp & ((1u << lp) - 1u)) << lc) +
                                            ((dp ? out[opos - 1] : 0u) >> (8u - lc))];
                    uint32_t sym = 1;
                    if (st >= 7u) {
                        if (r0 >= dp)
                            goto fail;
                        for (uint32_t mb = out[opos - r0 - 1]; sym < 0x100u;) {
                            uint32_t mbit = (mb >> 7) & 1u,
                                     bit = rc_bit(&rc, &sub[((1u + mbit) << 8) + sym]);
                            mb <<= 1;
                            sym = (sym << 1) | bit;
                            if (mbit != bit)
                                break;
                        }
                    }
                    while (sym < 0x100u)
                        sym = (sym << 1) | rc_bit(&rc, &sub[sym]);
                    out[opos++] = (uint8_t)sym;
                    st = st < 4u ? 0u : st < 10u ? st - 3u : st - 6u;
                } else {
                    uint32_t ml;
                    if (!rc_bit(&rc, &pr->is_rep[st])) {
                        r3 = r2;
                        r2 = r1;
                        r1 = r0;
                        ml = rc_len(&rc, &pr->match_len, ps);
                        st = st < 7u ? 7u : 10u;
                        uint32_t pslot = rc_tree(&rc, pr->pos_slot[ml - 2u < 4u ? ml - 2u : 3u], 6);
                        if (pslot < 4u)
                            r0 = pslot;
                        else {
                            int nd = (int)(pslot >> 1) - 1;
                            r0 = (2u | (pslot & 1u)) << nd;
                            if (pslot < 14u)
                                r0 += rc_rev(&rc, &pr->spec_pos[r0 - pslot], nd);
                            else {
                                uint32_t dir = 0;
                                for (int i = 0; i < nd - 4; i++) {
                                    rc_norm(&rc);
                                    rc.range >>= 1;
                                    dir <<= 1;
                                    if (rc.code >= rc.range) {
                                        rc.code -= rc.range;
                                        dir |= 1u;
                                    }
                                }
                                uint64_t r64 =
                                    (uint64_t)r0 + ((uint64_t)dir << 4) + rc_rev(&rc, pr->align, 4);
                                if (r64 >= dp)
                                    goto fail;
                                r0 = (uint32_t)r64;
                            }
                        }
                    } else {
                        if (!rc_bit(&rc, &pr->is_rep_g0[st])) {
                            if (!rc_bit(&rc, &pr->is_rep0_long[st][ps])) {
                                if (r0 >= dp)
                                    goto fail;
                                out[opos] = out[opos - r0 - 1];
                                opos++;
                                st = st < 7u ? 9u : 11u;
                                continue;
                            }
                        } else {
                            uint32_t d = r1;
                            if (rc_bit(&rc, &pr->is_rep_g1[st])) {
                                if (!rc_bit(&rc, &pr->is_rep_g2[st]))
                                    d = r2;
                                else {
                                    d = r3;
                                    r3 = r2;
                                }
                                r2 = r1;
                            }
                            r1 = r0;
                            r0 = d;
                        }
                        ml = rc_len(&rc, &pr->rep_len, ps);
                        st = st < 7u ? 8u : 11u;
                    }
                    if (r0 >= dp || opos + ml > tgt)
                        goto fail;
                    for (uint32_t k = 0; k < ml; k++) {
                        out[opos] = out[opos - r0 - 1];
                        opos++;
                    }
                }
            }
            rc_norm(&rc);
            if (rc.err || rc.pos != rc.len || rc.code)
                goto fail;
        }
        while ((pos - p0) & 3u)
            if (pos >= in_len || in[pos++])
                goto fail;
        if (pos + csz > in_len - 12)
            goto fail;
        pos += csz;
    }
    free(pr);
    *out_len = opos;
    return 0;
fail:
    free(pr);
    return -1;
}

/* --- Zero-Dependency RFC 1951 DEFLATE / RFC 1952 Gzip Inflater + Crown FPGA Extractor --- */

enum { E64_GZIP_MAX_OUT = 48u * 1024u * 1024u };

typedef struct {
    const uint8_t *src;
    size_t len, pos;
    uint32_t bitbuf;
    int bitcnt;
    int err;
} gz_br_t;

typedef struct {
    uint16_t count[16];
    uint16_t sym[288];
} gz_huff_t;

static uint32_t gz_bits(gz_br_t *r, int n) {
    while (r->bitcnt < n) {
        if (r->pos >= r->len) {
            r->err = 1;
            return 0u;
        }
        r->bitbuf |= (uint32_t)r->src[r->pos++] << r->bitcnt;
        r->bitcnt += 8;
    }
    uint32_t v = r->bitbuf & ((1u << n) - 1u);
    r->bitbuf >>= n;
    r->bitcnt -= n;
    return v;
}

static void gz_align(gz_br_t *r) {
    int drop = r->bitcnt & 7;
    r->bitbuf >>= drop;
    r->bitcnt -= drop;
    size_t unread = (size_t)(r->bitcnt / 8);
    if (unread <= r->pos)
        r->pos -= unread;
    r->bitbuf = 0u;
    r->bitcnt = 0;
}

static int gz_huff_build(gz_huff_t *h, const uint8_t *lens, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < n; i++) {
        if (lens[i] > 15u)
            return -1;
        h->count[lens[i]]++;
    }
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= (int)h->count[len];
        if (left < 0)
            return -1;
    }
    offs[1] = 0u;
    for (int len = 1; len < 15; len++)
        offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (int sym = 0; sym < n; sym++) {
        if (lens[sym] != 0u)
            h->sym[offs[lens[sym]]++] = (uint16_t)sym;
    }
    return 0;
}

static int gz_huff_decode(gz_br_t *r, const gz_huff_t *h) {
    int code = 0, first = 0, idx = 0;
    for (int len = 1; len <= 15; len++) {
        code |= (int)gz_bits(r, 1);
        if (r->err)
            return -1;
        int cnt = (int)h->count[len];
        if (code - cnt < first)
            return (int)h->sym[idx + (code - first)];
        idx += cnt;
        first = (first + cnt) << 1;
        code <<= 1;
    }
    r->err = 1;
    return -1;
}

static int gz_out_reserve(uint8_t **buf, size_t *cap, size_t need, size_t max_out) {
    if (need > max_out)
        return -1;
    if (need <= *cap)
        return 0;
    size_t ncap = *cap ? *cap : 262144u;
    while (ncap < need) {
        if (ncap >= max_out / 2u) {
            ncap = max_out;
            break;
        }
        ncap *= 2u;
    }
    uint8_t *nb = (uint8_t *)realloc(*buf, ncap);
    if (!nb)
        return -1;
    *buf = nb;
    *cap = ncap;
    return 0;
}

static uint32_t e64_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}

static int e64_gzip_decompress(const uint8_t *in, size_t in_len, uint8_t **out_buf, size_t *out_len,
                               size_t max_out) {
    *out_buf = NULL;
    *out_len = 0;
    if (!in || in_len < 18u || in[0] != 0x1fu || in[1] != 0x8bu || in[2] != 0x08u)
        return -1;
    uint8_t flg = in[3];
    if (flg & 0xe0u)
        return -1;
    size_t pos = 10u;
    if (flg & 0x04u) {
        if (pos + 2u > in_len)
            return -1;
        size_t xlen = (size_t)in[pos] | ((size_t)in[pos + 1u] << 8);
        pos += 2u;
        if (xlen > in_len - pos)
            return -1;
        pos += xlen;
    }
    if (flg & 0x08u) {
        while (pos < in_len && in[pos] != 0u)
            pos++;
        if (pos >= in_len)
            return -1;
        pos++;
    }
    if (flg & 0x10u) {
        while (pos < in_len && in[pos] != 0u)
            pos++;
        if (pos >= in_len)
            return -1;
        pos++;
    }
    if (flg & 0x02u) {
        if (pos + 2u > in_len)
            return -1;
        pos += 2u;
    }

    static const uint16_t LBASE[29] = {3,   4,   5,   6,   7,   8,   9,   10,  11,  13,
                                       15,  17,  19,  23,  27,  31,  35,  43,  51,  59,
                                       67,  83,  99,  115, 131, 163, 195, 227, 258};
    static const uint8_t LEXT[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                     2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t DBASE[30] = {1,     2,     3,     4,     5,     7,    9,    13,
                                       17,    25,    33,    49,    65,    97,   129,  193,
                                       257,   385,   513,   769,   1025,  1537, 2049, 3073,
                                       4097,  6145,  8193,  12289, 16385, 24577};
    static const uint8_t DEXT[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                     6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t CL_ORD[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                       11, 4,  12, 3, 13, 2, 14, 1, 15};

    gz_br_t br = {in, in_len, pos, 0u, 0, 0};
    uint8_t *out = NULL;
    size_t cap = 0, olen = 0;
    uint32_t bfinal = 0u;

    while (!bfinal) {
        bfinal = gz_bits(&br, 1);
        uint32_t btype = gz_bits(&br, 2);
        if (br.err || btype == 3u)
            goto fail;
        if (btype == 0u) {
            gz_align(&br);
            if (br.pos + 4u > br.len)
                goto fail;
            uint16_t slen = (uint16_t)br.src[br.pos] | ((uint16_t)br.src[br.pos + 1u] << 8);
            uint16_t nlen = (uint16_t)br.src[br.pos + 2u] | ((uint16_t)br.src[br.pos + 3u] << 8);
            br.pos += 4u;
            if ((uint16_t)(slen ^ nlen) != 0xffffu || slen > br.len - br.pos)
                goto fail;
            if (gz_out_reserve(&out, &cap, olen + (size_t)slen, max_out) < 0)
                goto fail;
            if (slen) {
                memcpy(out + olen, br.src + br.pos, slen);
                br.pos += slen;
                olen += slen;
            }
            continue;
        }

        gz_huff_t lit_h, dist_h;
        if (btype == 1u) {
            uint8_t ll[288], dl[32];
            for (int i = 0; i < 144; i++)
                ll[i] = 8u;
            for (int i = 144; i < 256; i++)
                ll[i] = 9u;
            for (int i = 256; i < 280; i++)
                ll[i] = 7u;
            for (int i = 280; i < 288; i++)
                ll[i] = 8u;
            for (int i = 0; i < 32; i++)
                dl[i] = 5u;
            if (gz_huff_build(&lit_h, ll, 288) < 0 || gz_huff_build(&dist_h, dl, 32) < 0)
                goto fail;
        } else {
            int hlit = (int)gz_bits(&br, 5) + 257;
            int hdist = (int)gz_bits(&br, 5) + 1;
            int hclen = (int)gz_bits(&br, 4) + 4;
            if (br.err || hlit > 286 || hdist > 30)
                goto fail;
            uint8_t cl[19] = {0};
            for (int i = 0; i < hclen; i++)
                cl[CL_ORD[i]] = (uint8_t)gz_bits(&br, 3);
            if (br.err)
                goto fail;
            gz_huff_t cl_h;
            if (gz_huff_build(&cl_h, cl, 19) < 0)
                goto fail;
            uint8_t lens[320];
            int total = hlit + hdist;
            for (int i = 0; i < total;) {
                int sym = gz_huff_decode(&br, &cl_h);
                if (sym < 0)
                    goto fail;
                if (sym < 16) {
                    lens[i++] = (uint8_t)sym;
                } else {
                    int rep = 0;
                    uint8_t val = 0u;
                    if (sym == 16) {
                        if (i == 0)
                            goto fail;
                        val = lens[i - 1];
                        rep = 3 + (int)gz_bits(&br, 2);
                    } else if (sym == 17) {
                        rep = 3 + (int)gz_bits(&br, 3);
                    } else {
                        rep = 11 + (int)gz_bits(&br, 7);
                    }
                    if (br.err || i + rep > total)
                        goto fail;
                    while (rep--)
                        lens[i++] = val;
                }
            }
            if (lens[256] == 0u || gz_huff_build(&lit_h, lens, hlit) < 0 ||
                gz_huff_build(&dist_h, lens + hlit, hdist) < 0)
                goto fail;
        }

        for (;;) {
            int sym = gz_huff_decode(&br, &lit_h);
            if (sym < 0)
                goto fail;
            if (sym < 256) {
                if (gz_out_reserve(&out, &cap, olen + 1u, max_out) < 0)
                    goto fail;
                out[olen++] = (uint8_t)sym;
            } else if (sym == 256) {
                break;
            } else {
                int li = sym - 257;
                if (li < 0 || li >= 29)
                    goto fail;
                size_t mlen = (size_t)LBASE[li] + (size_t)gz_bits(&br, LEXT[li]);
                int dsym = gz_huff_decode(&br, &dist_h);
                if (br.err || dsym < 0 || dsym >= 30)
                    goto fail;
                size_t dist = (size_t)DBASE[dsym] + (size_t)gz_bits(&br, DEXT[dsym]);
                if (br.err || dist == 0u || dist > olen)
                    goto fail;
                if (gz_out_reserve(&out, &cap, olen + mlen, max_out) < 0)
                    goto fail;
                for (size_t k = 0; k < mlen; k++) {
                    out[olen] = out[olen - dist];
                    olen++;
                }
            }
        }
    }

    gz_align(&br);
    if (br.pos + 8u > br.len)
        goto fail;
    uint32_t exp_crc = e64_le32(br.src + br.pos);
    uint32_t exp_isize = e64_le32(br.src + br.pos + 4u);
    if ((uint32_t)olen != exp_isize || e64_crc32(out, olen) != exp_crc)
        goto fail;

    *out_buf = out;
    *out_len = olen;
    return 0;
fail:
    free(out);
    return -1;
}

// --- Section 2: Filesystem, FDT/FIT Patching, 8349 Prep, and Release Fetch ---
static const char BD_OLD[13] = "bootdelay=-2", BD_NEW[13] = "bootdelay=03";
static const char MB_OLD[60] = "mtk_boot=run boot_rd_img;bootm ${loadaddr}#${loadcfg};reset",
                  MB_NEW[60] = "mtk_boot=fastboot usb 0;fastboot usb 0;                    ";

static const uint8_t *mem_find(const uint8_t *h, size_t hl, const void *n, size_t nl) {
    for (size_t i = 0; nl <= hl && i <= hl - nl; i++)
        if (!memcmp(h + i, n, nl))
            return h + i;
    return NULL;
}

static bool scan_crown_fpga_blob(const uint8_t *blob, size_t blen, const char *exp_sha,
                                 uint8_t out_fw[E64_CROWN_FPGA_FW_LEN]) {
    static const uint8_t LAT_HDR[10] = {0xff, 0x00, 'L', 'a', 't', 't', 'i', 'c', 'e', 0x00};
    static const uint8_t SYNC_W[4] = {0x7e, 0xaa, 0x99, 0x7e};
    static const uint8_t END_MK[3] = {0x01, 0x06, 0x00};
    for (size_t pos = 0; pos + E64_CROWN_FPGA_FW_LEN <= blen;) {
        const uint8_t *hit = mem_find(blob + pos, blen - pos, LAT_HDR, sizeof(LAT_HDR));
        if (!hit)
            return false;
        size_t at = (size_t)(hit - blob);
        if (at + E64_CROWN_FPGA_FW_LEN > blen)
            return false;
        const uint8_t *slice = blob + at;
        if (mem_find(slice, 0x80u, "Part: iCE40UL1K", 15u) &&
            mem_find(slice, 512u, SYNC_W, sizeof(SYNC_W)) &&
            mem_find(slice + E64_CROWN_FPGA_FW_LEN - 128u, 128u, END_MK, sizeof(END_MK))) {
            char sha[65];
            e64_sha256_hex(slice, E64_CROWN_FPGA_FW_LEN, sha);
            if (strcmp(sha, exp_sha) == 0) {
                memcpy(out_fw, slice, E64_CROWN_FPGA_FW_LEN);
                return true;
            }
        }
        pos = at + 1u;
    }
    return false;
}

static int e64_extract_crown_fpga(const uint8_t *boot_img, size_t boot_len, const char *exp_sha256,
                                  uint8_t out_fw[E64_CROWN_FPGA_FW_LEN], char *err, size_t cap) {
    const char *sha = (exp_sha256 && exp_sha256[0]) ? exp_sha256 : E64_CROWN_FPGA_FW_SHA256;
    if (!boot_img || boot_len < 2048u || memcmp(boot_img, ANDROID_BOOT_MAGIC, 8u) != 0)
        return e64_err(err, cap, "boot.orig.img is not an Android boot image");
    uint32_t ksize = e64_le32(boot_img + 0x08u);
    uint32_t psize = e64_le32(boot_img + 0x24u);
    if (psize < 2048u || psize > 16384u || (psize & (psize - 1u)) != 0u || ksize == 0u ||
        (uint64_t)psize + (uint64_t)ksize > (uint64_t)boot_len)
        return e64_err(err, cap, "invalid kernel/page size in boot.orig.img");

    const uint8_t *kern = boot_img + psize;
    size_t klen = (size_t)ksize;
    if (scan_crown_fpga_blob(kern, klen, sha, out_fw))
        return 0;

    static const uint8_t GZ_MAGIC[3] = {0x1f, 0x8b, 0x08};
    for (size_t pos = 0; pos + 18u <= klen;) {
        const uint8_t *gh = mem_find(kern + pos, klen - pos, GZ_MAGIC, sizeof(GZ_MAGIC));
        if (!gh)
            break;
        size_t idx = (size_t)(gh - kern);
        uint8_t *dec = NULL;
        size_t dec_len = 0;
        if (e64_gzip_decompress(kern + idx, klen - idx, &dec, &dec_len, E64_GZIP_MAX_OUT) == 0) {
            bool ok = (dec_len >= E64_CROWN_FPGA_FW_LEN &&
                       scan_crown_fpga_blob(dec, dec_len, sha, out_fw));
            free(dec);
            if (ok)
                return 0;
        }
        pos = idx + 1u;
    }
    return e64_err(err, cap, "iCE40UL1K FPGA bitstream (%s) not found or SHA-256 mismatch",
                   E64_CROWN_FPGA_FW_NAME);
}

static uint16_t e64_bl2_checksum16(const uint8_t *d, size_t n) {
    uint16_t a = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        a ^= (uint16_t)(d[i] | ((uint16_t)d[i + 1] << 8));
    return (n & 1) ? (uint16_t)(a ^ d[n - 1]) : a;
}

static int e64_mkdirs(const char *path) {
    char t[1024];
    if (snprintf(t, sizeof(t), "%s", path) >= (int)sizeof(t))
        return -1;
    for (char *p = t + 1; *p; p++)
        if (*p == '/' || *p == '\\') {
            char c = *p;
            *p = '\0';
            MKDIR(t);
            *p = c;
        }
    return (MKDIR(t) == 0 || errno == EEXIST) ? 0 : -1;
}

static uint8_t *e64_read_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    long sz = (fseek(f, 0, SEEK_END) == 0) ? ftell(f) : -1;
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *b = (uint8_t *)malloc((size_t)sz + 1u);
    if (!b || (sz > 0 && fread(b, 1, (size_t)sz, f) != (size_t)sz)) {
        free(b);
        fclose(f);
        return NULL;
    }
    b[sz] = '\0';
    fclose(f);
    *len_out = (size_t)sz;
    return b;
}

static int e64_atomic_write(const char *path, const uint8_t *data, size_t len, char *err,
                            size_t cap) {
    char dir[1024], tmp[1040];
    if (snprintf(dir, sizeof(dir), "%s", path) >= (int)sizeof(dir))
        return e64_err(err, cap, "path too long");
    char *sl = strrchr(dir, '/'), *bs = strrchr(dir, '\\');
    if (bs && (!sl || bs > sl))
        sl = bs;
    if (sl) {
        *sl = '\0';
        e64_mkdirs(dir);
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return e64_err(err, cap, "cannot create %s", tmp);
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        remove(tmp);
        return e64_err(err, cap, "write failed: %s", tmp);
    }
    fflush(f);
#ifdef _WIN32
    _commit(_fileno(f));
    fclose(f);
    remove(path);
#else
    fsync(fileno(f));
    fclose(f);
#endif
    return rename(tmp, path) == 0 ? 0 : (remove(tmp), e64_err(err, cap, "rename failed: %s", path));
}

static int e64_run_argv(const char *const *argv) {
#ifdef _WIN32
    return (int)_spawnvp(_P_WAIT, argv[0], argv);
#else
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execvp(argv[0], (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    return (r > 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
#endif
}

static int curl_dl(const char *url, const char *out, const char *rng) {
    const char *a[12] = {"curl", "-fsSL", "--connect-timeout", "15"};
    int i = 4;
    if (rng) {
        a[i++] = "-r";
        a[i++] = rng;
    }
    a[i++] = "-o";
    a[i++] = out;
    a[i++] = url;
    a[i] = NULL;
    return e64_run_argv(a);
}

static int e64_fetch_release_file(const char *ws_dir, const char *fn, uint8_t **out, size_t *len,
                                  char *err, size_t cap) {
    char rdir[1024], sp[1056], gp[1056], fp[1056], tmp[1072], url[1024], exp[65] = "", act[65];
    snprintf(rdir, sizeof(rdir), "%s/releases", (ws_dir && *ws_dir) ? ws_dir : ".");
    if (e64_mkdirs(rdir) < 0)
        return e64_err(err, cap, "cannot create directory %s", rdir);
    snprintf(sp, sizeof(sp), "%s/SHA256SUMS", rdir);
    snprintf(gp, sizeof(gp), "%s/SHA256SUMS.sig", rdir);
    snprintf(url, sizeof(url), "%s/SHA256SUMS", E64_RELEASE_URL);
    int d1 = curl_dl(url, sp, NULL);
    snprintf(url, sizeof(url), "%s/SHA256SUMS.sig", E64_RELEASE_URL);
    int d2 = curl_dl(url, gp, NULL);
    size_t sl = 0, gl = 0, fl = 0;
    uint8_t *sums = e64_read_file(sp, &sl), *sig = e64_read_file(gp, &gl);
    if (!sums || !sig) {
        free(sums);
        free(sig);
        return e64_err(err, cap, "failed to download release manifest (%d/%d) into %s", d1, d2,
                       rdir);
    }
    bool vok = e64_rsa4096_verify_sha256(sums, sl, sig, gl);
    free(sig);
    if (!vok) {
        free(sums);
        return e64_err(err, cap, "release manifest verification failed");
    }
    char *sv = NULL;
    for (char *ln = strtok_r((char *)sums, "\r\n", &sv); ln; ln = strtok_r(NULL, "\r\n", &sv)) {
        char h[65], nm[256];
        if (sscanf(ln, " %64s %255s", h, nm) == 2 && h[0] != '#' &&
            !strcmp(nm[0] == '*' ? nm + 1 : nm, fn) && strlen(h) == 64) {
            memcpy(exp, h, 65);
            break;
        }
    }
    free(sums);
    if (!exp[0])
        return e64_err(err, cap, "'%s' not in release manifest", fn);
    snprintf(fp, sizeof(fp), "%s/%s", rdir, fn);
    uint8_t *fd = e64_read_file(fp, &fl);
    if (fd) {
        e64_sha256_hex(fd, fl, act);
        if (!strcmp(act, exp)) {
            *out = fd;
            *len = fl;
            return 0;
        }
        free(fd);
    }
    snprintf(tmp, sizeof(tmp), "%s.dl", fp);
    snprintf(url, sizeof(url), "%s/%s", E64_RELEASE_URL, fn);
    if (curl_dl(url, tmp, NULL) != 0) {
        remove(tmp);
        return e64_err(err, cap, "download failed: %s", url);
    }
    fd = e64_read_file(tmp, &fl);
    remove(tmp);
    if (!fd)
        return e64_err(err, cap, "cannot read %s", fn);
    e64_sha256_hex(fd, fl, act);
    if (strcmp(act, exp) != 0) {
        free(fd);
        return e64_err(err, cap, "checksum mismatch for %s", fn);
    }
    if (e64_atomic_write(fp, fd, fl, err, cap) < 0) {
        free(fd);
        return -1;
    }
    *out = fd;
    *len = fl;
    return 0;
}

static int e64_check_uboot(const uint8_t *img, size_t len, const e64_board_t *b, bool *unl_out,
                           int *bcls_out, char *err, size_t cap) {
    if (len != E64_UBOOT_SIZE || memcmp(img, FIT_MAGIC, 4) ||
        !mem_find(img, len, "/images/archive/kernel-1", 24))
        return e64_err(err, cap, "uboot_a is not a valid shadowed FIT");
    uint8_t ph[32];
    e64_sha256(img + E64_PAYLOAD_OFF, b->payload_len, ph);
    if (memcmp(ph, img + b->hash_off, 32))
        return e64_err(err, cap, "uboot_a payload hash mismatch");
    const uint8_t *ub = img + E64_PAYLOAD_OFF + E64_UNLOCK_POFF, *b0 = img + b->branch_offs[0],
                  *b1 = img + b->branch_offs[1];
    bool unl = !memcmp(ub, UNLOCK_NEW, 8);
    if (!unl && memcmp(ub, b->unlock_old, 8))
        return e64_err(err, cap, "unexpected unlock instruction");
    int bcls = (!memcmp(b0, SA0, 4) && !memcmp(b1, SA1, 4))                                    ? 0
               : (!memcmp(b0, SB0, 4) && !memcmp(b1, SB1, 4))                                  ? 1
               : (!strcmp(b->name, "cannoli") && !memcmp(b0, SB0, 4) && !memcmp(b1, ONLY1, 4)) ? 2
                                                                                               : -1;
    if (bcls < 0)
        return e64_err(err, cap, "unrecognized slot branches");
    const uint8_t *bd = img + E64_PAYLOAD_OFF + b->bootdelay_poff,
                  *mb = img + E64_PAYLOAD_OFF + b->mtk_boot_poff;
    if ((memcmp(bd, BD_OLD, 13) && memcmp(bd, BD_NEW, 13)) ||
        (memcmp(mb, MB_OLD, 60) && memcmp(mb, MB_NEW, 60)))
        return e64_err(err, cap, "unexpected bootloader environment");
    if (unl_out)
        *unl_out = unl;
    if (bcls_out)
        *bcls_out = bcls;
    return 0;
}

static int e64_canonicalize_uboot(const uint8_t *in, size_t len, const e64_board_t *b,
                                  uint8_t *nand, uint8_t *ram, char *err, size_t cap) {
    int bcls = 0;
    if (e64_check_uboot(in, len, b, NULL, &bcls, err, cap) < 0)
        return -1;
    memcpy(nand, in, E64_UBOOT_SIZE);
    if (bcls == 2) {
        static const struct {
            uint32_t off;
            uint8_t o4[4], n4[4];
        } REV[6] = {{874132, {0x00, 0x04, 0x00, 0x35}, {0x60, 0x05, 0x00, 0x35}},
                    {874140, {0xc0, 0x03, 0x00, 0xb4}, {0x20, 0x05, 0x00, 0xb4}},
                    {874160, {0x20, 0x03, 0x00, 0x35}, {0x80, 0x04, 0x00, 0x35}},
                    {874208, {0xa0, 0x01, 0x00, 0x35}, {0x00, 0x03, 0x00, 0x35}},
                    {874240, {0xa1, 0x00, 0x00, 0x54}, {0x01, 0x02, 0x00, 0x54}},
                    {874256, {0x1f, 0x20, 0x03, 0xd5}, {0x81, 0x01, 0x00, 0x54}}};
        for (int i = 0; i < 6; i++) {
            if (!memcmp(nand + REV[i].off, REV[i].o4, 4))
                memcpy(nand + REV[i].off, REV[i].n4, 4);
            else if (memcmp(nand + REV[i].off, REV[i].n4, 4))
                return e64_err(err, cap, "revert mismatch");
        }
    } else if (bcls == 1) {
        memcpy(nand + b->branch_offs[0], SA0, 4);
        memcpy(nand + b->branch_offs[1], SA1, 4);
    }
    memcpy(nand + E64_PAYLOAD_OFF + b->bootdelay_poff, BD_OLD, 13);
    memcpy(nand + E64_PAYLOAD_OFF + b->mtk_boot_poff, MB_OLD, 60);
    memcpy(nand + E64_PAYLOAD_OFF + E64_UNLOCK_POFF, UNLOCK_NEW, 8);
    e64_sha256(nand + E64_PAYLOAD_OFF, b->payload_len, nand + b->hash_off);
    if (e64_check_uboot(nand, E64_UBOOT_SIZE, b, NULL, NULL, err, cap) < 0)
        return -1;
    memcpy(ram, nand, E64_UBOOT_SIZE);
    memcpy(ram + E64_PAYLOAD_OFF + b->mtk_boot_poff, MB_NEW, 60);
    e64_sha256(ram + E64_PAYLOAD_OFF, b->payload_len, ram + b->hash_off);
    return e64_check_uboot(ram, E64_UBOOT_SIZE, b, NULL, NULL, err, cap);
}

typedef struct {
    uint32_t total, off_s, off_str, off_rsv, ver, lver, cpuid, sz_str, sz_s;
} fdt_hdr_t;

static int fdt_hdr(const uint8_t *b, size_t len, fdt_hdr_t *h) {
    if (len < 40 || memcmp(b, FIT_MAGIC, 4))
        return -1;
    h->total = be32(b + 4);
    h->off_s = be32(b + 8);
    h->off_str = be32(b + 12);
    h->off_rsv = be32(b + 16);
    h->ver = be32(b + 20);
    h->lver = be32(b + 24);
    h->cpuid = be32(b + 28);
    h->sz_str = be32(b + 32);
    h->sz_s = be32(b + 36);
    return (h->total < 40 || h->total > len || h->off_s < 40 || h->off_rsv < 40 ||
            h->off_rsv > h->off_s || (uint64_t)h->off_s + h->sz_s > h->total ||
            (uint64_t)h->off_str + h->sz_str > h->total)
               ? -1
               : 0;
}

static int fdt_find(const uint8_t *b, size_t len, const char *wpath, const char *wprop, size_t *vo,
                    size_t *vl, size_t *ts, size_t *te) {
    fdt_hdr_t h;
    if (fdt_hdr(b, len, &h) < 0)
        return -1;
    const uint8_t *st = b + h.off_str;
    char path[512] = "";
    size_t doff[32], ns[32], d = 0, pos = h.off_s, end = h.off_s + h.sz_s;
    while (pos + 4 <= end) {
        size_t t0 = pos;
        uint32_t tag = be32(b + pos);
        pos += 4;
        if (tag == 1) {
            const uint8_t *nul = (const uint8_t *)memchr(b + pos, 0, end - pos);
            if (!nul || d >= 32)
                return -1;
            doff[d] = strlen(path);
            ns[d] = t0;
            if (d)
                snprintf(path + doff[d], sizeof(path) - doff[d], "/%.*s", (int)(nul - (b + pos)),
                         (const char *)(b + pos));
            else
                path[0] = '\0';
            d++;
            pos = ((size_t)(nul - b) + 4u) & ~3u;
        } else if (tag == 2) {
            if (!d)
                return -1;
            if (!wprop && !strcmp(d == 1 ? "/" : path, wpath)) {
                *ts = ns[d - 1];
                *te = pos;
                return 0;
            }
            path[doff[--d]] = '\0';
        } else if (tag == 3) {
            if (pos + 8 > end || !d)
                return -1;
            uint32_t pl = be32(b + pos), no = be32(b + pos + 4);
            pos += 8;
            size_t tend = (pos + pl + 3u) & ~3u;
            if (no >= h.sz_str || pos + pl > end || !memchr(st + no, 0, h.sz_str - no))
                return -1;
            if (wprop && !strcmp(d == 1 ? "/" : path, wpath) &&
                !strcmp((const char *)(st + no), wprop)) {
                if (vo)
                    *vo = pos;
                if (vl)
                    *vl = pl;
                if (ts)
                    *ts = t0;
                if (te)
                    *te = tend;
                return 0;
            }
            pos = tend;
        } else if (tag == 9)
            break;
        else if (tag != 4)
            return -1;
    }
    return -1;
}

typedef struct {
    uint8_t *sb, *stb;
    size_t sl, stl;
} fdt_out_t;

static void f_u32(fdt_out_t *o, uint32_t v) {
    put_be32(o->sb + o->sl, v);
    o->sl += 4;
}

static void f_beg(fdt_out_t *o, const char *nm) {
    f_u32(o, 1);
    size_t l = strlen(nm) + 1u;
    memcpy(o->sb + o->sl, nm, l);
    o->sl = (o->sl + l + 3u) & ~3u;
}

static void f_prp(fdt_out_t *o, const char *nm, const void *v, size_t l) {
    size_t nl = strlen(nm) + 1u, p = 0;
    while (p < o->stl && strcmp((const char *)(o->stb + p), nm))
        p += strlen((const char *)(o->stb + p)) + 1u;
    if (p == o->stl) {
        memcpy(o->stb + p, nm, nl);
        o->stl += nl;
    }
    f_u32(o, 3);
    f_u32(o, (uint32_t)l);
    f_u32(o, (uint32_t)p);
    if (l)
        memcpy(o->sb + o->sl, v, l);
    o->sl = (o->sl + l + 3u) & ~3u;
}

static void flush_i2c(fdt_out_t *o, const bool sn[4], const uint8_t ph[4], const uint8_t ck[4],
                      bool *dn) {
    if (*dn)
        return;
    if (!sn[0])
        f_prp(o, "status", "okay", 5);
    if (!sn[1])
        f_prp(o, "pinctrl-names", "default", 8);
    if (!sn[2])
        f_prp(o, "pinctrl-0", ph, 4);
    if (!sn[3])
        f_prp(o, "clock-frequency", ck, 4);
    *dn = true;
}

static int patch_uboot_dtb(const uint8_t *dtb, size_t dlen, const e64_board_t *b, uint8_t *out) {
    fdt_hdr_t h;
    size_t i2c_s = 0, i2c_e = 0, p_end = 0, p_dep = 0, d = 0, pos, end;
    uint32_t max_ph = 0;
    if (fdt_hdr(dtb, dlen, &h) < 0 ||
        fdt_find(dtb, h.total, b->i2c_node, NULL, NULL, NULL, &i2c_s, &i2c_e) < 0)
        return -1;
    const uint8_t *st = dtb + h.off_str;
    for (pos = h.off_s, end = h.off_s + h.sz_s; pos + 4 <= end;) {
        size_t t0 = pos;
        uint32_t tag = be32(dtb + pos);
        pos += 4;
        if (tag == 1) {
            const uint8_t *nul = (const uint8_t *)memchr(dtb + pos, 0, end - pos);
            if (!nul)
                return -1;
            const char *nm = (const char *)(dtb + pos);
            if (!p_end && !p_dep && !strncmp(nm, "pinctrl", 7))
                p_dep = d + 1;
            d++;
            pos = ((size_t)(nul - dtb) + 4u) & ~3u;
        } else if (tag == 2) {
            if (!d)
                return -1;
            if (p_dep == d && !p_end)
                p_end = t0;
            d--;
        } else if (tag == 3) {
            if (pos + 8 > end)
                return -1;
            uint32_t pl = be32(dtb + pos), no = be32(dtb + pos + 4);
            pos += 8;
            if (no >= h.sz_str || pos + pl > end || !memchr(st + no, 0, h.sz_str - no))
                return -1;
            const char *pn = (const char *)(st + no);
            if ((!strcmp(pn, "phandle") || !strcmp(pn, "linux,phandle")) && pl == 4 &&
                be32(dtb + pos) > max_ph)
                max_ph = be32(dtb + pos);
            if (!p_end && !p_dep && !strcmp(pn, "compatible") &&
                mem_find(dtb + pos, pl, "pinctrl", 7))
                p_dep = d;
            pos = (pos + pl + 3u) & ~3u;
        } else if (tag == 9)
            break;
        else if (tag != 4)
            return -1;
    }
    if (!p_end || d)
        return -1;
    uint8_t ph[4], ck[4];
    put_be32(ph, max_ph + 1u);
    put_be32(ck, 100000u);
    fdt_out_t o = {(uint8_t *)calloc(1, h.total + 4096u), (uint8_t *)calloc(1, h.total + 4096u), 0,
                   0};
    if (!o.sb || !o.stb) {
        free(o.sb);
        free(o.stb);
        return -1;
    }
    bool sn[4] = {0}, in_i2c = false, dn = false;
    size_t i2c_d = 0;
    for (pos = h.off_s, d = 0; pos + 4 <= end;) {
        size_t t0 = pos;
        uint32_t tag = be32(dtb + pos);
        pos += 4;
        if (tag == 1) {
            if (in_i2c && d == i2c_d)
                flush_i2c(&o, sn, ph, ck, &dn);
            const char *nm = (const char *)(dtb + pos);
            f_beg(&o, nm);
            d++;
            if (t0 == i2c_s) {
                in_i2c = true;
                i2c_d = d;
            }
            pos = (pos + strlen(nm) + 4u) & ~3u;
        } else if (tag == 2) {
            if (t0 == p_end) {
                f_beg(&o, b->pinctrl_sub);
                f_prp(&o, "phandle", ph, 4);
                f_prp(&o, "linux,phandle", ph, 4);
                f_beg(&o, "mux");
                f_prp(&o, "groups", b->i2c_group, strlen(b->i2c_group) + 1u);
                f_prp(&o, "function", "i2c", 4);
                f_prp(&o, "pins", b->i2c_pins, b->i2c_pins_len);
                f_u32(&o, 2);
                f_u32(&o, 2);
            }
            if (in_i2c && d == i2c_d) {
                flush_i2c(&o, sn, ph, ck, &dn);
                in_i2c = false;
            }
            f_u32(&o, 2);
            d--;
        } else if (tag == 3) {
            uint32_t pl = be32(dtb + pos), no = be32(dtb + pos + 4);
            pos += 8;
            const char *pn = (const char *)(st + no);
            const void *pv = dtb + pos;
            size_t vl = pl;
            if (in_i2c && d == i2c_d) {
                if (!strcmp(pn, "status")) {
                    pv = "okay";
                    vl = 5;
                    sn[0] = true;
                } else if (!strcmp(pn, "pinctrl-names")) {
                    pv = "default";
                    vl = 8;
                    sn[1] = true;
                } else if (!strcmp(pn, "pinctrl-0")) {
                    pv = ph;
                    vl = 4;
                    sn[2] = true;
                } else if (!strcmp(pn, "clock-frequency")) {
                    pv = ck;
                    vl = 4;
                    sn[3] = true;
                }
            }
            f_prp(&o, pn, pv, vl);
            pos = (pos + pl + 3u) & ~3u;
        } else if (tag == 9)
            break;
    }
    f_u32(&o, 9);
    size_t ro = h.off_rsv > 40u ? h.off_rsv : 40u, rl = h.off_s - h.off_rsv,
           ns = ro + (rl ? rl : 16u), nstr = ns + o.sl;
    int rc = (nstr + o.stl <= h.total) ? 0 : -1;
    if (rc == 0) {
        memset(out, 0, h.total);
        memcpy(out, FIT_MAGIC, 4);
        put_be32(out + 4, h.total);
        put_be32(out + 8, (uint32_t)ns);
        put_be32(out + 12, (uint32_t)nstr);
        put_be32(out + 16, (uint32_t)ro);
        put_be32(out + 20, h.ver);
        put_be32(out + 24, h.lver);
        put_be32(out + 28, h.cpuid);
        put_be32(out + 32, (uint32_t)o.stl);
        put_be32(out + 36, (uint32_t)o.sl);
        if (rl)
            memcpy(out + ro, dtb + h.off_rsv, rl);
        memcpy(out + ns, o.sb, o.sl);
        memcpy(out + nstr, o.stb, o.stl);
    }
    free(o.sb);
    free(o.stb);
    return rc;
}

static int e64_prepare_uboot_from_stock(const uint8_t *stock, size_t slen, const e64_board_t *b,
                                        uint8_t *nand, uint8_t *ram, char *err, size_t cap) {
    fdt_hdr_t sh;
    size_t k_s, k_e, d_vo, d_vl, d_ts, d_te, h_vo, h_vl, hn_vo, hn_vl, hn_ts, hn_te;
    if (fdt_hdr(stock, slen, &sh) < 0 ||
        fdt_find(stock, slen, "/images/kernel-1", NULL, NULL, NULL, &k_s, &k_e) < 0 ||
        fdt_find(stock, slen, "/images/kernel-1", "data", &d_vo, &d_vl, &d_ts, &d_te) < 0 ||
        fdt_find(stock, slen, "/images/kernel-1/hash-1", "value", &h_vo, &h_vl, NULL, NULL) < 0 ||
        fdt_find(stock, slen, "/configurations/conf-1/signature-1", "hashed-nodes", &hn_vo, &hn_vl,
                 &hn_ts, &hn_te) < 0 ||
        d_vl != b->payload_len || h_vl != 32 || k_e > hn_ts)
        return e64_err(err, cap, "invalid stock FIT layout");
    char psha[65];
    e64_sha256_hex(stock + d_vo, d_vl, psha);
    if (strcmp(psha, b->stock_payload_sha256))
        return e64_err(err, cap, "stock payload checksum mismatch");
    uint8_t *pay = (uint8_t *)malloc(b->payload_len), *shd = (uint8_t *)calloc(1, E64_UBOOT_SIZE);
    if (!pay || !shd) {
        free(pay);
        free(shd);
        return e64_err(err, cap, "OOM");
    }
    memcpy(pay, stock + d_vo, b->payload_len);
    if (memcmp(pay + b->hook_call_off, b->hook_call_old, 4)) {
        free(pay);
        free(shd);
        return e64_err(err, cap, "unexpected hook call");
    }
    memcpy(pay + b->hook_call_off, b->hook_call_new, 4);
    memset(pay + b->hook_off, 0, b->hook_slot_len);
    if (e64_hex_decode(b->hook_blob_hex, pay + b->hook_off, b->hook_slot_len) < 0) {
        free(pay);
        free(shd);
        return e64_err(err, cap, "invalid hook blob");
    }
    bool dok = false;
    for (size_t off = 900000; off + 40 <= b->payload_len && !dok; off++)
        if (!memcmp(pay + off, FIT_MAGIC, 4)) {
            uint32_t dt = be32(pay + off + 4);
            uint8_t *pd = (dt >= 40 && off + dt <= b->payload_len) ? (uint8_t *)malloc(dt) : NULL;
            if (pd && patch_uboot_dtb(pay + off, dt, b, pd) == 0) {
                memcpy(pay + off, pd, dt);
                dok = true;
            }
            free(pd);
        }
    if (!dok) {
        free(pay);
        free(shd);
        return e64_err(err, cap, "embedded U-Boot DTB patch failed");
    }
    uint8_t rep[512], hn_raw[540] = {0};
    size_t rl = 0;
    for (size_t i = 0; i < hn_vl;) {
        if (i + 16 <= hn_vl && !memcmp(stock + hn_vo + i, "/images/kernel-1", 16)) {
            if (rl + 24 > sizeof(rep)) {
                free(pay);
                free(shd);
                return e64_err(err, cap, "hashed-nodes overflow");
            }
            memcpy(rep + rl, "/images/archive/kernel-1", 24);
            rl += 24;
            i += 16;
        } else {
            if (rl + 1 > sizeof(rep)) {
                free(pay);
                free(shd);
                return e64_err(err, cap, "hashed-nodes overflow");
            }
            rep[rl++] = stock[hn_vo + i++];
        }
    }
    size_t hrl = (12u + rl + 3u) & ~3u, w = k_e, send = sh.off_s + sh.sz_s;
    size_t final_len = k_e + 12u + (d_ts - k_s) + (k_e - d_te) + 8u + (hn_ts - k_e) + hrl +
                       (send - hn_te) + (sh.total - sh.off_str);
    if (d_ts < k_s || d_te > k_e || hn_te > send || ((final_len + 4095u) & ~4095u) > E64_UBOOT_SIZE) {
        free(pay);
        free(shd);
        return e64_err(err, cap, "shadowed FIT exceeds slot");
    }
    put_be32(hn_raw, 3);
    put_be32(hn_raw + 4, (uint32_t)rl);
    memcpy(hn_raw + 8, stock + hn_ts + 8, 4);
    memcpy(hn_raw + 12, rep, rl);
    memcpy(shd, stock, k_e);
    memcpy(shd + d_vo, pay, b->payload_len);
    e64_sha256(pay, b->payload_len, shd + h_vo);
    free(pay);
    put_be32(shd + w, 1);
    memcpy(shd + w + 4, "archive\0", 8);
    w += 12;
    memcpy(shd + w, stock + k_s, d_ts - k_s);
    w += d_ts - k_s;
    memcpy(shd + w, stock + d_te, k_e - d_te);
    w += k_e - d_te;
    put_be32(shd + w, 4);
    put_be32(shd + w + 4, 2);
    w += 8;
    memcpy(shd + w, stock + k_e, hn_ts - k_e);
    w += hn_ts - k_e;
    memcpy(shd + w, hn_raw, hrl);
    w += hrl;
    memcpy(shd + w, stock + hn_te, send - hn_te);
    w += send - hn_te;
    size_t nsz = w - sh.off_s;
    int64_t shf = (int64_t)nsz - (int64_t)sh.sz_s;
    memcpy(shd + w, stock + sh.off_str, sh.total - sh.off_str);
    w += sh.total - sh.off_str;
    put_be32(shd + 4, (uint32_t)((int64_t)sh.total + shf));
    put_be32(shd + 12, (uint32_t)((int64_t)sh.off_str + shf));
    put_be32(shd + 36, (uint32_t)nsz);
    size_t al = (w + 4095u) & ~4095u;
    if (al > E64_UBOOT_SIZE) {
        free(shd);
        return e64_err(err, cap, "shadowed FIT exceeds slot");
    }
    memset(shd + al, 0xff, E64_UBOOT_SIZE - al);
    int rc = e64_canonicalize_uboot(shd, E64_UBOOT_SIZE, b, nand, ram, err, cap);
    free(shd);
    if (rc < 0)
        return -1;
    char nh[65], rh[65];
    e64_sha256_hex(nand, E64_UBOOT_SIZE, nh);
    e64_sha256_hex(ram, E64_UBOOT_SIZE, rh);
    return (!strcmp(nh, b->nand_uboot_sha256) && !strcmp(rh, b->ram_uboot_sha256))
               ? 0
               : e64_err(err, cap, "output digest mismatch");
}

static int e64_validate_boot_fit(const uint8_t *fit, size_t len, const e64_board_t *b,
                                 bool inst_mode, bool allow_install_flag, uint8_t *ram_fit,
                                 char *err, size_t cap) {
    size_t doff, dlen, hoff = 0, hlen = 0, coff, clen, ioff = 0, ilen = 0;
    if (len < 40 || memcmp(fit, FIT_MAGIC, 4) || len > E64_BOOT_LIMIT ||
        fdt_find(fit, len, "/images/fdt-1", "data", &doff, &dlen, NULL, NULL) < 0)
        return e64_err(err, cap, "invalid boot FIT");
    bool h_ok =
        (fdt_find(fit, len, "/images/fdt-1/hash-1", "value", &hoff, &hlen, NULL, NULL) == 0);
    if (h_ok && hlen == 32) {
        uint8_t d[32];
        e64_sha256(fit + doff, dlen, d);
        if (memcmp(d, fit + hoff, 32))
            return e64_err(err, cap, "boot FIT fdt-1 hash mismatch");
    }
    const uint8_t *dtb = fit + doff;
    if (fdt_find(dtb, dlen, "/", "compatible", &coff, &clen, NULL, NULL) < 0)
        return e64_err(err, cap, "boot DTB missing /compatible");
    bool cok = false;
    for (size_t i = 0; i < clen;) {
        const uint8_t *nul = (const uint8_t *)memchr(dtb + coff + i, 0, clen - i);
        size_t sl = nul ? (size_t)(nul - (dtb + coff + i)) : (clen - i);
        if (sl == strlen(b->compatible) && !memcmp(dtb + coff + i, b->compatible, sl))
            cok = true;
        i += sl + 1u;
    }
    if (!cok)
        return e64_err(err, cap, "boot FIT compatible != %s", b->compatible);
    bool has_im =
        (fdt_find(dtb, dlen, "/chosen", "echo64,install-mode", &ioff, &ilen, NULL, NULL) == 0 &&
         ilen == 4);
    if (!allow_install_flag && (!has_im || be32(dtb + ioff) != 0))
        return e64_err(err, cap, "NAND boot FIT must have echo64,install-mode = <0>");
    if (inst_mode) {
        if (!has_im || !h_ok || hlen != 32)
            return e64_err(err, cap, "boot FIT missing fdt-1/hash-1 or install-mode");
        memcpy(ram_fit, fit, len);
        put_be32(ram_fit + doff + ioff, 1u);
        e64_sha256(ram_fit + doff, dlen, ram_fit + hoff);
    }
    return 0;
}

static bool ci_prefix_eq(const char *s, const char *pfx) {
    for (; *pfx; s++, pfx++)
        if (tolower((unsigned char)*s) != tolower((unsigned char)*pfx))
            return false;
    return true;
}

static bool ci_str_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return false;
    return *a == '\0' && *b == '\0';
}

static int e64_validate_boot_android(const uint8_t *img, size_t len, const e64_board_t *b,
                                     bool inst_mode, bool allow_install_flag, uint8_t *ram_img,
                                     char *err, size_t cap) {
    e64_aboot_info_t hdr;
    if (!e64_aboot_parse_hdr(img, len, b->boot_limit, &hdr))
        return e64_err(err, cap, "invalid Android boot.img v0 header");
    size_t clen = strlen(hdr.cmdline);
    if (clen > E64_CROWN_CMDLINE_MAX)
        return e64_err(err, cap, "boot.img header cmdline (%zu chars) exceeds %s LK limit (%u)",
                       clen, b->name, E64_CROWN_CMDLINE_MAX);
    if (!allow_install_flag && strstr(hdr.cmdline, "echo64.install=1") != NULL)
        return e64_err(err, cap, "flash boot.img must not contain echo64.install=1");

    const uint8_t *kbuf = img + hdr.page_size;
    size_t klen = hdr.kernel_size;
    bool saw_dtb = false, compat_ok = false;
    for (size_t off = 0; off + 40u <= klen; off++) {
        if (kbuf[off] != FIT_MAGIC[0] || memcmp(kbuf + off, FIT_MAGIC, 4u) != 0)
            continue;
        fdt_hdr_t fh;
        size_t coff = 0, csz = 0;
        if (fdt_hdr(kbuf + off, klen - off, &fh) < 0)
            continue;
        if (fdt_find(kbuf + off, fh.total, "/", "compatible", &coff, &csz, NULL, NULL) == 0) {
            saw_dtb = true;
            const uint8_t *dtb = kbuf + off;
            for (size_t i = 0; i < csz;) {
                const uint8_t *nul = (const uint8_t *)memchr(dtb + coff + i, 0, csz - i);
                size_t sl = nul ? (size_t)(nul - (dtb + coff + i)) : (csz - i);
                if (sl == strlen(b->compatible) && !memcmp(dtb + coff + i, b->compatible, sl))
                    compat_ok = true;
                i += sl + 1u;
            }
        }
        off += (size_t)fh.total - 1u;
    }
    if (saw_dtb && !compat_ok)
        return e64_err(err, cap, "boot.img DTB compatible != %s", b->compatible);
    if (!saw_dtb && !ci_str_eq(hdr.name, b->name))
        return e64_err(err, cap, "boot.img missing %s compatible DTB or board name", b->name);

    if (inst_mode) {
        char patched[512];
        int pn = clen > 0 ? snprintf(patched, sizeof(patched), "%s echo64.install=1", hdr.cmdline)
                          : snprintf(patched, sizeof(patched), "echo64.install=1");
        if (pn < 0 || (size_t)pn > E64_CROWN_CMDLINE_MAX || (size_t)pn >= sizeof(patched))
            return e64_err(err, cap,
                           "patched installer cmdline (%d chars) exceeds %s LK limit (%u)", pn,
                           b->name, E64_CROWN_CMDLINE_MAX);
        memcpy(ram_img, img, len);
        memset(ram_img + 0x40u, 0, 512u);
        memcpy(ram_img + 0x40u, patched, (size_t)pn);
    }
    return 0;
}

static int e64_validate_boot_image(const uint8_t *img, size_t len, const e64_board_t *b,
                                   bool inst_mode, bool allow_install_flag, uint8_t *ram_img,
                                   char *err, size_t cap) {
    return b->boot_fmt == E64_BOOT_ANDROID
               ? e64_validate_boot_android(img, len, b, inst_mode, allow_install_flag, ram_img, err,
                                           cap)
               : e64_validate_boot_fit(img, len, b, inst_mode, allow_install_flag, ram_img, err,
                                       cap);
}

static int decode_8349(const uint8_t *sp, uint64_t base, const e64_board_t *b, uint8_t **ubo,
                       size_t *ulo, uint8_t **teo, size_t *tlo, char *err, size_t cap) {
    uint8_t *ub = (uint8_t *)malloc(E64_UBOOT_SIZE + 65536u),
            *te = (uint8_t *)malloc(b->tee_size + 65536u);
    size_t ul = 0, tl = 0;
    char uh[65], th[65];
    if (!ub || !te ||
        e64_xz_decompress(sp + (b->uboot_xz_off - base), (size_t)b->uboot_xz_len, ub,
                          E64_UBOOT_SIZE + 65536u, &ul) < 0 ||
        e64_xz_decompress(sp + (b->tee_xz_off - base), (size_t)b->tee_xz_len, te,
                          b->tee_size + 65536u, &tl) < 0) {
        free(ub);
        free(te);
        return e64_err(err, cap, "8349 XZ decompression failed");
    }
    e64_sha256_hex(ub, ul, uh);
    e64_sha256_hex(te, tl, th);
    if (strcmp(uh, b->stock_uboot_sha256) || tl != b->tee_size || strcmp(th, b->tee_sha256)) {
        free(ub);
        free(te);
        return e64_err(err, cap, "8349 firmware checksum mismatch for %s", b->name);
    }
    *ubo = ub;
    *ulo = ul;
    *teo = te;
    *tlo = tl;
    return 0;
}

static int e64_extract_8349_file(const char *path, const e64_board_t *b, uint8_t **ub, size_t *ul,
                                 uint8_t **te, size_t *tl, char *err, size_t cap) {
    size_t slen = (size_t)(b->tee_xz_off + b->tee_xz_len - b->uboot_xz_off);
    FILE *f = fopen(path, "rb");
    if (!f)
        return e64_err(err, cap, "cannot open %s", path);
    uint8_t *sp = (uint8_t *)malloc(slen);
    bool ok = sp && fseek(f, (long)b->uboot_xz_off, SEEK_SET) == 0 && fread(sp, 1, slen, f) == slen;
    fclose(f);
    if (!ok) {
        free(sp);
        return e64_err(err, cap, "archive does not match 8349 %s", b->name);
    }
    int rc = decode_8349(sp, b->uboot_xz_off, b, ub, ul, te, tl, err, cap);
    free(sp);
    return rc;
}

static int e64_prep_board_firmware(const char *ws_dir, const e64_board_t *b, char *err,
                                   size_t cap) {
    char sdir[1024], bdir[1024], lbin[1100], stmp[1100], rng[96], pn[1100], pr[1100], pt[1100];
    snprintf(sdir, sizeof(sdir), "%s/firmware/stock", ws_dir);
    snprintf(bdir, sizeof(bdir), "%s/firmware/built/%s", ws_dir, b->name);
    e64_mkdirs(sdir);
    e64_mkdirs(bdir);
    snprintf(lbin, sizeof(lbin), "%s/%s", sdir, b->ota_filename);
    uint8_t *sub = NULL, *tee = NULL;
    size_t ul = 0, tl = 0;
    e64_stat_t st;
    uint64_t lo = b->uboot_xz_off, hi = b->tee_xz_off + b->tee_xz_len;
    if (E64_STAT(lbin, &st) == 0 && (uint64_t)st.st_size > hi) {
        fprintf(stderr, "[prep] Extracting local 8349 firmware for %s (%s)...\n", b->name,
                b->model);
        if (e64_extract_8349_file(lbin, b, &sub, &ul, &tee, &tl, err, cap) < 0)
            return -1;
    } else {
        fprintf(stderr, "[prep] Fetching %llu KiB slice of 8349 firmware for %s (%s)...\n",
                (unsigned long long)((hi - lo) / 1024u), b->name, b->model);
        snprintf(stmp, sizeof(stmp), "%s/slice.tmp", bdir);
        snprintf(rng, sizeof(rng), "%llu-%llu", (unsigned long long)lo,
                 (unsigned long long)(hi - 1u));
        if (curl_dl(b->ota_url, stmp, rng) != 0) {
            remove(stmp);
            return e64_err(err, cap, "HTTPS Range fetch failed");
        }
        size_t sl = 0;
        uint8_t *sb = e64_read_file(stmp, &sl);
        remove(stmp);
        if (!sb)
            return e64_err(err, cap, "cannot read slice");
        int drc = (sl == (size_t)(hi - lo))
                      ? decode_8349(sb, lo, b, &sub, &ul, &tee, &tl, err, cap)
                      : (!e64_atomic_write(lbin, sb, sl, err, cap)
                             ? e64_extract_8349_file(lbin, b, &sub, &ul, &tee, &tl, err, cap)
                             : -1);
        free(sb);
        if (drc < 0)
            return -1;
    }
    uint8_t *nand = (uint8_t *)malloc(E64_UBOOT_SIZE), *ram = (uint8_t *)malloc(E64_UBOOT_SIZE);
    int rc = (nand && ram) ? e64_prepare_uboot_from_stock(sub, ul, b, nand, ram, err, cap)
                           : e64_err(err, cap, "OOM");
    free(sub);
    if (rc == 0) {
        snprintf(pn, sizeof(pn), "%s/uboot_a.img", bdir);
        snprintf(pr, sizeof(pr), "%s/uboot-ram.img", bdir);
        snprintf(pt, sizeof(pt), "%s/tee1.img", bdir);
        rc = (!e64_atomic_write(pn, nand, E64_UBOOT_SIZE, err, cap) &&
              !e64_atomic_write(pr, ram, E64_UBOOT_SIZE, err, cap) &&
              !e64_atomic_write(pt, tee, tl, err, cap))
                 ? 0
                 : -1;
    }
    free(nand);
    free(ram);
    free(tee);
    if (rc == 0)
        fprintf(stderr, "[prep] Ready: %s/{uboot_a.img,uboot-ram.img,tee1.img} (verified).\n",
                bdir);
    return rc;
}

static int e64_load_built_firmware(const char *ws_dir, const e64_board_t *b, e64_mock_mode_t mock,
                                   uint8_t *nand, uint8_t *ram, uint8_t *tee, char *err,
                                   size_t cap) {
    for (int t = 0; t < 2; t++) {
        char p1[1100], p2[1100], p3[1100], lbin[1100], h1[65], h2[65], h3[65];
        size_t l1 = 0, l2 = 0, l3 = 0;
        e64_stat_t st;
        snprintf(p1, sizeof(p1), "%s/firmware/built/%s/uboot_a.img", ws_dir, b->name);
        snprintf(p2, sizeof(p2), "%s/firmware/built/%s/uboot-ram.img", ws_dir, b->name);
        snprintf(p3, sizeof(p3), "%s/firmware/built/%s/tee1.img", ws_dir, b->name);
        snprintf(lbin, sizeof(lbin), "%s/firmware/stock/%s", ws_dir, b->ota_filename);
        uint8_t *d1 = e64_read_file(p1, &l1), *d2 = e64_read_file(p2, &l2),
                *d3 = e64_read_file(p3, &l3);
        bool ok =
            d1 && d2 && d3 && l1 == E64_UBOOT_SIZE && l2 == E64_UBOOT_SIZE && l3 == b->tee_size;
        if (ok) {
            e64_sha256_hex(d1, l1, h1);
            e64_sha256_hex(d2, l2, h2);
            e64_sha256_hex(d3, l3, h3);
            ok = !strcmp(h1, b->nand_uboot_sha256) && !strcmp(h2, b->ram_uboot_sha256) &&
                 !strcmp(h3, b->tee_sha256);
        }
        if (ok) {
            if (nand)
                memcpy(nand, d1, l1);
            if (ram)
                memcpy(ram, d2, l2);
            if (tee)
                memcpy(tee, d3, l3);
        }
        free(d1);
        free(d2);
        free(d3);
        if (ok)
            return 0;
        if (mock != E64_MOCK_NONE && E64_STAT(lbin, &st) != 0) {
            if (nand) {
                memset(nand, 0, E64_UBOOT_SIZE);
                memcpy(nand, FIT_MAGIC, 4);
                memcpy(nand + 4, "MOCKNAND", 8);
            }
            if (ram) {
                memset(ram, 0, E64_UBOOT_SIZE);
                memcpy(ram, FIT_MAGIC, 4);
                memcpy(ram + 4, "MOCKRAM!", 8);
            }
            if (tee)
                memset(tee, 0x5a, b->tee_size);
            return 0;
        }
        if (t == 0 && e64_prep_board_firmware(ws_dir, b, err, cap) < 0)
            return -1;
    }
    return e64_err(err, cap, "firmware not prepared for %s", b->name);
}

// --- Section 3: Cross-Platform USB Serial (BL2 & Gadget) + Fastboot Bulk + Mock ---
typedef struct {
#ifdef __APPLE__
    IOUSBDeviceInterface187 **dev;
    IOUSBInterfaceInterface190 **intf;
    uint8_t pin, pout;
#elif defined(__linux__)
    int fd, ifn;
    uint8_t pin, pout;
#elif defined(_WIN32)
    HANDLE dh;
    WINUSB_INTERFACE_HANDLE uh, sh;
    UCHAR pin, pout;
#endif
} fb_t;

#ifndef _WIN32
static bool fb_parse_desc(const uint8_t *raw, size_t dl, int *ifn_out, int *ei_out, int *eo_out) {
    bool infb = false;
    int cif = -1, ci = -1, co = -1;
    for (size_t i = 0; i + 2 <= dl && raw[i] >= 2 && i + raw[i] <= dl; i += raw[i]) {
        if (raw[i + 1] == 4 && raw[i] >= 9) {
            infb = (raw[i + 5] == 0xff && raw[i + 6] == 0x42 && raw[i + 7] == 0x03);
            cif = raw[i + 2];
            ci = co = -1;
        } else if (raw[i + 1] == 5 && raw[i] >= 7 && infb && (raw[i + 3] & 3) == 2) {
            if (raw[i + 2] & 0x80)
                ci = raw[i + 2];
            else
                co = raw[i + 2];
            if (ci >= 0 && co >= 0) {
                if (ifn_out)
                    *ifn_out = cif;
                if (ei_out)
                    *ei_out = ci;
                if (eo_out)
                    *eo_out = co;
                return true;
            }
        }
    }
    return false;
}
#endif

#ifdef __APPLE__
static bool cf_int(io_registry_entry_t e, CFStringRef k, int *out) {
    CFTypeRef r = IORegistryEntryCreateCFProperty(e, k, kCFAllocatorDefault, 0);
    bool ok = r && CFGetTypeID(r) == CFNumberGetTypeID() &&
              CFNumberGetValue((CFNumberRef)r, kCFNumberIntType, out);
    if (r)
        CFRelease(r);
    return ok;
}

static bool cf_str(io_registry_entry_t e, CFStringRef k, char *out, size_t cap) {
    CFTypeRef r = IORegistryEntryCreateCFProperty(e, k, kCFAllocatorDefault, 0);
    bool ok = r && CFGetTypeID(r) == CFStringGetTypeID() &&
              CFStringGetCString((CFStringRef)r, out, (CFIndex)cap, kCFStringEncodingUTF8);
    if (r)
        CFRelease(r);
    return ok;
}

static int os_find_serial(uint16_t vid, uint16_t pid, char *out, size_t cap) {
    io_iterator_t it = 0;
    int cnt = 0;
    io_object_t svc;
    if (IOServiceGetMatchingServices(0, IOServiceMatching(kIOSerialBSDServiceValue), &it) !=
        KERN_SUCCESS)
        return 0;
    while ((svc = IOIteratorNext(it)) != 0) {
        io_registry_entry_t cur = svc, par = 0;
        IOObjectRetain(cur);
        bool hit = false;
        for (int d = 0, v = -1, p = -1; d < 8; d++) {
            if (cf_int(cur, CFSTR("idVendor"), &v) && cf_int(cur, CFSTR("idProduct"), &p)) {
                hit = (v == vid && p == pid);
                break;
            }
            if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &par) != KERN_SUCCESS)
                break;
            IOObjectRelease(cur);
            cur = par;
        }
        IOObjectRelease(cur);
        if (hit && cnt++ == 0)
            cf_str(svc, CFSTR(kIOCalloutDeviceKey), out, cap);
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);
    return cnt;
}

static bool mac_dev_has_fb_intf(io_service_t dev) {
    IOCFPlugInInterface **pl = NULL;
    IOUSBDeviceInterface187 **udi = NULL;
    SInt32 sc = 0;
    if (IOCreatePlugInInterfaceForService(dev, kIOUSBDeviceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &pl, &sc) != KERN_SUCCESS ||
        !pl)
        return false;
    (*pl)->QueryInterface(pl, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID187), (LPVOID *)&udi);
    (*pl)->Release(pl);
    if (!udi)
        return false;
    UInt8 ncfg = 0;
    bool has = false;
    if ((*udi)->GetNumberOfConfigurations(udi, &ncfg) == KERN_SUCCESS) {
        for (UInt8 ci = 0; ci < ncfg && !has; ci++) {
            IOUSBConfigurationDescriptorPtr cd = NULL;
            if ((*udi)->GetConfigurationDescriptorPtr(udi, ci, &cd) == KERN_SUCCESS && cd) {
                const uint8_t *cb = (const uint8_t *)cd;
                size_t wlen = (size_t)cb[2] | ((size_t)cb[3] << 8);
                if (wlen >= 9u && fb_parse_desc(cb, wlen, NULL, NULL, NULL))
                    has = true;
            }
        }
    }
    (*udi)->Release(udi);
    return has;
}

static int fb_open(uint16_t vid, uint16_t pid, fb_t *f, char ser[64]) {
    io_iterator_t it = 0, iit = 0;
    io_service_t hit = 0, s, uif;
    int cnt = 0;
    if (IOServiceGetMatchingServices(0, IOServiceMatching(kIOUSBDeviceClassName), &it) !=
        KERN_SUCCESS)
        return 0;
    while ((s = IOIteratorNext(it)) != 0) {
        int v = -1, p = -1;
        bool match = cf_int(s, CFSTR("idVendor"), &v) && cf_int(s, CFSTR("idProduct"), &p) &&
                     v == vid && (pid != 0 ? p == pid : mac_dev_has_fb_intf(s));
        if (match && cnt++ == 0)
            hit = s;
        else
            IOObjectRelease(s);
    }
    IOObjectRelease(it);
    if (cnt != 1) {
        if (hit)
            IOObjectRelease(hit);
        return cnt > 1 ? -2 : 0;
    }
    cf_str(hit, CFSTR("USB Serial Number"), ser, 64);
    IOCFPlugInInterface **pl = NULL, **ipl = NULL;
    SInt32 sc = 0;
    kern_return_t kr = IOCreatePlugInInterfaceForService(hit, kIOUSBDeviceUserClientTypeID,
                                                         kIOCFPlugInInterfaceID, &pl, &sc);
    IOObjectRelease(hit);
    if (kr != KERN_SUCCESS || !pl)
        return -1;
    (*pl)->QueryInterface(pl, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID187), (LPVOID *)&f->dev);
    (*pl)->Release(pl);
    if (!f->dev)
        return -1;
    bool dev_open = ((*f->dev)->USBDeviceOpen(f->dev) == KERN_SUCCESS);
    if (dev_open) {
        IOUSBConfigurationDescriptorPtr cd = NULL;
        if ((*f->dev)->GetConfigurationDescriptorPtr(f->dev, 0, &cd) == KERN_SUCCESS && cd)
            (*f->dev)->SetConfiguration(f->dev, cd->bConfigurationValue);
    }
    IOUSBFindInterfaceRequest req = {0xff, 0x42, 0x03, kIOUSBFindInterfaceDontCare};
    if ((*f->dev)->CreateInterfaceIterator(f->dev, &req, &iit) != KERN_SUCCESS) {
        if (dev_open)
            (*f->dev)->USBDeviceClose(f->dev);
        (*f->dev)->Release(f->dev);
        f->dev = NULL;
        return -1;
    }
    uif = IOIteratorNext(iit);
    IOObjectRelease(iit);
    if (!uif ||
        IOCreatePlugInInterfaceForService(uif, kIOUSBInterfaceUserClientTypeID,
                                          kIOCFPlugInInterfaceID, &ipl, &sc) != KERN_SUCCESS ||
        !ipl) {
        if (uif)
            IOObjectRelease(uif);
        if (dev_open)
            (*f->dev)->USBDeviceClose(f->dev);
        (*f->dev)->Release(f->dev);
        f->dev = NULL;
        return -1;
    }
    IOObjectRelease(uif);
    (*ipl)->QueryInterface(ipl, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID190),
                           (LPVOID *)&f->intf);
    (*ipl)->Release(ipl);
    if (!f->intf || (*f->intf)->USBInterfaceOpen(f->intf) != KERN_SUCCESS) {
        if (f->intf) {
            (*f->intf)->Release(f->intf);
            f->intf = NULL;
        }
        if (dev_open)
            (*f->dev)->USBDeviceClose(f->dev);
        (*f->dev)->Release(f->dev);
        f->dev = NULL;
        return -1;
    }
    UInt8 nep = 0;
    (*f->intf)->GetNumEndpoints(f->intf, &nep);
    for (UInt8 i = 1; i <= nep; i++) {
        UInt8 dir = 0, num = 0, tt = 0, iv = 0;
        UInt16 mps = 0;
        if ((*f->intf)->GetPipeProperties(f->intf, i, &dir, &num, &tt, &mps, &iv) == KERN_SUCCESS &&
            tt == kUSBBulk) {
            if (dir == kUSBIn)
                f->pin = i;
            else if (dir == kUSBOut)
                f->pout = i;
        }
    }
    if (!f->pin || !f->pout) {
        (*f->intf)->USBInterfaceClose(f->intf);
        (*f->intf)->Release(f->intf);
        f->intf = NULL;
        if (dev_open)
            (*f->dev)->USBDeviceClose(f->dev);
        (*f->dev)->Release(f->dev);
        f->dev = NULL;
        return -1;
    }
    return 1;
}

static void fb_close(fb_t *f) {
    if (f->intf) {
        (*f->intf)->USBInterfaceClose(f->intf);
        (*f->intf)->Release(f->intf);
    }
    if (f->dev) {
        (*f->dev)->USBDeviceClose(f->dev);
        (*f->dev)->Release(f->dev);
    }
}

static int fb_wr(fb_t *f, const void *b, size_t n) {
    return (*f->intf)->WritePipeTO(f->intf, f->pout, (void *)(uintptr_t)b, (UInt32)n, 15000,
                                   15000) == KERN_SUCCESS
               ? 0
               : -1;
}

static int fb_rd(fb_t *f, void *b, size_t c) {
    UInt32 s = (UInt32)c;
    return (*f->intf)->ReadPipeTO(f->intf, f->pin, b, &s, 15000, 15000) == KERN_SUCCESS ? (int)s
                                                                                        : -1;
}
#elif defined(__linux__)
static bool sys_num(const char *dir, const char *leaf, const char *fmt, unsigned *out) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, leaf);
    FILE *f = fopen(p, "r");
    if (!f)
        return false;
    bool ok = fscanf(f, fmt, out) == 1;
    fclose(f);
    return ok;
}

static int os_find_serial(uint16_t vid, uint16_t pid, char *out, size_t cap) {
    DIR *d = opendir("/sys/class/tty");
    if (!d)
        return 0;
    int cnt = 0;
    struct dirent *de;
    static const char *U[3] = {"..", "../..", "../../.."};
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "ttyACM", 6) && strncmp(de->d_name, "ttyUSB", 6))
            continue;
        for (int u = 0; u < 3; u++) {
            char dir[480];
            unsigned v = 0, p = 0;
            snprintf(dir, sizeof(dir), "/sys/class/tty/%s/device/%s", de->d_name, U[u]);
            if (sys_num(dir, "idVendor", "%x", &v) && sys_num(dir, "idProduct", "%x", &p)) {
                if (v == vid && p == pid && cnt++ == 0)
                    snprintf(out, cap, "/dev/%.240s", de->d_name);
                break;
            }
        }
    }
    closedir(d);
    return cnt;
}

static size_t sys_read_bin(const char *path, uint8_t *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    size_t got = 0;
    while (got < cap) {
        ssize_t n = read(fd, buf + got, cap - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    return got;
}

static int fb_open(uint16_t vid, uint16_t pid, fb_t *f, char ser[64]) {
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d)
        return 0;
    char node[128] = "";
    int cnt = 0, ifn = -1, ei = -1, eo = -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char dir[460], dp[512];
        unsigned v = 0, p = 0, bn = 0, dn = 0;
        snprintf(dir, sizeof(dir), "/sys/bus/usb/devices/%s", de->d_name);
        if (!sys_num(dir, "idVendor", "%x", &v) || !sys_num(dir, "idProduct", "%x", &p) ||
            v != vid || (pid != 0 && p != pid))
            continue;
        snprintf(dp, sizeof(dp), "%s/descriptors", dir);
        uint8_t raw[4096];
        size_t dl = sys_read_bin(dp, raw, sizeof(raw));
        int cif = -1, ci = -1, co = -1;
        if (dl < 18 || !fb_parse_desc(raw, dl, &cif, &ci, &co))
            continue;
        if (cnt++ == 0) {
            if (sys_num(dir, "busnum", "%u", &bn) && sys_num(dir, "devnum", "%u", &dn))
                snprintf(node, sizeof(node), "/dev/bus/usb/%03u/%03u", bn, dn);
            snprintf(dp, sizeof(dp), "%s/serial", dir);
            FILE *sf = fopen(dp, "r");
            if (sf) {
                if (fgets(ser, 64, sf))
                    ser[strcspn(ser, "\r\n")] = '\0';
                fclose(sf);
            }
            ifn = cif;
            ei = ci;
            eo = co;
        }
    }
    closedir(d);
    if (cnt != 1)
        return cnt > 1 ? -2 : 0;
    if ((f->fd = open(node, O_RDWR)) < 0)
        return (errno == EACCES || errno == EPERM) ? -3 : -1;
    f->ifn = ifn;
    f->pin = (uint8_t)ei;
    f->pout = (uint8_t)eo;
    struct usbdevfs_ioctl dis = {ifn, USBDEVFS_DISCONNECT, NULL};
    ioctl(f->fd, USBDEVFS_IOCTL, &dis);
    unsigned uif = (unsigned)ifn;
    if (ioctl(f->fd, USBDEVFS_CLAIMINTERFACE, &uif) < 0) {
        close(f->fd);
        return -1;
    }
    return 1;
}

static void fb_close(fb_t *f) {
    if (f->fd >= 0) {
        unsigned u = (unsigned)f->ifn;
        ioctl(f->fd, USBDEVFS_RELEASEINTERFACE, &u);
        close(f->fd);
    }
}

static int fb_wr(fb_t *f, const void *b, size_t n) {
    const uint8_t *p = (const uint8_t *)b;
    for (size_t o = 0; o < n;) {
        unsigned chunk = (unsigned)(n - o > 16384u ? 16384u : n - o);
        struct usbdevfs_bulktransfer t = {f->pout, chunk, 15000, (void *)(uintptr_t)(p + o)};
        int r;
        do {
            r = ioctl(f->fd, USBDEVFS_BULK, &t);
        } while (r < 0 && errno == EINTR);
        if (r <= 0)
            return -1;
        o += (size_t)r;
    }
    return 0;
}

static int fb_rd(fb_t *f, void *b, size_t c) {
    struct usbdevfs_bulktransfer t = {f->pin, (unsigned)(c > 16384u ? 16384u : c), 15000, b};
    int r;
    do {
        r = ioctl(f->fd, USBDEVFS_BULK, &t);
    } while (r < 0 && errno == EINTR);
    return r;
}
#elif defined(_WIN32)
static const GUID GUID_USB = {
    0xA5DCBF10u, 0x6530u, 0x11D2u, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}};
static bool ci_has(const char *h, const char *n) {
    for (size_t nl = strlen(n); *h; h++) {
        size_t i = 0;
        while (i < nl && tolower((unsigned char)h[i]) == tolower((unsigned char)n[i]))
            i++;
        if (i == nl)
            return true;
    }
    return false;
}

static int os_find_serial(uint16_t vid, uint16_t pid, char *out, size_t cap) {
    HDEVINFO hdi = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (hdi == INVALID_HANDLE_VALUE)
        return 0;
    char tag[32];
    snprintf(tag, sizeof(tag), "vid_%04x&pid_%04x", vid, pid);
    SP_DEVINFO_DATA did = {.cbSize = sizeof(did)};
    int cnt = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(hdi, i, &did); i++) {
        char hw[512] = "", pn[64] = "";
        DWORD psz = sizeof(pn) - 1, pt = 0;
        if (!SetupDiGetDeviceRegistryPropertyA(hdi, &did, SPDRP_HARDWAREID, NULL, (PBYTE)hw,
                                               sizeof(hw) - 1, NULL) ||
            !ci_has(hw, tag))
            continue;
        HKEY hk = SetupDiOpenDevRegKey(hdi, &did, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (hk == INVALID_HANDLE_VALUE)
            continue;
        if (RegQueryValueExA(hk, "PortName", NULL, &pt, (LPBYTE)pn, &psz) == ERROR_SUCCESS &&
            !strncmp(pn, "COM", 3) && cnt++ == 0)
            snprintf(out, cap, "\\\\.\\%s", pn);
        RegCloseKey(hk);
    }
    SetupDiDestroyDeviceInfoList(hdi);
    return cnt;
}

static bool win_path_has_fb_intf(const char *path) {
    HANDLE dh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                            FILE_FLAG_OVERLAPPED, NULL);
    if (dh == INVALID_HANDLE_VALUE)
        return false;
    WINUSB_INTERFACE_HANDLE uh = NULL;
    if (!WinUsb_Initialize(dh, &uh)) {
        CloseHandle(dh);
        return false;
    }
    bool found = false;
    for (int idx = -1; idx < 8 && !found; idx++) {
        WINUSB_INTERFACE_HANDLE cur = uh;
        if (idx >= 0 && !WinUsb_GetAssociatedInterface(uh, (UCHAR)idx, &cur))
            break;
        USB_INTERFACE_DESCRIPTOR id;
        if (WinUsb_QueryInterfaceSettings(cur, 0, &id) && id.bInterfaceClass == 0xff &&
            id.bInterfaceSubClass == 0x42 && id.bInterfaceProtocol == 0x03) {
            UCHAR pin = 0, pout = 0;
            for (UCHAR p = 0; p < id.bNumEndpoints; p++) {
                WINUSB_PIPE_INFORMATION pi;
                if (WinUsb_QueryPipe(cur, 0, p, &pi) && pi.PipeType == UsbdPipeTypeBulk) {
                    if (USB_ENDPOINT_DIRECTION_IN(pi.PipeId))
                        pin = pi.PipeId;
                    else
                        pout = pi.PipeId;
                }
            }
            if (pin && pout)
                found = true;
        }
        if (idx >= 0)
            WinUsb_Free(cur);
    }
    WinUsb_Free(uh);
    CloseHandle(dh);
    return found;
}

static int fb_open(uint16_t vid, uint16_t pid, fb_t *f, char ser[64]) {
    (void)ser;
    HDEVINFO hdi =
        SetupDiGetClassDevsA(&GUID_USB, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdi == INVALID_HANDLE_VALUE)
        return 0;
    char tag[32], dp[512] = "";
    if (pid != 0)
        snprintf(tag, sizeof(tag), "vid_%04x&pid_%04x", vid, pid);
    else
        snprintf(tag, sizeof(tag), "vid_%04x", vid);
    SP_DEVICE_INTERFACE_DATA ifd = {.cbSize = sizeof(ifd)};
    int cnt = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(hdi, NULL, &GUID_USB, i, &ifd); i++) {
        BYTE db[600];
        PSP_DEVICE_INTERFACE_DETAIL_DATA_A det = (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)db;
        det->cbSize = sizeof(*det);
        if (SetupDiGetDeviceInterfaceDetailA(hdi, &ifd, det, sizeof(db), NULL, NULL) &&
            ci_has(det->DevicePath, tag) &&
            (pid != 0 || win_path_has_fb_intf(det->DevicePath)) && cnt++ == 0)
            snprintf(dp, sizeof(dp), "%s", det->DevicePath);
    }
    SetupDiDestroyDeviceInfoList(hdi);
    if (cnt != 1)
        return cnt > 1 ? -2 : 0;
    f->dh = CreateFileA(dp, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (f->dh == INVALID_HANDLE_VALUE || !WinUsb_Initialize(f->dh, &f->uh)) {
        if (f->dh != INVALID_HANDLE_VALUE)
            CloseHandle(f->dh);
        return -1;
    }
    WINUSB_INTERFACE_HANDLE th = NULL;
    for (int idx = -1; idx < 8 && !th; idx++) {
        WINUSB_INTERFACE_HANDLE cur = f->uh;
        if (idx >= 0 && !WinUsb_GetAssociatedInterface(f->uh, (UCHAR)idx, &cur))
            break;
        USB_INTERFACE_DESCRIPTOR id;
        if (WinUsb_QueryInterfaceSettings(cur, 0, &id) && id.bInterfaceClass == 0xff &&
            id.bInterfaceSubClass == 0x42 && id.bInterfaceProtocol == 0x03) {
            for (UCHAR p = 0; p < id.bNumEndpoints; p++) {
                WINUSB_PIPE_INFORMATION pi;
                if (WinUsb_QueryPipe(cur, 0, p, &pi) && pi.PipeType == UsbdPipeTypeBulk) {
                    if (USB_ENDPOINT_DIRECTION_IN(pi.PipeId))
                        f->pin = pi.PipeId;
                    else
                        f->pout = pi.PipeId;
                }
            }
            if (f->pin && f->pout) {
                th = cur;
                if (idx >= 0)
                    f->sh = cur;
            } else if (idx >= 0)
                WinUsb_Free(cur);
        } else if (idx >= 0)
            WinUsb_Free(cur);
    }
    if (!th) {
        WinUsb_Free(f->uh);
        CloseHandle(f->dh);
        return -1;
    }
    ULONG to = 15000;
    WinUsb_SetPipePolicy(th, f->pin, PIPE_TRANSFER_TIMEOUT, sizeof(to), &to);
    WinUsb_SetPipePolicy(th, f->pout, PIPE_TRANSFER_TIMEOUT, sizeof(to), &to);
    return 1;
}

static void fb_close(fb_t *f) {
    if (f->sh)
        WinUsb_Free(f->sh);
    if (f->uh)
        WinUsb_Free(f->uh);
    if (f->dh && f->dh != INVALID_HANDLE_VALUE)
        CloseHandle(f->dh);
}

static int fb_wr(fb_t *f, const void *b, size_t n) {
    ULONG w = 0;
    return (WinUsb_WritePipe(f->sh ? f->sh : f->uh, f->pout, (PUCHAR)(uintptr_t)b, (ULONG)n, &w,
                             NULL) &&
            w == n)
               ? 0
               : -1;
}

static int fb_rd(fb_t *f, void *b, size_t c) {
    ULONG r = 0;
    return WinUsb_ReadPipe(f->sh ? f->sh : f->uh, f->pin, (PUCHAR)b, (ULONG)c, &r, NULL) ? (int)r
                                                                                         : -1;
}
#endif

static ser_t ser_open(const char *path, uint32_t baud, bool bl2) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return SER_BAD;
    DCB dcb = {.DCBlength = sizeof(dcb)};
    COMMTIMEOUTS to = {10, 0, 15, 0, 5000};
    if (!GetCommState(h, &dcb)) {
        CloseHandle(h);
        return SER_BAD;
    }
    dcb.BaudRate = baud;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fDtrControl = bl2 ? DTR_CONTROL_DISABLE : DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    if (!SetCommState(h, &dcb) || !SetCommTimeouts(h, &to)) {
        CloseHandle(h);
        return SER_BAD;
    }
    return h;
#else
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
        return SER_BAD;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0)
        fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    struct termios t;
    if (tcgetattr(fd, &t) != 0) {
        close(fd);
        return SER_BAD;
    }
    cfmakeraw(&t);
    t.c_cflag |= (CLOCAL | CREAD | CS8);
    t.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
#ifdef __APPLE__
    cfsetispeed(&t, B115200);
    cfsetospeed(&t, B115200);
    speed_t spd = (speed_t)baud;
    if (tcsetattr(fd, TCSANOW, &t) != 0 || ioctl(fd, IOSSIOSPEED, &spd) < 0) {
        close(fd);
        return SER_BAD;
    }
#else
    speed_t bc = baud == 921600 ? B921600 : B115200;
    cfsetispeed(&t, bc);
    cfsetospeed(&t, bc);
    if (tcsetattr(fd, TCSANOW, &t) != 0) {
        close(fd);
        return SER_BAD;
    }
#endif
    int mb = 0;
    if (ioctl(fd, TIOCMGET, &mb) == 0) {
        mb = bl2 ? ((mb & ~TIOCM_DTR) | TIOCM_RTS) : (mb | TIOCM_DTR | TIOCM_RTS);
        ioctl(fd, TIOCMSET, &mb);
    }
    return fd;
#endif
}

static void ser_close(ser_t h) {
#ifdef _WIN32
    if (h != SER_BAD)
        CloseHandle(h);
#else
    if (h != SER_BAD)
        close(h);
#endif
}

static int ser_write(ser_t h, const void *buf, size_t len) {
    for (size_t o = 0; o < len;) {
#ifdef _WIN32
        DWORD w = 0;
        if (!WriteFile(h, (const uint8_t *)buf + o, (DWORD)(len - o), &w, NULL) || !w)
            return -1;
        o += w;
#else
        ssize_t n = write(h, (const uint8_t *)buf + o, len - o);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        o += (size_t)n;
#endif
    }
    return 0;
}

static int ser_read(ser_t h, uint8_t *buf, size_t cap, int to_ms) {
#ifdef _WIN32
    COMMTIMEOUTS to = {5, 0, (DWORD)(to_ms > 0 ? to_ms : 1), 0, 5000};
    SetCommTimeouts(h, &to);
    DWORD r = 0;
    return ReadFile(h, buf, (DWORD)cap, &r, NULL) ? (int)r : -1;
#else
    struct pollfd p = {h, POLLIN, 0};
    int pr = poll(&p, 1, to_ms);
    if (pr <= 0)
        return (pr == 0 || errno == EINTR) ? 0 : -1;
    ssize_t n = read(h, buf, cap);
    return n < 0 ? ((errno == EAGAIN || errno == EINTR) ? 0 : -1)
           : (!n && (p.revents & (POLLHUP | POLLERR))) ? -1
                                                       : (int)n;
#endif
}

static void ser_drain(ser_t h) {
    uint8_t t[256];
    for (int i = 0; i < 6 && ser_read(h, t, sizeof(t), 10) > 0; i++) {
    }
}

static int ser_exact(ser_t h, uint8_t *out, size_t len, int to_ms) {
    for (uint64_t dl = now_ms() + (uint64_t)to_ms, g = 0; g < len;) {
        uint64_t c = now_ms();
        int n =
            c < dl ? ser_read(h, out + g, len - (size_t)g, (int)(dl - c > 200 ? 200 : dl - c)) : -1;
        if (n < 0)
            return -1;
        g += (uint64_t)n;
    }
    return 0;
}

static const uint32_t E64_EL3_HANDOFF[65] = {
    0xd2a86006u, 0x52800007u, 0x72b25007u, 0x52807c08u, 0x72bad3e8u, 0xd2800009u, 0x8b0900cau,
    0x29002147u, 0xd50b7b2au, 0x91020129u, 0xf120013fu, 0x54ffff6bu, 0xd5033f9fu, 0xd508751fu,
    0xd5033f9fu, 0xd5033fdfu, 0xd51ec006u, 0xd51cc01fu, 0xd2a18086u, 0xb94014c7u, 0x121e78e7u,
    0xb90014c7u, 0xd5033f9fu, 0xb94014c7u, 0x3717ffe7u, 0xd2a180a6u, 0x12800007u, 0xb90080c7u,
    0xb90d00dfu, 0xd2a18006u, 0x52800608u, 0xb90000c8u, 0xd5033f9fu, 0x910210c8u, 0x913410c9u,
    0xd28003cau, 0xb8004507u, 0xb800453fu, 0xf100054au, 0x54ffffa1u, 0x528006e8u, 0xb90000c8u,
    0xd5033f9fu, 0xd53ecca6u, 0xb2400cc6u, 0xd51ecca6u, 0xd5033fdfu, 0xd53cc9a6u, 0xb2400cc6u,
    0xd51cc9a6u, 0xd5033fdfu, 0xd2801fe6u, 0xd5184606u, 0xd2800026u, 0xd51ecce6u, 0xd2800066u,
    0xd51ce106u, 0xd5033fdfu, 0xd280a626u, 0xd51e1106u, 0xd2807926u, 0xd51e4006u, 0xd51e4024u,
    0xd5033fdfu, 0xd69f03e0u};

static int e64_arm_bl2_el3_handoff(uint8_t *rub, size_t len, const e64_board_t *b, char *err,
                                   size_t cap) {
    uint32_t sp = b->hook_off + 0x260u, ho = E64_PAYLOAD_OFF + 0x16e54u;
    if (len != E64_UBOOT_SIZE || sp + sizeof(E64_EL3_HANDOFF) > b->hook_off + b->hook_slot_len ||
        memcmp(rub + ho, "\x06\xc0\x3e\xd5", 4))
        return e64_err(err, cap, "RAM U-Boot EL3 hook site mismatch");
    for (size_t i = 0; i < sizeof(E64_EL3_HANDOFF); i++)
        if (rub[E64_PAYLOAD_OFF + sp + i])
            return e64_err(err, cap, "RAM U-Boot EL3 cave not empty");
    for (size_t i = 0; i < 65; i++)
        put_le32(rub + E64_PAYLOAD_OFF + sp + i * 4u, E64_EL3_HANDOFF[i]);
    put_le32(rub + ho, 0x14000000u | (((sp - 0x16e54u) >> 2) & 0x03ffffffu));
    e64_sha256(rub + E64_PAYLOAD_OFF, b->payload_len, rub + b->hash_off);
    return 0;
}

static int bl2_echo(ser_t h, const uint8_t *b, size_t n) {
    uint8_t r[8];
    return (!ser_write(h, b, n) && !ser_exact(h, r, n, 10000) && !memcmp(r, b, n)) ? 0 : -1;
}

static int e64_bl2_listen_upload(const uint8_t *rub, size_t len, int wait_s, e64_mock_mode_t mock,
                                 char *err, size_t cap) {
    if (!len || len > 2 * 1024 * 1024 || memcmp(rub, FIT_MAGIC, 4))
        return e64_err(err, cap, "invalid RAM U-Boot FIT");
    if (mock != E64_MOCK_NONE) {
        fprintf(stderr, "[bl2] (mock) Uploaded %zu B RAM U-Boot (xor16=0x%04x).\n", len,
                e64_bl2_checksum16(rub, len));
        return 0;
    }
    fprintf(stderr, "[bl2] Listening for MT8519 BL2 (0e8d:2000) — power-cycle your Echo now...\n");
    char port[256] = "";
    ser_t h = SER_BAD;
    for (uint64_t dl = now_ms() + (uint64_t)wait_s * 1000u; now_ms() < dl; sleep_ms(5)) {
        int c = os_find_serial(E64_BL2_VID, E64_BL2_PID, port, sizeof(port));
        if (c > 1)
            return e64_err(err, cap, "multiple BL2 ports detected");
        if (c == 1 && (h = ser_open(port, 921600, true)) != SER_BAD)
            break;
    }
    if (h == SER_BAD)
        return e64_err(err, cap, "timed out waiting for BL2 (0e8d:2000)");
    fprintf(stderr, "[bl2] Caught %s; uploading RAM U-Boot...\n", port);
    ser_drain(h);
    uint8_t a0 = 0xa0, rx[2], ok = 0;
    static const uint8_t HS[3] = {0x0a, 0x50, 0x05};
    if (ser_write(h, &a0, 1) == 0)
        for (uint64_t dl = now_ms() + 3000u; now_ms() < dl;)
            if (ser_exact(h, rx, 1, 500) == 0) {
                if (rx[0] == 0x5f) {
                    ok = 1;
                    break;
                }
                if (rx[0] != 0x01)
                    break;
            }
    for (int i = 0; ok && i < 3; i++)
        if (ser_write(h, &HS[i], 1) < 0 || ser_exact(h, rx, 1, 5000) < 0 ||
            rx[0] != (uint8_t)(HS[i] ^ 0xffu))
            ok = 0;
    if (!ok) {
        ser_close(h);
        return e64_err(err, cap, "BL2 handshake failed");
    }
    uint8_t d7 = 0xd7, ad[4] = {0, 0x20, 0, 0}, sz[4], z4[4] = {0};
    put_be32(sz, (uint32_t)len);
    if (bl2_echo(h, &d7, 1) < 0 || bl2_echo(h, ad, 4) < 0 || bl2_echo(h, sz, 4) < 0 ||
        bl2_echo(h, z4, 4) < 0 || ser_exact(h, rx, 2, 5000) < 0 || (rx[0] | rx[1])) {
        ser_close(h);
        return e64_err(err, cap, "BL2 0xD7 rejected");
    }
    for (size_t o = 0; o < len; o += 8192)
        if (ser_write(h, rub + o, len - o > 8192 ? 8192 : len - o) < 0) {
            ser_close(h);
            return e64_err(err, cap, "BL2 write failed");
        }
    uint16_t cs = e64_bl2_checksum16(rub, len);
    uint8_t ecs[2] = {(uint8_t)(cs >> 8), (uint8_t)cs}, d5 = 0xd5, ff[4] = {255, 255, 255, 255};
    if (ser_exact(h, rx, 2, 10000) < 0 || memcmp(rx, ecs, 2) || ser_exact(h, rx, 2, 10000) < 0 ||
        (rx[0] | rx[1]) || bl2_echo(h, &d5, 1) < 0 || bl2_echo(h, ff, 4) < 0) {
        ser_close(h);
        return e64_err(err, cap, "BL2 verify/jump failed");
    }
    (void)ser_exact(h, rx, 2, 1500);
    ser_close(h);
    fprintf(stderr, "[bl2] RAM Fastboot U-Boot started (zero flash written).\n");
    return 0;
}

static int fb_cmd(fb_t *f, const char *cmd, char rep[256]) {
    if (cmd && fb_wr(f, cmd, strlen(cmd)) < 0)
        return -1;
    for (char buf[257];;) {
        int n = fb_rd(f, buf, 256);
        if (n < 4)
            return -1;
        buf[n] = '\0';
        if (!strncmp(buf, "INFO", 4)) {
            fprintf(stderr, "[fastboot] INFO: %s\n", buf + 4);
            continue;
        }
        snprintf(rep, 256, "%.255s", buf);
        return 0;
    }
}

static int e64_fastboot_boot(const e64_board_t *b, const uint8_t *img, size_t len, int wait_s,
                             bool allow_flash_boot, e64_mock_mode_t mock, char ser[64], char *err,
                             size_t cap) {
    ser[0] = '\0';
    if (b->boot_fmt == E64_BOOT_ANDROID) {
        if (len < 8 || memcmp(img, ANDROID_BOOT_MAGIC, 8))
            return e64_err(err, cap, "Android boot image lacks magic");
    } else if (len < 4 || memcmp(img, FIT_MAGIC, 4)) {
        return e64_err(err, cap, "FIT lacks magic");
    }
    if (mock != E64_MOCK_NONE) {
        snprintf(ser, 64, "%s", mock == E64_MOCK_BAD_SERIAL ? "MOCKOTHER999" : "MOCK12345678");
        fprintf(stderr, "[fastboot] (mock) Booted %zu B %s image on %s.\n", len,
                b->boot_fmt == E64_BOOT_ANDROID ? "Android boot.img" : "Linux FIT", b->name);
        return 0;
    }
    if (b->fastboot_pid)
        fprintf(stderr, "[fastboot] Waiting for Fastboot (%04x:%04x) for %s...\n", b->fastboot_vid,
                b->fastboot_pid, b->name);
    else
        fprintf(stderr,
                "[fastboot] Waiting for unlocked LK Fastboot (%04x:*, class ff/42/03) for %s...\n",
                b->fastboot_vid, b->name);
    char rep[256] = "", dlc[32];
    fb_t fb;
    memset(&fb, 0, sizeof(fb));
    int st = 0;
    for (uint64_t dl = now_ms() + (uint64_t)wait_s * 1000u; now_ms() < dl; sleep_ms(50)) {
        st = fb_open(b->fastboot_vid, b->fastboot_pid, &fb, ser);
        if (st == 1 || st == -2)
            break;
    }
    if (st != 1)
        return e64_err(err, cap,
                       st == -2   ? "multiple Fastboot devices"
                       : st == -3 ? "permission denied opening Fastboot USB (run sudo or ./echo64 setup-linux)"
                       : b->storage == E64_STORAGE_EMMC
                           ? "timed out waiting for unlocked Fastboot device (ensure bootloader is unlocked and in fastboot mode)"
                           : "timed out opening Fastboot USB");
    if (fb_cmd(&fb, "getvar:product", rep) < 0 || strncmp(rep, "OKAY", 4) ||
        (b->fastboot_pid == 0 ? (!rep[4] || !ci_prefix_eq(rep + 4, b->name))
                              : (rep[4] && !ci_prefix_eq(rep + 4, b->name)))) {
        fb_close(&fb);
        return e64_err(err, cap, "product mismatch (%s)", rep);
    }
    if (!fb_cmd(&fb, "getvar:serialno", rep) && !strncmp(rep, "OKAY", 4) && rep[4])
        snprintf(ser, 64, "%.63s", rep + 4);
    if (!fb_cmd(&fb, "getvar:max-download-size", rep) && !strncmp(rep, "OKAY", 4) && rep[4]) {
        unsigned long long m = strtoull(rep + 4, NULL, 16);
        if (m && len > m) {
            fb_close(&fb);
            return e64_err(err, cap, "boot image exceeds max-download-size");
        }
    }
    snprintf(dlc, sizeof(dlc), "download:%08zx", len);
    if (fb_cmd(&fb, dlc, rep) < 0 || strncmp(rep, "DATA", 4)) {
        fb_close(&fb);
        return e64_err(err, cap, "download rejected");
    }
    for (size_t o = 0; o < len; o += 65536)
        if (fb_wr(&fb, img + o, len - o > 65536 ? 65536 : len - o) < 0) {
            fb_close(&fb);
            return e64_err(err, cap, "Fastboot write failed");
        }
    if (fb_cmd(&fb, NULL, rep) < 0 || strncmp(rep, "OKAY", 4)) {
        fb_close(&fb);
        return e64_err(err, cap, "download ACK failed");
    }
    int brc = fb_cmd(&fb, "boot", rep);
    if (brc == 0 && !strncmp(rep, "FAIL", 4)) {
        if (b->storage == E64_STORAGE_EMMC && strstr(rep + 4, "unknown command")) {
            if (!allow_flash_boot) {
                fb_close(&fb);
                return e64_err(
                    err, cap,
                    "Fastboot 'boot' not supported by this bootloader (%s); back up stock boot "
                    "first (e.g. via recovery), then pass --force to boot via 'flash:boot + "
                    "continue', or boot manually and pass --attach-console <serial>",
                    rep + 4);
            }
            fprintf(stderr,
                    "[fastboot] Bootloader lacks 'boot'; flashing boot partition and continuing "
                    "(--force)...\n");
            if (fb_cmd(&fb, "flash:boot", rep) < 0 || strncmp(rep, "OKAY", 4)) {
                fb_close(&fb);
                return e64_err(err, cap, "Fastboot flash:boot failed (%s)", rep);
            }
            int crc = fb_cmd(&fb, "continue", rep);
            fb_close(&fb);
            if (crc == 0 && !strncmp(rep, "FAIL", 4))
                return e64_err(err, cap, "Fastboot continue failed (%s)", rep + 4);
            fprintf(stderr, "[fastboot] Flashed %zu B boot image and continued boot.\n", len);
            return 0;
        }
        fb_close(&fb);
        return e64_err(err, cap,
                       b->storage == E64_STORAGE_EMMC
                           ? "Fastboot boot rejected (%s) -- ensure bootloader is unlocked"
                           : "Fastboot boot rejected (%s)",
                       rep + 4);
    }
    fb_close(&fb);
    fprintf(stderr, "[fastboot] Uploaded %zu B boot image and started Linux in RAM.\n", len);
    return 0;
}

typedef struct {
    ser_t h_rd, h_wr;
    bool is_ssh;
#ifdef _WIN32
    HANDLE ssh_proc;
#endif
    e64_mock_mode_t mock;
    bool keep_mock;
    char mock_dir[512];
    int mock_pid;
    uint8_t rx[16384];
    size_t rx_len;
} e64_gadget_t;

static int gad_write(e64_gadget_t *g, const void *buf, size_t len) {
    return ser_write(g->h_wr, buf, len);
}

static int gad_read(e64_gadget_t *g, uint8_t *buf, size_t cap, int to_ms) {
#ifdef _WIN32
    if (g->is_ssh) {
        for (uint64_t dl = now_ms() + (uint64_t)(to_ms > 0 ? to_ms : 1);;) {
            DWORD avail = 0, r = 0;
            if (!PeekNamedPipe(g->h_rd, NULL, 0, NULL, &avail, NULL))
                return -1;
            if (avail > 0)
                return ReadFile(g->h_rd, buf, avail < (DWORD)cap ? avail : (DWORD)cap, &r, NULL)
                           ? (int)r
                           : -1;
            if (now_ms() >= dl)
                return 0;
            sleep_ms(5);
        }
    }
#endif
    return ser_read(g->h_rd, buf, cap, to_ms);
}

static void mk_nonce(char out[9]) {
    uint8_t b[4];
    if (e64_os_random(b, 4) < 0) {
        uint32_t t = (uint32_t)now_ms();
        memcpy(b, &t, 4);
    }
    e64_hex_encode(b, 4, out);
}

static int read_until(e64_gadget_t *g, const char *m, int to_s, char *out, size_t cap) {
    size_t ml = strlen(m);
    for (uint64_t dl = now_ms() + (uint64_t)to_s * 1000u;;) {
        for (size_t i = 0; i + ml <= g->rx_len; i++)
            if (!memcmp(g->rx + i, m, ml)) {
                if (out && cap) {
                    size_t cp = i < cap - 1u ? i : cap - 1u;
                    memcpy(out, g->rx, cp);
                    out[cp] = '\0';
                }
                size_t rem = g->rx_len - (i + ml);
                if (rem)
                    memmove(g->rx, g->rx + i + ml, rem);
                g->rx_len = rem;
                return 0;
            }
        if (now_ms() >= dl || g->rx_len >= sizeof(g->rx) - 1u)
            return -1;
        int n = gad_read(g, g->rx + g->rx_len, sizeof(g->rx) - g->rx_len, 100);
        if (n < 0)
            return -1;
        g->rx_len += (size_t)n;
    }
}
#ifndef _WIN32
static void make_mock_crown_fpga(uint8_t out[E64_CROWN_FPGA_FW_LEN], char sha_out[65]) {
    memset(out, 0xa5, E64_CROWN_FPGA_FW_LEN);
    static const uint8_t HDR[] = {0xff, 0x00, 'L', 'a', 't', 't', 'i', 'c', 'e', 0x00,
                                  'P',  'a',  'r', 't', ':', ' ', 'i', 'C', 'E', '4',
                                  '0',  'U',  'L', '1', 'K', '-', 'S', 'W', 'G', '1',
                                  '6',  0x00, 0x00, 0xff, 0x7e, 0xaa, 0x99, 0x7e};
    static const uint8_t END[] = {0x01, 0x06, 0x00, 0x00, 0x00, 0x00};
    memcpy(out, HDR, sizeof(HDR));
    memcpy(out + E64_CROWN_FPGA_FW_LEN - sizeof(END), END, sizeof(END));
    if (sha_out)
        e64_sha256_hex(out, E64_CROWN_FPGA_FW_LEN, sha_out);
}

static int start_mock(e64_gadget_t *g, const e64_board_t *b) {
    const char *ed = getenv("E64_MOCK_DIR"), *preset = getenv("E64_MOCK_PRESET");
    uint8_t r[2] = {0};
    e64_os_random(r, 2);
    if (ed && *ed) {
        snprintf(g->mock_dir, sizeof(g->mock_dir), "%s", ed);
        g->keep_mock = true;
    } else
        snprintf(g->mock_dir, sizeof(g->mock_dir), "/tmp/e64-mock-%d-%02x%02x", (int)getpid(), r[0],
                 r[1]);
    if (!preset || !*preset || strcmp(preset, "1") != 0) {
        char cmd[2560];
        if (b->storage == E64_STORAGE_EMMC) {
            snprintf(
                cmd, sizeof(cmd),
                "R='%s'; rm -rf \"$R\" && mkdir -p \"$R/bin\" \"$R/dev/block/by-name\" \"$R/proc/device-tree\" \"$R/mnt/data/techo5-linux\" \"$R/mnt/store\" \"$R/mnt/stock_sys/vendor/firmware\" \"$R/sys/class/block\" && "
                "printf '%s\\0mediatek,mt8163\\0' > \"$R/proc/device-tree/compatible\" && printf '%s' > \"$R/proc/device-tree/serial-number\" && "
                "for spec in '1:lk:8' '2:tee1:8' '3:tee2:8' '4:MISC:8' '5:expdb:8' '9:boot:128' '10:recovery:16' '11:system:128' '12:userdata:16'; do "
                "IFS=: read pn nm sc <<EOF\n$spec\nEOF\n"
                "bd=\"$R/sys/class/block/mmcblk0p$pn\"; mkdir -p \"$bd\"; printf 'DEVNAME=mmcblk0p%%s\\nPARTNAME=%%s\\n' \"$pn\" \"$nm\" > \"$bd/uevent\"; echo \"$sc\" > \"$bd/size\"; "
                "dd if=/dev/zero of=\"$R/dev/mmcblk0p$pn\" bs=512 count=\"$sc\" 2>/dev/null; ln -sf \"/dev/mmcblk0p$pn\" \"$R/dev/block/by-name/$nm\"; done && "
                "printf 'MOCK_EEPROM' > \"$R/mnt/stock_sys/vendor/firmware/EEPROM_MT7668.bin\" && "
                "printf 'MOCK_WIFIRAM' > \"$R/mnt/stock_sys/vendor/firmware/WIFI_RAM_CODE_MT7668.bin\" && "
                "printf 'MOCK_WIFIRAM2' > \"$R/mnt/stock_sys/vendor/firmware/WIFI_RAM_CODE2_SDIO_MT7668.bin\" && "
                "printf 'MOCK_BTPATCH' > \"$R/mnt/stock_sys/vendor/firmware/mt7668_patch_e2_hdr.bin\" && "
                "printf 'MOCK_TXPWR' > \"$R/mnt/stock_sys/vendor/firmware/TxPwrLimit_MT76x8.dat\" && "
                "printf 'MOCK_WIFICFG' > \"$R/mnt/stock_sys/vendor/firmware/wifi.cfg\" && "
                "printf 'ctrl_interface=/run/wpa\\nnetwork={\\n\\tssid=\"HomeNet\"\\n\\tpsk=\"secret123\"\\n}\\n' > \"$R/mnt/data/techo5-linux/wpa_supplicant.conf\" && "
                "printf 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAILM+rvN+ot98qgEN796jTiQfZfG1KaT0PtFDJ/XFSqti mock@host\\n' > \"$R/mnt/data/techo5-linux/authorized_keys\"",
                g->mock_dir, b->compatible,
                g->mock == E64_MOCK_BAD_SERIAL ? "MOCKOTHER999" : "MOCK12345678");
            if (system(cmd) != 0)
                return -1;
            /* Write synthetic stock Android boot.img v0 containing mock FPGA bitstream into mmcblk0p9 */
            uint8_t *sboot = (uint8_t *)calloc(1, 65536u);
            if (!sboot)
                return -1;
            memcpy(sboot, ANDROID_BOOT_MAGIC, 8u);
            uint32_t ksz = 4096u + E64_CROWN_FPGA_FW_LEN;
            put_le32(sboot + 0x08u, ksz);
            put_le32(sboot + 0x0cu, 0x40080000u);
            put_le32(sboot + 0x10u, 0u);
            put_le32(sboot + 0x14u, 0x44000000u);
            put_le32(sboot + 0x20u, 0x48000000u);
            put_le32(sboot + 0x24u, 2048u);
            put_le32(sboot + 0x28u, 0u);
            memcpy(sboot + 0x30u, "crown", 5u);
            make_mock_crown_fpga(sboot + 2048u + 1024u, NULL);
            char bp[600];
            snprintf(bp, sizeof(bp), "%s/dev/mmcblk0p9", g->mock_dir);
            int wrc = e64_atomic_write(bp, sboot, 65536u, NULL, 0);
            free(sboot);
            if (wrc < 0)
                return -1;
        } else {
            snprintf(
                cmd, sizeof(cmd),
                "R='%s'; rm -rf \"$R\" && mkdir -p \"$R/bin\" \"$R/dev\" \"$R/proc/device-tree\" \"$R/mnt/data/techo5-linux\" \"$R/sys/class/ubi/ubi0\" && printf '%s\\0mediatek,mt8519\\0' > \"$R/proc/device-tree/compatible\" && printf '%s' > \"$R/proc/device-tree/serial-number\" && echo 0 > \"$R/sys/class/ubi/ubi0/ro_mode\" && "
                "for spec in '0:uboot_a:4:1032192' '3:tee1:5:647168' '4:tee2:5:647168' '7:boot_a:53:4096' '9:system_a:508:4096' '11:userdata:400:4096'; do IFS=: read id nm eb us <<EOF\n$spec\nEOF\nvd=\"$R/sys/class/ubi/ubi0/ubi0_$id\"; mkdir -p \"$vd\"; printf '%%s' \"$nm\" > \"$vd/name\"; echo \"$eb\" > \"$vd/reserved_ebs\"; echo 258048 > \"$vd/usable_eb_size\"; echo \"$us\" > \"$vd/data_bytes\"; echo 0 > \"$vd/upd_marker\"; dd if=/dev/zero of=\"$R/dev/ubi0_$id\" bs=\"$us\" count=1 2>/dev/null; done && "
                "printf '\\320\\015\\376\\355ORIG' | dd of=\"$R/dev/ubi0_0\" bs=1 count=8 conv=notrunc 2>/dev/null && %sprintf 'ctrl_interface=/run/wpa\\nnetwork={\\n\\tssid=\"HomeNet\"\\n\\tpsk=\"secret123\"\\n}\\n' > \"$R/mnt/data/techo5-linux/wpa_supplicant.conf\" && printf 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAILM+rvN+ot98qgEN796jTiQfZfG1KaT0PtFDJ/XFSqti mock@host\\n' > \"$R/mnt/data/techo5-linux/authorized_keys\" && cat > \"$R/bin/ubiupdatevol\" <<'EOS'\n#!/bin/sh\ncp \"$2\" \"$1\"\n%sEOS\nchmod 755 \"$R/bin/ubiupdatevol\"",
                g->mock_dir, b->compatible,
                g->mock == E64_MOCK_BAD_SERIAL ? "MOCKOTHER999" : "MOCK12345678",
                g->mock == E64_MOCK_CORRUPT_UBOOT
                    ? "echo 1 > \"$R/sys/class/ubi/ubi0/ubi0_0/upd_marker\" && echo 0 > \"$R/sys/class/ubi/ubi0/ubi0_0/data_bytes\" && : > \"$R/dev/ubi0_0\" && "
                    : "",
                g->mock == E64_MOCK_UBOOT_FAIL
                    ? "if echo \"$1\" | grep -q 'ubi0_0$' && [ ! -f \"$1.fail1\" ]; then touch \"$1.fail1\"; printf X | dd of=\"$1\" bs=1 count=1 conv=notrunc 2>/dev/null; fi\n"
                    : "");
            if (system(cmd) != 0)
                return -1;
        }
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        close(sv[0]);
        dup2(sv[1], 0);
        dup2(sv[1], 1);
        dup2(sv[1], 2);
        if (sv[1] > 2)
            close(sv[1]);
        char pe[1024];
        snprintf(pe, sizeof(pe), "%s/bin:%s", g->mock_dir,
                 getenv("PATH") ? getenv("PATH") : "/usr/bin:/bin");
        setenv("E64_ROOT", g->mock_dir, 1);
        setenv("PATH", pe, 1);
        execl("/bin/sh", "sh", NULL);
        _exit(127);
    }
    close(sv[1]);
    g->h_rd = g->h_wr = sv[0];
    g->mock_pid = (int)pid;
    return 0;
}
#endif
static void e64_gadget_close(e64_gadget_t *g) {
    if (!g)
        return;
    if (g->h_wr != SER_BAD && g->h_wr != g->h_rd)
        ser_close(g->h_wr);
    ser_close(g->h_rd);
#ifdef _WIN32
    if (g->ssh_proc) {
        TerminateProcess(g->ssh_proc, 0);
        CloseHandle(g->ssh_proc);
    }
#else
    if (g->mock_pid > 0) {
        kill((pid_t)g->mock_pid, SIGTERM);
        waitpid((pid_t)g->mock_pid, NULL, 0);
    }
    if (g->mock_dir[0] && !g->keep_mock) {
        char cmd[600];
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g->mock_dir);
        if (system(cmd)) {
        }
    }
#endif
    free(g);
}

static int e64_gadget_exec(e64_gadget_t *g, const char *cmd, int to_s, char *out, size_t ocap,
                           int *rc_out, char *err, size_t cap) {
    if (out && ocap)
        out[0] = '\0';
    char nc[9], beg[32], endp[32], rcb[32];
    mk_nonce(nc);
    snprintf(beg, sizeof(beg), "__E64B_%s__", nc);
    snprintf(endp, sizeof(endp), "__E64E_%s_", nc);
    size_t fl = strlen(cmd) + 192u;
    char *fr = (char *)malloc(fl);
    if (!fr)
        return e64_err(err, cap, "OOM");
    int n = snprintf(
        fr, fl,
        "printf '__E64%%s_%%s__\\n' B '%s'; (\n%s\n); __rc=$?; printf '\\n__E64%%s_%%s_%%d__\\n' E '%s' \"$__rc\"\n",
        nc, cmd, nc);
    int wr = (n > 0 && (size_t)n < fl) ? gad_write(g, fr, (size_t)n) : -1;
    free(fr);
    if (wr < 0 || read_until(g, beg, to_s, NULL, 0) < 0 ||
        read_until(g, endp, to_s, out, ocap) < 0 || read_until(g, "__", 10, rcb, sizeof(rcb)) < 0)
        return e64_err(err, cap, "%s command timed out", g->is_ssh ? "SSH" : "gadget");
    if (out && ocap) {
        size_t s = 0, l = strlen(out);
        while (out[s] == '\r' || out[s] == '\n')
            s++;
        if (s) {
            memmove(out, out + s, l - s + 1u);
            l -= s;
        }
        while (l && (out[l - 1] == '\n' || out[l - 1] == '\r'))
            out[--l] = '\0';
    }
    if (rc_out)
        *rc_out = atoi(rcb);
    return 0;
}

static e64_gadget_t *e64_ssh_connect(const char *target, const char *key_path, int port,
                                     e64_mock_mode_t mock, const e64_board_t *mb, char *err,
                                     size_t cap) {
    if (!target || !*target || target[0] == '-' || strpbrk(target, "\"'\r\n\t ") || port < 0 ||
        port > 65535 || (key_path && *key_path && (key_path[0] == '-' || strpbrk(key_path, "\"\r\n")))) {
        e64_err(err, cap, "invalid SSH target or option");
        return NULL;
    }
    e64_gadget_t *g = (e64_gadget_t *)calloc(1, sizeof(*g));
    if (!g) {
        e64_err(err, cap, "OOM");
        return NULL;
    }
    g->h_rd = g->h_wr = SER_BAD;
    g->is_ssh = true;
    g->mock = mock;
    if (mock != E64_MOCK_NONE) {
#ifndef _WIN32
        if (start_mock(g, mb ? mb : &E64_BOARDS[0]) < 0) {
            free(g);
            e64_err(err, cap, "mock sandbox failed");
            return NULL;
        }
#else
        (void)mb;
        free(g);
        e64_err(err, cap, "mock requires Unix /bin/sh");
        return NULL;
#endif
    } else {
        const char *rcmd =
            "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin; exec sh";
        char pstr[16] = "";
        if (port > 0)
            snprintf(pstr, sizeof(pstr), "%d", port);
#ifdef _WIN32
        SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
        HANDLE in_rd = NULL, in_wr = NULL, out_rd = NULL, out_wr = NULL;
        if (!CreatePipe(&in_rd, &in_wr, &sa, 0) || !CreatePipe(&out_rd, &out_wr, &sa, 0)) {
            if (in_rd) CloseHandle(in_rd);
            if (in_wr) CloseHandle(in_wr);
            free(g);
            e64_err(err, cap, "CreatePipe failed");
            return NULL;
        }
        SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_rd, HANDLE_FLAG_INHERIT, 0);
        char cmdl[2048];
        int cl = snprintf(cmdl, sizeof(cmdl),
                          "ssh -T -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 "
                          "-o ServerAliveCountMax=3");
        if (cl > 0 && (size_t)cl < sizeof(cmdl) && key_path && *key_path)
            cl += snprintf(cmdl + cl, sizeof(cmdl) - (size_t)cl, " -i \"%s\"", key_path);
        if (cl > 0 && (size_t)cl < sizeof(cmdl) && port > 0)
            cl += snprintf(cmdl + cl, sizeof(cmdl) - (size_t)cl, " -p %s", pstr);
        int cl_end = (cl > 0 && (size_t)cl < sizeof(cmdl))
                         ? cl + snprintf(cmdl + cl, sizeof(cmdl) - (size_t)cl, " -- %s \"%s\"",
                                         target, rcmd)
                         : (int)sizeof(cmdl);
        if (cl_end <= 0 || (size_t)cl_end >= sizeof(cmdl)) {
            CloseHandle(in_rd);
            CloseHandle(out_wr);
            CloseHandle(in_wr);
            CloseHandle(out_rd);
            free(g);
            e64_err(err, cap, "SSH command line too long");
            return NULL;
        }
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof(si));
        memset(&pi, 0, sizeof(pi));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_rd;
        si.hStdOutput = out_wr;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        BOOL ok = CreateProcessA(NULL, cmdl, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
        CloseHandle(in_rd);
        CloseHandle(out_wr);
        if (!ok) {
            CloseHandle(in_wr);
            CloseHandle(out_rd);
            free(g);
            e64_err(err, cap, "failed to launch ssh");
            return NULL;
        }
        CloseHandle(pi.hThread);
        g->h_rd = out_rd;
        g->h_wr = in_wr;
        g->ssh_proc = pi.hProcess;
#else
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
            free(g);
            e64_err(err, cap, "socketpair failed");
            return NULL;
        }
        pid_t pid = fork();
        if (pid < 0) {
            close(sv[0]);
            close(sv[1]);
            free(g);
            e64_err(err, cap, "fork failed");
            return NULL;
        }
        if (pid == 0) {
            close(sv[0]);
            dup2(sv[1], 0);
            dup2(sv[1], 1);
            if (sv[1] > 2)
                close(sv[1]);
            const char *av[20];
            int k = 0;
            av[k++] = "ssh";
            av[k++] = "-T";
            av[k++] = "-o";
            av[k++] = "BatchMode=yes";
            av[k++] = "-o";
            av[k++] = "ConnectTimeout=10";
            av[k++] = "-o";
            av[k++] = "ServerAliveInterval=5";
            av[k++] = "-o";
            av[k++] = "ServerAliveCountMax=3";
            if (key_path && *key_path) {
                av[k++] = "-i";
                av[k++] = key_path;
            }
            if (port > 0) {
                av[k++] = "-p";
                av[k++] = pstr;
            }
            av[k++] = "--";
            av[k++] = target;
            av[k++] = rcmd;
            av[k] = NULL;
            execvp("ssh", (char *const *)(uintptr_t)av);
            _exit(127);
        }
        close(sv[1]);
        g->h_rd = g->h_wr = sv[0];
        g->mock_pid = (int)pid;
#endif
    }
    char out[128] = "";
    int rc = -1;
    if (e64_gadget_exec(g, "echo ECHO64_OK", 15, out, sizeof(out), &rc, err, cap) < 0 || rc != 0 ||
        !strstr(out, "ECHO64_OK")) {
        e64_gadget_close(g);
        e64_err(err, cap, "SSH connection to %s failed", target);
        return NULL;
    }
    if (mock == E64_MOCK_NONE)
        fprintf(stderr, "[ssh] Connected to %s.\n", target);
    return g;
}

static e64_gadget_t *e64_gadget_connect(const char *eport, int wait_s, e64_mock_mode_t mock,
                                        const e64_board_t *mb, char *err, size_t cap) {
    e64_gadget_t *g = (e64_gadget_t *)calloc(1, sizeof(*g));
    if (!g) {
        e64_err(err, cap, "OOM");
        return NULL;
    }
    g->h_rd = g->h_wr = SER_BAD;
    g->mock = mock;
    char port[256] = "mock-sh";
    if (mock != E64_MOCK_NONE) {
#ifndef _WIN32
        if (start_mock(g, mb ? mb : &E64_BOARDS[0]) < 0) {
            free(g);
            e64_err(err, cap, "mock sandbox failed");
            return NULL;
        }
#else
        (void)mb;
        free(g);
        e64_err(err, cap, "mock requires Unix /bin/sh");
        return NULL;
#endif
    } else if (eport && *eport) {
        snprintf(port, sizeof(port), "%s", eport);
        if ((g->h_rd = ser_open(port, 115200, false)) == SER_BAD) {
            free(g);
            e64_err(err, cap, "cannot open %s", port);
            return NULL;
        }
        g->h_wr = g->h_rd;
    } else {
        fprintf(stderr, "[gadget] Waiting for Linux 6.18 USB console (0525:a4a7)...\n");
        for (uint64_t dl = now_ms() + (uint64_t)wait_s * 1000u; now_ms() < dl; sleep_ms(100)) {
            int c1 = os_find_serial(E64_GADGET_VID, E64_GADGET_PID1, port, sizeof(port));
            int c2 = c1 ? 0 : os_find_serial(E64_GADGET_VID, E64_GADGET_PID2, port, sizeof(port));
            if (c1 + c2 > 1) {
                free(g);
                e64_err(err, cap, "multiple USB gadget consoles");
                return NULL;
            }
            if (c1 + c2 == 1 && (g->h_rd = ser_open(port, 115200, false)) != SER_BAD) {
                g->h_wr = g->h_rd;
                break;
            }
        }
        if (g->h_rd == SER_BAD) {
            free(g);
            e64_err(err, cap, "timed out waiting for Linux USB console");
            return NULL;
        }
    }
    if (mock == E64_MOCK_NONE) {
        const char *in = "\nstty raw -echo 2>/dev/null || true\n";
        ser_drain(g->h_rd);
        (void)gad_write(g, in, strlen(in));
        sleep_ms(120);
        ser_drain(g->h_rd);
    }
    char out[128] = "";
    int rc = -1;
    if (e64_gadget_exec(g, "echo ECHO64_OK", 5, out, sizeof(out), &rc, err, cap) < 0 || rc != 0 ||
        !strstr(out, "ECHO64_OK")) {
        e64_gadget_close(g);
        e64_err(err, cap, "gadget console sync failed");
        return NULL;
    }
    if (mock == E64_MOCK_NONE)
        fprintf(stderr, "[gadget] Connected to %s.\n", port);
    return g;
}

static int e64_gadget_push(e64_gadget_t *g, const char *rp, const uint8_t *data, size_t len,
                           const char *sha, char *err, size_t cap) {
    char nc[9], rdy[32], dnp[32], cmd[768], body[256], rcb[32], rsha[65] = "";
    if (!g->is_ssh && g->mock == E64_MOCK_NONE && len > 2048u) {
        char init_cmd[512], init_out[128] = "";
        int irc = -1;
        snprintf(init_cmd, sizeof(init_cmd),
                 "stty raw -echo 2>/dev/null; _p=\"$E64_ROOT%s\"; mkdir -p \"${_p%%/*}\" && : > \"$_p\"",
                 rp);
        if (e64_gadget_exec(g, init_cmd, 15, init_out, sizeof(init_out), &irc, err, cap) < 0 ||
            irc != 0)
            return e64_err(err, cap, "staging prep failed: %s", rp);
        const size_t chunk_max = 262144u;
        size_t next_log = 8u * 1024u * 1024u;
        for (size_t off = 0; off < len; off += chunk_max) {
            size_t clen = len - off > chunk_max ? chunk_max : len - off;
            mk_nonce(nc);
            snprintf(rdy, sizeof(rdy), "__E64R_%s__\n", nc);
            snprintf(dnp, sizeof(dnp), "__E64D_%s_", nc);
            snprintf(
                cmd, sizeof(cmd),
                "stty raw -echo 2>/dev/null; _p=\"$E64_ROOT%s\"; printf '__E64%%s_%%s__\\n' R '%s' && head -c %zu >> \"$_p\"; printf '__E64%%s_%%s_%%d__\\n' D '%s' \"$?\"\n",
                rp, nc, clen, nc);
            if (gad_write(g, cmd, strlen(cmd)) < 0 || read_until(g, rdy, 15, NULL, 0) < 0)
                return e64_err(err, cap, "staging chunk init failed: %s", rp);
            for (size_t o = 0; o < clen; o += 1024u) {
                if (gad_write(g, data + off + o, clen - o > 1024u ? 1024u : clen - o) < 0)
                    return e64_err(err, cap, "staging write failed");
                sleep_ms(1);
            }
            if (read_until(g, dnp, 30, body, sizeof(body)) < 0 ||
                read_until(g, "__", 10, rcb, sizeof(rcb)) < 0 || atoi(rcb))
                return e64_err(err, cap, "staging chunk failed: %s (at %zu/%zu)", rp, off, len);
            if (len >= 1024u * 1024u && (off + clen >= next_log || off + clen == len)) {
                fprintf(stderr, "[push] %s: %.1f/%.1f MiB\n", rp,
                        (double)(off + clen) / (1024.0 * 1024.0),
                        (double)len / (1024.0 * 1024.0));
                next_log += 8u * 1024u * 1024u;
            }
        }
        char vcmd[512];
        int vrc = -1;
        snprintf(vcmd, sizeof(vcmd), "sha256sum \"$E64_ROOT%s\" | awk '{print $1}'", rp);
        if (e64_gadget_exec(g, vcmd, 60, body, sizeof(body), &vrc, err, cap) < 0 || vrc != 0)
            return e64_err(err, cap, "staging checksum failed: %s", rp);
        sscanf(body, "%64s", rsha);
        return !strcmp(rsha, sha) ? 0 : e64_err(err, cap, "staged checksum mismatch: %s", rp);
    }
    mk_nonce(nc);
    snprintf(rdy, sizeof(rdy), "__E64R_%s__\n", nc);
    snprintf(dnp, sizeof(dnp), "__E64D_%s_", nc);
    snprintf(
        cmd, sizeof(cmd),
        "%s_p=\"$E64_ROOT%s\"; mkdir -p \"${_p%%/*}\" && printf '__E64%%s_%%s__\\n' R '%s' && head -c %zu > \"$_p\" && sha256sum \"$_p\" | awk '{print $1}'; printf '__E64%%s_%%s_%%d__\\n' D '%s' \"$?\"\n",
        (!g->is_ssh && g->mock == E64_MOCK_NONE) ? "stty raw -echo 2>/dev/null; " : "", rp, nc, len,
        nc);
    if (gad_write(g, cmd, strlen(cmd)) < 0 || read_until(g, rdy, 15, NULL, 0) < 0)
        return e64_err(err, cap, "staging init failed: %s", rp);
    for (size_t o = 0; o < len; o += 16384)
        if (gad_write(g, data + o, len - o > 16384 ? 16384 : len - o) < 0)
            return e64_err(err, cap, "staging write failed");
    if (read_until(g, dnp, 120, body, sizeof(body)) < 0 ||
        read_until(g, "__", 10, rcb, sizeof(rcb)) < 0 || atoi(rcb))
        return e64_err(err, cap, "staging failed: %s", rp);
    sscanf(body, "%64s", rsha);
    return !strcmp(rsha, sha) ? 0 : e64_err(err, cap, "staged checksum mismatch: %s", rp);
}

static int e64_gadget_pull_file(e64_gadget_t *g, const char *dp, uint64_t sz, const char *lp,
                                char sha_out[65], char *err, size_t cap) {
    char nc[9], beg[32], mid[32], endp[32], cmd[640], body[256], rcb[32], dsha[65] = "";
    mk_nonce(nc);
    snprintf(beg, sizeof(beg), "__E64P_%s__\n", nc);
    snprintf(mid, sizeof(mid), "__E64M_%s__\n", nc);
    snprintf(endp, sizeof(endp), "__E64Q_%s_", nc);
    snprintf(
        cmd, sizeof(cmd),
        "%sprintf '__E64%%s_%%s__\\n' P '%s' && head -c %llu \"$E64_ROOT%s\" && printf '__E64%%s_%%s__\\n' M '%s' && head -c %llu \"$E64_ROOT%s\" | sha256sum; printf '__E64%%s_%%s_%%d__\\n' Q '%s' \"$?\"\n",
        (!g->is_ssh && g->mock == E64_MOCK_NONE) ? "stty raw -echo 2>/dev/null; " : "", nc,
        (unsigned long long)sz, dp, nc, (unsigned long long)sz, dp, nc);
    if (gad_write(g, cmd, strlen(cmd)) < 0 || read_until(g, beg, 15, NULL, 0) < 0)
        return e64_err(err, cap, "pull start failed: %s", dp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf)
        return e64_err(err, cap, "OOM");
    size_t got = 0;
    uint64_t dl = now_ms() + 180000u;
    if (g->rx_len) {
        size_t tk = g->rx_len < sz ? g->rx_len : (size_t)sz;
        memcpy(buf, g->rx, tk);
        if (g->rx_len > tk)
            memmove(g->rx, g->rx + tk, g->rx_len - tk);
        g->rx_len -= tk;
        got += tk;
    }
    while (got < sz) {
        if (now_ms() >= dl) {
            free(buf);
            return e64_err(err, cap, "pull timed out: %s", dp);
        }
        int n = gad_read(g, buf + got, (size_t)sz - got > 32768 ? 32768 : (size_t)sz - got, 200);
        if (n < 0) {
            free(buf);
            return e64_err(err, cap, "pull I/O failed");
        }
        got += (size_t)n;
    }
    if (read_until(g, mid, 15, NULL, 0) < 0 || read_until(g, endp, 60, body, sizeof(body)) < 0 ||
        read_until(g, "__", 10, rcb, sizeof(rcb)) < 0 || atoi(rcb)) {
        free(buf);
        return e64_err(err, cap, "pull framing error");
    }
    e64_sha256_hex(buf, (size_t)sz, sha_out);
    sscanf(body, "%64s", dsha);
    int wrc = strcmp(sha_out, dsha) ? e64_err(err, cap, "backup checksum mismatch on %s", dp)
                                    : e64_atomic_write(lp, buf, (size_t)sz, err, cap);
    free(buf);
    return wrc;
}

static int e64_gadget_shell(e64_gadget_t *g, char *err, size_t cap) {
    if (g->mock != E64_MOCK_NONE) {
        fprintf(stderr, "[shell] (mock) Rescue shell ready.\n");
        return 0;
    }
    fprintf(stderr, "\r\n--- Connected to echo64 RAM rescue shell (press Ctrl-] to exit) ---\r\n");
    const char *in = "\nstty sane echo 2>/dev/null || true; export PS1='echo64-rescue:\\w# '\n";
    if (gad_write(g, in, strlen(in)) < 0)
        return e64_err(err, cap, "shell init failed");
#ifdef _WIN32
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    DWORD om = 0;
    GetConsoleMode(hin, &om);
    SetConsoleMode(hin, om & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT));
    for (uint8_t buf[1024];;) {
        int n = gad_read(g, buf, sizeof(buf), 15);
        if (n < 0)
            break;
        if (n > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
            fflush(stdout);
        }
        for (INPUT_RECORD ir;;) {
            DWORD got = 0;
            if (!PeekConsoleInputA(hin, &ir, 1, &got) || !got)
                break;
            ReadConsoleInputA(hin, &ir, 1, &got);
            if (ir.EventType == KEY_EVENT && ir.Event.KeyEvent.bKeyDown) {
                char c = ir.Event.KeyEvent.uChar.AsciiChar;
                if (c == 0x1d)
                    goto done_w;
                if (c)
                    gad_write(g, &c, 1);
            }
        }
    }
done_w:
    SetConsoleMode(hin, om);
#else
    struct termios orig, raw;
    bool tok = tcgetattr(0, &orig) == 0;
    if (tok) {
        raw = orig;
        cfmakeraw(&raw);
        tcsetattr(0, TCSANOW, &raw);
    }
    for (uint8_t buf[2048];;) {
        struct pollfd p[2] = {{g->h_rd, POLLIN, 0}, {0, POLLIN, 0}};
        if ((poll(p, 2, 100) < 0 && errno != EINTR) || (p[0].revents & (POLLHUP | POLLERR)))
            break;
        if (p[0].revents & POLLIN) {
            ssize_t n = read(g->h_rd, buf, sizeof(buf));
            if (n <= 0)
                break;
            (void)!write(1, buf, (size_t)n);
        }
        if (p[1].revents & POLLIN) {
            ssize_t n = read(0, buf, 64);
            if (n <= 0 || memchr(buf, 0x1d, (size_t)n) || gad_write(g, buf, (size_t)n) < 0)
                break;
        }
    }
    if (tok)
        tcsetattr(0, TCSANOW, &orig);
#endif
    fprintf(stderr, "\r\n--- Disconnected from rescue shell ---\r\n");
    const char *re = "\nstty raw -echo 2>/dev/null || true\n";
    (void)gad_write(g, re, strlen(re));
    sleep_ms(100);
    ser_drain(g->h_rd);
    g->rx_len = 0;
    return 0;
}

// --- Section 4: Target POSIX /bin/sh Agent, Workflows, CLI & Guided Wizard ---
static const char TARGET_AGENT_SH[] =
    "#!/bin/sh\nset -u; R=\"${E64_ROOT:-}\"; cmd=\"${1:-}\"; shift || true\ncase \"$cmd\" in\nprobe)\n"
    "  tr '\\0' '\\n' < \"$R/proc/device-tree/compatible\" 2>/dev/null | grep -qx \"$1\" || { echo \"ERR=board mismatch\"; exit 1; }; ser=\"$(tr -d '\\0\\r\\n ' < \"$R/proc/device-tree/serial-number\" 2>/dev/null || true)\"\n"
    "  if [ -z \"$R\" ] && [ ! -d /sys/class/ubi/ubi0 ]; then _m=\"$(awk -F: '/\"ubi0\"/{gsub(/^mtd/,\"\",$1);print $1;exit}' /proc/mtd 2>/dev/null || true)\"; [ -n \"$_m\" ] && ubiattach -d 0 -m \"$_m\" >/dev/null 2>&1 || true; fi\n"
    "  [ -n \"$ser\" ] || ser=\"$(sed -n 's/.*androidboot\\.serialno=\\([^ ]*\\).*/\\1/p' \"$R/proc/cmdline\" 2>/dev/null | head -n1)\"; echo \"SERIAL=$ser\"; echo \"RO=$(cat \"$R/sys/class/ubi/ubi0/ro_mode\" 2>/dev/null || echo 1)\"\n"
    "  echo \"UID=${E64_MOCK_UID:-$(id -u 2>/dev/null || echo 0)}\"; echo \"ARCH=${E64_MOCK_ARCH:-$(uname -m 2>/dev/null || echo unknown)}\"\n"
    "  sl=\"\"; for sf in \"$R/etc/echo64-slot\" \"$R/etc/cannoli-slot\"; do [ -f \"$sf\" ] || continue; s=\"$(tr -d ' \\t\\r\\n' < \"$sf\" 2>/dev/null || true)\"; case \"$s\" in _a|_b) sl=\"$s\"; break ;; esac; done\n"
    "  [ -n \"$sl\" ] || sl=\"$({ tr '\\0' '\\n' < \"$R/sys/firmware/devicetree/base/chosen/bootargs\" 2>/dev/null; tr ' ' '\\n' < \"$R/proc/cmdline\" 2>/dev/null; } | sed -n 's/^androidboot\\.slot_suffix=\\(_[ab]\\)$/\\1/p' | head -n1)\"; echo \"SLOT=${sl:-unknown}\"\n"
    "  wr=none; if [ -x \"$R/tmp/e64/ubiblock-update\" ] && \"$R/tmp/e64/ubiblock-update\" 2>&1 | grep -q 'ubiblock update'; then wr=staged; elif command -v ubiupdatevol >/dev/null 2>&1; then wr=ubiupdatevol; elif command -v ubiblock >/dev/null 2>&1 && ubiblock 2>&1 | grep -q 'ubiblock update'; then wr=ubiblock; fi; echo \"WRITER=$wr\"\n"
    "  mkdir -p \"$R/tmp/e64\"; tkb=\"$(df -Pk \"$R/tmp/e64\" 2>/dev/null | awk 'NR==2{print $4}')\"; mkb=\"$(awk '/^MemAvailable:/{print $2}' \"$R/proc/meminfo\" 2>/dev/null || true)\"; [ -z \"$tkb\" ] || echo \"TMP_KB=$tkb\"; [ -z \"$mkb\" ] || echo \"MEM_KB=$mkb\"\n"
    "  mnta=0; for d in \"$R\"/sys/class/ubi/ubi0/ubi0_* \"$R\"/sys/class/ubi/ubi0_*; do [ -f \"$d/name\" ] || continue; b=\"${d##*/}\"; nm=\"$(cat \"$d/name\")\"; case \" ${seen:-} \" in *\" $nm \"*) continue ;; esac; seen=\"${seen:-} $nm\"\n"
    "    used=\"$(cat \"$d/data_bytes\")\"; upd=\"$(cat \"$d/upd_marker\")\"; echo \"VOL=$nm|/dev/$b|$used|$(( $(cat \"$d/reserved_ebs\") * $(cat \"$d/usable_eb_size\") ))|$upd\"\n"
    "    if [ \"$nm\" = uboot_a ] || [ \"$nm\" = boot_a ] || [ \"$nm\" = system_a ]; then [ ! -f \"$R/proc/mounts\" ] || awk -v a=\"ubi0:$nm\" -v dv=\"/dev/$b\" -v k=\"/dev/ubiblock${b#ubi}\" '$1==a||$1==dv||$1==k{exit 1}' \"$R/proc/mounts\" 2>/dev/null || mnta=1; fi\n"
    "    if [ \"$nm\" = tee1 ] || [ \"$nm\" = tee2 ]; then [ \"$upd\" = 0 ] && [ \"$used\" -ge \"$2\" ] && [ \"$(head -c \"$2\" \"$R/dev/$b\" | sha256sum | awk '{print $1}')\" = \"$3\" ] && echo \"TEE=$nm|ok\" || echo \"TEE=$nm|old\"; fi; done; echo \"MNT_A=$mnta\"\n"
    "  if [ -d \"$R/data\" ] && { [ -n \"$R\" ] || grep -q ' /data ' /proc/mounts 2>/dev/null; }; then D=\"$R/data\"; mnt=0; else D=\"$R/mnt/data\"; mkdir -p \"$D\"; mnt=0; [ -z \"$R\" ] && ! grep -q ' /mnt/data ' /proc/mounts 2>/dev/null && mount -t ubifs -o ro ubi0:userdata /mnt/data 2>/dev/null && mnt=1; fi\n"
    "  for f in \"$D/techo5-linux/wpa_supplicant.conf\" \"$D/techo5-linux/wifi.conf\" \"$D/wpa_supplicant.conf\" \"$D/misc/apexdata/com.android.wifi/WifiConfigStore.xml\" \"$D/misc/wifi/WifiConfigStore.xml\" \"$D/misc/wifi/wpa_supplicant.conf\"; do [ -s \"$f\" ] || continue; ss=\"$(grep -Eo '(ssid=(\\\"[^\\\"]+\\\"|[0-9A-Fa-f]{2,64})|<string name=\\\"SSID\\\">[^<]+)' \"$f\" 2>/dev/null | sed -E 's/^ssid=//;s/^<string name=\"SSID\">//;s/&quot;/\"/g' | head -n1)\"; [ -n \"$ss\" ] && { echo \"WIFI=$f|$ss\"; break; }; done\n"
    "  for f in \"$D/cannoli64/authorized_keys\" \"$D/techo5-linux/authorized_keys\" \"$D/misc/echolocal/ssh/authorized_keys\" \"$D/techo5-linux/ssh/authorized_keys\" \"$D/ssh/authorized_keys\"; do [ -s \"$f\" ] && grep -Eq '^(ssh-|ecdsa-|sk-)' \"$f\" 2>/dev/null && { echo \"SSH=$f|$(grep -Ec '^(ssh-|ecdsa-|sk-)' \"$f\")\"; break; }; done\n"
    "  nm=\"$(head -n1 \"$D/misc/echolocal/name\" 2>/dev/null | tr -d '\\r\\n' || true)\"; [ -z \"$nm\" ] || echo \"NAME=$nm\"; hn=\"$(head -n1 \"$D/techo5-linux/hostname\" 2>/dev/null | tr -d '\\r\\n' || true)\"; [ -z \"$hn\" ] || echo \"HOST=$hn\"; head -n1 \"$D/misc/echolocal/psk\" 2>/dev/null | tr -d ' \\t\\r\\n' | grep -Eq '^[A-Za-z0-9+/]{43}=?$' && echo \"PSK=1\"; [ \"$mnt\" = 1 ] && umount /mnt/data 2>/dev/null || true ;;\n"
    "flash)\n"
    "  vn=\"$1\"; dev=\"$R$2\"; stg=\"$R$3\"; sz=\"$4\"; exp=\"$5\"; iub=\"$6\"; rcf=\"$stg.rc\"; rm -f \"$rcf\"; case \"$2\" in /dev/ubi0_[0-9]*) ;; *) echo \"ERR=unsafe $2\"; exit 1 ;; esac; [ \"$(cat \"$R/sys/class/ubi/ubi0/ro_mode\" 2>/dev/null || echo 1)\" = 0 ] || { echo \"ERR=ro_mode\"; exit 1; }\n"
    "  if [ -x \"$R/tmp/e64/ubiblock-update\" ]; then wcmd=\"'$R/tmp/e64/ubiblock-update' update\"; rcmd=\"'$R/tmp/e64/ubiblock-update' remove\"\n"
    "  elif command -v ubiupdatevol >/dev/null 2>&1; then wcmd=\"ubiupdatevol\"; rcmd=\"\"; if command -v ubiblock >/dev/null 2>&1; then ubiblock 2>&1 | grep -q 'ubiblock update' && rcmd=\"ubiblock remove\" || rcmd=\"ubiblock --remove\"; fi\n"
    "  elif command -v ubiblock >/dev/null 2>&1 && ubiblock 2>&1 | grep -q 'ubiblock update'; then wcmd=\"ubiblock update\"; rcmd=\"ubiblock remove\"; else echo \"ERR=no writer\"; exit 1; fi\n"
    "  blk=\"ubiblock${2#/dev/ubi}\"; if [ \"$vn\" = system_a ] && [ -e \"$R/sys/class/block/$blk\" ]; then [ -n \"$rcmd\" ] && eval \"$rcmd '$dev'\" || { echo \"ERR=stale $blk\"; exit 1; }; fi\n"
    "  mkdir -p \"$R/tmp/e64\"; orig=\"$R/tmp/e64/uboot_a.orig\"; osha=\"\"\n"
    "  if [ \"$iub\" = 1 ]; then head -c 1032192 \"$dev\" > \"$orig\" 2>/dev/null && [ \"$(wc -c < \"$orig\" | tr -d ' ')\" = 1032192 ] && osha=\"$(sha256sum \"$orig\" | awk '{print $1}')\" || rm -f \"$orig\"\n"
    "    if [ -s \"$orig\" ] && [ -d \"$R/data\" ] && [ -w \"$R/data\" ] && [ \"$(df -Pk \"$R/data\" 2>/dev/null | awk 'NR==2{print $4+0}')\" -ge 4096 ]; then (umask 077; cp \"$orig\" \"$R/data/uboot_a.bak.tmp\" && mv -f \"$R/data/uboot_a.bak.tmp\" \"$R/data/uboot_a.bak\") 2>/dev/null || true; fi; fi\n"
    "  cat > \"$stg.sh\" <<EOS\n$wcmd '$dev' '$stg' >'$stg.log' 2>&1; rc=\\$?; sync; got=\\$(head -c $sz '$dev' | sha256sum | awk '{print \\$1}')\nif [ \"\\$rc\" != 0 ] || [ \"\\$got\" != '$exp' ]; then\n  if [ '$iub' = 1 ] && [ -s '$orig' ]; then $wcmd '$dev' '$orig' >>'$stg.log' 2>&1; sync; [ \"\\$(head -c 1032192 '$dev' | sha256sum | awk '{print \\$1}')\" = '$osha' ] && echo ROLLED_BACK >'$rcf.t' || echo CRITICAL >'$rcf.t'; else echo \"FAIL:\\$rc:\\$got\" >'$rcf.t'; fi\nelse echo OK >'$rcf.t'; fi\nmv -f '$rcf.t' '$rcf'; rm -f '$stg' '$stg.sh'\nEOS\n"
    "  (trap '' HUP INT TERM; if command -v setsid >/dev/null 2>&1; then exec setsid sh \"$stg.sh\"; elif [ -x /bin/busybox ] && /bin/busybox setsid true 2>/dev/null; then exec /bin/busybox setsid sh \"$stg.sh\"; else exec sh \"$stg.sh\"; fi) </dev/null >/dev/null 2>&1 &\n"
    "  i=0; while [ $i -lt 3600 ]; do if [ -f \"$rcf\" ]; then r=\"$(cat \"$rcf\")\"; rm -f \"$rcf\" \"$stg.log\"; echo \"RES=$r\"; [ \"$r\" = OK ] && exit 0 || exit 1; fi; if sleep 0.1 2>/dev/null; then i=$((i + 1)); else sleep 1; i=$((i + 10)); fi; done; echo \"RES=TIMEOUT\"; exit 1 ;;\n"
    "seed)\n"
    "  if [ -d \"$R/data\" ] && { [ -n \"$R\" ] || grep -q ' /data ' /proc/mounts 2>/dev/null; }; then D=\"$R/data\"; mnt=0; else D=\"$R/mnt/data\"; mkdir -p \"$D\"; mnt=0; if [ -z \"$R\" ] && ! grep -q ' /mnt/data ' /proc/mounts 2>/dev/null; then mount -t ubifs -o rw,noatime ubi0:userdata /mnt/data || exit 1; mnt=1; fi; fi\n"
    "  umask 077; mkdir -p -m 0700 \"$D/techo5-linux\"; dstw=\"$D/techo5-linux/wpa_supplicant.conf\"\n"
    "  if [ \"$1\" = new ]; then mv -f \"$R/tmp/e64/wpa.conf\" \"$dstw\" && chmod 600 \"$dstw\"\n  elif [ \"$1\" = reuse ]; then case \"$2\" in\n"
    "    *WifiConfigStore.xml) awk -v cc=\"$3\" -v fl=\"5180 5200 5220 5240 5260 5280 5300 5320 5500 5520 5540 5560 5580 5600 5620 5640 5660 5680 5700 5720 5745 5765 5785 5805 5825\" 'BEGIN{print \"ctrl_interface=/run/wpa\\nupdate_config=1\";if(cc!=\"\")print \"country=\"cc;print \"\"}{gsub(/></,\">\\n<\");n=split($0,a,\"\\n\");for(i=1;i<=n;i++){if(a[i]~/<Network>/){b=1;s=\"\";k=\"\"}else if(b&&a[i]~/name=\"SSID\">/){s=a[i];sub(/^[^>]*>/,\"\",s);sub(/<.*$/,\"\",s);gsub(/&quot;/,\"\\\"\",s)}else if(b&&a[i]~/name=\"PreSharedKey\">/){k=a[i];sub(/^[^>]*>/,\"\",k);sub(/<.*$/,\"\",k);gsub(/&quot;/,\"\\\"\",k)}else if(b&&a[i]~/<\\/Network>/){if(s!=\"\"){km=(k!=\"\"?\"\\tpsk=\"k:\"\\tkey_mgmt=NONE\");print \"network={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\"km\"\\n\\tfreq_list=\"fl\"\\n\\tpriority=10\\n}\\n\\nnetwork={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\"km\"\\n\\tpriority=1\\n}\";ok++}b=0}}}END{if(!ok)exit 1}' \"$2\" >\"$dstw.t\" && mv -f \"$dstw.t\" \"$dstw\" && chmod 600 \"$dstw\" ;;\n"
    "    *wifi.conf) awk -v cc=\"$3\" -v fl=\"5180 5200 5220 5240 5260 5280 5300 5320 5500 5520 5540 5560 5580 5600 5620 5640 5660 5680 5700 5720 5745 5765 5785 5805 5825\" '/^[ \\t]*ssid=/{sub(/^[ \\t]*ssid=/,\"\");sub(/\\r$/,\"\");s=$0}/^[ \\t]*psk=/{sub(/^[ \\t]*psk=/,\"\");sub(/\\r$/,\"\");k=$0}END{if(s==\"\"||k==\"\")exit 1;print \"ctrl_interface=/run/wpa\\nupdate_config=1\";if(cc!=\"\")print \"country=\"cc;print \"\\nnetwork={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\\tpsk=\"k\"\\n\\tfreq_list=\"fl\"\\n\\tpriority=10\\n}\\n\\nnetwork={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\\tpsk=\"k\"\\n\\tpriority=1\\n}\"}' \"$2\" >\"$dstw.t\" && mv -f \"$dstw.t\" \"$dstw\" && chmod 600 \"$dstw\" ;;\n"
    "    *) awk -v cc=\"$3\" 'BEGIN{print \"ctrl_interface=/run/wpa\\nupdate_config=1\";if(cc!=\"\")print \"country=\"cc}/^[ \\t]*network[ \\t]*=/{b=1;print \"\\nnetwork={\";next}b&&/^[ \\t]*\\}/{b=0;print \"}\";ok++;next}b&&/^[ \\t]*(ssid|psk|key_mgmt|scan_ssid|priority|freq_list|ieee80211w)[ \\t]*=/{sub(/^[ \\t]+/,\"\");sub(/\\r$/,\"\");print \"\\t\"$0}END{if(!ok)exit 1}' \"$2\" >\"$dstw.t\" && mv -f \"$dstw.t\" \"$dstw\" && chmod 600 \"$dstw\" ;; esac || { [ \"$mnt\" = 1 ] && umount /mnt/data; exit 1; }; fi\n"
    "  if [ \"$4\" = new ]; then mv -f \"$R/tmp/e64/authorized_keys\" \"$D/techo5-linux/authorized_keys\" && chmod 600 \"$D/techo5-linux/authorized_keys\" && rm -f \"$D/cannoli64/authorized_keys\"; elif [ \"$4\" = reuse ] && [ \"$5\" != \"$D/techo5-linux/authorized_keys\" ]; then cp \"$5\" \"$D/techo5-linux/authorized_keys\" && chmod 600 \"$D/techo5-linux/authorized_keys\"; fi\n"
    "  for p in \"name|$D/misc/echolocal/name|644\" \"hostname|$D/techo5-linux/hostname|644\" \"psk|$D/misc/echolocal/psk|600\" \"world|$D/techo5-linux/firstboot-world|644\"; do k=\"${p%%|*}\"; r=\"${p#*|}\"; d=\"${r%%|*}\"; m=\"${r#*|}\"; [ -f \"$R/tmp/e64/$k\" ] && mkdir -p -m 0700 \"${d%/*}\" && mv -f \"$R/tmp/e64/$k\" \"$d\" && chmod \"$m\" \"$d\"; done; sync; [ \"$mnt\" = 1 ] && umount /mnt/data || true; echo \"SEED=OK\" ;;\n"
    "probe_emmc)\n"
    "  tr '\\0' '\\n' < \"$R/proc/device-tree/compatible\" 2>/dev/null | grep -qx \"$1\" || { echo \"ERR=board mismatch\"; exit 1; }\n"
    "  ser=\"$(tr -d '\\0\\r\\n ' < \"$R/proc/device-tree/serial-number\" 2>/dev/null || true)\"\n"
    "  [ -n \"$ser\" ] || ser=\"$(sed -n 's/.*androidboot\\.serialno=\\([^ ]*\\).*/\\1/p' \"$R/proc/cmdline\" 2>/dev/null | head -n1)\"\n"
    "  echo \"SERIAL=$ser\"; echo \"RO=0\"; echo \"WRITER=emmc\"\n"
    "  echo \"UID=${E64_MOCK_UID:-$(id -u 2>/dev/null || echo 0)}\"; echo \"ARCH=${E64_MOCK_ARCH:-$(uname -m 2>/dev/null || echo unknown)}\"\n"
    "  sl=\"\"; for sf in \"$R/etc/echo64-slot\"; do [ -f \"$sf\" ] || continue; s=\"$(tr -d ' \\t\\r\\n' < \"$sf\" 2>/dev/null || true)\"; case \"$s\" in _a|_b) sl=\"$s\"; break ;; esac; done; echo \"SLOT=${sl:-unknown}\"\n"
    "  mkdir -p \"$R/tmp/e64\" \"$R/dev/block/by-name\"\n"
    "  tkb=\"$(df -Pk \"$R/tmp/e64\" 2>/dev/null | awk 'NR==2{print $4}')\"; mkb=\"$(awk '/^MemAvailable:/{print $2}' \"$R/proc/meminfo\" 2>/dev/null || true)\"; [ -z \"$tkb\" ] || echo \"TMP_KB=$tkb\"; [ -z \"$mkb\" ] || echo \"MEM_KB=$mkb\"\n"
    "  uddev=\"\"; for uev in \"$R\"/sys/class/block/mmcblk0p*/uevent; do [ -f \"$uev\" ] || continue; dv=\"${uev%/uevent}\"; dv=\"${dv##*/}\"\n"
    "    pn=\"$(sed -n 's/^PARTNAME=//p' \"$uev\" | head -n1)\"; [ -n \"$pn\" ] || continue\n"
    "    sc=\"$(cat \"${uev%/uevent}/size\" 2>/dev/null || echo 0)\"; sz=$((sc * 512))\n"
    "    [ -e \"$R/dev/block/by-name/$pn\" ] || ln -sf \"/dev/$dv\" \"$R/dev/block/by-name/$pn\" 2>/dev/null || true\n"
    "    echo \"VOL=$pn|/dev/$dv|$sz|$sz|0\"; [ \"$pn\" = userdata ] && uddev=\"/dev/$dv\"; done\n"
    "  D=\"$R/mnt/data\"; mkdir -p \"$D\"; mnt=0\n"
    "  if [ -z \"$R\" ] && [ -n \"$uddev\" ] && [ -b \"$uddev\" ] && ! grep -q ' /mnt/data ' /proc/mounts 2>/dev/null; then mount -o ro,noload \"$uddev\" /mnt/data 2>/dev/null && mnt=1 || mount -o ro \"$uddev\" /mnt/data 2>/dev/null && mnt=1 || true; fi\n"
    "  for f in \"$D/techo5-linux/wpa_supplicant.conf\" \"$D/techo5-linux/wifi.conf\" \"$D/wpa_supplicant.conf\" \"$D/misc/apexdata/com.android.wifi/WifiConfigStore.xml\" \"$D/misc/wifi/WifiConfigStore.xml\" \"$D/misc/wifi/wpa_supplicant.conf\"; do [ -s \"$f\" ] || continue; ss=\"$(grep -Eo '(ssid=(\\\"[^\\\"]+\\\"|[0-9A-Fa-f]{2,64})|<string name=\\\"SSID\\\">[^<]+)' \"$f\" 2>/dev/null | sed -E 's/^ssid=//;s/^<string name=\"SSID\">//;s/&quot;/\"/g' | head -n1)\"; [ -n \"$ss\" ] && { echo \"WIFI=$f|$ss\"; break; }; done\n"
    "  for f in \"$D/techo5-linux/authorized_keys\" \"$D/misc/echolocal/ssh/authorized_keys\" \"$D/techo5-linux/ssh/authorized_keys\" \"$D/ssh/authorized_keys\"; do [ -s \"$f\" ] && grep -Eq '^(ssh-|ecdsa-|sk-)' \"$f\" 2>/dev/null && { echo \"SSH=$f|$(grep -Ec '^(ssh-|ecdsa-|sk-)' \"$f\")\"; break; }; done\n"
    "  nm=\"$(head -n1 \"$D/misc/echolocal/name\" 2>/dev/null | tr -d '\\r\\n' || true)\"; [ -z \"$nm\" ] || echo \"NAME=$nm\"; hn=\"$(head -n1 \"$D/techo5-linux/hostname\" 2>/dev/null | tr -d '\\r\\n' || true)\"; [ -z \"$hn\" ] || echo \"HOST=$hn\"; head -n1 \"$D/misc/echolocal/psk\" 2>/dev/null | tr -d ' \\t\\r\\n' | grep -Eq '^[A-Za-z0-9+/]{43}=?$' && echo \"PSK=1\"; [ \"$mnt\" = 1 ] && umount /mnt/data 2>/dev/null || true ;;\n"
    "extract_fw)\n"
    "  sdev=\"$1\"; vdev=\"$2\"; fname=\"$3\"; fsha=\"$4\"; fdir=\"$R${5:-/tmp/e64/fw}\"\n"
    "  mkdir -p \"$fdir\" \"$R/tmp/e64\"; smnt=0; vmnt=0\n"
    "  if [ -z \"$R\" ]; then\n"
    "    if [ -n \"$sdev\" ] && [ -b \"$sdev\" ]; then mkdir -p /mnt/stock_sys; mount -o ro,noload \"$sdev\" /mnt/stock_sys 2>/dev/null && smnt=1 || mount -o ro \"$sdev\" /mnt/stock_sys 2>/dev/null && smnt=1 || true; fi\n"
    "    if [ -n \"$vdev\" ] && [ -b \"$vdev\" ]; then mkdir -p /mnt/stock_vnd; mount -o ro,noload \"$vdev\" /mnt/stock_vnd 2>/dev/null && vmnt=1 || mount -o ro \"$vdev\" /mnt/stock_vnd 2>/dev/null && vmnt=1 || true; fi\n"
    "  fi\n"
    "  for sd in \"$R/mnt/stock_sys/fw\" \"$R/mnt/stock_sys/vendor/firmware\" \"$R/mnt/stock_sys/system/vendor/firmware\" \"$R/mnt/stock_sys/etc/firmware\" \"$R/mnt/stock_sys/lib/firmware\" \"$R/mnt/stock_vnd/firmware\" \"$R/mnt/stock_vnd/etc/firmware\"; do\n"
    "    [ -d \"$sd\" ] || continue\n"
    "    if [ ! -f \"$fdir/$fname\" ] || [ \"$(sha256sum \"$fdir/$fname\" 2>/dev/null | awk '{print $1}')\" != \"$fsha\" ]; then\n"
    "      if [ -f \"$sd/$fname\" ] && [ \"$(sha256sum \"$sd/$fname\" 2>/dev/null | awk '{print $1}')\" = \"$fsha\" ]; then cp \"$sd/$fname\" \"$fdir/$fname\" && chmod 644 \"$fdir/$fname\"; fi\n"
    "    fi\n"
    "    for _f in \"$sd\"/EEPROM_MT7668*.bin \"$sd\"/WIFI_RAM_CODE* \"$sd\"/mt7668_patch_e2_hdr.bin \"$sd\"/TxPwrLimit_MT76x8.dat \"$sd\"/wifi.cfg; do [ -f \"$_f\" ] || continue; cp \"$_f\" \"$fdir/${_f##*/}\" && chmod 644 \"$fdir/${_f##*/}\"; done\n"
    "  done\n"
    "  [ \"$smnt\" = 1 ] && umount /mnt/stock_sys 2>/dev/null || true; [ \"$vmnt\" = 1 ] && umount /mnt/stock_vnd 2>/dev/null || true\n"
    "  for _req in WIFI_RAM_CODE_MT7668.bin mt7668_patch_e2_hdr.bin EEPROM_MT7668.bin; do\n"
    "    [ -s \"$fdir/$_req\" ] || { echo \"ERR=missing essential wireless firmware $_req\"; exit 1; }\n"
    "  done\n"
    "  if [ -f \"$fdir/$fname\" ] && [ \"$(sha256sum \"$fdir/$fname\" 2>/dev/null | awk '{print $1}')\" = \"$fsha\" ]; then echo \"FW_FPGA=ok\"; echo \"FW_COUNT=$(ls -1 \"$fdir\" | wc -l | tr -d ' ')\"; exit 0; fi\n"
    "  echo \"ERR=fpga firmware $fname missing or sha256 mismatch\"; exit 1 ;;\n"
    "flash_emmc_part)\n"
    "  dev=\"$R$1\"; stg=\"$R$2\"; sz=\"$3\"; exp=\"$4\"; afw=\"${5:-0}\"; rcf=\"$stg.rc\"; rm -f \"$rcf\"\n"
    "  case \"$1\" in\n"
    "    /dev/mmcblk0p[0-9]*) case \"${1#/dev/mmcblk0p}\" in \"\"|*[!0-9]*) echo \"ERR=unsafe $1\"; exit 1 ;; esac ;;\n"
    "    /dev/mmcblk0|/dev/mmcblk0boot[01]) [ \"$afw\" = 1 ] || { echo \"ERR=refusing raw $1 without --allow-firmware\"; exit 1; } ;;\n"
    "    *) echo \"ERR=unsafe $1\"; exit 1 ;;\n"
    "  esac\n"
    "  _bn=\"${1#/dev/}\"; pn=\"\"\n"
    "  [ -f \"$R/sys/class/block/$_bn/uevent\" ] && pn=\"$(sed -n 's/^PARTNAME=//p' \"$R/sys/class/block/$_bn/uevent\" | head -n1)\"\n"
    "  case \"$pn\" in\n"
    "    lk|lk2|tee1|tee2|expdb|kb|dkb|seccfg|proinfo|nvram|preloader|mmcblk0boot0|mmcblk0boot1)\n"
    "      [ \"$afw\" = 1 ] || { echo \"ERR=refusing firmware partition $pn ($1) without --allow-firmware\"; exit 1; } ;;\n"
    "  esac\n"
    "  [ -r \"$stg\" ] || { echo \"ERR=missing staged $stg\"; exit 1; }\n"
    "  mkdir -p \"$R/tmp/e64\"; orig=\"$R/tmp/e64/boot.orig\"; osha=\"\"; osz=0\n"
    "  if [ \"$pn\" = boot ]; then\n"
    "    sc=\"$(cat \"$R/sys/class/block/$_bn/size\" 2>/dev/null || echo 0)\"; bsz=$((sc * 512))\n"
    "    if [ \"$bsz\" -le 0 ] || [ \"$bsz\" -gt 33554432 ]; then bsz=\"$sz\"; fi\n"
    "    head -c \"$bsz\" \"$dev\" > \"$orig\" 2>/dev/null && osz=\"$(wc -c < \"$orig\" | tr -d ' ')\" && [ \"${osz:-0}\" -gt 0 ] && osha=\"$(sha256sum \"$orig\" | awk '{print $1}')\" || rm -f \"$orig\"\n"
    "  fi\n"
    "  cat > \"$stg.sh\" <<EOS\ndd if='$stg' of='$dev' bs=65536 conv=notrunc >'$stg.log' 2>&1 || dd if='$stg' of='$dev' bs=65536 >'$stg.log' 2>&1\nrc=\\$?; sync\n[ -z '$R' ] && echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true\ngot=\\$(head -c $sz '$dev' | sha256sum | awk '{print \\$1}')\nif [ \"\\$rc\" != 0 ] || [ \"\\$got\" != '$exp' ]; then\n  if [ '$pn' = boot ] && [ -s '$orig' ] && [ '${osz:-0}' -gt 0 ]; then\n    dd if='$orig' of='$dev' bs=65536 conv=notrunc >>'$stg.log' 2>&1 || dd if='$orig' of='$dev' bs=65536 >>'$stg.log' 2>&1\n    sync; [ -z '$R' ] && echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true\n    [ \"\\$(head -c $osz '$dev' | sha256sum | awk '{print \\$1}')\" = '$osha' ] && echo ROLLED_BACK >'$rcf.t' || echo CRITICAL >'$rcf.t'\n  else echo \"FAIL:\\$rc:\\$got\" >'$rcf.t'; fi\nelse echo OK >'$rcf.t'; fi\nmv -f '$rcf.t' '$rcf'; rm -f '$stg' '$stg.sh' '$orig'\nEOS\n"
    "  (trap '' HUP INT TERM; if command -v setsid >/dev/null 2>&1; then exec setsid sh \"$stg.sh\"; elif [ -x /bin/busybox ] && /bin/busybox setsid true 2>/dev/null; then exec /bin/busybox setsid sh \"$stg.sh\"; else exec sh \"$stg.sh\"; fi) </dev/null >/dev/null 2>&1 &\n"
    "  i=0; while [ $i -lt 1800 ]; do if [ -f \"$rcf\" ]; then r=\"$(cat \"$rcf\")\"; rm -f \"$rcf\" \"$stg.log\"; echo \"RES=$r\"; [ \"$r\" = OK ] && exit 0 || exit 1; fi; if sleep 0.1 2>/dev/null; then i=$((i + 1)); else sleep 1; i=$((i + 10)); fi; done; echo \"RES=TIMEOUT\"; exit 1 ;;\n"
    "seed_emmc)\n"
    "  sdev=\"$1\"; ddev=\"$2\"; sl=\"$3\"; bstg=\"$R$4\"; bsha=\"$5\"; sstg=\"$R$6\"; ssha=\"$7\"; fwstg=\"$R$8\"; wm=\"$9\"; shift 9\n"
    "  wpath=\"${1:-}\"; cc=\"${2:-}\"; sm=\"${3:-none}\"; spath=\"${4:-}\"\n"
    "  case \"$sdev\" in\n"
    "    /dev/mmcblk0p[0-9]*) case \"${sdev#/dev/mmcblk0p}\" in \"\"|*[!0-9]*) echo \"ERR=unsafe store dev $sdev\"; exit 1 ;; esac ;;\n"
    "    *) echo \"ERR=unsafe store dev $sdev\"; exit 1 ;;\n"
    "  esac\n"
    "  _spn=\"$(sed -n 's/^PARTNAME=//p' \"$R/sys/class/block/${sdev#/dev/}/uevent\" 2>/dev/null | head -n1)\"\n"
    "  [ \"$_spn\" = system ] || { echo \"ERR=refusing to format non-system partition ${_spn:-unknown} ($sdev)\"; exit 1; }\n"
    "  rdir=\"$R/tmp/e64/reuse\"; rm -rf \"$rdir\"; wsrc=\"\"; ssrc=\"\"\n"
    "  if [ \"$wm\" = reuse ] || [ \"$sm\" = reuse ]; then\n"
    "    mkdir -p -m 0700 \"$rdir\"; rmnt=0\n"
    "    if [ -z \"$R\" ] && [ -n \"$ddev\" ] && [ -b \"$ddev\" ] && ! grep -q ' /mnt/data ' /proc/mounts 2>/dev/null; then\n"
    "      mkdir -p /mnt/data\n"
    "      mount -o ro,noload \"$ddev\" /mnt/data 2>/dev/null && rmnt=1 || mount -o ro \"$ddev\" /mnt/data 2>/dev/null && rmnt=1 || true\n"
    "    fi\n"
    "    if [ \"$wm\" = reuse ]; then\n"
    "      if [ -r \"$wpath\" ] && cp \"$wpath\" \"$rdir/wifi.src\"; then chmod 600 \"$rdir/wifi.src\"; wsrc=\"$rdir/wifi.src\"; else [ \"$rmnt\" = 1 ] && umount /mnt/data 2>/dev/null || true; rm -rf \"$rdir\"; echo \"ERR=cannot stage reuse wifi $wpath\"; exit 1; fi\n"
    "    fi\n"
    "    if [ \"$sm\" = reuse ]; then\n"
    "      if [ -r \"$spath\" ] && cp \"$spath\" \"$rdir/ssh.src\"; then chmod 600 \"$rdir/ssh.src\"; ssrc=\"$rdir/ssh.src\"; else [ \"$rmnt\" = 1 ] && umount /mnt/data 2>/dev/null || true; rm -rf \"$rdir\"; echo \"ERR=cannot stage reuse ssh $spath\"; exit 1; fi\n"
    "    fi\n"
    "    [ \"$rmnt\" = 1 ] && umount /mnt/data 2>/dev/null || true\n"
    "  fi\n"
    "  S=\"$R/mnt/store\"; mkdir -p \"$S\"; smnt=0\n"
    "  if [ -z \"$R\" ]; then\n"
    "    if ! mount -o rw,noatime \"$sdev\" /mnt/store 2>/dev/null || [ ! -d /mnt/store/slots ]; then\n"
    "      umount /mnt/store 2>/dev/null || true\n"
    "      mkfs.ext4 -F -L echo64-store \"$sdev\" >/dev/null 2>&1 || { rm -rf \"$rdir\"; echo \"ERR=mkfs.ext4 failed\"; exit 1; }\n"
    "      mount -t ext4 -o rw,noatime \"$sdev\" /mnt/store || { rm -rf \"$rdir\"; echo \"ERR=mount store failed\"; exit 1; }\n"
    "    fi; smnt=1\n"
    "  fi\n"
    "  mkdir -p \"$S/fw\" \"$S/slots/$sl\"\n"
    "  if [ -d \"$fwstg\" ]; then for _f in \"$fwstg\"/*; do [ -f \"$_f\" ] || continue; cp \"$_f\" \"$S/fw/${_f##*/}\" && chmod 644 \"$S/fw/${_f##*/}\"; done; fi\n"
    "  cp \"$bstg\" \"$S/slots/$sl/boot.img.tmp\" && [ \"$(sha256sum \"$S/slots/$sl/boot.img.tmp\" | awk '{print $1}')\" = \"$bsha\" ] && mv -f \"$S/slots/$sl/boot.img.tmp\" \"$S/slots/$sl/boot.img\" || { [ \"$smnt\" = 1 ] && umount /mnt/store 2>/dev/null || true; rm -rf \"$rdir\"; echo \"ERR=boot stage failed\"; exit 1; }\n"
    "  cp \"$sstg\" \"$S/slots/$sl/system.sqfs.tmp\" && [ \"$(sha256sum \"$S/slots/$sl/system.sqfs.tmp\" | awk '{print $1}')\" = \"$ssha\" ] && mv -f \"$S/slots/$sl/system.sqfs.tmp\" \"$S/slots/$sl/system.sqfs\" || { [ \"$smnt\" = 1 ] && umount /mnt/store 2>/dev/null || true; rm -rf \"$rdir\"; echo \"ERR=system stage failed\"; exit 1; }\n"
    "  rm -f \"$sstg\"\n"
    "  printf '%s  boot.img\\n%s  system.sqfs\\n' \"$bsha\" \"$ssha\" > \"$S/slots/$sl/sha256.tmp\" && mv -f \"$S/slots/$sl/sha256.tmp\" \"$S/slots/$sl/sha256\"\n"
    "  printf 'active=%s\\nprev=%s\\ntrial=0\\ntries=0\\nboot_restored=0\\nboot_sha=%s\\n' \"$sl\" \"$sl\" \"$bsha\" > \"$S/slot.state.tmp\" && mv -f \"$S/slot.state.tmp\" \"$S/slot.state\"\n"
    "  D=\"$R/mnt/data\"; mkdir -p \"$D\"; dmnt=0\n"
    "  if [ -z \"$R\" ]; then\n"
    "    if [ -n \"$ddev\" ] && [ -b \"$ddev\" ] && mount -o rw,noatime \"$ddev\" /mnt/data 2>/dev/null; then dmnt=1; else mkdir -p \"$S/data\"; D=\"$S/data\"; fi\n"
    "  fi\n"
    "  umask 077; mkdir -p -m 0700 \"$D/techo5-linux\"; dstw=\"$D/techo5-linux/wpa_supplicant.conf\"\n"
    "  if [ \"$wm\" = new ]; then mv -f \"$R/tmp/e64/wpa.conf\" \"$dstw\" && chmod 600 \"$dstw\"\n"
    "  elif [ \"$wm\" = reuse ]; then case \"$wpath\" in\n"
    "    *WifiConfigStore.xml) awk -v cc=\"$cc\" -v fl=\"5180 5200 5220 5240 5260 5280 5300 5320 5500 5520 5540 5560 5580 5600 5620 5640 5660 5680 5700 5720 5745 5765 5785 5805 5825\" 'BEGIN{print \"ctrl_interface=/run/wpa\\nupdate_config=1\";if(cc!=\"\")print \"country=\"cc;print \"\"}{gsub(/></,\">\\n<\");n=split($0,a,\"\\n\");for(i=1;i<=n;i++){if(a[i]~/<Network>/){b=1;s=\"\";k=\"\"}else if(b&&a[i]~/name=\"SSID\">/){s=a[i];sub(/^[^>]*>/,\"\",s);sub(/<.*$/,\"\",s);gsub(/&quot;/,\"\\\"\",s)}else if(b&&a[i]~/name=\"PreSharedKey\">/){k=a[i];sub(/^[^>]*>/,\"\",k);sub(/<.*$/,\"\",k);gsub(/&quot;/,\"\\\"\",k)}else if(b&&a[i]~/<\\/Network>/){if(s!=\"\"){km=(k!=\"\"?\"\\tpsk=\"k:\"\\tkey_mgmt=NONE\");print \"network={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\"km\"\\n\\tfreq_list=\"fl\"\\n\\tpriority=10\\n}\\n\\nnetwork={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\"km\"\\n\\tpriority=1\\n}\";ok++}b=0}}}END{if(!ok)exit 1}' \"$wsrc\" >\"$dstw.t\" && mv -f \"$dstw.t\" \"$dstw\" && chmod 600 \"$dstw\" ;;\n"
    "    *wifi.conf) awk -v cc=\"$cc\" -v fl=\"5180 5200 5220 5240 5260 5280 5300 5320 5500 5520 5540 5560 5580 5600 5620 5640 5660 5680 5700 5720 5745 5765 5785 5805 5825\" '/^[ \\t]*ssid=/{sub(/^[ \\t]*ssid=/,\"\");sub(/\\r$/,\"\");s=$0}/^[ \\t]*psk=/{sub(/^[ \\t]*psk=/,\"\");sub(/\\r$/,\"\");k=$0}END{if(s==\"\"||k==\"\")exit 1;print \"ctrl_interface=/run/wpa\\nupdate_config=1\";if(cc!=\"\")print \"country=\"cc;print \"\\nnetwork={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\\tpsk=\"k\"\\n\\tfreq_list=\"fl\"\\n\\tpriority=10\\n}\\n\\nnetwork={\\n\\tssid=\"s\"\\n\\tscan_ssid=1\\n\\tpsk=\"k\"\\n\\tpriority=1\\n}\"}' \"$wsrc\" >\"$dstw.t\" && mv -f \"$dstw.t\" \"$dstw\" && chmod 600 \"$dstw\" ;;\n"
    "    *) awk -v cc=\"$cc\" 'BEGIN{print \"ctrl_interface=/run/wpa\\nupdate_config=1\";if(cc!=\"\")print \"country=\"cc}/^[ \\t]*network[ \\t]*=/{b=1;print \"\\nnetwork={\";next}b&&/^[ \\t]*\\}/{b=0;print \"}\";ok++;next}b&&/^[ \\t]*(ssid|psk|key_mgmt|scan_ssid|priority|freq_list|ieee80211w)[ \\t]*=/{sub(/^[ \\t]+/,\"\");sub(/\\r$/,\"\");print \"\\t\"$0}END{if(!ok)exit 1}' \"$wsrc\" >\"$dstw.t\" && mv -f \"$dstw.t\" \"$dstw\" && chmod 600 \"$dstw\" ;; esac || { rm -rf \"$rdir\"; [ \"$dmnt\" = 1 ] && umount /mnt/data 2>/dev/null; [ \"$smnt\" = 1 ] && umount /mnt/store 2>/dev/null; exit 1; }; fi\n"
    "  if [ \"$sm\" = new ]; then mv -f \"$R/tmp/e64/authorized_keys\" \"$D/techo5-linux/authorized_keys\" && chmod 600 \"$D/techo5-linux/authorized_keys\"; elif [ \"$sm\" = reuse ]; then cp \"$ssrc\" \"$D/techo5-linux/authorized_keys\" && chmod 600 \"$D/techo5-linux/authorized_keys\"; fi\n"
    "  rm -rf \"$rdir\"\n"
    "  for p in \"name|$D/misc/echolocal/name|644\" \"hostname|$D/techo5-linux/hostname|644\" \"psk|$D/misc/echolocal/psk|600\" \"world|$D/techo5-linux/firstboot-world|644\"; do k=\"${p%%|*}\"; r=\"${p#*|}\"; d=\"${r%%|*}\"; m=\"${r#*|}\"; [ -f \"$R/tmp/e64/$k\" ] && mkdir -p -m 0700 \"${d%/*}\" && mv -f \"$R/tmp/e64/$k\" \"$d\" && chmod \"$m\" \"$d\"; done\n"
    "  sync; [ \"$dmnt\" = 1 ] && umount /mnt/data 2>/dev/null || true; [ \"$smnt\" = 1 ] && umount /mnt/store 2>/dev/null || true; echo \"SEED=OK\" ;;\n"
    "esac\n";
typedef struct {
    char name[32], dev[32];
    uint64_t used, cap;
    bool upd;
} ubi_vol_t;

typedef struct {
    char serial[64], arch[32], slot[16], writer[24];
    char wifi_path[256], wifi_ssid[96], ssh_path[256], t5_name[68], hostname[68];
    int uid, ro_mode, ssh_count, nvols;
    uint64_t tmp_kb, mem_kb;
    bool tee1_ok, tee2_ok, has_psk, mnt_a;
    ubi_vol_t vols[32];
} probe_info_t;

static const ubi_vol_t *find_vol(const probe_info_t *p, const char *nm) {
    for (int i = 0; i < p->nvols; i++)
        if (!strcmp(p->vols[i].name, nm))
            return &p->vols[i];
    return NULL;
}

static bool csv_has(const char *csv, const char *tok) {
    size_t l = strlen(tok);
    for (const char *p = csv; (p = strstr(p, tok)) != NULL; p += l)
        if ((p == csv || p[-1] == ',') && (!p[l] || p[l] == ','))
            return true;
    return false;
}

static void clean_id(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 1 < cap; in++)
        if (isalnum((unsigned char)*in) || *in == '-' || *in == '_')
            out[o++] = *in;
    out[o] = '\0';
}

static void derive_host(const char *nm, char out[64]) {
    size_t o = 0;
    bool d = true;
    for (; *nm && o < 63; nm++) {
        int c = tolower((unsigned char)*nm);
        if (isalnum(c)) {
            out[o++] = (char)c;
            d = false;
        } else if (!d && o) {
            out[o++] = '-';
            d = true;
        }
    }
    while (o && out[o - 1] == '-')
        o--;
    out[o] = '\0';
}

static int check_country_code(char cc[8]) {
    if (!cc[0])
        return 0;
    if (strlen(cc) != 2 || !isalpha((unsigned char)cc[0]) || !isalpha((unsigned char)cc[1]))
        return -1;
    cc[0] = (char)toupper((unsigned char)cc[0]);
    cc[1] = (char)toupper((unsigned char)cc[1]);
    return 0;
}

static int build_world_packages(const char *board_name, const char *pkgs, char *world, size_t cap) {
    world[0] = '\0';
    if (!pkgs || !*pkgs)
        return 0;
    int wl = snprintf(world, cap, "echo64-board-%s\n", board_name);
    if (wl <= 0 || (size_t)wl >= cap)
        return -1;
    bool tok_start = true;
    int n_tok = 0;
    for (const char *p = pkgs; *p; p++) {
        if (*p == ',') {
            if (!tok_start) {
                if ((size_t)wl + 2u >= cap)
                    return -1;
                world[wl++] = '\n';
                tok_start = true;
            }
            continue;
        }
        if (tok_start) {
            if (!isalnum((unsigned char)*p))
                return -1;
            tok_start = false;
            n_tok++;
        } else if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' && *p != '.' &&
                   *p != '+') {
            return -1;
        }
        if ((size_t)wl + 2u >= cap)
            return -1;
        world[wl++] = *p;
    }
    if (!n_tok)
        return -1;
    if (!tok_start) {
        if ((size_t)wl + 1u >= cap)
            return -1;
        world[wl++] = '\n';
    }
    world[wl] = '\0';
    return 0;
}

static int resolve_profile_image(const char *board_name, const char *profile, const char *pkgs,
                                 bool has_local_sys, char *sfn, size_t sfn_cap, char *world,
                                 size_t world_cap, char *err, size_t err_cap) {
    const char *p = (profile && profile[0]) ? profile : "base";
    const char *eff_pkgs = pkgs ? pkgs : "";
    if (strcmp(p, "base") && strcmp(p, "full") && strcmp(p, "display"))
        return e64_err(err, err_cap, "unknown --profile '%s' (expected base, full, or display)", p);
    if (!eff_pkgs[0] && !has_local_sys) {
        if (!strcmp(p, "full"))
            eff_pkgs = "echo64-bluetooth,echo64-debug";
        else if (!strcmp(p, "display"))
            eff_pkgs = "echo64-display";
    }
    if (build_world_packages(board_name, eff_pkgs, world, world_cap) < 0)
        return e64_err(err, err_cap, "invalid package name in --packages");
    snprintf(sfn, sfn_cap, "system-%s-base.sqfs", board_name);
    return 0;
}

static int check_host(const char *h) {
    size_t n = strlen(h);
    if (!n || n > 63 || h[0] == '-' || h[n - 1] == '-')
        return -1;
    for (size_t i = 0; i < n; i++)
        if (!islower((unsigned char)h[i]) && !isdigit((unsigned char)h[i]) && h[i] != '-')
            return -1;
    return 0;
}

static int parse_psk(const char *in, char out[45]) {
    uint8_t k[40] = {0};
    bool nz = false;
    if (!strcmp(in, "gen")) {
        do {
            if (e64_os_random(k, 32) < 0)
                return -1;
        } while (!k[0] && !k[1] && !k[2]);
    } else if (e64_b64_decode(in, k, sizeof(k)) != 32)
        return -1;
    for (int i = 0; i < 32; i++)
        if (k[i])
            nz = true;
    if (nz)
        e64_b64_encode32(k, out);
    e64_wipe(k, sizeof(k));
    return nz ? 0 : -1;
}

static int build_wpa(const char *ssid, const char *psk, const char *cc, char *out, size_t cap) {
    size_t sl = strlen(ssid), pl = strlen(psk), eo = 0, po = 0;
    if (!sl || sl > 32 || strlen(cc) != 2 || !isalpha((unsigned char)cc[0]) ||
        !isalpha((unsigned char)cc[1]))
        return -1;
    bool h64 = (pl == 64);
    for (size_t i = 0; h64 && i < 64; i++)
        if (!isxdigit((unsigned char)psk[i]))
            h64 = false;
    if (!h64 && (pl < 8 || pl > 63))
        return -1;
    char es[72], ep[140];
    for (size_t i = 0; i < sl; i++) {
        if ((unsigned char)ssid[i] < 32 || ssid[i] == 127)
            return -1;
        if (ssid[i] == '"' || ssid[i] == '\\')
            es[eo++] = '\\';
        es[eo++] = ssid[i];
    }
    for (size_t i = 0; i < pl; i++) {
        if ((unsigned char)psk[i] < 32 || psk[i] == 127)
            return -1;
        if (psk[i] == '"' || psk[i] == '\\')
            ep[po++] = '\\';
        ep[po++] = psk[i];
    }
    es[eo] = '\0';
    ep[po] = '\0';
    static const char FREQ_5GHZ[] =
        "5180 5200 5220 5240 5260 5280 5300 5320 5500 5520 5540 5560 5580 5600 5620 5640 5660 "
        "5680 5700 5720 5745 5765 5785 5805 5825";
    const char *pq = h64 ? "" : "\"", *pv = h64 ? psk : ep;
    int n = snprintf(
        out, cap,
        "ctrl_interface=/run/wpa\nupdate_config=1\ncountry=%c%c\n\n"
        "network={\n    ssid=\"%s\"\n    psk=%s%s%s\n    key_mgmt=WPA-PSK\n"
        "    freq_list=%s\n    priority=10\n}\n\n"
        "network={\n    ssid=\"%s\"\n    psk=%s%s%s\n    key_mgmt=WPA-PSK\n"
        "    priority=1\n}\n",
        toupper((unsigned char)cc[0]), toupper((unsigned char)cc[1]), es, pq, pv, pq, FREQ_5GHZ, es,
        pq, pv, pq);
    e64_wipe(ep, sizeof(ep));
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int check_ssh_keys(const char *text) {
    static const char *T[] = {"ssh-ed25519",
                              "ssh-rsa",
                              "ecdsa-sha2-nistp256",
                              "ecdsa-sha2-nistp384",
                              "ecdsa-sha2-nistp521",
                              "sk-ssh-ed25519@openssh.com",
                              "sk-ecdsa-sha2-nistp256@openssh.com",
                              NULL};
    if (strstr(text, "PRIVATE KEY"))
        return -1;
    char *dup = (char *)malloc(strlen(text) + 1u);
    if (!dup)
        return -1;
    strcpy(dup, text);
    int cnt = 0;
    char *sv = NULL;
    for (char *ln = strtok_r(dup, "\r\n", &sv); ln; ln = strtok_r(NULL, "\r\n", &sv)) {
        while (*ln == ' ' || *ln == '\t')
            ln++;
        if (!*ln || *ln == '#')
            continue;
        char kt[64] = "", kb[2048] = "";
        uint8_t raw[1600];
        bool ok = false;
        if (sscanf(ln, "%63s %2047s", kt, kb) != 2) {
            cnt = -1;
            break;
        }
        for (int i = 0; T[i]; i++)
            if (!strcmp(kt, T[i]))
                ok = true;
        int rl = ok ? e64_b64_decode(kb, raw, sizeof(raw)) : -1;
        uint32_t tl = rl >= 4 ? be32(raw) : 9999u;
        if (rl < 4 || 4u + tl > (size_t)rl || tl != strlen(kt) || memcmp(raw + 4, kt, tl)) {
            cnt = -1;
            break;
        }
        cnt++;
    }
    free(dup);
    return cnt > 0 ? cnt : -1;
}

static int gen_ssh_key(const char *ws, const char *bn, char pub[1024]) {
    char kd[1040], pr[1088];
    e64_stat_t st;
    snprintf(kd, sizeof(kd), "%s/keys", ws);
    e64_mkdirs(kd);
    snprintf(pr, sizeof(pr), "%s/echo64-%s-id_ed25519", kd, bn);
    snprintf(pub, 1024, "%.1018s.pub", pr);
    if (E64_STAT(pub, &st) == 0 && st.st_size > 20)
        return 0;
    const char *a[] = {"ssh-keygen", "-q",     "-t", "ed25519", "-N", "",
                       "-C",         "echo64", "-f", pr,        NULL};
    return (!e64_run_argv(a) && E64_STAT(pub, &st) == 0) ? 0 : -1;
}

static int load_fit(const char *ws, const e64_board_t *b, const char *p, uint8_t **out, size_t *len,
                    char *err, size_t cap) {
    if (p && *p) {
        *out = e64_read_file(p, len);
        return *out ? 0 : e64_err(err, cap, "cannot read %s", p);
    }
    return e64_fetch_release_file(ws, b->boot_release_file, out, len, err, cap);
}

static int agent_probe(e64_gadget_t *g, const e64_board_t *b, const char *fser, probe_info_t *pi,
                       char *err, size_t cap) {
    char asha[65], cmd[256], out[8192] = "";
    int rc = -1;
    e64_sha256_hex((const uint8_t *)TARGET_AGENT_SH, strlen(TARGET_AGENT_SH), asha);
    if (b->storage == E64_STORAGE_EMMC)
        snprintf(cmd, sizeof(cmd), "sh \"$E64_ROOT/tmp/e64-agent.sh\" probe_emmc '%s'",
                 b->compatible);
    else
        snprintf(cmd, sizeof(cmd), "sh \"$E64_ROOT/tmp/e64-agent.sh\" probe '%s' %u '%s'",
                 b->compatible, b->tee_size, b->tee_sha256);
    if (e64_gadget_push(g, "/tmp/e64-agent.sh", (const uint8_t *)TARGET_AGENT_SH,
                        strlen(TARGET_AGENT_SH), asha, err, cap) < 0 ||
        e64_gadget_exec(g, cmd, 45, out, sizeof(out), &rc, err, cap) < 0 || rc != 0) {
        if (!err[0])
            e64_err(err, cap, "device probe failed: %s", out);
        return -1;
    }
    memset(pi, 0, sizeof(*pi));
    pi->ro_mode = 1;
    snprintf(pi->slot, sizeof(pi->slot), "unknown");
    snprintf(pi->writer, sizeof(pi->writer), "none");
    for (char *sv = NULL, *ln = strtok_r(out, "\r\n", &sv); ln; ln = strtok_r(NULL, "\r\n", &sv)) {
        if (!strncmp(ln, "SERIAL=", 7))
            clean_id(ln + 7, pi->serial, sizeof(pi->serial));
        else if (!strncmp(ln, "UID=", 4))
            pi->uid = atoi(ln + 4);
        else if (!strncmp(ln, "ARCH=", 5))
            snprintf(pi->arch, sizeof(pi->arch), "%s", ln + 5);
        else if (!strncmp(ln, "SLOT=", 5))
            snprintf(pi->slot, sizeof(pi->slot), "%s", ln + 5);
        else if (!strncmp(ln, "WRITER=", 7))
            snprintf(pi->writer, sizeof(pi->writer), "%s", ln + 7);
        else if (!strncmp(ln, "TMP_KB=", 7))
            pi->tmp_kb = strtoull(ln + 7, NULL, 10);
        else if (!strncmp(ln, "MEM_KB=", 7))
            pi->mem_kb = strtoull(ln + 7, NULL, 10);
        else if (!strncmp(ln, "MNT_A=", 6))
            pi->mnt_a = atoi(ln + 6) != 0;
        else if (!strncmp(ln, "RO=", 3))
            pi->ro_mode = atoi(ln + 3);
        else if (!strncmp(ln, "TEE=tee1|", 9))
            pi->tee1_ok = !strcmp(ln + 9, "ok");
        else if (!strncmp(ln, "TEE=tee2|", 9))
            pi->tee2_ok = !strcmp(ln + 9, "ok");
        else if (!strncmp(ln, "NAME=", 5))
            snprintf(pi->t5_name, sizeof(pi->t5_name), "%s", ln + 5);
        else if (!strncmp(ln, "HOST=", 5))
            snprintf(pi->hostname, sizeof(pi->hostname), "%s", ln + 5);
        else if (!strcmp(ln, "PSK=1"))
            pi->has_psk = true;
        else if (!strncmp(ln, "WIFI=", 5)) {
            char *p = strchr(ln + 5, '|');
            uint8_t hx[33];
            int hl;
            if (p) {
                *p = 0;
                snprintf(pi->wifi_path, sizeof(pi->wifi_path), "%s", ln + 5);
                hl = (p[1] != '"' && strlen(p + 1) <= 64) ? e64_hex_decode(p + 1, hx, 32) : -1;
                if (hl > 0) {
                    hx[hl] = 0;
                    snprintf(pi->wifi_ssid, sizeof(pi->wifi_ssid), "\"%s\"", (char *)hx);
                } else
                    snprintf(pi->wifi_ssid, sizeof(pi->wifi_ssid), "%s", p + 1);
            }
        } else if (!strncmp(ln, "SSH=", 4)) {
            char *p = strchr(ln + 4, '|');
            if (p) {
                *p = 0;
                snprintf(pi->ssh_path, sizeof(pi->ssh_path), "%s", ln + 4);
                pi->ssh_count = atoi(p + 1);
            }
        } else if (!strncmp(ln, "VOL=", 4) && pi->nvols < 32) {
            ubi_vol_t *v = &pi->vols[pi->nvols];
            int upd = 0;
            unsigned long long u = 0, c = 0;
            if (sscanf(ln + 4, "%31[^|]|%31[^|]|%llu|%llu|%d", v->name, v->dev, &u, &c, &upd) ==
                5) {
                v->used = u;
                v->cap = c;
                v->upd = upd != 0;
                pi->nvols++;
            }
        }
    }
    if (!pi->serial[0] && fser && fser[0])
        clean_id(fser, pi->serial, sizeof(pi->serial));
    fprintf(stderr,
            "[probe] Verified %s (serial=%s, arch=%s, slot=%s, ro=%d, %d vols, writer=%s).\n",
            b->compatible, pi->serial[0] ? pi->serial : "unknown",
            pi->arch[0] ? pi->arch : "unknown", pi->slot, pi->ro_mode, pi->nvols, pi->writer);
    return 0;
}

static e64_gadget_t *boot_and_probe(const char *ws, const e64_board_t *b, const uint8_t *fit,
                                    size_t flen, bool skip_bl2, const char *port, bool ram_only,
                                    bool allow_flash_boot, e64_mock_mode_t mock, probe_info_t *pi,
                                    char *err, size_t cap) {
    char fser[64] = "";
    if (!port || !*port) {
        uint8_t *rfit = (uint8_t *)malloc(flen);
        if (!rfit) {
            e64_err(err, cap, "OOM");
            return NULL;
        }
        if (ram_only) {
            if (e64_validate_boot_image(fit, flen, b, false, true, NULL, err, cap) < 0) {
                free(rfit);
                return NULL;
            }
            memcpy(rfit, fit, flen);
        } else if (e64_validate_boot_image(fit, flen, b, true, false, rfit, err, cap) < 0) {
            free(rfit);
            return NULL;
        }
        if (b->storage == E64_STORAGE_UBI) {
            uint8_t *rub = (uint8_t *)malloc(E64_UBOOT_SIZE);
            if (!rub || e64_load_built_firmware(ws, b, mock, NULL, rub, NULL, err, cap) < 0) {
                free(rub);
                free(rfit);
                if (!err[0])
                    e64_err(err, cap, "OOM");
                return NULL;
            }
            int brc = skip_bl2 ? 0
                               : ((memcmp(rub + 4, "MOCK", 4) &&
                                   e64_arm_bl2_el3_handoff(rub, E64_UBOOT_SIZE, b, err, cap) < 0)
                                      ? -1
                                      : e64_bl2_listen_upload(rub, E64_UBOOT_SIZE, 60, mock, err,
                                                              cap));
            free(rub);
            if (brc < 0) {
                free(rfit);
                return NULL;
            }
        }
        int frc = e64_fastboot_boot(b, rfit, flen, 30, allow_flash_boot, mock, fser, err, cap);
        free(rfit);
        if (frc < 0 || ram_only)
            return NULL;
    }
    e64_gadget_t *g = e64_gadget_connect(port, 45, mock, b, err, cap);
    if (!g)
        return NULL;
    if (agent_probe(g, b, fser, pi, err, cap) < 0) {
        e64_gadget_close(g);
        return NULL;
    }
    if (b->storage == E64_STORAGE_UBI && !strcmp(pi->writer, "none")) {
        e64_err(err, cap, "ubiupdatevol missing on target");
        e64_gadget_close(g);
        return NULL;
    }
    return g;
}

static int run_backup(const char *ws, const e64_board_t *b, e64_gadget_t *g, const probe_info_t *pi,
                      const char *dev_ov, char bdir[1024], bool *ub_ok, char *err, size_t cap) {
    char id[64] = "", ts[32], mf[4096], mp[1100];
    if (dev_ov && *dev_ov)
        clean_id(dev_ov, id, sizeof(id));
    else
        snprintf(id, sizeof(id), "%s", pi->serial);
    if (!id[0])
        return e64_err(err, cap, "device reported no serial; pass --device <id>");
    time_t now = time(NULL);
    strftime(ts, sizeof(ts), "%Y%m%dT%H%M%SZ", gmtime(&now));
    snprintf(bdir, 1024, "%s/devices/%s/backups/%s", ws, id, ts);
    e64_mkdirs(bdir);
    static const char *BV_UBI[] = {"uboot_a", "boot_a", "tee1", "tee2", "mcupm_a", "scp_a", NULL};
    static const char *BV_EMMC[] = {"boot", "recovery", "lk", "tee1", "tee2", "expdb",
                                    "misc", "MISC",     NULL};
    const char *const *bv = (b->storage == E64_STORAGE_EMMC) ? BV_EMMC : BV_UBI;
    int ml = snprintf(mf, sizeof(mf), "board=%s\nserial=%s\ncreated=%s\n", b->name, id, ts);
    *ub_ok = false;
    for (int i = 0; bv[i]; i++) {
        const ubi_vol_t *v = find_vol(pi, bv[i]);
        if (!v || !v->used || v->upd)
            continue;
        uint64_t sz = (b->storage == E64_STORAGE_UBI && !strcmp(v->name, "uboot_a") &&
                       v->used >= E64_UBOOT_SIZE)
                          ? E64_UBOOT_SIZE
                          : v->used;
        char fp[1100], sha[65] = "";
        snprintf(fp, sizeof(fp), "%s/%s.orig.img", bdir, v->name);
        fprintf(stderr, "[backup] Pulling %s (%llu B)...\n", v->name, (unsigned long long)sz);
        if (e64_gadget_pull_file(g, v->dev, sz, fp, sha, err, cap) < 0)
            return -1;
        if (ml > 0 && (size_t)ml < sizeof(mf)) {
            int add = snprintf(mf + ml, sizeof(mf) - (size_t)ml, "vol=%s|%s.orig.img|%llu|%s\n",
                               v->name, v->name, (unsigned long long)sz, sha);
            if (add < 0 || (size_t)ml + (size_t)add >= sizeof(mf))
                return e64_err(err, cap, "backup manifest too large");
            ml += add;
        }
        if ((b->storage == E64_STORAGE_UBI && !strcmp(v->name, "uboot_a")) ||
            (b->storage == E64_STORAGE_EMMC && !strcmp(v->name, "boot")))
            *ub_ok = true;
    }
    snprintf(mp, sizeof(mp), "%s/manifest.txt", bdir);
    return e64_atomic_write(mp, (const uint8_t *)mf, (size_t)ml, err, cap) < 0
               ? -1
               : (fprintf(stderr, "[backup] Saved verified backup to %s\n", bdir), 0);
}

static int flash_emmc_part(e64_gadget_t *g, const probe_info_t *pi, const char *pn,
                           const uint8_t *data, size_t len, bool allow_fw, char *err, size_t cap) {
    const ubi_vol_t *v = find_vol(pi, pn);
    if (!v || !len || len > v->cap)
        return e64_err(err, cap, "partition '%s' missing or image (%zu B) exceeds capacity", pn,
                       len);
    char sha[65], stg[128], cmd[512], out[512] = "";
    int rc = -1;
    e64_sha256_hex(data, len, sha);
    snprintf(stg, sizeof(stg), "/tmp/e64/%s.img", pn);
    fprintf(stderr, "[flash] Writing eMMC %s (%s, %zu B)...\n", pn, v->dev, len);
    if (e64_gadget_push(g, stg, data, len, sha, err, cap) < 0)
        return -1;
    snprintf(cmd, sizeof(cmd),
             "sh \"$E64_ROOT/tmp/e64-agent.sh\" flash_emmc_part '%s' '%s' %zu '%s' %d", v->dev, stg,
             len, sha, allow_fw ? 1 : 0);
    if (e64_gadget_exec(g, cmd, 180, out, sizeof(out), &rc, err, cap) < 0 || rc != 0)
        return e64_err(
            err, cap,
            strstr(out, "RES=ROLLED_BACK")
                ? "eMMC %s verification failed; autonomous rollback restored original boot"
                : "failed writing eMMC %s: %s",
            pn, out);
    fprintf(stderr, "[flash] Verified eMMC %s (sha256=%.12s... OK).\n", pn, sha);
    return 0;
}

static int flash_vol(e64_gadget_t *g, const probe_info_t *pi, const char *vn, const uint8_t *data,
                     size_t len, bool iub, char *err, size_t cap) {
    const ubi_vol_t *v = find_vol(pi, vn);
    if (!v || !len || len > v->cap)
        return e64_err(err, cap, "volume '%s' missing or image (%zu B) exceeds capacity", vn, len);
    char sha[65], stg[128], cmd[512], out[512] = "";
    int rc = -1;
    e64_sha256_hex(data, len, sha);
    snprintf(stg, sizeof(stg), "/tmp/e64/%s.img", vn);
    fprintf(stderr, "[flash] Writing %s (%s, %zu B)...\n", vn, v->dev, len);
    if (e64_gadget_push(g, stg, data, len, sha, err, cap) < 0)
        return -1;
    snprintf(cmd, sizeof(cmd), "sh \"$E64_ROOT/tmp/e64-agent.sh\" flash '%s' '%s' '%s' %zu '%s' %d",
             vn, v->dev, stg, len, sha, iub ? 1 : 0);
    if (e64_gadget_exec(g, cmd, 400, out, sizeof(out), &rc, err, cap) < 0 || rc != 0)
        return e64_err(
            err, cap,
            strstr(out, "RES=ROLLED_BACK")
                ? "uboot_a verification failed; autonomous RAM rollback restored original uboot_a"
                : "failed writing %s: %s",
            vn, out);
    fprintf(stderr, "[flash] Verified %s (sha256=%.12s... OK).\n", vn, sha);
    return 0;
}

static int push_opt(e64_gadget_t *g, const char *rp, const char *s, bool nl, char *err,
                    size_t cap) {
    if (!s || !*s)
        return 0;
    size_t l = strlen(s);
    char *buf = (char *)malloc(l + 2u), sha[65];
    if (!buf)
        return e64_err(err, cap, "OOM");
    memcpy(buf, s, l);
    if (nl)
        buf[l++] = '\n';
    buf[l] = '\0';
    e64_sha256_hex((const uint8_t *)buf, l, sha);
    int rc = e64_gadget_push(g, rp, (const uint8_t *)buf, l, sha, err, cap);
    free(buf);
    return rc;
}

#ifndef E64_NO_MAIN
typedef struct {
    char ws_dir[1024], attach_port[256], board_arg[32], profile[32], boot_path[1024],
        sys_path[1024];
    char pkgs[512], wifi_ssid[64], wifi_psk[128], wifi_cc[8], wifi_file[1024];
    char ssh_key_path[1024], t5_name[68], hostname[68], esphome_in[64], dev_id[64], bkp_dir[1024],
        vols_csv[256];
    char ssh_target[256], ssh_id_path[1024], ubiblock_path[1024];
    int ssh_port;
    const char *cmd;
    bool skip_bl2, wifi_reuse, ssh_reuse, ssh_gen, allow_fw, auto_yes, do_reboot;
    bool keep_uboot, allow_old_tee, force, dry_run;
    e64_mock_mode_t mock;
} cli_opts_t;

static void ask(const char *msg, const char *def, bool sec, char *out, size_t cap) {
    char dcopy[1024] = "";
    if (def && *def)
        snprintf(dcopy, sizeof(dcopy), "%s", def);
    fprintf(stderr, "%s%s%s%s: ", msg, dcopy[0] ? " [" : "", dcopy, dcopy[0] ? "]" : "");
    fflush(stderr);
#ifdef _WIN32
    (void)sec;
#else
    struct termios o, n;
    bool r = false;
    if (sec && tcgetattr(0, &o) == 0) {
        n = o;
        n.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(0, TCSANOW, &n);
        r = true;
    }
#endif
    if (!fgets(out, (int)cap, stdin))
        out[0] = '\0';
#ifndef _WIN32
    if (r) {
        tcsetattr(0, TCSANOW, &o);
        fprintf(stderr, "\n");
    }
#endif
    out[strcspn(out, "\r\n")] = '\0';
    if (!out[0] && dcopy[0])
        snprintf(out, cap, "%s", dcopy);
}

static bool write_gate(bool yes) {
    if (yes)
        return true;
    char a[32] = "";
    ask("Type WRITE to unlock flash writing (anything else aborts)", NULL, false, a, sizeof(a));
    return !strcmp(a, "WRITE");
}

static bool load_crown_fpga_from_backup_dir(const char *bdir, const char *exp_sha,
                                            uint8_t out_fw[E64_CROWN_FPGA_FW_LEN]) {
    char p[1200];
    size_t len = 0;
    snprintf(p, sizeof(p), "%s/%s", bdir, E64_CROWN_FPGA_FW_NAME);
    uint8_t *raw = e64_read_file(p, &len);
    if (raw) {
        bool ok = false;
        if (len == E64_CROWN_FPGA_FW_LEN) {
            char sha[65];
            e64_sha256_hex(raw, len, sha);
            if (strcmp(sha, exp_sha) == 0) {
                memcpy(out_fw, raw, E64_CROWN_FPGA_FW_LEN);
                ok = true;
            }
        }
        free(raw);
        if (ok)
            return true;
    }
    snprintf(p, sizeof(p), "%s/boot.orig.img", bdir);
    uint8_t *bimg = e64_read_file(p, &len);
    if (bimg) {
        bool ok = (e64_extract_crown_fpga(bimg, len, exp_sha, out_fw, NULL, 0) == 0);
        free(bimg);
        if (ok)
            return true;
    }
    return false;
}

static bool find_crown_fpga_on_host(const char *bdir, const char *exp_sha,
                                    uint8_t out_fw[E64_CROWN_FPGA_FW_LEN]) {
    if (load_crown_fpga_from_backup_dir(bdir, exp_sha, out_fw))
        return true;
    /* Reinstall fallback: scan prior timestamped backup dirs under <device>/backups/ */
    char parent[1024];
    snprintf(parent, sizeof(parent), "%s", bdir);
    char *sl = strrchr(parent, '/'), *bs = strrchr(parent, '\\');
    if (bs && (!sl || bs > sl))
        sl = bs;
    if (!sl || sl == parent)
        return false;
    *sl = '\0';
#ifdef _WIN32
    char pat[1040];
    snprintf(pat, sizeof(pat), "%s\\*", parent);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    bool ok = false;
    do {
        if (fd.cFileName[0] == '.' || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            continue;
        char sub[1536];
        int nw = snprintf(sub, sizeof(sub), "%s/%s", parent, fd.cFileName);
        if (nw < 0 || (size_t)nw >= sizeof(sub))
            continue;
        if (load_crown_fpga_from_backup_dir(sub, exp_sha, out_fw)) {
            ok = true;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return ok;
#else
    DIR *d = opendir(parent);
    if (!d)
        return false;
    bool ok = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        char sub[1536];
        int nw = snprintf(sub, sizeof(sub), "%s/%s", parent, de->d_name);
        if (nw < 0 || (size_t)nw >= sizeof(sub))
            continue;
        if (load_crown_fpga_from_backup_dir(sub, exp_sha, out_fw)) {
            ok = true;
            break;
        }
    }
    closedir(d);
    return ok;
#endif
}

static int exec_install(cli_opts_t *o, bool wiz, char *err, size_t cap) {
    const e64_board_t *b = e64_find_board(o->board_arg);
    if (!b)
        return e64_err(err, cap, "unknown board '%s'", o->board_arg);
    uint8_t *nub = NULL, *tee = NULL, *fit = NULL, *sqfs = NULL;
    char *skeys = NULL, wpa[1024] = "", psk[45] = "", ehost[68] = "", world[512] = "", sfn[64];
    size_t fl = 0, sl = 0;
    int ret = -1;
    if (b->storage == E64_STORAGE_UBI) {
        nub = (uint8_t *)malloc(E64_UBOOT_SIZE);
        tee = (uint8_t *)malloc(b->tee_size);
        if (!nub || !tee ||
            e64_load_built_firmware(o->ws_dir, b, o->mock, nub, NULL, tee, err, cap) < 0) {
            if (!err[0])
                e64_err(err, cap, "OOM");
            goto out;
        }
    }
    if (resolve_profile_image(b->name, o->profile, o->pkgs, o->sys_path[0] != '\0', sfn,
                              sizeof(sfn), world, sizeof(world), err, cap) < 0)
        goto out;
    if (check_country_code(o->wifi_cc) < 0) {
        e64_err(err, cap, "invalid --wifi-country (expected 2-letter ISO code)");
        goto out;
    }
    if (load_fit(o->ws_dir, b, o->boot_path, &fit, &fl, err, cap) < 0)
        goto out;
    if (o->sys_path[0]) {
        sqfs = e64_read_file(o->sys_path, &sl);
        if (!sqfs) {
            e64_err(err, cap, "cannot read %s", o->sys_path);
            goto out;
        }
    } else if (e64_fetch_release_file(o->ws_dir, sfn, &sqfs, &sl, err, cap) < 0)
        goto out;
    if (sl < 4 || memcmp(sqfs, "hsqs", 4) || sl > b->system_max ||
        e64_validate_boot_image(fit, fl, b, false, false, NULL, err, cap) < 0) {
        if (!err[0])
            e64_err(err, cap, "invalid SquashFS image");
        goto out;
    }
    if (o->wifi_file[0]) {
        size_t wl = 0;
        uint8_t *wf = e64_read_file(o->wifi_file, &wl);
        if (!wf || !wl || wl >= sizeof(wpa)) {
            free(wf);
            e64_err(err, cap, "invalid --wifi-file");
            goto out;
        }
        memcpy(wpa, wf, wl);
        wpa[wl] = '\0';
        free(wf);
    } else if (o->wifi_ssid[0] &&
               build_wpa(o->wifi_ssid, o->wifi_psk, o->wifi_cc[0] ? o->wifi_cc : "US", wpa,
                         sizeof(wpa)) < 0) {
        e64_err(err, cap, "invalid Wi-Fi credentials");
        goto out;
    }
    if (o->ssh_gen && gen_ssh_key(o->ws_dir, b->name, o->ssh_key_path) < 0) {
        e64_err(err, cap, "ssh-keygen failed");
        goto out;
    }
    if (o->ssh_key_path[0]) {
        size_t kl = 0;
        skeys = (char *)e64_read_file(o->ssh_key_path, &kl);
        if (!skeys || check_ssh_keys(skeys) < 0) {
            e64_err(err, cap, "invalid SSH public key");
            goto out;
        }
    }
    for (const char *p = o->t5_name; *p; p++)
        if ((unsigned char)*p < 32 || strlen(o->t5_name) > 64) {
            e64_err(err, cap, "invalid --name");
            goto out;
        }
    if (o->hostname[0]) {
        if (check_host(o->hostname) < 0) {
            e64_err(err, cap, "invalid hostname");
            goto out;
        }
        snprintf(ehost, sizeof(ehost), "%s", o->hostname);
    } else if (o->t5_name[0])
        derive_host(o->t5_name, ehost);
    if (o->esphome_in[0] && parse_psk(o->esphome_in, psk) < 0) {
        e64_err(err, cap, "invalid ESPHome key");
        goto out;
    }

    probe_info_t pi;
    e64_gadget_t *g = boot_and_probe(o->ws_dir, b, fit, fl, o->skip_bl2, o->attach_port, false,
                                     o->force, o->mock, &pi, err, cap);
    if (!g)
        goto out;
    if (b->storage == E64_STORAGE_EMMC) {
        const ubi_vol_t *vboot = find_vol(&pi, "boot"), *vsys = find_vol(&pi, "system"),
                        *vvnd = find_vol(&pi, "vendor"), *vdata = find_vol(&pi, "userdata");
        if (!vboot || !vsys) {
            e64_err(err, cap, "eMMC GPT missing required 'boot' or 'system' partition");
            e64_gadget_close(g);
            goto out;
        }
        if (wiz && o->wifi_reuse && !pi.wifi_path[0]) {
            ask("No saved Wi-Fi on /data — enter SSID (blank to skip)", NULL, false, o->wifi_ssid,
                sizeof(o->wifi_ssid));
            o->wifi_reuse = false;
            if (o->wifi_ssid[0]) {
                ask("Wi-Fi password", NULL, true, o->wifi_psk, sizeof(o->wifi_psk));
                ask("2-letter country code", "US", false, o->wifi_cc, sizeof(o->wifi_cc));
                if (build_wpa(o->wifi_ssid, o->wifi_psk, o->wifi_cc, wpa, sizeof(wpa)) < 0) {
                    e64_err(err, cap, "invalid Wi-Fi");
                    e64_gadget_close(g);
                    goto out;
                }
            }
        }
        if ((o->wifi_reuse && !pi.wifi_path[0]) || (o->ssh_reuse && !pi.ssh_path[0])) {
            e64_err(err, cap, "requested /data credentials not found");
            e64_gadget_close(g);
            goto out;
        }
        char bdir[1024] = "";
        bool boot_bkp = false;
        if (run_backup(o->ws_dir, b, g, &pi, o->dev_id, bdir, &boot_bkp, err, cap) < 0 ||
            !boot_bkp) {
            if (!err[0])
                e64_err(err, cap, "verified eMMC boot partition backup required");
            e64_gadget_close(g);
            goto out;
        }
        /* Extract & verify FPGA bitstream on host from boot.orig.img (or prior backup on reinstall),
         * push to target, then copy & verify essential MT7668 wireless firmware RO before formatting. */
        char fpga_sha[65];
        snprintf(fpga_sha, sizeof(fpga_sha), "%s", E64_CROWN_FPGA_FW_SHA256);
#ifndef _WIN32
        if (o->mock != E64_MOCK_NONE) {
            uint8_t *tmp_fpga = (uint8_t *)malloc(E64_CROWN_FPGA_FW_LEN);
            if (tmp_fpga) {
                make_mock_crown_fpga(tmp_fpga, fpga_sha);
                free(tmp_fpga);
            }
        }
#endif
        uint8_t *fpga_fw = (uint8_t *)malloc(E64_CROWN_FPGA_FW_LEN);
        if (!fpga_fw) {
            e64_err(err, cap, "OOM");
            e64_gadget_close(g);
            goto out;
        }
        if (find_crown_fpga_on_host(bdir, fpga_sha, fpga_fw)) {
            char bfw[1100], rfw[128];
            snprintf(bfw, sizeof(bfw), "%s/%s", bdir, E64_CROWN_FPGA_FW_NAME);
            (void)e64_atomic_write(bfw, fpga_fw, E64_CROWN_FPGA_FW_LEN, NULL, 0);
            snprintf(rfw, sizeof(rfw), "/tmp/e64/fw/%s", E64_CROWN_FPGA_FW_NAME);
            fprintf(stderr, "[firmware] Host verified %s (sha256=%.12s...); pushing to target...\n",
                    E64_CROWN_FPGA_FW_NAME, fpga_sha);
            if (e64_gadget_push(g, rfw, fpga_fw, E64_CROWN_FPGA_FW_LEN, fpga_sha, err, cap) < 0) {
                free(fpga_fw);
                e64_gadget_close(g);
                goto out;
            }
        }
        free(fpga_fw);
        char fwcmd[768], fwout[512] = "";
        int fwrc = -1;
        snprintf(fwcmd, sizeof(fwcmd),
                 "sh \"$E64_ROOT/tmp/e64-agent.sh\" extract_fw '%s' '%s' '%s' '%s' '/tmp/e64/fw'",
                 vsys->dev, vvnd ? vvnd->dev : "", E64_CROWN_FPGA_FW_NAME, fpga_sha);
        fprintf(stderr, "[firmware] Extracting unit wireless firmware (read-only)...\n");
        if (e64_gadget_exec(g, fwcmd, 60, fwout, sizeof(fwout), &fwrc, err, cap) < 0 || fwrc != 0) {
            e64_err(err, cap, "unit firmware extraction failed: %s", fwout);
            e64_gadget_close(g);
            goto out;
        }
        fprintf(stderr, "\n=== Frozen eMMC Write Plan (%s / serial %s) ===\n", b->name,
                pi.serial[0] ? pi.serial : "unknown");
        fprintf(stderr, "  - system (%s) -> ext4 /store/slots/a/{boot.img,system.sqfs} + /store/fw/\n",
                vsys->dev);
        fprintf(stderr, "  - boot   (%s) <- %zu B Android boot.img [LAST + VERIFIED]\n", vboot->dev,
                fl);
        if (!write_gate(o->auto_yes)) {
            fprintf(stderr, "Aborted (zero flash writes).\n");
            ret = 0;
            e64_gadget_close(g);
            goto out;
        }
        char bsha[65], ssha[65];
        e64_sha256_hex(fit, fl, bsha);
        e64_sha256_hex(sqfs, sl, ssha);
        if (e64_gadget_push(g, "/tmp/e64/boot.img", fit, fl, bsha, err, cap) < 0 ||
            e64_gadget_push(g, "/tmp/e64/system.sqfs", sqfs, sl, ssha, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/wpa.conf", wpa, false, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/authorized_keys", skeys, false, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/world", world, false, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/name", o->t5_name, true, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/hostname", ehost, true, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/psk", psk, true, err, cap) < 0) {
            e64_gadget_close(g);
            goto out;
        }
        const char *wm = wpa[0] ? "new" : (o->wifi_reuse ? "reuse" : "none"),
                   *sm = skeys ? "new" : (o->ssh_reuse ? "reuse" : "none");
        char scmd[1024], sout[512] = "";
        int src = -1;
        snprintf(scmd, sizeof(scmd),
                 "sh \"$E64_ROOT/tmp/e64-agent.sh\" seed_emmc '%s' '%s' a '/tmp/e64/boot.img' '%s' "
                 "'/tmp/e64/system.sqfs' '%s' '/tmp/e64/fw' '%s' '%s' '%s' '%s' '%s'",
                 vsys->dev, vdata ? vdata->dev : "", bsha, ssha, wm, pi.wifi_path, o->wifi_cc, sm,
                 pi.ssh_path);
        fprintf(stderr, "[store] Staging eMMC slot A + firmware + credentials...\n");
        if (e64_gadget_exec(g, scmd, 240, sout, sizeof(sout), &src, err, cap) < 0 || src != 0) {
            e64_err(err, cap, "eMMC store staging failed: %s", sout);
            e64_gadget_close(g);
            goto out;
        }
        char fcmd[512], fout[512] = "";
        int frc = -1;
        snprintf(fcmd, sizeof(fcmd),
                 "sh \"$E64_ROOT/tmp/e64-agent.sh\" flash_emmc_part '%s' '/tmp/e64/boot.img' %zu '%s' 0",
                 vboot->dev, fl, bsha);
        fprintf(stderr, "[flash] Writing eMMC boot (%s, %zu B)...\n", vboot->dev, fl);
        if (e64_gadget_exec(g, fcmd, 180, fout, sizeof(fout), &frc, err, cap) < 0 || frc != 0) {
            e64_err(err, cap,
                    strstr(fout, "RES=ROLLED_BACK")
                        ? "eMMC boot verification failed; autonomous rollback restored original boot"
                        : "failed writing eMMC boot: %s",
                    fout);
            e64_gadget_close(g);
            goto out;
        }
        fprintf(stderr, "[flash] Verified eMMC boot (sha256=%.12s... OK).\n", bsha);
        goto finish_install;
    }
    if (pi.nvols == 0 || pi.ro_mode != 0) {
        e64_err(
            err, cap,
            pi.nvols == 0
                ? "ubi0 failed to attach (corrupted UBI on mtd7); use 'echo64 rescue' to inspect"
                : "ubi0 is read-only");
        e64_gadget_close(g);
        goto out;
    }
    if (wiz && o->wifi_reuse && !pi.wifi_path[0]) {
        ask("No saved Wi-Fi on /data — enter SSID (blank to skip)", NULL, false, o->wifi_ssid,
            sizeof(o->wifi_ssid));
        o->wifi_reuse = false;
        if (o->wifi_ssid[0]) {
            ask("Wi-Fi password", NULL, true, o->wifi_psk, sizeof(o->wifi_psk));
            ask("2-letter country code", "US", false, o->wifi_cc, sizeof(o->wifi_cc));
            if (build_wpa(o->wifi_ssid, o->wifi_psk, o->wifi_cc, wpa, sizeof(wpa)) < 0) {
                e64_err(err, cap, "invalid Wi-Fi");
                e64_gadget_close(g);
                goto out;
            }
        }
    }
    if ((o->wifi_reuse && !pi.wifi_path[0]) || (o->ssh_reuse && !pi.ssh_path[0])) {
        e64_err(err, cap, "requested /data credentials not found");
        e64_gadget_close(g);
        goto out;
    }
    char bdir[1024] = "";
    bool ub_bkp = false;
    const ubi_vol_t *ubv = find_vol(&pi, "uboot_a");
    bool need_ub = ubv && ubv->used > 0 && !ubv->upd;
    if (!need_ub)
        fprintf(
            stderr,
            "[backup] Note: uboot_a on device is empty/interrupted; recovering without uboot_a backup.\n");
    if (run_backup(o->ws_dir, b, g, &pi, o->dev_id, bdir, &ub_bkp, err, cap) < 0 ||
        (need_ub && !ub_bkp)) {
        if (!err[0])
            e64_err(err, cap, "verified uboot_a backup required");
        e64_gadget_close(g);
        goto out;
    }
    fprintf(stderr, "\n=== Frozen Write Plan (%s / serial %s) ===\n", b->name,
            pi.serial[0] ? pi.serial : "unknown");
    if (!pi.tee1_ok || !pi.tee2_ok)
        fprintf(stderr, "  - tee1/tee2 <- 8349 tee1.img (%u B)\n", b->tee_size);
    fprintf(
        stderr,
        "  - boot_a    <- %zu B\n  - system_a  <- %zu B\n  - uboot_a   <- %u B [LAST + RAM ROLLBACK]\n",
        fl, sl, E64_UBOOT_SIZE);
    if (!write_gate(o->auto_yes)) {
        fprintf(stderr, "Aborted (zero flash writes).\n");
        ret = 0;
        e64_gadget_close(g);
        goto out;
    }

    if ((!pi.tee1_ok && flash_vol(g, &pi, "tee1", tee, b->tee_size, false, err, cap) < 0) ||
        (!pi.tee2_ok && flash_vol(g, &pi, "tee2", tee, b->tee_size, false, err, cap) < 0) ||
        flash_vol(g, &pi, "boot_a", fit, fl, false, err, cap) < 0 ||
        flash_vol(g, &pi, "system_a", sqfs, sl, false, err, cap) < 0 ||
        flash_vol(g, &pi, "uboot_a", nub, E64_UBOOT_SIZE, true, err, cap) < 0) {
        e64_gadget_close(g);
        goto out;
    }
    const char *wm = wpa[0] ? "new" : (o->wifi_reuse ? "reuse" : "none"),
               *sm = skeys ? "new" : (o->ssh_reuse ? "reuse" : "none");
    char scmd[768], sout[512] = "";
    int src = -1;
    if (push_opt(g, "/tmp/e64/wpa.conf", wpa, false, err, cap) < 0 ||
        push_opt(g, "/tmp/e64/authorized_keys", skeys, false, err, cap) < 0 ||
        push_opt(g, "/tmp/e64/world", world, false, err, cap) < 0 ||
        push_opt(g, "/tmp/e64/name", o->t5_name, true, err, cap) < 0 ||
        push_opt(g, "/tmp/e64/hostname", ehost, true, err, cap) < 0 ||
        push_opt(g, "/tmp/e64/psk", psk, true, err, cap) < 0) {
        e64_gadget_close(g);
        goto out;
    }
    if (strcmp(wm, "none") || strcmp(sm, "none") || o->t5_name[0] || ehost[0] || psk[0] ||
        world[0]) {
        snprintf(scmd, sizeof(scmd),
                 "sh \"$E64_ROOT/tmp/e64-agent.sh\" seed '%s' '%s' '%s' '%s' '%s'", wm,
                 pi.wifi_path, o->wifi_cc, sm, pi.ssh_path);
        if (e64_gadget_exec(g, scmd, 30, sout, sizeof(sout), &src, err, cap) < 0 || src != 0) {
            e64_err(err, cap, "/data seeding failed: %s", sout);
            e64_gadget_close(g);
            goto out;
        }
    }
finish_install:
    fprintf(stderr, "\n=== Done! SSH: ssh root@%s.local ===\n",
            ehost[0] ? ehost : (pi.hostname[0] ? pi.hostname : b->name));
    if (psk[0])
        fprintf(stderr, "  ESPHome key: %s\n", psk);
    if (wiz && !o->do_reboot && o->mock == E64_MOCK_NONE) {
        char a[16] = "";
        ask("Action (r = reboot, s = rescue shell, q = quit)", "r", false, a, sizeof(a));
        if (a[0] == 's')
            e64_gadget_shell(g, err, cap);
        else if (a[0] == 'r')
            o->do_reboot = true;
    }
    if (o->do_reboot) {
        int rrc = 0;
        char ro[64];
        (void)e64_gadget_exec(g, "(sleep 1; reboot -f) >/dev/null 2>&1 &", 5, ro, sizeof(ro), &rrc,
                              NULL, 0);
    }
    e64_gadget_close(g);
    ret = 0;
out:
    e64_wipe(wpa, sizeof(wpa));
    e64_wipe(psk, sizeof(psk));
    e64_wipe(o->wifi_psk, sizeof(o->wifi_psk));
    free(fit);
    free(sqfs);
    free(nub);
    free(tee);
    free(skeys);
    return ret;
}

static int exec_restore(cli_opts_t *o, char *err, size_t cap) {
    const e64_board_t *b = e64_find_board(o->board_arg);
    if (!b || !o->bkp_dir[0])
        return e64_err(err, cap, "restore requires --board and --backup <dir>");
    char mp[1100], bser[64] = "", bboard[64] = "";
    snprintf(mp, sizeof(mp), "%s/manifest.txt", o->bkp_dir);
    size_t ml = 0, fl = 0;
    char *mt = (char *)e64_read_file(mp, &ml);
    if (!mt)
        return e64_err(err, cap, "cannot read %s", mp);
    uint8_t *fit = NULL;
    if (load_fit(o->ws_dir, b, o->boot_path, &fit, &fl, err, cap) < 0) {
        free(mt);
        return -1;
    }
    probe_info_t pi;
    e64_gadget_t *g = boot_and_probe(o->ws_dir, b, fit, fl, o->skip_bl2, o->attach_port, false,
                                     o->force, o->mock, &pi, err, cap);
    free(fit);
    if (!g) {
        free(mt);
        return -1;
    }
    struct {
        char vol[32], file[64], sha[65];
        uint64_t sz;
    } e[16];
    int ne = 0, ord[16], no = 0, ubi = -1;
    char *sv = NULL;
    for (char *ln = strtok_r(mt, "\r\n", &sv); ln; ln = strtok_r(NULL, "\r\n", &sv)) {
        unsigned long long sz = 0;
        if (!strncmp(ln, "board=", 6))
            snprintf(bboard, sizeof(bboard), "%s", ln + 6);
        else if (!strncmp(ln, "serial=", 7))
            snprintf(bser, sizeof(bser), "%s", ln + 7);
        else if (!strncmp(ln, "vol=", 4) && ne < 16 &&
                 sscanf(ln + 4, "%31[^|]|%63[^|]|%llu|%64s", e[ne].vol, e[ne].file, &sz,
                        e[ne].sha) == 4)
            e[ne++].sz = sz;
    }
    free(mt);
    if ((bboard[0] && strcmp(bboard, b->name) != 0) ||
        (!bboard[0] && b->storage == E64_STORAGE_EMMC)) {
        e64_gadget_close(g);
        return e64_err(err, cap, "refusing cross-board restore (manifest board '%s' != '%s')",
                       bboard[0] ? bboard : "missing", b->name);
    }
    if (bser[0] && pi.serial[0] && strcmp(bser, pi.serial)) {
        e64_gadget_close(g);
        return e64_err(err, cap, "refusing cross-serial restore (%s != %s)", bser, pi.serial);
    }
    const char *want = o->vols_csv[0]
                           ? o->vols_csv
                           : (b->storage == E64_STORAGE_EMMC ? "boot,recovery"
                                                             : "boot_a,system_a,uboot_a");
    const char *fw_list =
        b->storage == E64_STORAGE_EMMC
            ? "lk,lk2,tee1,tee2,expdb,kb,dkb,seccfg,proinfo,nvram,preloader,mmcblk0,mmcblk0boot0,"
              "mmcblk0boot1"
            : "tee1,tee2,mcupm_a,scp_a";
    for (int i = 0; i < ne; i++) {
        if (!csv_has(want, e[i].vol))
            continue;
        if (csv_has(fw_list, e[i].vol) && !o->allow_fw) {
            e64_gadget_close(g);
            return e64_err(err, cap, "refusing firmware restore of '%s' without --allow-firmware",
                           e[i].vol);
        }
        if (!strcmp(e[i].vol, "uboot_a"))
            ubi = i;
        else
            ord[no++] = i;
    }
    if (ubi >= 0)
        ord[no++] = ubi;
    if (!no) {
        e64_gadget_close(g);
        return e64_err(err, cap, "no matching volumes in backup");
    }
    if (!write_gate(o->auto_yes)) {
        e64_gadget_close(g);
        return 0;
    }
    for (int k = 0; k < no; k++) {
        int i = ord[k];
        char fp[1100], act[65];
        snprintf(fp, sizeof(fp), "%s/%s", o->bkp_dir, e[i].file);
        size_t bl = 0;
        uint8_t *bd = e64_read_file(fp, &bl);
        if (!bd) {
            e64_gadget_close(g);
            return e64_err(err, cap, "missing %s", fp);
        }
        e64_sha256_hex(bd, bl, act);
        int frc = strcmp(act, e[i].sha) ? e64_err(err, cap, "corrupt %s", fp)
                  : b->storage == E64_STORAGE_EMMC
                      ? flash_emmc_part(g, &pi, e[i].vol, bd, bl, o->allow_fw, err, cap)
                      : flash_vol(g, &pi, e[i].vol, bd, bl, !strcmp(e[i].vol, "uboot_a"), err, cap);
        free(bd);
        if (frc < 0) {
            e64_gadget_close(g);
            return -1;
        }
    }
    e64_gadget_close(g);
    fprintf(stderr, "[restore] Complete and verified.\n");
    return 0;
}

static int exec_migrate(cli_opts_t *o, char *err, size_t cap) {
    if (!o->ssh_target[0])
        return e64_err(err, cap, "migrate requires <root@host>");
    if (o->board_arg[0] && strcmp(o->board_arg, "cannoli") != 0)
        return e64_err(err, cap,
                       "Wi-Fi SSH migration supports Echo Dot 5th Gen (cannoli) 32-bit TECHO5 only");
    const e64_board_t *b = &E64_BOARDS[0];
    uint8_t *fit = NULL, *sqfs = NULL, *orig_ub = NULL, *nand_ub = NULL, *ram_ub = NULL,
            *ubb = NULL;
    char *skeys = NULL, sfn[64], world[512] = "", bdir[1152] = "", orig_p[1216], pat_p[1216],
         mf_p[1216], osha[65] = "", psha[65] = "";
    size_t fl = 0, sl = 0, ubl = 0, ul = 0;
    int ret = -1;
    e64_gadget_t *g = NULL;

    if (resolve_profile_image("cannoli", o->profile, o->pkgs, o->sys_path[0] != '\0', sfn,
                              sizeof(sfn), world, sizeof(world), err, cap) < 0)
        goto out;
    if (check_country_code(o->wifi_cc) < 0) {
        e64_err(err, cap, "invalid --wifi-country (expected 2-letter ISO code)");
        goto out;
    }
    if (o->ssh_key_path[0]) {
        size_t kl = 0;
        skeys = (char *)e64_read_file(o->ssh_key_path, &kl);
        if (!skeys) {
            e64_err(err, cap, "cannot read %s", o->ssh_key_path);
            goto out;
        }
        if (strstr(skeys, "PRIVATE KEY")) {
            e64_err(err, cap,
                    "--ssh-key takes a public .pub key; pass -i / --ssh-identity <key> for SSH login");
            goto out;
        }
        if (check_ssh_keys(skeys) < 0) {
            e64_err(err, cap, "invalid SSH public key");
            goto out;
        }
    }
    if (o->ubiblock_path[0]) {
        ubb = e64_read_file(o->ubiblock_path, &ubl);
        if (!ubb || !ubl) {
            e64_err(err, cap, "cannot read --ubiblock %s", o->ubiblock_path);
            goto out;
        }
    }
    if (load_fit(o->ws_dir, b, o->boot_path, &fit, &fl, err, cap) < 0)
        goto out;
    if (o->sys_path[0]) {
        sqfs = e64_read_file(o->sys_path, &sl);
        if (!sqfs) {
            e64_err(err, cap, "cannot read %s", o->sys_path);
            goto out;
        }
    } else if (e64_fetch_release_file(o->ws_dir, sfn, &sqfs, &sl, err, cap) < 0)
        goto out;
    if (sl < 4 || memcmp(sqfs, SQFS_MAGIC, 4) || sl > E64_SYSTEM_MAX ||
        e64_validate_boot_fit(fit, fl, b, false, false, NULL, err, cap) < 0) {
        if (!err[0])
            e64_err(err, cap, "invalid SquashFS image");
        goto out;
    }

    g = e64_ssh_connect(o->ssh_target, o->ssh_id_path, o->ssh_port, o->mock, b, err, cap);
    if (!g)
        goto out;
    if (ubb) {
        char usha[65], co[128];
        int crc = -1;
        e64_sha256_hex(ubb, ubl, usha);
        if (e64_gadget_push(g, "/tmp/e64/ubiblock-update", ubb, ubl, usha, err, cap) < 0 ||
            e64_gadget_exec(g, "chmod 700 \"$E64_ROOT/tmp/e64/ubiblock-update\"", 10, co,
                            sizeof(co), &crc, err, cap) < 0 ||
            crc != 0) {
            if (!err[0])
                e64_err(err, cap, "failed staging --ubiblock binary");
            goto out;
        }
    }
    probe_info_t pi;
    if (agent_probe(g, b, "", &pi, err, cap) < 0)
        goto out;
    if (o->mock == E64_MOCK_NONE && pi.uid != 0) {
        e64_err(err, cap, "SSH user must be root (got uid=%d)", pi.uid);
        goto out;
    }
    if (!strcmp(pi.arch, "aarch64") && !o->force) {
        e64_err(err, cap,
                "unit already runs 64-bit Linux; use 'echo64-ota' instead (or pass --force)");
        goto out;
    }
    if (strcmp(pi.slot, "_b") != 0 && !o->force) {
        e64_err(err, cap,
                "expected active slot _b (32-bit TECHO5), found '%s' (pass --force to override)",
                pi.slot);
        goto out;
    }
    if (pi.nvols == 0 || pi.ro_mode != 0) {
        e64_err(err, cap, "ubi0 is missing or read-only");
        goto out;
    }
    if (pi.mnt_a) {
        e64_err(err, cap, "slot A volume is mounted; refusing to overwrite");
        goto out;
    }
    const ubi_vol_t *vb = find_vol(&pi, "boot_a"), *vs = find_vol(&pi, "system_a"),
                    *vu = find_vol(&pi, "uboot_a");
    if (!vb || !vs || !vu || vb->upd || vs->upd || vu->upd || fl > vb->cap || sl > vs->cap ||
        vu->used != E64_UBOOT_SIZE) {
        e64_err(err, cap, "slot A volumes invalid, interrupted, or too small");
        goto out;
    }
    if ((!pi.tee1_ok || !pi.tee2_ok) && !o->allow_old_tee) {
        e64_err(err, cap,
                "tee1/tee2 do not hold 8349 BL31; upgrade to 8349 first or pass --allow-old-tee");
        goto out;
    }
    if (!strcmp(pi.writer, "none")) {
        e64_err(err, cap,
                "unit has neither ubiupdatevol nor 'ubiblock update'; pass --ubiblock <arm-binary>");
        goto out;
    }
    uint64_t need_tmp = ((fl > sl ? fl : sl) / 1024u) + 8192u;
    uint64_t need_mem =
        ((uint64_t)(strcmp(pi.writer, "ubiupdatevol") ? 2u : 1u) * (sl / 1024u)) + 32768u;
    if (pi.tmp_kb > 0 && pi.tmp_kb < need_tmp) {
        e64_err(err, cap, "insufficient /tmp staging space (%llu KiB < %llu KiB)",
                (unsigned long long)pi.tmp_kb, (unsigned long long)need_tmp);
        goto out;
    }
    if (pi.mem_kb > 0 && pi.mem_kb < need_mem) {
        e64_err(err, cap, "insufficient MemAvailable (%llu MiB < %llu MiB)",
                (unsigned long long)(pi.mem_kb / 1024u), (unsigned long long)(need_mem / 1024u));
        goto out;
    }

    char ts[32], id[64] = "";
    time_t now = time(NULL);
    strftime(ts, sizeof(ts), "%Y%m%dT%H%M%SZ", gmtime(&now));
    if (o->bkp_dir[0])
        snprintf(bdir, sizeof(bdir), "%s", o->bkp_dir);
    else {
        clean_id(o->dev_id[0] ? o->dev_id : (pi.serial[0] ? pi.serial : "cannoli-ssh"), id,
                 sizeof(id));
        snprintf(bdir, sizeof(bdir), "%s/devices/%s/backups/%s", o->ws_dir, id, ts);
    }
    e64_mkdirs(bdir);
    snprintf(orig_p, sizeof(orig_p), "%s/uboot_a.orig.img", bdir);
    e64_stat_t ost;
    if (E64_STAT(orig_p, &ost) == 0)
        snprintf(orig_p, sizeof(orig_p), "%s/uboot_a.orig.%s.img", bdir, ts);
    fprintf(stderr, "[backup] Pulling uboot_a (%s, %u B)...\n", vu->dev, E64_UBOOT_SIZE);
    if (e64_gadget_pull_file(g, vu->dev, E64_UBOOT_SIZE, orig_p, osha, err, cap) < 0)
        goto out;
    orig_ub = e64_read_file(orig_p, &ul);
    nand_ub = (uint8_t *)malloc(E64_UBOOT_SIZE);
    ram_ub = (uint8_t *)malloc(E64_UBOOT_SIZE);
    if (!orig_ub || ul != E64_UBOOT_SIZE || !nand_ub || !ram_ub) {
        e64_err(err, cap, "OOM");
        goto out;
    }
    if (e64_canonicalize_uboot(orig_ub, E64_UBOOT_SIZE, b, nand_ub, ram_ub, err, cap) < 0)
        goto out;
    e64_sha256_hex(nand_ub, E64_UBOOT_SIZE, psha);
    snprintf(pat_p, sizeof(pat_p), "%s/uboot_a.echo64.img", bdir);
    if (e64_atomic_write(pat_p, nand_ub, E64_UBOOT_SIZE, err, cap) < 0)
        goto out;
    char mf[512];
    int mfl = snprintf(mf, sizeof(mf), "board=cannoli\nserial=%s\ncreated=%s\nvol=uboot_a|%s|%u|%s\n",
                       pi.serial[0] ? pi.serial : "unknown", ts, strrchr(orig_p, '/') + 1,
                       E64_UBOOT_SIZE, osha);
    snprintf(mf_p, sizeof(mf_p), "%s/manifest.txt", bdir);
    if (E64_STAT(mf_p, &ost) != 0 &&
        e64_atomic_write(mf_p, (const uint8_t *)mf, (size_t)mfl, err, cap) < 0)
        goto out;

    bool changed = memcmp(orig_ub, nand_ub, E64_UBOOT_SIZE) != 0;
    bool write_ub = changed && !o->keep_uboot;
    fprintf(stderr, "[backup] Saved original uboot_a -> %s (sha256=%.16s..., changed=%s).\n",
            orig_p, osha, changed ? "yes" : "no");
    if (o->dry_run) {
        fprintf(stderr, "Dry-run passed cleanly (zero flash writes).\n");
        ret = 0;
        goto cleanup_remote;
    }
    fprintf(stderr, "\n=== Frozen SSH Migration Plan (cannoli / %s) ===\n", o->ssh_target);
    fprintf(stderr, "  - boot_a    (%s) <- %zu B\n  - system_a  (%s) <- %zu B\n", vb->dev, fl,
            vs->dev, sl);
    fprintf(stderr, "  - uboot_a   (%s) <- %s\n", vu->dev,
            write_ub ? "unlock + default slot A (Vol+ keeps 32-bit TECHO5 on slot B) [LAST]"
                     : "unchanged");
    if (!write_gate(o->auto_yes)) {
        fprintf(stderr, "Aborted (zero flash writes).\n");
        ret = 0;
        goto cleanup_remote;
    }

    if (flash_vol(g, &pi, "boot_a", fit, fl, false, err, cap) < 0 ||
        flash_vol(g, &pi, "system_a", sqfs, sl, false, err, cap) < 0 ||
        (write_ub && flash_vol(g, &pi, "uboot_a", nand_ub, E64_UBOOT_SIZE, true, err, cap) < 0))
        goto cleanup_remote;

    bool need_w = pi.wifi_path[0] && !strstr(pi.wifi_path, "/techo5-linux/wpa_supplicant.conf");
    bool need_s = skeys != NULL ||
                  (pi.ssh_path[0] && !strstr(pi.ssh_path, "/cannoli64/authorized_keys") &&
                   !strstr(pi.ssh_path, "/techo5-linux/authorized_keys") &&
                   !strstr(pi.ssh_path, "/misc/echolocal/ssh/authorized_keys"));
    if (need_w || need_s || world[0]) {
        char scmd[768], sout[256] = "";
        int src = -1;
        if (push_opt(g, "/tmp/e64/authorized_keys", skeys, false, err, cap) < 0 ||
            push_opt(g, "/tmp/e64/world", world, false, err, cap) < 0)
            goto cleanup_remote;
        snprintf(scmd, sizeof(scmd),
                 "sh \"$E64_ROOT/tmp/e64-agent.sh\" seed '%s' '%s' '%s' '%s' '%s'",
                 need_w ? "reuse" : "none", pi.wifi_path, o->wifi_cc,
                 skeys ? "new" : (need_s ? "reuse" : "none"), pi.ssh_path);
        if (e64_gadget_exec(g, scmd, 20, sout, sizeof(sout), &src, err, cap) < 0 || src != 0) {
            e64_err(err, cap, "/data credential sync failed: %s", sout);
            goto cleanup_remote;
        }
    }
    fprintf(stderr,
            "\n=== Migration complete! Slot A = 64-bit echo64; Vol+ = 32-bit TECHO5 (slot B) ===\n");
    if (o->do_reboot) {
        int rrc = 0;
        char ro[64];
        fprintf(stderr, "Rebooting %s into 64-bit echo64...\n", o->ssh_target);
        (void)e64_gadget_exec(g, "(rm -rf \"$E64_ROOT/tmp/e64\" \"$E64_ROOT/tmp/e64-agent.sh\"; "
                                 "sleep 1; sync; reboot) >/dev/null 2>&1 &",
                              5, ro, sizeof(ro), &rrc, NULL, 0);
        ret = 0;
        goto out;
    }
    ret = 0;

cleanup_remote:
    if (g) {
        int crc = 0;
        char co[64];
        (void)e64_gadget_exec(g, "rm -rf \"$E64_ROOT/tmp/e64\" \"$E64_ROOT/tmp/e64-agent.sh\"", 5,
                              co, sizeof(co), &crc, NULL, 0);
    }
out:
    if (g)
        e64_gadget_close(g);
    free(fit);
    free(sqfs);
    free(orig_ub);
    free(nand_ub);
    free(ram_ub);
    free(ubb);
    free(skeys);
    return ret;
}

static int run_wizard(cli_opts_t *o, char *err, size_t cap) {
    static const char *P[2] = {"echo64-bluetooth", "echo64-debug"};
    char a[256], dh[64] = "";
    fprintf(stderr, "=== echo64 Guided Flasher v" E64_VERSION " ===\n");
    ask("Workspace directory", o->ws_dir, false, o->ws_dir, sizeof(o->ws_dir));
    e64_mkdirs(o->ws_dir);
    ask("Board (1 = cannoli Echo Dot 5, 2 = churro Echo Pop, 3 = crown Echo Show 8)", "1", false, a,
        sizeof(a));
    snprintf(o->board_arg, sizeof(o->board_arg), "%s",
             (a[0] == '2' || !strcmp(a, "churro"))  ? "churro"
             : (a[0] == '3' || !strcmp(a, "crown")) ? "crown"
                                                    : "cannoli");
    ask("Action (1 = Install USB, 2 = Backup, 3 = Restore, 4 = Rescue Shell, 5 = RAM-Boot, "
        "6 = Migrate 32-bit TECHO5 over SSH)",
        "1", false, a, sizeof(a));
    if (a[0] == '6') {
        ask("SSH target (e.g. root@192.0.2.10)", NULL, false, o->ssh_target, sizeof(o->ssh_target));
        ask("SSH private key (-i, blank = default SSH agent/key)", NULL, false, o->ssh_id_path,
            sizeof(o->ssh_id_path));
        ask("Profile (1 = base, 2 = full)", "1", false, a, sizeof(a));
        snprintf(o->profile, sizeof(o->profile), "%s", a[0] == '2' ? "full" : "base");
        return exec_migrate(o, err, cap);
    }
    if (a[0] == '5' && !o->boot_path[0])
        ask("Boot FIT path (blank = download rolling release)", NULL, false, o->boot_path,
            sizeof(o->boot_path));
    if (a[0] == '2' || a[0] == '4' || a[0] == '5') {
        o->cmd = a[0] == '2' ? "backup" : a[0] == '4' ? "rescue" : "ramboot";
        return -2;
    }
    if (a[0] == '3') {
        ask("Backup directory", NULL, false, o->bkp_dir, sizeof(o->bkp_dir));
        return exec_restore(o, err, cap);
    }
    ask("Profile (1 = base, 2 = full, 3 = custom)", "1", false, a, sizeof(a));
    if (a[0] == '2')
        snprintf(o->profile, sizeof(o->profile), "full");
    else if (a[0] == '3') {
        for (int i = 0; i < 2; i++)
            fprintf(stderr, "  %d) %s\n", i + 1, P[i]);
        ask("Select numbers (e.g. 1,2)", "1", false, a, sizeof(a));
        bool picked[2] = {false};
        for (size_t l = 0, k = 0; a[k]; k++)
            if (a[k] >= '1' && a[k] <= '2' && !picked[a[k] - '1']) {
                picked[a[k] - '1'] = true;
                int add = snprintf(o->pkgs + l, sizeof(o->pkgs) - l, "%s%s", l ? "," : "",
                                   P[a[k] - '1']);
                if (add > 0 && l + (size_t)add < sizeof(o->pkgs))
                    l += (size_t)add;
            }
    } else
        snprintf(o->profile, sizeof(o->profile), "base");
    ask("Wi-Fi (1 = reuse /data Wi-Fi, 2 = configure new)", "1", false, a, sizeof(a));
    if (a[0] == '2') {
        ask("  SSID", NULL, false, o->wifi_ssid, sizeof(o->wifi_ssid));
        ask("  Password", NULL, true, o->wifi_psk, sizeof(o->wifi_psk));
        ask("  Country code", "US", false, o->wifi_cc, sizeof(o->wifi_cc));
    } else
        o->wifi_reuse = true;
    ask("SSH (1 = workspace Ed25519 key, 2 = reuse /data keys, 3 = .pub path)", "1", false, a,
        sizeof(a));
    if (a[0] == '2')
        o->ssh_reuse = true;
    else if (a[0] == '3')
        ask("  .pub path", NULL, false, o->ssh_key_path, sizeof(o->ssh_key_path));
    else
        o->ssh_gen = true;
    ask("TECHO5 name (optional)", NULL, false, o->t5_name, sizeof(o->t5_name));
    if (o->t5_name[0])
        derive_host(o->t5_name, dh);
    ask("Hostname (optional)", dh[0] ? dh : NULL, false, o->hostname, sizeof(o->hostname));
    ask("ESPHome key (blank = keep, 'gen' = new)", NULL, false, o->esphome_in,
        sizeof(o->esphome_in));
    return exec_install(o, true, err, cap);
}

int main(int argc, char **argv) {
    cli_opts_t o;
    memset(&o, 0, sizeof(o));
    snprintf(o.ws_dir, sizeof(o.ws_dir), ".");
    struct {
        const char *f;
        char *d;
        size_t c;
    } SF[] = {{"--dir", o.ws_dir, sizeof(o.ws_dir)},
              {"--attach-console", o.attach_port, sizeof(o.attach_port)},
              {"--board", o.board_arg, sizeof(o.board_arg)},
              {"--profile", o.profile, sizeof(o.profile)},
              {"--boot", o.boot_path, sizeof(o.boot_path)},
              {"--system", o.sys_path, sizeof(o.sys_path)},
              {"--packages", o.pkgs, sizeof(o.pkgs)},
              {"--wifi-ssid", o.wifi_ssid, sizeof(o.wifi_ssid)},
              {"--wifi-psk", o.wifi_psk, sizeof(o.wifi_psk)},
              {"--wifi-country", o.wifi_cc, sizeof(o.wifi_cc)},
              {"--wifi-file", o.wifi_file, sizeof(o.wifi_file)},
              {"--ssh-key", o.ssh_key_path, sizeof(o.ssh_key_path)},
              {"--ssh-identity", o.ssh_id_path, sizeof(o.ssh_id_path)},
              {"-i", o.ssh_id_path, sizeof(o.ssh_id_path)},
              {"--ubiblock", o.ubiblock_path, sizeof(o.ubiblock_path)},
              {"--name", o.t5_name, sizeof(o.t5_name)},
              {"--hostname", o.hostname, sizeof(o.hostname)},
              {"--esphome-key", o.esphome_in, sizeof(o.esphome_in)},
              {"--device", o.dev_id, sizeof(o.dev_id)},
              {"--backup", o.bkp_dir, sizeof(o.bkp_dir)},
              {"--volumes", o.vols_csv, sizeof(o.vols_csv)},
              {NULL, NULL, 0}};
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        bool hit = false;
        for (int s = 0; SF[s].f; s++)
            if (!strcmp(a, SF[s].f)) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "error: %s requires a value\n", a);
                    return 2;
                }
                snprintf(SF[s].d, SF[s].c, "%s", argv[++i]);
                hit = true;
                break;
            }
        if (hit)
            continue;
        if (!strcmp(a, "--ssh-port") || !strcmp(a, "-p")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: %s requires a value\n", a);
                return 2;
            }
            o.ssh_port = atoi(argv[++i]);
            continue;
        }
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            puts("Usage: echo64 [--dir DIR] [--mock] [--skip-bl2] [--attach-console PORT]\n"
                 "              [prep | install | migrate <root@host> | backup | restore | "
                 "rescue | ramboot | setup-linux]\n"
                 "              [--board cannoli|churro|crown] [--profile base|full|display] "
                 "[--boot IMG] [--system SQFS]\n"
                 "              [-i KEY] [-p PORT] [--ubiblock BIN] [--dry-run] [--yes] [--reboot]");
            return 0;
        }
        if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
            puts("echo64 " E64_VERSION);
            return 0;
        }
        if (!strcmp(a, "--mock"))
            o.mock = E64_MOCK_ON;
        else if (!strcmp(a, "--mock-fault") && i + 1 < argc) {
            const char *f = argv[++i];
            o.mock = !strcmp(f, "uboot")           ? E64_MOCK_UBOOT_FAIL
                     : !strcmp(f, "corrupt-uboot") ? E64_MOCK_CORRUPT_UBOOT
                                                   : E64_MOCK_BAD_SERIAL;
        } else if (!strcmp(a, "--skip-bl2"))
            o.skip_bl2 = true;
        else if (!strcmp(a, "--wifi-reuse"))
            o.wifi_reuse = true;
        else if (!strcmp(a, "--ssh-reuse"))
            o.ssh_reuse = true;
        else if (!strcmp(a, "--ssh-gen"))
            o.ssh_gen = true;
        else if (!strcmp(a, "--allow-firmware"))
            o.allow_fw = true;
        else if (!strcmp(a, "--keep-uboot"))
            o.keep_uboot = true;
        else if (!strcmp(a, "--allow-old-tee"))
            o.allow_old_tee = true;
        else if (!strcmp(a, "--force"))
            o.force = true;
        else if (!strcmp(a, "--dry-run"))
            o.dry_run = true;
        else if (!strcmp(a, "--yes"))
            o.auto_yes = true;
        else if (!strcmp(a, "--reboot"))
            o.do_reboot = true;
        else if (!o.cmd && a[0] != '-')
            o.cmd = a;
        else if (o.cmd && !strcmp(o.cmd, "migrate") && !o.ssh_target[0] && a[0] != '-')
            snprintf(o.ssh_target, sizeof(o.ssh_target), "%s", a);
        else if (o.cmd && (!strcmp(o.cmd, "rescue") || !strcmp(o.cmd, "ramboot")) &&
                 !o.boot_path[0] && a[0] != '-')
            snprintf(o.boot_path, sizeof(o.boot_path), "%s", a);
        else {
            fprintf(stderr, "error: unknown argument '%s'\n", a);
            return 2;
        }
    }
    char err[512] = "";
    int wrc = !o.cmd ? run_wizard(&o, err, sizeof(err)) : -2;
    if (wrc != -2) {
        if (wrc < 0)
            fprintf(stderr, "error: %s\n", err);
        return wrc < 0 ? 1 : 0;
    }
    if (!strcmp(o.cmd, "setup-linux")) {
        puts(
            "SUBSYSTEM==\"tty\", ATTRS{idVendor}==\"0e8d\", ATTRS{idProduct}==\"2000\", MODE=\"0666\", ENV{ID_MM_DEVICE_IGNORE}=\"1\"\n"
            "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"0e8d\", ATTR{idProduct}==\"2000\", MODE=\"0666\", ENV{ID_MM_DEVICE_IGNORE}=\"1\"\nSUBSYSTEM==\"usb\", ATTR{idVendor}==\"1949\", MODE=\"0666\"\n"
            "SUBSYSTEM==\"tty\", ATTRS{idVendor}==\"0525\", ATTRS{idProduct}==\"a4a7\", MODE=\"0666\", ENV{ID_MM_DEVICE_IGNORE}=\"1\"\nSUBSYSTEM==\"tty\", ATTRS{idVendor}==\"0525\", ATTRS{idProduct}==\"a4a6\", MODE=\"0666\", ENV{ID_MM_DEVICE_IGNORE}=\"1\"");
        return 0;
    }
    if (!strcmp(o.cmd, "prep")) {
        const char *ba = o.board_arg[0] ? o.board_arg : "all";
        if (strcmp(ba, "all") && !e64_find_board(ba)) {
            fprintf(stderr, "error: unknown board '%s'\n", ba);
            return 1;
        }
        for (size_t i = 0; i < E64_NUM_BOARDS; i++) {
            if (strcmp(ba, "all") && strcmp(ba, E64_BOARDS[i].name))
                continue;
            if (E64_BOARDS[i].storage != E64_STORAGE_UBI) {
                if (!strcmp(ba, E64_BOARDS[i].name))
                    fprintf(stderr,
                            "[prep] %s uses unlocked LK Fastboot (no 8349 U-Boot prep needed).\n",
                            E64_BOARDS[i].name);
                continue;
            }
            if (e64_prep_board_firmware(o.ws_dir, &E64_BOARDS[i], err, sizeof(err)) < 0) {
                fprintf(stderr, "error: %s\n", err);
                return 1;
            }
        }
        return 0;
    }
    if (!strcmp(o.cmd, "install")) {
        if (exec_install(&o, false, err, sizeof(err)) < 0) {
            fprintf(stderr, "error: %s\n", err);
            return 1;
        }
        return 0;
    }
    if (!strcmp(o.cmd, "restore")) {
        if (exec_restore(&o, err, sizeof(err)) < 0) {
            fprintf(stderr, "error: %s\n", err);
            return 1;
        }
        return 0;
    }
    if (!strcmp(o.cmd, "migrate")) {
        if (exec_migrate(&o, err, sizeof(err)) < 0) {
            fprintf(stderr, "error: %s\n", err);
            return 1;
        }
        return 0;
    }
    if (strcmp(o.cmd, "ramboot") && strcmp(o.cmd, "rescue") && strcmp(o.cmd, "backup")) {
        fprintf(stderr, "error: unknown command '%s'\n", o.cmd);
        return 2;
    }
    const e64_board_t *b = e64_find_board(o.board_arg);
    if (!b) {
        fprintf(stderr, "error: %s requires --board cannoli|churro|crown\n", o.cmd);
        return 1;
    }
    uint8_t *fit = NULL;
    size_t fl = 0;
    if ((!o.attach_port[0] || !strcmp(o.cmd, "ramboot")) &&
        load_fit(o.ws_dir, b, o.boot_path, &fit, &fl, err, sizeof(err)) < 0) {
        fprintf(stderr, "error: %s\n", err);
        return 1;
    }
    probe_info_t pi;
    if (!strcmp(o.cmd, "ramboot")) {
        (void)boot_and_probe(o.ws_dir, b, fit, fl, o.skip_bl2, NULL, true, o.force, o.mock, &pi,
                             err, sizeof(err));
        free(fit);
        if (err[0]) {
            fprintf(stderr, "error: %s\n", err);
            return 1;
        }
        return 0;
    }
    e64_gadget_t *g = boot_and_probe(o.ws_dir, b, fit, fl, o.skip_bl2, o.attach_port, false,
                                     o.force, o.mock, &pi, err, sizeof(err));
    free(fit);
    if (!g) {
        fprintf(stderr, "error: %s\n", err);
        return 1;
    }
    char bdir[1024];
    bool ub = false;
    int rc = !strcmp(o.cmd, "rescue") ? e64_gadget_shell(g, err, sizeof(err))
             : !strcmp(o.cmd, "backup")
                 ? run_backup(o.ws_dir, b, g, &pi, o.dev_id, bdir, &ub, err, sizeof(err))
                 : e64_err(err, sizeof(err), "unknown command '%s'", o.cmd);
    e64_gadget_close(g);
    if (rc < 0) {
        fprintf(stderr, "error: %s\n", err);
        return 1;
    }
    return 0;
}
#endif
