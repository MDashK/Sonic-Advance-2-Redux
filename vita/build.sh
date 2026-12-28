#!/bin/bash
# Builds sa2_redux.vpk for the PS Vita. Runs on Linux or WSL with VitaSDK installed.
#
#   bash vita/build.sh [ROM.gba]
#
# ROM.gba: your own dump of Sonic Advance 2 (USA). It is only needed the first time; without it, the script looks for the
# right ROM in this folder and in the one above.
set -e -o pipefail

ROM_SHA1=7bcd6a07af7c894746fa28073fe0c0e34408022d
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${SA2_VITA_BUILD:-$HOME/build/sa2-vita}"
JOBS="${JOBS:-$(nproc)}"
export VITASDK="${VITASDK:-/usr/local/vitasdk}"

[ -x "$VITASDK/bin/arm-vita-eabi-gcc" ] || { echo "VitaSDK not found in $VITASDK (set VITASDK)"; exit 1; }

mkdir -p "$BUILD"
python3 "$SRC/vita/sync.py" "$SRC" "$BUILD"

# --- assets, from the ROM. Extracted again when the extractor's list changes
stamp="$BUILD/.assets"
if [ ! -f "$stamp" ] || [ "$BUILD/tools/redux_extract/data/manifest.txt" -nt "$stamp" ]; then
    rom="$1"
    if [ -z "$rom" ]; then
        for f in "$SRC"/*.gba "$SRC"/../*.gba; do
            [ -f "$f" ] && [ "$(sha1sum < "$f" | cut -d' ' -f1)" = "$ROM_SHA1" ] && rom="$f" && break
        done
    fi
    [ -f "$rom" ] || { echo "Sonic Advance 2 (USA) ROM not found: bash vita/build.sh path/to/rom.gba"; exit 1; }
    make -s -C "$BUILD/tools/redux_extract"
    "$BUILD/tools/redux_extract/redux_extract" "$rom" "$BUILD/tools/redux_extract/data" "$BUILD" | tr '\r' '\n' | tail -1
    touch "$stamp"
fi

# --- helper tools. gbagfx needs libpng: without its development package, use VitaSDK's headers with the system's library
cd "$BUILD"
if [ ! -f /usr/include/png.h ] && ! pkg-config --exists libpng 2>/dev/null; then
    lib="$(ls /usr/lib/*/libpng16.so.16 2>/dev/null | head -1)"
    [ -n "$lib" ] || { echo "libpng not found (sudo apt install libpng-dev)"; exit 1; }
    mkdir -p .hostpng
    cp "$VITASDK"/arm-vita-eabi/include/{png,pngconf,pnglibconf}.h .hostpng/
    ln -sf "$lib" .hostpng/libpng.so
    CPATH="$BUILD/.hostpng" LIBRARY_PATH="$BUILD/.hostpng" make -s tools PLATFORM=sdl_vita 2>&1 | tail -5
else
    make -s tools PLATFORM=sdl_vita 2>&1 | tail -5
fi

# --- the game
touch src/platform/pret_sdl/vita.c # log.txt starts with the date of the build: keep it true
make -j"$JOBS" PLATFORM=sdl_vita REDUX_PREBUILT_TOOLS=1 > build.log 2>&1 || { grep -n -i -A8 "error" build.log | head -60; echo "FAILED, see $BUILD/build.log"; exit 1; }
[ -n "$SA2_VITA_NO_COPY" ] && exit 0 # norom.sh
cp sa2_redux.vpk "$SRC/"
ls -l "$SRC/sa2_redux.vpk"
