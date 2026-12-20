#!/usr/bin/env bash
# Build the offline shader tools under external/ (never part of the
# repository):
#   external/bin/o2n-uam      uam (devkitPro, MIT) at a pinned commit with
#                             tools/shaders/uam/o2n-uam.patch applied
#   external/xlate/           the translator front end (tools/shaders/xlate)
#                             with the vendored Ryujinx shader library
#   external/shader-venv/     Python with lz4 for the shader extractor
# Needs git, meson, ninja, bison, flex, a C++ compiler, Python 3 with mako, and the .NET 10
# SDK. A part is rebuilt when its sources changed since it was built (a stamp
# beside each output); pass --force to rebuild everything. --uam-only builds
# uam alone (the runtime's build compiles its upscaler shaders with it;
# needs no .NET).
#
# O2N_XLATE_SELF_CONTAINED=1 publishes the translator with the .NET runtime
# beside it (external/xlate/o2n_xlate runs on its own, with the runtime's
# licence texts in external/xlate/licenses/): the prebuilt tools and the
# AppImage carry that one, so a user needs no .NET.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

UAM_URL=https://github.com/devkitPro/uam
UAM_COMMIT=5a5afc2bae8b55409ab36ba45be63fcb73f68993
UAM_SRC="$ROOT/external/uam-src"
UAM_BIN="$ROOT/external/bin/o2n-uam"
PATCH="$ROOT/tools/shaders/uam/o2n-uam.patch"
XLATE_OUT="$ROOT/external/xlate"
VENV="$ROOT/external/shader-venv"
FORCE=0
UAM_ONLY=0
for a in "$@"; do
    case "$a" in
        --force) FORCE=1 ;;
        --uam-only) UAM_ONLY=1 ;;
        *) echo "usage: $0 [--force] [--uam-only]" >&2; exit 2 ;;
    esac
done

fail() {
    echo "shader-tools: $*" >&2
    exit 1
}

need() {
    command -v "$1" >/dev/null 2>&1 || fail "$1 is required ($2)"
}

mkdir -p "$ROOT/external/bin"

# SHA-256 sums: sha256sum, or shasum where there is none (macOS before 15).
# Both print "<sum>  <file>".
if command -v sha256sum >/dev/null 2>&1; then
    SHA256=(sha256sum)
else
    SHA256=(shasum -a 256)
fi

# A hash of the files a part is built from.
stamp_of() {
    { echo "$UAM_COMMIT"; find "$@" -type f -not -path '*/bin/*' -not -path '*/obj/*' \
          -not -name '*.pyc' -print0 | sort -z | xargs -0 "${SHA256[@]}" | sed "s|$ROOT/||"; } |
        "${SHA256[@]}" | cut -c1-16
}
stale() { # <output> <stamp file> <stamp>
    [ "$FORCE" = 1 ] || [ ! -e "$1" ] || [ "$(cat "$2" 2>/dev/null)" != "$3" ]
}
UAM_STAMP=$(stamp_of "$PATCH")
XLATE_SC="${O2N_XLATE_SELF_CONTAINED:-0}"
# -map-nolink: built with the folder's path mapped and without source link
# (below); an older build counts as stale.
XLATE_STAMP="$(stamp_of "$ROOT/tools/shaders/xlate" "$ROOT/third_party/ryujinx-shader")-sc$XLATE_SC-map-nolink"

