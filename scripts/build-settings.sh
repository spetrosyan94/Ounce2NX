#!/usr/bin/env bash
# Builds the settings app (src/settings, borealis) with CMake and Ninja.
#
#   scripts/build-settings.sh switch    build/Ounce2NX.nro (make runs this)
#   scripts/build-settings.sh desktop   build/settings-desktop/o2n-settings,
#                                       with AddressSanitizer
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
target=${1:-switch}
if [ ! -f external/borealis/library/CMakeLists.txt ]; then
    echo "build-settings: external/borealis is missing; run ./scripts/bootstrap.sh" >&2
    exit 1
fi
for tool in cmake ninja; do
    command -v "$tool" >/dev/null 2>&1 || { echo "build-settings: missing $tool" >&2; exit 1; }
done
case "$target" in
switch)
    # shellcheck disable=SC1091
    source scripts/env.sh
    out=app/build/settings-ui
    if [ ! -f "$out/build.ninja" ]; then
        cmake -S src/settings -B "$out" -G Ninja -DPLATFORM_SWITCH=ON \
            -DCMAKE_BUILD_TYPE=Release >/dev/null
    fi
    ninja -C "$out" o2n_settings_nro
    mkdir -p build
    cp "$out/Ounce2NX.nro" build/Ounce2NX.nro
    ;;
desktop)
    out=build/settings-desktop
    if [ "$(uname -s)" != Linux ]; then
        # borealis's own SDL2 (src/settings/CMakeLists.txt).
        git -C external/borealis submodule update --init --depth 1 library/lib/extern/SDL
    fi
    if [ ! -f "$out/build.ninja" ]; then
        asan="-fsanitize=address -fno-omit-frame-pointer"
        cmake -S src/settings -B "$out" -G Ninja -DPLATFORM_DESKTOP=ON -DCMAKE_BUILD_TYPE=Debug \
            -DCMAKE_C_FLAGS="$asan" -DCMAKE_CXX_FLAGS="$asan" \
            -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address" >/dev/null
    fi
    ninja -C "$out" o2n-settings
    ;;
*)
    echo "build-settings: switch or desktop" >&2
    exit 2
    ;;
esac
