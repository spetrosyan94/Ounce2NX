#!/usr/bin/env bash
# Builds dist/Ounce2NX-macos-arm64.zip: Ounce2NX.app, the desktop app with
# everything it needs on a Mac, for the commit checked out here (docs/gui.md,
# "macOS app"). The macOS counterpart of scripts/build-appimage.sh:
#
#   Contents/MacOS/Ounce2NX                        the app, SDL2 built in
#   Contents/Resources/resources/, engine/         its resources and download
#                                                  helper; resources/licenses:
#                                                  the licence texts of all
#                                                  this (scripts/collect-
#                                                  licenses.py)
#   Contents/Resources/payload/
#     payload.json                                 the commit, a SHA-256 each
#     source.zip                                   git archive of the commit
#     ounce2nx-toolkit-macos-arm64.zip             its prebuilt tools
#                                                  (scripts/build-toolkit.py)
#     hacbrewpack-source-<commit>.zip              hacBrewPack's source (GPL-2.0)
#     python/                                      Python with the extractor's
#                                                  packages (without dbm and
#                                                  tkinter)
#
# At its first start the app installs the payload into its data folder
# (tools/engine/o2n_fetch.py bundled), as the AppImage does. The bundle is
# signed ad hoc, not by a developer: macOS asks once before it opens it.
#
# usage: scripts/build-macapp.sh [--staged] [--toolkit DIR] [--out DIR] [--allow-libs]
#   --toolkit   where build-toolkit.py wrote the toolkit (default dist/)
#   --allow-libs  skip the check of the app's libraries and oldest macOS
#               (a local test only)
#
# Needs Xcode's command line tools, git, cmake, ninja, curl and python3.
# Environment: O2N_APPIMAGE_REPO (owner/repo; default the origin remote or
# GITHUB_REPOSITORY), O2N_APPIMAGE_REF (default the branch or tag), as for
# the AppImage.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

# Pinned downloads (a SHA-256 each): the AppImage's Python, built for macOS.
PY_REL=20261026
PY_NAME="cpython-3.12.16+$PY_REL"
PY_FILE="$PY_NAME-aarch64-apple-darwin-install_only.tar.gz"
PY_SHA=fbf4afef53c2a6b72bb741bc06d5671a9dfaf87bd84e5aa73ac9b3d0d589f14e
PY_URL="https://github.com/astral-sh/python-build-standalone/releases/download/$PY_REL/${PY_FILE//+/%2B}"

TOOLKIT_DIR="$ROOT/dist"
OUT="$ROOT/dist"
STAGED=0
ALLOW_LIBS=0
while [ $# -gt 0 ]; do
    case "$1" in
        --toolkit) TOOLKIT_DIR="$(cd "$2" && pwd)"; shift 2 ;;
        --out) mkdir -p "$2"; OUT="$(cd "$2" && pwd)"; shift 2 ;;
        --staged) STAGED=1; shift ;;
        --allow-libs) ALLOW_LIBS=1; shift ;;
        *) echo "usage: $0 [--toolkit DIR] [--out DIR] [--allow-libs]" >&2; exit 2 ;;
    esac
done

fail() {
    echo "build-macapp: $*" >&2
    exit 1
}
[ "$(uname -s)" = Darwin ] || fail "macOS only"
[ "$(uname -m)" = arm64 ] || fail "Apple silicon (arm64) only so far"
for t in git cmake ninja curl python3 shasum ditto codesign; do
    command -v "$t" >/dev/null 2>&1 || fail "$t is required"
done
sum() { shasum -a 256 "$1" | cut -c1-64; }

COMMIT="$(git rev-parse HEAD)"
if [ "$STAGED" = 1 ]; then
    git diff --quiet || fail "stage all tracked changes before --staged"
    # Pair local builds with a toolkit built using --commit "$(git write-tree)".
    COMMIT="$(git write-tree)"
    O2N_APPIMAGE_REF="local-${COMMIT:0:12}"
elif [ -n "$(git status --porcelain --untracked-files=no)" ]; then
    echo "build-macapp: warning: the tree has changes; the payload holds commit ${COMMIT:0:12} only" >&2
