#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Pack a surya build as AnyKernel3 zips.
# Usage: mkzip.sh <build output dir> <AnyKernel3 checkout> <destination dir>
set -e

here=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 3 ] || { sed -n '4,5s/^# //p' "$0"; exit 1; }
out=$(realpath "$1")
ak=$(realpath "$2")
mkdir -p "$3"
dest=$(realpath "$3")

boot=$out/arch/arm64/boot
dts=$boot/dts/vendor/qcom
ver=$(cat "$out/include/config/kernel.release")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkdir "$tmp/base"
cp -r "$ak"/{META-INF,LICENSE,tools} "$tmp/base"
cp "$boot/Image.gz" "$tmp/base"
cp "$dts/sdmmagpie.dtb" "$tmp/base/dtb"
python3 "$here/mkdtbo.py" "$tmp/base/dtbo.img" "$dts/sdmmagpie-idp-overlay.dtbo"

pack() { # <suffix> <title> <trial>
	local zip="$dest/surya-$ver-$1.zip"

	sed -e "s/@TITLE@/$2/" -e "s/@TRIAL@/$3/" "$here/anykernel.sh" \
		> "$tmp/base/anykernel.sh"
	rm -f "$zip"
	(cd "$tmp/base" && zip -qr9 "$zip" .)
	echo "$zip"
}

pack trial "(TRIAL)" 1
pack normal "" 0
(cd "$dest" && sha256sum "surya-$ver"-*.zip > SHA256SUMS)
