#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Pack a surya build as AnyKernel3 zips.
# Usage: mkzip.sh <build output dir> <AnyKernel3 checkout> <destination dir> [diag]
# With "diag" only the diagnostic zip is made, for a build that was configured
# with surya_diag.config.
set -e

here=$(cd "$(dirname "$0")" && pwd)
[ $# -eq 3 ] || [ "$#$4" = 4diag ] || { sed -n '4,7s/^# //p' "$0"; exit 1; }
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

pack() { # <suffix> <title> <trial> [fixed fps]
	local zip="$dest/surya-$ver-$1.zip"

	sed -e "s/@TITLE@/$2/" -e "s/@TRIAL@/$3/" \
		-e "s/@FIXED_FPS@/${4:-0}/" "$here/anykernel.sh" \
		> "$tmp/base/anykernel.sh"
	rm -f "$zip"
	(cd "$tmp/base" && zip -qr9 "$zip" .)
	echo "$zip"
}

diag=0
grep -q '^CONFIG_SERIAL_EARLYCON_SIMPLEFB=y' "$out/.config" && diag=1
if [ "$4" ]; then
	[ $diag = 1 ] || { echo "not a surya_diag.config build"; exit 1; }
	# keeps /data, so that the next zip can be downloaded on the phone
	pack diag39 "(DIAGNOSTIC 39)" 0
else
	[ $diag = 0 ] || { echo "this is a surya_diag.config build"; exit 1; }
	pack trial "(TRIAL)" 1
	pack normal "" 0
fi
(cd "$dest" && sha256sum "surya-$ver"-*.zip > SHA256SUMS)