fi
REPO_NAME="${O2N_APPIMAGE_REPO:-${GITHUB_REPOSITORY:-}}"
if [ -z "$REPO_NAME" ]; then
    REPO_NAME="$(git remote get-url origin 2>/dev/null | sed -E 's#.*github\.com[:/]##; s#\.git$##' || true)"
fi
[[ "$REPO_NAME" =~ ^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$ ]] || fail "no owner/repo (set O2N_APPIMAGE_REPO)"
REF="${O2N_APPIMAGE_REF:-$(git symbolic-ref --quiet --short HEAD 2>/dev/null || git describe --tags --exact-match 2>/dev/null || echo "$COMMIT")}"

TK="$TOOLKIT_DIR/ounce2nx-toolkit-macos-arm64.zip"
[ -f "$TK" ] || fail "$TK is missing (scripts/build-toolkit.py)"
HBP="$(ls "$TOOLKIT_DIR"/hacbrewpack-source-*.zip 2>/dev/null | head -n 1)"
[ -n "$HBP" ] || fail "no hacbrewpack-source-*.zip in $TOOLKIT_DIR (scripts/build-toolkit.py)"
python3 -I - "$TK" "$COMMIT" <<'EOF' || fail "the toolkit is not of commit ${COMMIT:0:12}"
import json, sys, zipfile
m = json.loads(zipfile.ZipFile(sys.argv[1]).read("manifest.json"))
sys.exit(0 if m.get("commit") == sys.argv[2] and m.get("os") == "macos" else 1)
EOF

WORK="$ROOT/build/macapp"
CACHE="$ROOT/build/macapp-cache"
APP="$WORK/Ounce2NX.app"
mkdir -p "$CACHE"
rm -rf "${WORK:?}"
mkdir -p "$WORK"

fetch() { # <url> <file> <sha256>
    if [ ! -f "$CACHE/$2" ] || [ "$(sum "$CACHE/$2")" != "$3" ]; then
        curl -fsSL -A "generic-client" -o "$CACHE/$2.part" "$1"
        mv -f "$CACHE/$2.part" "$CACHE/$2"
    fi
    [ "$(sum "$CACHE/$2")" = "$3" ] || fail "$2 does not match its SHA-256"
}

# --- the app, with SDL2 built in ------------------------------------------------
./scripts/fetch-borealis.sh >/dev/null
./scripts/fetch-pfd.sh >/dev/null
./scripts/fetch-fonts.sh >/dev/null
# borealis's own SDL2 (a submodule at the commit borealis names).
git -C external/borealis submodule update --init --depth 1 library/lib/extern/SDL
GUI="$ROOT/build/gui-macapp"
# The app plays no sound (borealis starts no SDL audio).
cmake -S src/gui -B "$GUI" -G Ninja -DCMAKE_BUILD_TYPE=Release -DO2N_GUI_SYSTEM_SDL2=OFF \
    -DSDL_AUDIO=OFF >/dev/null
ninja -C "$GUI" ounce2nx-gui
if [ "$ALLOW_LIBS" = 0 ]; then
    python3 -I scripts/build-toolkit.py --check "$GUI/Ounce2NX.app/Contents/MacOS/Ounce2NX"
fi
cp -R "$GUI/Ounce2NX.app" "$APP"
RES="$APP/Contents/Resources"

# --- the payload --------------------------------------------------------------
PAY="$RES/payload"
mkdir -p "$PAY"
fetch "$PY_URL" "$PY_FILE" "$PY_SHA"
tar -xzf "$CACHE/$PY_FILE" -C "$PAY"
[ -x "$PAY/python/bin/python3" ] || fail "the Python archive holds no python/bin/python3"
"$PAY/python/bin/python3" -I -m pip install --quiet --no-cache-dir --disable-pip-version-check \
    --only-binary=:all: -r tools/shaders/requirements.txt -r scripts/requirements-mac-usb.txt
"$PAY/python/bin/python3" -I -c 'import lz4.block
try:
    from compression import zstd
except ImportError:
    from backports import zstd' || fail "the extractor's packages do not import"
