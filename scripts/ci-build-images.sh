#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Assemble every board x profile SquashFS rootfs from the local apk repo in out/apk-repo.
#
# Usage (from the repo root): ci-build-images.sh <trust-keys-dir>
#   <trust-keys-dir> is a container path: /repo/keys (PR dev key) or /work/keys (committed keys).
# Required env: ALPINE_IMAGE, ALPINE_BRANCH.
set -eu

[ $# -eq 1 ] || { echo "usage: $0 <trust-keys-dir>" >&2; exit 1; }
: "${ALPINE_IMAGE:?}" "${ALPINE_BRANCH:?}"
cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
trust_keys_dir="$1"
SOURCE_DATE_EPOCH="$(git log -1 --format=%ct)"

for board in cannoli churro; do
	for profile in base techo5; do
		docker run --rm \
			-v "$PWD":/work \
			-v "$PWD/out/apk-repo":/repo:ro \
			-e TARGET_DEVICE="$board" \
			-e PROFILE="$profile" \
			-e SOURCE_DATE_EPOCH="$SOURCE_DATE_EPOCH" \
			-e ALPINE_BRANCH="$ALPINE_BRANCH" \
			-e LOCAL_APK_REPO="/repo/${ALPINE_BRANCH}" \
			-e TRUST_KEYS_DIR="$trust_keys_dir" \
			"$ALPINE_IMAGE" \
			/work/scripts/build-image-from-apk.sh
	done
done
ls -lh out/system-*.sqfs
