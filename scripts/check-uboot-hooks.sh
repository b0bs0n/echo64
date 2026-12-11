#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Reproducibly assemble scripts/uboot-buttons.S (cannoli + churro) and
# scripts/uboot-el3-handoff.S, then verify every byte against flasher/echo64.c.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/echo64-hooks.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT INT TERM

assemble_bin() {
  src="$1"; lds="$2"; out="$3"; shift 3
  if command -v zig >/dev/null 2>&1; then
    zig cc -target aarch64-freestanding -c "$@" "$src" -o "$TMP/t.o"
    zig ld.lld -T "$lds" --oformat=binary "$TMP/t.o" -o "$out"
  elif command -v aarch64-linux-gnu-gcc >/dev/null 2>&1 && \
       command -v aarch64-linux-gnu-ld >/dev/null 2>&1 && \
       command -v aarch64-linux-gnu-objcopy >/dev/null 2>&1; then
    aarch64-linux-gnu-gcc -c "$@" "$src" -o "$TMP/t.o"
    aarch64-linux-gnu-ld -T "$lds" "$TMP/t.o" -o "$TMP/t.elf"
    aarch64-linux-gnu-objcopy -O binary -j .text "$TMP/t.elf" "$out"
  elif [ "$(uname -m)" = "aarch64" ] && command -v cc >/dev/null 2>&1 && \
       command -v ld >/dev/null 2>&1 && command -v objcopy >/dev/null 2>&1; then
    cc -c "$@" "$src" -o "$TMP/t.o"
    ld -T "$lds" "$TMP/t.o" -o "$TMP/t.elf"
    objcopy -O binary -j .text "$TMP/t.elf" "$out"
  else
    echo "error: install zig or aarch64-linux-gnu-{gcc,ld,objcopy} to verify U-Boot hooks" >&2
    exit 1
  fi
}

cat > "$TMP/cannoli.ld" <<'EOF'
SECTIONS { . = 0xd5580; .text : { *(.text) } }
stock_get_active = 0x1558;
stock_i2c_get_chip_for_bus = 0x469b4;
stock_dm_i2c_read = 0x4652c;
stock_udelay = 0x932c8;
stock_env_set = 0x247fc;
stock_recovery_cache = 0x111450;
stock_fastboot_okay = 0x3f0e8;
EOF

cat > "$TMP/churro.ld" <<'EOF'
SECTIONS { . = 0xd51a0; .text : { *(.text) } }
stock_get_active = 0x1558;
stock_i2c_get_chip_for_bus = 0x46520;
stock_dm_i2c_read = 0x46098;
stock_udelay = 0x92dbc;
stock_env_set = 0x245fc;
stock_recovery_cache = 0x10ebb0;
stock_fastboot_okay = 0x3ec54;
EOF

printf 'SECTIONS { . = 0x0; .text : { *(.text) } }\n' > "$TMP/el3.ld"

assemble_bin "$ROOT/scripts/uboot-buttons.S" "$TMP/cannoli.ld" "$TMP/cannoli.bin" \
  -DI2C_BUS=4 '-DMARKER_STR="cannoli-keys-"' -DPROBE=0
assemble_bin "$ROOT/scripts/uboot-buttons.S" "$TMP/churro.ld" "$TMP/churro.bin" \
  -DI2C_BUS=3 '-DMARKER_STR="churro-keys-"' -DPROBE=0
assemble_bin "$ROOT/scripts/uboot-el3-handoff.S" "$TMP/el3.ld" "$TMP/el3.bin"

ECHO64_HOOK_CANNOLI_BIN="$TMP/cannoli.bin" \
ECHO64_HOOK_CHURRO_BIN="$TMP/churro.bin" \
ECHO64_HOOK_EL3_BIN="$TMP/el3.bin" \
  make -C "$ROOT/flasher" test
echo "OK: Vol+ hooks and BL2 EL3 handoff match flasher/echo64.c byte-for-byte."