find "$PAY/python" -name __pycache__ -type d -prune -exec rm -rf {} +
# Unused, and left out for their licences: dbm (Berkeley DB asks for the
# source of every program that uses it) and tkinter with Tcl/Tk and IDLE.
PYL="$PAY/python/lib"
rm -f "${PYL:?}"/python3.12/lib-dynload/_dbm.cpython-312-darwin.so \
    "${PYL:?}"/python3.12/lib-dynload/_tkinter.cpython-312-darwin.so \
    "${PYL:?}/libtcl9.0.dylib" "${PYL:?}/libtcl9tk9.0.dylib" \
    "$PAY/python/bin/idle3" "$PAY/python/bin/idle3.12"
rm -rf "${PYL:?}/itcl4.3.8" "${PYL:?}/tcl9" "${PYL:?}/tcl9.0" "${PYL:?}/thread3.0.6" \
    "${PYL:?}/tk9.0" "${PYL:?}/python3.12/tkinter" "${PYL:?}/python3.12/idlelib" \
    "${PYL:?}/python3.12/turtledemo" "${PYL:?}/python3.12/turtle.py"
left="$(find "$PAY/python" \( -name '_dbm*' -o -name '_tkinter*' -o -name 'libtcl*' -o -name 'libtk*' \) -print)"
[ -z "$left" ] || fail "Python still holds $left"
# The licence texts cover these packages only (scripts/collect-licenses.py).
for d in "$PYL"/python3.12/site-packages/*.dist-info; do
    case "$(basename "$d")" in
        pip-*|lz4-*|backports_zstd-*|libusb1-*|libusb_package-*|importlib_resources-*) ;;
        *) fail "Python holds $(basename "$d"), which scripts/collect-licenses.py does not list" ;;
    esac
done
grep -Fq "$PY_NAME-" third_party/licenses/README.md ||
    fail "third_party/licenses/python is not from $PY_NAME"
# The licences of what the app carries besides its own.
rm -rf "$RES/resources/licenses"
python3 -I scripts/collect-licenses.py gui macapp --out "$RES/resources/licenses"

git archive --format=zip --prefix="${REPO_NAME#*/}-$COMMIT/" -o "$PAY/source.zip" "$COMMIT"
if [ "$STAGED" = 1 ]; then
    # git archive omits the ZIP comment for a tree. The installer checks
    # that the source and toolkit identify the same snapshot.
    python3 -I - "$PAY/source.zip" "$COMMIT" <<'PYTHON'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "a") as archive:
    archive.comment = sys.argv[2].encode("ascii")
PYTHON
fi
cp "$TK" "$PAY/"
cp "$HBP" "$PAY/"
python3 -I - "$PAY" "$REPO_NAME" "$REF" "$COMMIT" "$PY_NAME" "$(basename "$TK")" "$(basename "$HBP")" <<'EOF'
import hashlib, json, os, sys
pay, repo, ref, commit, py, tk, hbp = sys.argv[1:8]
def sha(n):
    h = hashlib.sha256()
    with open(os.path.join(pay, n), "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()
owner, name = repo.split("/")
doc = {"owner": owner, "repo": name, "ref": ref, "commit": commit, "python": py,
       "source": "source.zip", "source_sha256": sha("source.zip"),
       "toolkit": tk, "toolkit_sha256": sha(tk),
       "hacbrewpack_source": hbp, "hacbrewpack_source_sha256": sha(hbp)}
with open(os.path.join(pay, "payload.json"), "w") as f:
    json.dump(doc, f, indent=1)
EOF

# --- the bundle -----------------------------------------------------------------
# Signed ad hoc: Apple silicon runs nothing unsigned, and the signature seals
# the bundle's files. (A developer ID signature and Apple's notarization would
# open it without asking.)
codesign --force --deep --sign - "$APP"
codesign --verify --deep --strict "$APP" || fail "the bundle's signature does not verify"
mkdir -p "$OUT"
rm -f "$OUT/Ounce2NX-macos-arm64.zip"
ditto -c -k --keepParent "$APP" "$OUT/Ounce2NX-macos-arm64.zip"
echo "build-macapp: $OUT/Ounce2NX-macos-arm64.zip ($(du -m "$OUT/Ounce2NX-macos-arm64.zip" | cut -f1) MiB, commit ${COMMIT:0:12}, $REPO_NAME $REF)"
