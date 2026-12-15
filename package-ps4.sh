#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
GDIFFUSER_PS4="${GDIFFUSER_PS4:-$HOME/gdiffuserps4}"
PS4_BUILD="${PS4_BUILD:-$HERE/build-ps4}"
STAGE="$PS4_BUILD/pkg_stage"
OUT_DIR="${1:-$PS4_BUILD/pkg}"
export LD_LIBRARY_PATH="$HOME/.local/lib:${LD_LIBRARY_PATH:-}"

EBOOT="$PS4_BUILD/fzerogx_eboot/eboot.bin"
if [ ! -f "$EBOOT" ]; then
    echo "Missing $EBOOT — run ./build-ps4.sh first." >&2
    exit 1
fi

rm -rf "$STAGE"
mkdir -p "$STAGE/sce_sys" "$STAGE/sce_module"
cp -f "$HERE/ps4/sce_module/"*.sprx "$STAGE/sce_module/" 2>/dev/null || true
cp "$EBOOT" "$STAGE/eboot.bin"

if [ -f "$GDIFFUSER_PS4/sce_sys/icon0.png" ]; then
    cp "$GDIFFUSER_PS4/sce_sys/icon0.png" "$STAGE/sce_sys/icon0.png"
elif [ -f "$GDIFFUSER_PS4/scripts/make-icon.py" ]; then
    python3 "$GDIFFUSER_PS4/scripts/make-icon.py" "$STAGE/sce_sys/icon0.png" "F-Zero GX"
fi

if [ "${BUNDLE_ISO:-0}" = "1" ]; then
    ISO_FILE="$(find "$HERE/rom" -maxdepth 1 \( -name '*.iso' -o -name '*.ciso' \) | head -n 1)"
    if [ -n "$ISO_FILE" ]; then
        echo ">>> Bundling $(basename "$ISO_FILE") into /app0/rom/..."
        mkdir -p "$STAGE/rom"
        cp "$ISO_FILE" "$STAGE/rom/"
    fi
fi

SFO_STYLE=retroarch "$GDIFFUSER_PS4/scripts/make-pkg.sh" \
    "$STAGE" \
    "GFZE01001" \
    "F-Zero GX Recomp" \
    "01.00" \
    "FZEROGXRECOMP" \
    "$OUT_DIR"
