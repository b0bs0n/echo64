#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
# Compare dsp/ or mic/ golden hashes between a base git commit and the working tree.
# Usage: scripts/dev/ab-golden.sh <base-commit> [dsp|mic|all]
set -eu

BASE="${1:-main}"
MODE="${2:-all}"
REPO_ROOT="$(git rev-parse --show-toplevel)"
TMP_WT="$(mktemp -d "${TMPDIR:-/tmp}/echo64-ab.XXXXXX")"
trap 'git -C "$REPO_ROOT" worktree remove --force "$TMP_WT" >/dev/null 2>&1 || rm -rf "$TMP_WT"' EXIT

git -C "$REPO_ROOT" worktree add --detach "$TMP_WT" "$BASE" >/dev/null

run_dsp() {
  echo "[ab-golden] DSP: base ($BASE) vs working tree"
  # Copy the current test_golden.c into the base worktree if base predates W0.
  if [ ! -f "$TMP_WT/dsp/test_golden.c" ]; then
    cp "$REPO_ROOT/dsp/test_golden.c" "$TMP_WT/dsp/test_golden.c"
    cp "$REPO_ROOT/dsp/Makefile" "$TMP_WT/dsp/Makefile"
  fi
  base_out="$TMP_WT/base_dsp.txt"
  cur_out="$TMP_WT/cur_dsp.txt"
  make -C "$TMP_WT/dsp" clean >/dev/null
  make -C "$REPO_ROOT/dsp" clean >/dev/null
  make -C "$TMP_WT/dsp" golden >"$base_out"
  make -C "$REPO_ROOT/dsp" golden >"$cur_out"
  grep '^GOLDEN ' "$base_out" >"$base_out.g"
  grep '^GOLDEN ' "$cur_out" >"$cur_out.g"
  diff -u "$base_out.g" "$cur_out.g"
  echo "[ab-golden] DSP bit-identical OK ($(wc -l < "$cur_out.g" | tr -d ' ') hashes)"
}

run_mic() {
  echo "[ab-golden] MIC: base ($BASE) vs working tree"
  if [ ! -f "$TMP_WT/mic/tools/fl_replay.c" ] || ! grep -q 'FL_LOCKSTEP' "$TMP_WT/mic/flushlock/async_pipeline.c"; then
    echo "[ab-golden] mic A/B requires a W0+ base with FL_LOCKSTEP (skipping for base $BASE)" >&2
    if [ "$MODE" = "mic" ]; then
      exit 1
    fi
    return 0
  fi
  base_out="$TMP_WT/base_mic.txt"
  cur_out="$TMP_WT/cur_mic.txt"
  make -C "$TMP_WT/mic" clean >/dev/null
  make -C "$REPO_ROOT/mic" clean >/dev/null
  make -C "$TMP_WT/mic" golden >"$base_out"
  make -C "$REPO_ROOT/mic" golden >"$cur_out"
  grep '^GOLDEN ' "$base_out" >"$base_out.g"
  grep '^GOLDEN ' "$cur_out" >"$cur_out.g"
  diff -u "$base_out.g" "$cur_out.g"
  echo "[ab-golden] MIC bit-identical OK ($(wc -l < "$cur_out.g" | tr -d ' ') hashes)"
}

case "$MODE" in
  dsp) run_dsp ;;
  mic) run_mic ;;
  all) run_dsp; run_mic ;;
  *) echo "usage: $0 <base-commit> [dsp|mic|all]" >&2; exit 2 ;;
esac
