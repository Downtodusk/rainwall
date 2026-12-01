#!/bin/sh
# Cross-compile RainWallpaper.exe from Linux with mingw-w64
# (Ubuntu: sudo apt install mingw-w64). Output: build/win/
set -e
cd "$(dirname "$0")"
mkdir -p build/win
CC=${CC:-x86_64-w64-mingw32-gcc}
WINDRES=${WINDRES:-x86_64-w64-mingw32-windres}
(cd src && $WINDRES RainWallpaper.rc -O coff -o ../build/win/resources.o)
$CC -std=c11 -O2 -DNDEBUG -municode -mwindows -Wall -Wno-missing-field-initializers \
    -Ithird_party/sokol -Ithird_party/stb \
    src/win32_main.c src/rain_scene.c src/rain_sim.c src/sokol_impl.c build/win/resources.o \
    -o build/win/RainWallpaper.exe -static \
    -ld3d11 -ldxgi -ldxguid -ldwmapi -lwtsapi32 -luser32 -lgdi32 -lshell32 -ladvapi32
rm -rf build/win/assets && cp -r assets build/win/assets
echo "built build/win/RainWallpaper.exe"
