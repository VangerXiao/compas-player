#!/bin/bash
# Build an R1 multi-boot UPT image from a prepared HiByOS rootfs tree.
#
# Installs S20switch, compiles bootmenu.c, installs row assets (pre-rendered
# under rows/, or regenerated from assets/ when REGEN_ROWS=1), installs the
# gradient HiBy boot logo as logo.jpeg/logo1.jpeg/logo2.jpeg, then packs the
# base tree and kernel with ../common/pack_upt.sh.
#
# Usage:
#   build_upt.sh [--base <rootfs-tree>] [--kernel <xImage>] [--out <name.upt>]
#                [--outdir <dir>] [--cc <gcc>] [--rows <row-dir>]
#                [--firmware <dir-with-.Firmware>]
#
# Defaults (override by flags or environment):
#   base   = /build/r1_final_ck
#   kernel = /build/mb_upstream/compas166/parts/xImage
#   out    = r1_multiboot.upt
#   outdir = ./out (or $UPT_OUTDIR)
#
# Requirements: bash, mksquashfs/mkisofs via pack_upt.sh, and either the
# pre-rendered rows/ directory or python3 + Pillow for REGEN_ROWS=1.
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
COMMON="$HERE/../common/pack_upt.sh"

BASE="${BASE:-/build/r1_final_ck}"
KERNEL="${KERNEL:-/build/mb_upstream/compas166/parts/xImage}"
OUT="${OUT:-r1_multiboot.upt}"
OUTDIR="${UPT_OUTDIR:-}"
CC="${CC:-}"
ROWS="${ROWS:-$HERE/rows}"
LOGO="$HERE/assets/logo_r1_gradient.jpeg"
LOGO_MD5="6b8809cba1f8f7ca9a7f443c1e02013d"
FIRMWARE_DIR="${FIRMWARE_DIR:-}"

while [ $# -gt 0 ]; do
    case "$1" in
        --base)   BASE="$2"; shift 2 ;;
        --kernel) KERNEL="$2"; shift 2 ;;
        --out)    OUT="$2"; shift 2 ;;
        --outdir) OUTDIR="$2"; shift 2 ;;
        --cc)     CC="$2"; shift 2 ;;
        --rows)   ROWS="$2"; shift 2 ;;
        --firmware) FIRMWARE_DIR="$2"; shift 2 ;;
        -h|--help)
            sed -n '2,25p' "$0"
            exit 0 ;;
        *)
            echo "unknown argument: $1" >&2
            exit 2 ;;
    esac
done

[ -d "$BASE" ] || { echo "missing base tree: $BASE" >&2; exit 2; }
[ -f "$KERNEL" ] || { echo "missing kernel: $KERNEL" >&2; exit 2; }
[ -f "$LOGO" ] || { echo "missing boot logo: $LOGO" >&2; exit 2; }

if [ -z "$CC" ]; then
    if [ -x /opt/compas-tc/mipsel-linux-musl-cross/bin/mipsel-linux-musl-gcc ]; then
        CC=/opt/compas-tc/mipsel-linux-musl-cross/bin/mipsel-linux-musl-gcc
    else
        CC=mipsel-linux-musl-gcc
    fi
fi
if [ -z "$OUTDIR" ]; then
    OUTDIR="$(pwd)/out"
fi
mkdir -p "$OUTDIR"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

if [ "${REGEN_ROWS:-0}" = 1 ] || ! ls "$ROWS"/row_*.raw >/dev/null 2>&1; then
    python3 -c 'import PIL' 2>/dev/null || {
        echo "no pre-rendered rows in $ROWS and python3 Pillow is unavailable" >&2
        exit 1
    }
    BOOTMENU_ASSETS="$HERE/assets" python3 "$HERE/gen_bootmenu.py" "$TMP/rows" >/dev/null
    ROWS="$TMP/rows"
fi

echo "== install hook and boot menu"
install -m 0755 "$HERE/S20switch" "$BASE/etc/init.d/S20switch"
sh -n "$BASE/etc/init.d/S20switch"

"$CC" -O2 -Wall -Wextra -static -o "$TMP/bootmenu" "$HERE/bootmenu.c"
install -m 0755 "$TMP/bootmenu" "$BASE/usr/bin/bootmenu"

mkdir -p "$BASE/usr/share/bootmenu" "$BASE/etc"
rm -f "$BASE"/usr/share/bootmenu/*.raw
install -m 0644 "$ROWS"/row_*.raw "$BASE/usr/share/bootmenu/"
echo "   rows: $(ls "$BASE"/usr/share/bootmenu/row_*.raw | wc -l)"

echo "== install gradient HiBy boot logos"
for f in logo.jpeg logo1.jpeg logo2.jpeg; do
    install -m 0644 "$LOGO" "$BASE/etc/$f"
done
if command -v md5sum >/dev/null 2>&1; then
    actual=$(md5sum "$BASE/etc/logo.jpeg" | awk '{print $1}')
    [ "$actual" = "$LOGO_MD5" ] || {
        echo "unexpected boot logo md5: $actual (expected $LOGO_MD5)" >&2
        exit 1
    }
fi

echo "== pack UPT"
UPT_OUTDIR="$OUTDIR" bash "$COMMON" --base "$BASE" --kernel "$KERNEL" --out "$OUT"
case "$OUT" in
    /*) OUTPATH="$OUT" ;;
    *)  OUTPATH="$OUTDIR/$OUT" ;;
esac
echo "UPT ready: $OUTPATH"
sha256sum "$OUTPATH"

if [ -n "$FIRMWARE_DIR" ]; then
    [ -d "$FIRMWARE_DIR/.Firmware" ] || {
        echo "firmware dir has no .Firmware: $FIRMWARE_DIR" >&2
        exit 2
    }
    NAME="${OUTPATH##*/}"
    NAME="${NAME%.upt}"
    PKG="$TMP/testpkg"
    mkdir -p "$PKG"
    cp -a "$FIRMWARE_DIR/.Firmware" "$PKG/.Firmware"
    [ -f "$PKG/.Firmware/boot_target.txt" ] || printf 'compas\n' > "$PKG/.Firmware/boot_target.txt"
    cp "$OUTPATH" "$PKG/r1.upt"
    ZIP="$OUTDIR/${NAME}_test.zip"
    rm -f "$ZIP"
    (cd "$PKG" && zip -q -r -y "$ZIP" r1.upt .Firmware)
    echo "test zip: $ZIP"
    sha256sum "$ZIP"
fi