# --- uam ---------------------------------------------------------------------
if stale "$UAM_BIN" "$UAM_BIN.stamp" "$UAM_STAMP"; then
    need git "to fetch uam"
    need ninja "to build uam"
    need c++ "to build uam"
    # uam's GLSL grammar needs bison 3; macOS's own is 2.3, and Homebrew's
    # is not linked onto PATH.
    if [ "$(uname -s)" = Darwin ] && command -v brew >/dev/null 2>&1; then
        b="$(brew --prefix bison 2>/dev/null)/bin"
        if [ -x "$b/bison" ]; then
            PATH="$b:$PATH"
        fi
    fi
    # On macOS, the oldest system the shipped tools run on (the same as the
    # translator's .NET 10); without it the compiler takes this computer's.
    if [ "$(uname -s)" = Darwin ]; then
        export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
    fi
    need bison "to build uam"
    [ "$(bison --version | sed -n '1s/.* \([0-9][0-9]*\)\..*/\1/p')" -ge 3 ] 2>/dev/null ||
        fail "bison 3 or newer is required to build uam (found: $(bison --version | head -n 1))"
    need flex "to build uam"
    # uam's meson.build looks for mako with the Python meson runs on. Where
    # that one has none (Homebrew's meson: its Python takes no pip
    # installs), meson and mako come from a venv of their own.
    MESON=meson
    if ! { command -v meson >/dev/null 2>&1 && meson runpython -c 'import mako' >/dev/null 2>&1; }; then
        UAM_VENV="$ROOT/external/uam-venv"
        if ! "$UAM_VENV/bin/meson" runpython -c 'import mako' >/dev/null 2>&1; then
            echo "shader-tools: meson and mako for uam's build in external/uam-venv"
            python3 -m venv "$UAM_VENV" || fail "Python's venv is required to build uam"
            "$UAM_VENV/bin/python3" -m pip install --quiet -r "$ROOT/tools/shaders/uam/requirements.txt" ||
                fail "could not install meson and mako (tools/shaders/uam/requirements.txt)"
        fi
        MESON="$UAM_VENV/bin/meson"
    fi
    if [ ! -d "$UAM_SRC/.git" ]; then
        echo "shader-tools: cloning uam into external/uam-src"
        git clone --quiet "$UAM_URL" "$UAM_SRC"
    fi
    git -C "$UAM_SRC" fetch --quiet origin
    git -C "$UAM_SRC" checkout --quiet --force "$UAM_COMMIT"
    git -C "$UAM_SRC" clean --quiet -fdx -e build
    git -C "$UAM_SRC" apply "$PATCH"
    # uam --o2n-id prints this source identity (not tracked: git clean
    # removes it with every build, and git diff of the patch leaves it out).
    printf '#define O2N_UAM_ID "%s"\n' "$UAM_STAMP" > "$UAM_SRC/source/o2n_id.h"
    if [ ! -f "$UAM_SRC/build/build.ninja" ]; then
        # meson writes its errors to stdout: shown only when it fails.
        if ! out="$("$MESON" setup --buildtype=release "$UAM_SRC/build" "$UAM_SRC" 2>&1)"; then
            echo "$out" >&2
            fail "meson could not set up uam's build"
        fi
    fi
    # The same binary from the same source at any time on this computer: a
    # shader pack build takes a uam of the same binary as the same, without
    # looking at changes.json. __DATE__ and __TIME__ take this (GCC, and
    # Clang from 16). (Other computers and compilers make other binaries of
    # the same source.)
    SOURCE_DATE_EPOCH="$(git -C "$UAM_SRC" show -s --format=%ct HEAD)" ninja -C "$UAM_SRC/build"
    # The binary being replaced, by the hash shader pack builds keep it under
    # (o2n_shbuild.py file_hash) and the source it was built from: compile
    # records written before uam printed its source (--o2n-id) name only the
    # binary, and through this list a later uam still knows which of them its
    # changes leave as they are (tools/shaders/uam/changes.json).
    if [ -f "$UAM_BIN" ] && [ -s "$UAM_BIN.stamp" ]; then
        line="$(python3 -I -c 'import sys; sys.path.insert(0, sys.argv[1])
from o2n_shbuild import file_hash
print(file_hash([sys.argv[2]]))' "$ROOT/tools/shaders" "$UAM_BIN") $(cat "$UAM_BIN.stamp")"
        grep -qxF "$line" "$UAM_BIN.history" 2>/dev/null || echo "$line" >> "$UAM_BIN.history"
    fi
    # Renamed into place: a running compile keeps the old file.
    cp "$UAM_SRC/build/uam" "$UAM_BIN.tmp"
    mv -f "$UAM_BIN.tmp" "$UAM_BIN"
    echo "$UAM_STAMP" > "$UAM_BIN.stamp"
    echo "shader-tools: built $UAM_BIN"
else
    echo "shader-tools: uam already built at $UAM_BIN"
fi
[ "$UAM_ONLY" = 1 ] && exit 0

