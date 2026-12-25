#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Assemble every board x profile SquashFS rootfs inside a single aarch64 Alpine container.
#
# Usage (from the repo root): ci-build-images.sh <trust-keys-dir>
# Required env: ALPINE_IMAGE, ALPINE_BRANCH.
set -eu

[ $# -eq 1 ] || { echo "usage: $0 <trust-keys-dir>" >&2; exit 1; }
: "${ALPINE_IMAGE:?}" "${ALPINE_BRANCH:?}"
cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
trust_keys_dir="$1"
SOURCE_DATE_EPOCH="$(git log -1 --format=%ct)"

docker run --rm \
	-v "$PWD":/work \
	-v "$PWD/out/apk-repo":/repo:ro \
	-e SOURCE_DATE_EPOCH="$SOURCE_DATE_EPOCH" \
	-e ALPINE_BRANCH="$ALPINE_BRANCH" \
	-e LOCAL_APK_REPO="/repo/${ALPINE_BRANCH}" \
	-e TRUST_KEYS_DIR="$trust_keys_dir" \
	"$ALPINE_IMAGE" \
	sh -ec '
		for board in cannoli churro crown; do
			for profile in base; do
				TARGET_DEVICE="$board" PROFILE="$profile" /work/scripts/build-image-from-apk.sh
			done
		done
		TARGET_DEVICE="crown" PROFILE="display" /work/scripts/build-image-from-apk.sh
	'
ls -lh out/system-*.sqfs
