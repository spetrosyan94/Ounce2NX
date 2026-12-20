#!/usr/bin/env bash
# Development environment setup for the public tree.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

# shellcheck disable=SC1091
source scripts/env.sh

fail() {
    echo "bootstrap: $*" >&2
    exit 1
}

echo "== Ounce2NX bootstrap =="

if [ ! -d "$DEVKITPRO" ]; then
    fail "devkitPro not found at $DEVKITPRO (set DEVKITPRO or install to /opt/devkitpro)"
fi
if [ ! -x "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-gcc" ]; then
    fail "devkitA64 not found under $DEVKITPRO"
fi
if [ ! -d "$DEVKITPRO/libnx" ]; then
    fail "libnx not found under $DEVKITPRO"
fi
# The game runtime's graphics use deko3d, and its own shaders are compiled
# with uam (devkitPro packages deko3d and uam, both in the switch-dev group).
if [ ! -f "$DEVKITPRO/libnx/lib/libdeko3d.a" ]; then
    fail "deko3d not found under $DEVKITPRO/libnx (install the devkitPro package deko3d)"
fi
if [ ! -x "$DEVKITPRO/tools/bin/uam" ]; then
    fail "uam not found under $DEVKITPRO/tools/bin (install the devkitPro package uam)"
fi
# The settings app's graphics (borealis's deko3d renderer) include glm from
# devkitPro's portlibs: a glm installed for the host (apt, pacman) does not
# reach the Switch compiler.
if [ ! -f "$DEVKITPRO/portlibs/switch/include/glm/vec2.hpp" ]; then
    fail "glm not found under $DEVKITPRO/portlibs/switch (install the devkitPro package switch-glm)"
fi
echo "  devkitA64: $("$DEVKITPRO/devkitA64/bin/aarch64-none-elf-gcc" -dumpversion)"
echo "  libnx:     $DEVKITPRO/libnx"

# cmake and ninja build the settings app (src/settings, borealis); patch
# applies third_party/deko3d/o2n-deko3d.patch.
for tool in make git cc cmake ninja patch; do
    command -v "$tool" >/dev/null 2>&1 || fail "missing host tool: $tool"
done
"$ROOT/scripts/fetch-borealis.sh" || fail "could not fetch borealis (the settings app's UI library)"

if [ ! -f "$ROOT/.env" ]; then
    cp "$ROOT/.env.example" "$ROOT/.env"
    echo "  created .env from .env.example; edit O2N_KEYS and O2N_FTP_HOST"
fi

"$ROOT/scripts/build-hacbrewpack.sh" || \
    echo "  warning: hacBrewPack was not built; 'make game' will not work" >&2

# The shader tools (make shader-tools) are optional: only building a shader
# pack needs them. Ounce2NX's uam among them is built below, before the
# runtime, when ninja, bison and flex are there (meson too, or Python's venv
# for one of its own).
missing=""
for tool in dotnet ninja bison flex; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
if [ -n "$missing" ]; then
    echo "  note: missing$missing; 'make shader-tools' (shader packs) needs them"
fi

if [ -d "$ROOT/.git" ]; then
    git -C "$ROOT" config core.hooksPath .githooks
fi

echo "== checks =="
make check-public
# The runtime compiles its present upscaler shaders with Ounce2NX's uam and
# keeps the upscalers off without it.
if ! "$ROOT/scripts/build-shader-tools.sh" --uam-only; then
    echo "  warning: Ounce2NX's uam was not built: the runtime keeps its present upscalers off until 'make shader-tools' and 'make'" >&2
fi
make app

echo
echo "bootstrap: done."
echo "  source scripts/env.sh"
echo "  make shader-tools"
echo "  make gui"
echo "  make game PROFILE=games/<folder>"