# --- translator ----------------------------------------------------------------
if stale "$XLATE_OUT/o2n_xlate.dll" "$XLATE_OUT/.o2n-stamp" "$XLATE_STAMP"; then
    need dotnet "the .NET 10 SDK, to build the translator"
    sc=()
    if [ "$XLATE_SC" = 1 ]; then
        case "$(uname -s)-$(uname -m)" in
            Linux-x86_64) rid=linux-x64 ;;
            Linux-aarch64) rid=linux-arm64 ;;
            Darwin-arm64) rid=osx-arm64 ;;
            Darwin-x86_64) rid=osx-x64 ;;
            *) fail "no .NET runtime for $(uname -s) $(uname -m)" ;;
        esac
        # No ICU on the user's system needed: the translator formats no text
        # by culture.
        sc=(-r "$rid" --self-contained true -p:InvariantGlobalization=true)
        # On macOS the runtime is Microsoft's own, from NuGet: the packs
        # Homebrew's .NET carries are its own build, which links Homebrew's
        # libraries (brotli) by their paths there. No packs folder of the SDK
        # is looked in, so every pack comes from NuGet; the SDK's own still
        # tells restore which packages the framework holds.
        if [ "$(uname -s)" = Darwin ]; then
            packs="$(dotnet msbuild "$ROOT/tools/shaders/xlate/o2n_xlate.csproj" -nologo \
                -getProperty:NetCoreTargetingPackRoot)"
            sc+=(-p:NetCoreTargetingPackRoot="$ROOT/external/xlate-build/no-packs"
                 -p:PrunePackageTargetingPackRoots="$packs")
        fi
    fi
    # One kind at a time: a self-contained build leaves the runtime's files.
    rm -rf "${XLATE_OUT:?}"
    # No shared build servers: they outlive the build and hold the tree.
    # The same translator from the same source at every commit and in every
    # folder (packs translate again for another one): no commit in the
    # assembly's version, and the folder's path mapped to one name (an
    # assembly holds its .pdb's path, and the regular expression generator
    # names its types after a hash of its file's path). No source link: in a
    # git checkout it writes the repository's address and commit into the
    # .pdb, and the .dll carries the .pdb's checksum.
    case "$ROOT" in
        *[,\;=]*) fail "the translator build maps the path of $ROOT, which may not hold , ; or =" ;;
    esac
    dotnet publish "$ROOT/tools/shaders/xlate/o2n_xlate.csproj" -c Release --nologo \
        -o "$XLATE_OUT" --artifacts-path "$ROOT/external/xlate-build" ${sc[@]+"${sc[@]}"} \
        -nodeReuse:false -p:UseSharedCompilation=false \
        -p:IncludeSourceRevisionInInformationalVersion=false "-p:PathMap=$ROOT=/o2n" \
        -p:EnableSourceLink=false -p:EmbedUntrackedSources=false
    if [ "$XLATE_SC" = 1 ]; then
        # The runtime's LTTng trace provider links liblttng-ust, which few
        # systems have; .NET runs without it.
        rm -f "$XLATE_OUT/libcoreclrtraceptprovider.so"
        mkdir -p "$XLATE_OUT/licenses"
        if [ "$(uname -s)" = Darwin ]; then
            # The texts of the runtime pack it came from (NuGet's folder).
            ver="$(sed -n 's|.*"runtimepack\.Microsoft\.NETCore\.App\.Runtime\.[^/"]*/\([^"]*\)".*|\1|p' \
                "$XLATE_OUT/o2n_xlate.deps.json" | head -n 1)"
            nuget="$(dotnet nuget locals global-packages --list | sed 's/^global-packages: //')"
            pack="${nuget%/}/microsoft.netcore.app.runtime.$rid/$ver"
            for f in LICENSE.TXT:LICENSE.txt THIRD-PARTY-NOTICES.TXT:ThirdPartyNotices.txt; do
                [ -f "$pack/${f%%:*}" ] ||
                    fail "no ${f%%:*} of the .NET runtime in $pack: its licence goes with it"
                cp "$pack/${f%%:*}" "$XLATE_OUT/licenses/dotnet-${f#*:}"
            done
        else
            dn="$(dirname "$(readlink -f "$(command -v dotnet)")")"
            for f in LICENSE.txt ThirdPartyNotices.txt; do
                src=""
                for d in "$dn" /usr/share/licenses/dotnet-runtime; do
                    if [ -f "$d/$f" ]; then src="$d/$f"; break; fi
                done
                [ -n "$src" ] || fail "no $f of the .NET runtime: its licence goes with it"
                cp "$src" "$XLATE_OUT/licenses/dotnet-$f"
            done
        fi
    fi
    echo "$XLATE_STAMP" > "$XLATE_OUT/.o2n-stamp"
    echo "shader-tools: built $XLATE_OUT/o2n_xlate.dll"
else
    echo "shader-tools: translator already built at $XLATE_OUT/o2n_xlate.dll"
fi

# --- extractor's Python ------------------------------------------------------
if [ "$FORCE" = 1 ] || [ ! -x "$VENV/bin/python3" ]; then
    python3 -m venv "$VENV"
    # lz4, and backports.zstd before Python 3.14, at pinned versions.
    "$VENV/bin/python3" -m pip install --quiet -r "$ROOT/tools/shaders/requirements.txt" ||
        echo "shader-tools: warning: tools/shaders/requirements.txt was not installed; the extractor falls back to a slow pure-Python LZ4 and skips zstd-compressed files (and lists them)" >&2
    echo "shader-tools: Python for the extractor in $VENV"
else
    echo "shader-tools: extractor Python already in $VENV"
fi
