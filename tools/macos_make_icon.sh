#!/bin/sh
# Makes the app bundle's icon from a branding folder's icon.ico, with the tools
# macOS carries.
# usage: macos_make_icon.sh <icon.ico> <out.icns>

set -eu

SOURCE="$1"
OUT="$2"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

mkdir "$WORK/icon.iconset"
# The largest picture the icon holds
sips -s format png "$SOURCE" --out "$WORK/full.png" > /dev/null

for size in 16 32 128 256 512; do
	double=$((size * 2))
	sips -z "$size" "$size" "$WORK/full.png" --out "$WORK/icon.iconset/icon_${size}x${size}.png" > /dev/null
	sips -z "$double" "$double" "$WORK/full.png" --out "$WORK/icon.iconset/icon_${size}x${size}@2x.png" > /dev/null
done

iconutil -c icns "$WORK/icon.iconset" -o "$OUT"
