#!/usr/bin/env bash
# Builds the desktop app (src/gui) into build/gui/: ounce2nx-gui and its
# resources folder. Needs cmake, ninja, a C++17 compiler and SDL2 (Linux:
# the system's; elsewhere borealis's own, a submodule fetched here). ASAN=1
# builds it with AddressSanitizer for checks.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
"$ROOT/scripts/fetch-borealis.sh" >/dev/null
if [ "$(uname -s)" != Linux ]; then
    # borealis's own SDL2 (src/gui/CMakeLists.txt), at the commit it names.
    git -C external/borealis submodule update --init --depth 1 library/lib/extern/SDL
fi
"$ROOT/scripts/fetch-pfd.sh" >/dev/null
"$ROOT/scripts/fetch-fonts.sh" >/dev/null
out=build/gui
if [ "${ASAN:-0}" = 1 ]; then
    out=build/gui-asan
fi
if [ ! -f "$out/build.ninja" ]; then
    if [ "${ASAN:-0}" = 1 ]; then
        asan="-fsanitize=address -fno-omit-frame-pointer"
        cmake -S src/gui -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
            -DCMAKE_C_FLAGS="$asan" -DCMAKE_CXX_FLAGS="$asan" \
            -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address" >/dev/null
    else
        cmake -S src/gui -B "$out" -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null
    fi
fi
ninja -C "$out" ounce2nx-gui
if [ "$(uname -s)" = Darwin ]; then
    echo "build-gui: $out/Ounce2NX.app"
else
    echo "build-gui: $out/ounce2nx-gui"
fi
