#!/bin/bash
# Builds Lightswitch for Windows into ../build, in a Docker container.
#   ./build.sh         check, then build LightswitchSetup.exe
#   ./build.sh demo    build LightswitchDemo.exe, whose panel lists made-up windows, tabs and apps
set -euo pipefail
cd "$(dirname "$0")"

if [[ "${1:-}" != "inside" ]]; then
    VERSION=$(< VERSION) # the Mac app has its own, in Info.plist
    mkdir -p ../build/windows
    docker build -q -t lightswitch-windows - < Dockerfile > /dev/null
    # It sees the source, the icon and the build folder, nothing else.
    exec docker run --rm --network none -e VERSION="$VERSION" -v "$PWD:/lightswitch/windows:ro" -v "$PWD/../icon:/lightswitch/icon:ro" \
        -v "$PWD/../build:/lightswitch/build" lightswitch-windows /lightswitch/windows/build.sh inside "${1:-}"
fi

OUT=/lightswitch/build/windows
MODE="${2:-}"
IFS=. read -r MAJOR MINOR PATCH <<< "$VERSION.0"
PATCH=${PATCH%%.*}
# Small rather than fast: a keystroke takes a millisecond or two either way.
FLAGS=(-std=c++20 -Os -ffunction-sections -fdata-sections -Wall -Wextra -Wno-missing-field-initializers -Wno-cast-function-type -municode -DUNICODE -D_UNICODE
       -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A000006 "-DLIGHTSWITCH_VERSION=\"$VERSION\"")
APP=Lightswitch
if [[ "$MODE" == "demo" ]]; then
    APP=LightswitchDemo
    FLAGS+=(-DDEMO)
fi

g++ -std=c++20 -O1 -Isrc -o /tmp/check check.cpp src/fuzzy.cpp src/model.cpp src/web.cpp -lsqlite3
/tmp/check > /tmp/check.txt || { grep -v '^ok' /tmp/check.txt; exit 1; }
tail -1 /tmp/check.txt

# The Mac's icon without the empty space around it, which Windows icons don't have.
convert ../icon/AppIcon-1024.png -gravity center -crop 840x840+0+0 +repage -resize 256x256 \
    -define icon:auto-resize=256,128,64,48,40,32,24,20,16 "$OUT/app.ico"

# The picture beside the installer's text, twice its size for sharp screens.
convert -size 328x628 gradient:'#3b3f5c-#14131f' \( ../icon/AppIcon-1024.png -resize 250x250 \) -gravity center -geometry +0-60 -composite \
    -alpha off -type TrueColor "BMP3:$OUT/installer.bmp"

JOBS=()
for SOURCE in src/*.cpp; do
    while (( $(jobs -rp | wc -l) >= 4 )); do wait -n; done # more would take more memory than Docker may have
    x86_64-w64-mingw32-g++-posix "${FLAGS[@]}" -c "$SOURCE" -o "/tmp/$(basename "$SOURCE" .cpp).o" & JOBS+=($!)
done
x86_64-w64-mingw32-windres -I "$OUT" -I src "-DLIGHTSWITCH_VERSION=\\\"$VERSION\\\"" "-DVERSION_COMMAS=$MAJOR,$MINOR,$PATCH,0" \
    src/app.rc /tmp/resources.o & JOBS+=($!)
for JOB in "${JOBS[@]}"; do wait "$JOB"; done
# Everything in one file: no runtime to install.
x86_64-w64-mingw32-g++-posix -municode -mwindows -static -s -Wl,--gc-sections -o "$OUT/$APP.exe" /tmp/*.o \
    -lbcrypt -lcomctl32 -ld2d1 -ldwmapi -ldwrite -lgdi32 -lole32 -loleaut32 -lshell32 -lpropsys -lshcore -lshlwapi -luiautomationcore -luuid -lversion -lwinhttp
echo "Built build/windows/$APP.exe $VERSION ($(du -h "$OUT/$APP.exe" | cut -f1))"
[[ "$MODE" == "demo" ]] && exit

makensis -V2 -DVERSION="$VERSION" -DVERSION_FOUR="$MAJOR.$MINOR.$PATCH.0" -DOUT="$OUT" installer.nsi
mv "$OUT/LightswitchSetup.exe" ../build/LightswitchSetup.exe
echo "Built build/LightswitchSetup.exe $VERSION ($(du -h ../build/LightswitchSetup.exe | cut -f1))"
