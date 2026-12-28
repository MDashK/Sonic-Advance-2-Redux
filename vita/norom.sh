#!/bin/bash
# Builds sa2_redux_norom.vpk: the game without anything from the ROM. It gets it from the player's own ROM, a .gba file in
# ux0:data/SonicAdvance2Redux/, each time it starts.
#
#   bash vita/norom.sh [ROM.gba]
#
# It first does the normal build (build.sh), without touching the sa2_redux.vpk in the project folder. Needs Python with numpy, and about 600 MB for two more copies of the build.
# How it works, and why nothing of the ROM can be left: norom.py.
set -e -o pipefail

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${SA2_VITA_BUILD:-$HOME/build/sa2-vita}"
JOBS="${JOBS:-$(nproc)}"
export VITASDK="${VITASDK:-/usr/local/vitasdk}"
export PATH="$VITASDK/bin:$PATH"
ROM_SHA1=7bcd6a07af7c894746fa28073fe0c0e34408022d

python3 -c "import numpy" 2>/dev/null || { echo "Python's numpy is missing (sudo apt install python3-numpy)"; exit 1; }
rom="$1"
if [ -z "$rom" ]; then
    for f in "$SRC"/*.gba "$SRC"/../*.gba; do
        [ -f "$f" ] && [ "$(sha1sum < "$f" | cut -d' ' -f1)" = "$ROM_SHA1" ] && rom="$f" && break
    done
fi
[ -f "$rom" ] || { echo "Sonic Advance 2 (USA) ROM not found: bash vita/norom.sh path/to/rom.gba"; exit 1; }

SA2_VITA_NO_COPY=1 bash "$SRC/vita/build.sh" "$rom" # leaves a sa2_redux.vpk in the project folder alone

# --- the same build from two scrambled ROMs. Only what is made from the ROM's data is compiled again
scrambled() {
    local copy="$BUILD-scrambled$1"
    rm -rf "$copy"
    cp -a "$BUILD" "$copy"
    cd "$copy"
    python3 vita/norom.py scrambler tools/redux_extract/redux_extract.c scrambler.c
    gcc -O2 -w -Itools/redux_extract -DRX_MAIN scrambler.c -o scrambler
    SCRAMBLE=$1 ./scrambler "$rom" tools/redux_extract/data . > /dev/null
    rm -f sa2.sdl_vita.elf sa2_redux.vpk
    # no target named: with one, the Makefile leaves out which files the data is made from
    make -j$(((JOBS + 1) / 2)) PLATFORM=sdl_vita REDUX_PREBUILT_TOOLS=1 > build.log 2>&1 \
        || { grep -n -i -A8 "error" build.log | head -40; echo "FAILED, see $copy/build.log"; exit 1; }
}
scrambled 1 & one=$!
scrambled 2 & two=$!
wait $one && wait $two

# --- take the ROM's bytes out, and pack
cd "$BUILD"
out=build/sdl_vita/norom
mkdir -p "$out"
rm -f "$out"/*
python3 vita/norom.py strip sa2.sdl_vita.elf "$BUILD-scrambled1/sa2.sdl_vita.elf" "$BUILD-scrambled2/sa2.sdl_vita.elf" "$rom" \
    tools/redux_extract/data/manifest.txt tools/redux_extract/data/fields.bin "$out/game.elf" "$out/romdata.bin"
arm-vita-eabi-strip -g "$out/game.elf" -o "$out/stripped.elf"
vita-elf-create "$out/stripped.elf" "$out/eboot.velf"
vita-make-fself -c -s "$out/eboot.velf" "$out/eboot.bin"
files=()
while read -r f; do files+=(-a "vita/$f=$f"); done < <(cd vita && find sce_sys -type f)
vita-pack-vpk -s build/sdl_vita/sa2/param.sfo -b "$out/eboot.bin" -a "$out/romdata.bin=romdata.bin" "${files[@]}" "$out/sa2_redux_norom.vpk"
rm -rf "$BUILD-scrambled1" "$BUILD-scrambled2"
cp "$out/sa2_redux_norom.vpk" "$SRC/"
ls -l "$SRC/sa2_redux_norom.vpk"
