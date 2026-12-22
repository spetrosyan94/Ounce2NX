#!/usr/bin/env bash
# Checks a macOS app from scripts/build-macapp.sh as a Mac without Python,
# .NET, devkitPro or Homebrew would run it (none are on the PATH while it
# runs): unpacked, its signature checked, its payload installed into an
# empty data folder as the app's first start does it, then the checkout's
# own checks (doctor), the extractor's packages, a compute shader through
# the translator's self-test and the compiler, and the libraries the tools
# load. Set O2N_TEST_UI=1 to exercise the window. The counterpart of
# scripts/test-appimage.sh.
#
# usage: scripts/test-macapp.sh <Ounce2NX-macos-arm64.zip>
set -euo pipefail

ZIP="$(cd "$(dirname "${1:?usage: $0 <Ounce2NX-macos-arm64.zip>}")" && pwd)/$(basename "$1")"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fail() {
    echo "test-macapp: FAIL: $*" >&2
    exit 1
}

cd "$T"
ditto -x -k "$ZIP" "$T" || fail "the zip does not unpack"
A="$T/Ounce2NX.app"
codesign --verify --deep --strict "$A" || fail "the bundle's signature does not verify"
# ditto consumes AppleDouble entries, while unzip extracts them as files.
unzip -q "$ZIP" -d "$T/unzip" || fail "unzip could not extract the app"
codesign --verify --deep --strict "$T/unzip/Ounce2NX.app" ||
    fail "the bundle's signature does not verify after unzip"
echo "test-macapp: signature valid after ditto and unzip"
R="$A/Contents/Resources"
PAY="$R/payload"
L=resources/licenses
for f in ../Info.plist ../MacOS/Ounce2NX Ounce2NX.icns engine/o2n_fetch.py \
         $L/README.txt $L/Ounce2NX.txt $L/borealis-NOTICE.txt $L/SDL2.txt \
         $L/python/LICENSE.cpython.txt $L/python/LICENSE.openssl-3.txt $L/lz4-library.txt \
         payload/payload.json; do
    [ -e "$R/$f" ] || fail "$f is missing"
done
[ -z "$(find "$PAY/python" \( -name '_dbm*' -o -name '_tkinter*' -o -name 'libtcl*' \) -print)" ] ||
    fail "the bundled Python still holds dbm or tkinter"
python3 -I "$ROOT/scripts/build-toolkit.py" --check "$A/Contents/MacOS/Ounce2NX" ||
    fail "the app needs a library or a macOS this test does not allow"

mkdir -p "$T/bin" "$T/user/Library/Ounce2NX"
for u in bash sh cat grep sed rm mktemp dirname uname head env; do
    p="$(PATH=/usr/bin:/bin command -v "$u" || true)"
    if [ -n "$p" ]; then ln -s "$p" "$T/bin/$u"; fi
done
HOST_PATH="$PATH"
export PATH="$T/bin" HOME="$T/user"
unset PYTHONPATH PYTHONHOME DOTNET_ROOT
unset O2N_KEYS O2N_OUTPUT O2N_WORK O2N_VIA O2N_FTP_HOST O2N_FTP_USER O2N_FTP_PASS
DATA="$T/user/Library/Ounce2NX"

py0="$PAY/python/bin/python3"
"$py0" -I -X utf8 "$R/engine/o2n_fetch.py" bundled "$PAY" "$DATA" \
    > "$T/bundled.jsonl" || { cat "$T/bundled.jsonl" >&2; fail "the payload does not install"; }
# One per line: a path may hold a space.
{ IFS= read -r CO; IFS= read -r PY; } < <("$py0" -I -c '
import json, sys
for l in open(sys.argv[1]):
    d = json.loads(l)
    if d["t"] == "result":
        print(d["data"]["dir"])
        print(d["data"]["python"])
' "$T/bundled.jsonl")
[ -d "$CO" ] && [ -x "$PY" ] || fail "no checkout or Python after the install"
case "$PY$CO" in *Ounce2NX.app*) fail "the install points into the app" ;; esac
"$PY" -I -c 'import ctypes, libusb_package, usb1
usb1.loadLibrary(ctypes.CDLL(str(libusb_package.get_library_path())))' || fail "DBI USB runtime"
# The toolkit's licence texts (scripts/build-toolkit.py).
for f in README.txt libnx.txt newlib.txt libvpx-PATENTS.txt hacBrewPack.txt mbedtls.txt \
         uam.txt switch-tools.txt Ryujinx.txt MsgPack-Cli.txt dotnet.txt; do
    [ -f "$CO/build/licenses/$f" ] || fail "the toolkit lacks build/licenses/$f"
done

"$PY" -I -X utf8 "$CO/tools/engine/o2n_engine.py" --repo "$CO" doctor > "$T/doctor.jsonl" || true
"$PY" -I - "$T/doctor.jsonl" <<'EOF' || fail "doctor"
import json, sys
checks = {}
for l in open(sys.argv[1]):
    d = json.loads(l)
    if d["t"] == "result":
        checks = {c["id"]: c for c in d["data"]["checks"]}
need = ("python", "runtime", "settings_app", "hacbrewpack", "switch_tools", "shader_tools",
        "shader_python")
bad = ["%s: %s (%s)" % (n, checks.get(n, {}).get("status"), checks.get(n, {}).get("detail"))
       for n in need if checks.get(n, {}).get("status") != "ok"]
# The translator carries its .NET: the row is ready, bundled.
dn = checks.get("dotnet", {})
if dn.get("status") != "ok" or dn.get("detail") != "bundled":
    bad.append("dotnet: %s (%s), not bundled" % (dn.get("status"), dn.get("detail")))
for n in sorted(checks):
    print("  %-14s %-8s %s" % (n, checks[n]["status"], checks[n].get("detail", "")[:90]))
if bad:
    print("not ready: " + "; ".join(bad), file=sys.stderr)
    sys.exit(1)
EOF

"$PY" -I -c 'import lz4.block
try:
    from compression import zstd
except ImportError:
    from backports import zstd' || fail "the extractor's packages do not import"
"$CO/external/xlate/o2n_xlate" selftest >/dev/null || fail "the translator's self-test"
cat > "$T/t.comp" <<'EOF'
#version 460
layout(local_size_x = 64) in;
layout(std430, binding = 0) buffer B { float v[]; };
void main() { v[gl_GlobalInvocationID.x] *= 2.0; }
EOF
"$CO/external/bin/o2n-uam" -s comp -o "$T/t.dksh" "$T/t.comp" >/dev/null ||
    fail "the compiler does not compile a compute shader"
[ -s "$T/t.dksh" ] || fail "the compiler wrote nothing"
# Shader pack builds keep the shaders a new uam does not change by its source
# id (tools/shaders/uam/changes.json): the bundled uam must print the newest.
want="$("$PY" -I -c 'import json, sys
print(json.load(open(sys.argv[1]))["changes"][-1]["id"])' "$CO/tools/shaders/uam/changes.json")" ||
    fail "the installed checkout has no tools/shaders/uam/changes.json"
got="$("$CO/external/bin/o2n-uam" --o2n-id)" || true
[ "$got" = "$want" ] ||
    fail "the compiler prints source id '$got', changes.json's newest is $want"
if [ "${O2N_TEST_UI:-0}" = 1 ]; then
    PATH="$HOST_PATH" "$PY" -I "$ROOT/scripts/test-mac-ui.py" "$A" "$CO" "$PY"
fi
echo "test-macapp: ok (macOS $(/usr/bin/sw_vers -productVersion))"
