#!/usr/bin/env python3
"""Packs the prebuilt tools of this checkout for one system, for a GitHub
release: dist/ounce2nx-toolkit-<os>-<arch>.zip and dist/SHA256SUMS. The
desktop app's download helper (tools/engine/o2n_fetch.py) installs it into a
checkout of the same commit.

usage: scripts/build-toolkit.py [--commit SHA] [--out DIR] [--allow-libs]
       scripts/build-toolkit.py --check FILE...   (this system's checks below
                                                   on other binaries: the app's)

It holds what a user would otherwise build with devkitPro, meson and the
.NET SDK:

  build/o2n-game.nso, build/Ounce2NX.nro      the runtime and the settings app
                                              (make; the same on every system).
                                              A runtime built without
                                              Ounce2NX's uam (its present
                                              upscalers off) is refused
  external/bin/hacbrewpack, npdmtool,         the NSP tools (scripts/
  nacptool                                    build-hacbrewpack.sh, devkitPro's
                                              switch-tools)
  external/bin/o2n-uam                        the shader compiler (make
                                              shader-tools)
  external/xlate/                             the shader translator with the .NET
                                              runtime beside it (O2N_XLATE_SELF_
                                              CONTAINED=1 make shader-tools): it
                                              needs no .NET on the user's system
  build/licenses/                             the licence texts of all of these,
                                              with an index (scripts/collect-
                                              licenses.py)
  manifest.json                              the commit, the system, a SHA-256
                                              per file, the sources of the
                                              third-party binaries

Beside it, dist/hacbrewpack-source-<commit>.zip: the source of the
hacBrewPack the binary was built from (GPL-2.0: it goes into the same
release as the binary): its commit, the Mbed TLS archive it was built
against and scripts/build-hacbrewpack.sh.

The extractor's Python is not in it: a venv holds absolute paths. The app
makes it on the user's machine from tools/shaders/requirements.txt, or
brings its own (the AppImage, scripts/build-appimage.sh).

On Linux every binary may link only the C and C++ runtimes (a plain system
has nothing else), and may need no newer glibc and libstdc++ than Ubuntu
22.04 has (GLIBC_2.35, GLIBCXX_3.4.30; checked with binutils' objdump). So
build a release's tools on such a system, without jemalloc (uam links it
only where it is installed; its output is the same).

On macOS every binary may link only the system's libraries (/usr/lib,
/System/Library) and libraries beside it (@rpath, @loader_path and
@executable_path ones: the .NET runtime's own), and must run on macOS 12.0,
the oldest .NET 10 runs on (its minimum in LC_BUILD_VERSION; checked with
otool). scripts/build-hacbrewpack.sh and build-shader-tools.sh build for it
(MACOSX_DEPLOYMENT_TARGET); no Homebrew library goes in.

--allow-libs skips these checks, for a local test only.
"""

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import time
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import o2n_nso  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
# Libraries every Linux system has.
PLAIN_LIBS = re.compile(r"^(linux-vdso\.so\.1|linux-gate\.so\.1|ld-linux[-\w.]*\.so\.\d|"
                        r"libc\.so\.6|libm\.so\.6|libstdc\+\+\.so\.6|libgcc_s\.so\.1|"
                        r"libpthread\.so\.0|libdl\.so\.2|librt\.so\.1)$")


def die(msg):
    sys.exit("build-toolkit: " + msg)


def system_tag():
    # The same spelling as o2n_fetch.system_tag().
    sys.path.insert(0, os.path.join(ROOT, "tools", "engine"))
    import o2n_fetch
    return o2n_fetch.system_tag()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def devkitpro_tool(name):
    own = os.path.join(ROOT, "external", "bin", name + EXE)
    if os.path.isfile(own):
        return own
    found = shutil.which(name)
    if found:
        return found
    dkp = os.environ.get("DEVKITPRO", "/opt/devkitpro")
    p = os.path.join(dkp, "tools", "bin", name + EXE)
    return p if os.path.isfile(p) else None


def pinned_hacbrewpack():
    """(url, commit, Mbed TLS version) that scripts/build-hacbrewpack.sh builds."""
    with open(os.path.join(ROOT, "scripts", "build-hacbrewpack.sh")) as f:
        text = f.read()
    url = re.search(r"^HBP_URL=(\S+)$", text, re.M)
    commit = re.search(r"^HBP_COMMIT=([0-9a-f]{40})$", text, re.M)
    mbed = re.search(r"^MBED_VERSION=([0-9.]+)$", text, re.M)
    if not url or not commit or not mbed:
        die("scripts/build-hacbrewpack.sh names no HBP_URL, HBP_COMMIT and MBED_VERSION")
    return url.group(1), commit.group(1), mbed.group(1)


HBP_SOURCE_README = """The source of the hacBrewPack in the Ounce2NX toolkit (GPL-2.0).

  hacBrewPack-{commit12}/      hacBrewPack at commit {commit} of
                              {url}, without src/mbedtls/
                              (its copy of Mbed TLS 2.6.1, which is not
                              built)
  mbedtls-{mbed}.tar.gz      Mbed TLS {mbed}, the official release archive
                              (Apache-2.0 OR GPL-2.0-or-later)
  build-hacbrewpack.sh        how the binary was built from these two: the
                              settings it turns on in Mbed TLS's config.h,
                              and the make calls
"""


def hacbrewpack_source(out):
    """Writes the source of the hacBrewPack the toolkit holds; its record."""
    url, commit, mbed = pinned_hacbrewpack()
    bin_dir = os.path.join(ROOT, "external", "bin")

    def stamp(ext):
        try:
            with open(os.path.join(bin_dir, "hacbrewpack" + EXE + ext)) as f:
                return f.read().strip()
        except OSError:
            return ""
    if stamp(".commit") != commit or stamp(".mbedtls") != mbed:
        die("external/bin/hacbrewpack was not built from commit %s with Mbed TLS %s (run "
            "scripts/build-hacbrewpack.sh)" % (commit[:12], mbed))
    src = os.path.join(ROOT, "external", "hacBrewPack-src")
    r = subprocess.run(["git", "-C", src, "rev-parse", "HEAD"], capture_output=True, text=True)
    if r.stdout.strip() != commit:
        die("external/hacBrewPack-src is not at commit %s" % commit[:12])
    tar = os.path.join(ROOT, "external", "mbedtls-%s.tar.gz" % mbed)
    if not os.path.isfile(tar):
        die("%s is missing (run scripts/build-hacbrewpack.sh)" % os.path.relpath(tar, ROOT))
    name = "hacbrewpack-source-%s.zip" % commit[:12]
    path = os.path.join(out, name)
    r = subprocess.run(["git", "-C", src, "archive", "--format=zip",
                        "--prefix=hacBrewPack-%s/" % commit[:12], "-o", path + ".tmp", commit,
                        "--", ".", ":(exclude)src/mbedtls"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        die("git archive of hacBrewPack failed: %s" % r.stderr.strip())
    # The added files carry the commit's time, so the zip is the same each build.
    r = subprocess.run(["git", "-C", src, "log", "-1", "--format=%ct", commit],
                       capture_output=True, text=True)
    when = time.gmtime(int(r.stdout.strip() or 0))[:6]
    readme = HBP_SOURCE_README.format(commit=commit, commit12=commit[:12], url=url, mbed=mbed)
    with zipfile.ZipFile(path + ".tmp", "a", zipfile.ZIP_DEFLATED) as z:
        for arc, data in (("README.txt", readme.encode()),
                          ("build-hacbrewpack.sh",
                           open(os.path.join(ROOT, "scripts", "build-hacbrewpack.sh"), "rb").read()),
                          (os.path.basename(tar), open(tar, "rb").read())):
            zi = zipfile.ZipInfo(arc, when)
            zi.compress_type = zipfile.ZIP_DEFLATED
            zi.external_attr = 0o644 << 16
            z.writestr(zi, data)
    os.replace(path + ".tmp", path)
    return name, {"url": url, "commit": commit, "license": "GPL-2.0", "source": name,
                  "mbedtls": mbed}


def collect():
    """[(path in the toolkit, file on disk)]."""
    out = []

    def need(rel, src, how):
        if not src or not os.path.isfile(src):
            die("%s is missing (%s)" % (rel, how))
        out.append((rel, src))

    need("build/o2n-game.nso", os.path.join(ROOT, "build", "o2n-game.nso"), "make")
    try:
        stock = o2n_nso.built_with_stock_uam(out[-1][1])
    except (OSError, ValueError) as e:
        die("build/o2n-game.nso cannot be read (%s)" % e)
    if stock:
        die("build/o2n-game.nso was built without Ounce2NX's uam, so its present upscalers are "
            "off: build external/bin/o2n-uam (scripts/build-shader-tools.sh --uam-only), then "
            "make clean and make")
    need("build/Ounce2NX.nro", os.path.join(ROOT, "build", "Ounce2NX.nro"), "make app")
    need("external/bin/hacbrewpack" + EXE,
         os.path.join(ROOT, "external", "bin", "hacbrewpack" + EXE), "scripts/build-hacbrewpack.sh")
    for t in ("npdmtool", "nacptool"):
        need("external/bin/" + t + EXE, devkitpro_tool(t), "devkitPro's switch-tools")
    need("external/bin/o2n-uam" + EXE, os.path.join(ROOT, "external", "bin", "o2n-uam" + EXE),
         "make shader-tools")
    xlate = os.path.join(ROOT, "external", "xlate")
    if not os.path.isfile(os.path.join(xlate, "o2n_xlate.dll")):
        die("external/xlate/o2n_xlate.dll is missing (make shader-tools)")
    if not any(os.path.isfile(os.path.join(xlate, n))
               for n in ("libcoreclr.so", "coreclr.dll", "libcoreclr.dylib")):
        die("external/xlate does not carry the .NET runtime (O2N_XLATE_SELF_CONTAINED=1 "
            "make shader-tools)")
    for dirpath, dirs, files in os.walk(xlate):
        dirs.sort()
        for f in sorted(files):
            if f.endswith(".pdb") or f == ".o2n-stamp":
                continue
            src = os.path.join(dirpath, f)
            out.append(("external/xlate/" + os.path.relpath(src, xlate).replace(os.sep, "/"),
                        src))
    return out


# Run as programs, outside external/bin.
EXECUTABLES = ("external/xlate/o2n_xlate", "external/xlate/o2n_xlate.exe")

# The oldest Linux a toolkit is for: Ubuntu 22.04.
OLDEST = {"GLIBC": (2, 35), "GLIBCXX": (3, 4, 30)}
# The oldest macOS: the oldest the translator's .NET 10 runs on.
OLDEST_MACOS = (12, 0)


def newest_versions(path):
    """{"GLIBC": (2, 34), ...}: the newest symbol version the ELF needs."""
    r = subprocess.run(["objdump", "-T", path], capture_output=True, text=True)
    if r.returncode != 0:
        die("objdump -T %s failed: %s" % (path, r.stderr.strip()))
    out = {}
    for lib, ver in re.findall(r"\b(GLIBC|GLIBCXX)_(\d+(?:\.\d+)+)\b", r.stdout):
        v = tuple(int(x) for x in ver.split("."))
        out[lib] = max(out.get(lib, v), v)
    return out


def check_libs(files):
    """Linux: each ELF links only PLAIN_LIBS, of versions Ubuntu 22.04 has."""
    if not shutil.which("objdump"):
        die("objdump (binutils) is needed to check the binaries' glibc versions")
    bad = []
    for rel, src in files:
        with open(src, "rb") as f:
            if f.read(4) != b"\x7fELF":
                continue
        r = subprocess.run(["ldd", src], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            lib = line.strip().split(" ", 1)[0]
            # A library beside it goes with it (the .NET runtime's own).
            found = re.search(r"=> (\S+)", line)
            beside = found and os.path.dirname(os.path.abspath(found.group(1))) == \
                os.path.dirname(os.path.abspath(src))
            if lib and not PLAIN_LIBS.match(os.path.basename(lib)) and \
                    "statically" not in line and not beside:
                bad.append("%s links %s" % (rel, lib))
        for lib, v in sorted(newest_versions(src).items()):
            if v > OLDEST[lib]:
                bad.append("%s needs %s_%s (Ubuntu 22.04 has %s_%s)" % (
                    rel, lib, ".".join(map(str, v)), lib, ".".join(map(str, OLDEST[lib]))))
    if bad:
        die("not every Linux system has these:\n  " + "\n  ".join(bad) +
            "\n(build on an older system without them, or --allow-libs for a local test)")


def is_macho(path):
    """A Mach-O file: one architecture, or several (a universal binary)."""
    with open(path, "rb") as f:
        head = f.read(8)
    if head[:4] in (b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe", b"\xfe\xed\xfa\xcf",
                    b"\xfe\xed\xfa\xce"):
        return True
    # A universal binary's count of architectures follows its magic, which a
    # Java class file shares (its version is there, 45 and up).
    return head[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf") and \
        0 < int.from_bytes(head[4:8], "big") < 20


def otool(flag, path):
    """otool's lines for the file, without its own name (one per architecture)."""
    r = subprocess.run(["otool", flag, path], capture_output=True, text=True)
    if r.returncode != 0:
        die("otool %s %s failed: %s" % (flag, path, r.stderr.strip()))
    return [line for line in r.stdout.splitlines()
            if not (line.endswith(":") and line.startswith(path))]


def check_macho(files):
    """macOS: each Mach-O links only the system's libraries and its own
    beside it, and runs on OLDEST_MACOS."""
    if not shutil.which("otool"):
        die("otool (Xcode's command line tools) is needed to check the binaries")
    oldest = ".".join(map(str, OLDEST_MACOS))
    bad = []
    for rel, src in files:
        if not is_macho(src):
            continue
        # A library's own install name is listed with what it links.
        ids = {line.strip() for line in otool("-D", src)}
        for line in otool("-L", src):
            lib = line.strip().split(" (compatibility version", 1)[0]
            if not lib or lib in ids or lib.startswith(("/usr/lib/", "/System/Library/")):
                continue
            # A library beside it goes with it (the .NET runtime's own).
            prefix, _, rest = lib.partition("/")
            if prefix in ("@rpath", "@loader_path", "@executable_path") and os.path.isfile(
                    os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(src)), rest))):
                continue
            bad.append("%s links %s" % (rel, lib))
        # The minimum of each architecture: LC_BUILD_VERSION's minos, or the
        # older LC_VERSION_MIN_MACOSX's version.
        mins, cmd = [], None
        for line in otool("-l", src):
            words = line.split()
            if words[:1] == ["cmd"]:
                cmd = words[1] if len(words) > 1 else None
            elif (cmd == "LC_BUILD_VERSION" and words[:1] == ["minos"]) or \
                    (cmd == "LC_VERSION_MIN_MACOSX" and words[:1] == ["version"]):
                mins.append(words[1])
        if not mins:
            bad.append("%s names no oldest macOS" % rel)
        for v in sorted(set(mins)):
            if tuple(int(x) for x in v.split(".")) > OLDEST_MACOS:
                bad.append("%s needs macOS %s (the toolkit is for %s)" % (rel, v, oldest))
    if bad:
        die("not every macOS %s or newer runs these:\n  " % oldest + "\n  ".join(bad) +
            "\n(build them with MACOSX_DEPLOYMENT_TARGET=%s: the build scripts set it, but a "
            "tool built before must be built again (uam: remove external/uam-src/build "
            "first); or --allow-libs for a local test)" % oldest)


def licences(files):
    """Adds build/licenses/: the licence texts of what the toolkit holds,
    with their index (scripts/collect-licenses.py)."""
    tmp = os.path.join(ROOT, "build", "toolkit-licenses")
    shutil.rmtree(tmp, ignore_errors=True)
    r = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "scripts", "collect-licenses.py"),
                        "settings", "runtime", "tools", "--out", tmp])
    if r.returncode:
        die("the licence texts are incomplete (scripts/collect-licenses.py)")
    for dirpath, dirs, names in os.walk(tmp):
        dirs.sort()
        for n in sorted(names):
            src = os.path.join(dirpath, n)
            files.append(("build/licenses/" + os.path.relpath(src, tmp).replace(os.sep, "/"), src))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--commit", help="the checkout's commit (default: git rev-parse HEAD)")
    ap.add_argument("--out", default=os.path.join(ROOT, "dist"))
    ap.add_argument("--allow-libs", action="store_true")
    ap.add_argument("--check", nargs="+", metavar="FILE")
    a = ap.parse_args()
    if a.check:
        if system_tag()[0] == "macos":
            check_macho([(f, f) for f in a.check])
            print("build-toolkit: %d file(s) run on macOS %s and newer" % (
                len(a.check), ".".join(map(str, OLDEST_MACOS))))
            return
        check_libs([(f, f) for f in a.check])
        print("build-toolkit: %d file(s) run on Ubuntu 22.04 and newer" % len(a.check))
        return
    a.out = os.path.abspath(a.out)  # git -C runs elsewhere
    commit = a.commit
    if not commit:
        r = subprocess.run(["git", "-C", ROOT, "rev-parse", "HEAD"], capture_output=True,
                           text=True)
        commit = r.stdout.strip()
    if not re.fullmatch(r"[0-9a-f]{40}", commit or ""):
        die("no commit (give --commit SHA)")
    osn, arch = system_tag()
    files = collect()
    if osn == "linux" and not a.allow_libs:
        check_libs(files)
    elif osn == "macos" and not a.allow_libs:
        check_macho(files)
    licences(files)
    os.makedirs(a.out, exist_ok=True)
    hbp_name, hbp = hacbrewpack_source(a.out)
    manifest = {"commit": commit, "os": osn, "arch": arch,
                "built": time.strftime("%Y-%m-%dT%H:%M:%S"),
                "files": {rel: sha256(src) for rel, src in files},
                "sources": {"hacbrewpack": hbp}}
    name = "ounce2nx-toolkit-%s-%s.zip" % (osn, arch)
    path = os.path.join(a.out, name)
    with zipfile.ZipFile(path + ".tmp", "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("manifest.json", json.dumps(manifest, indent=1))
        for rel, src in files:
            zi = zipfile.ZipInfo.from_file(src, rel)
            zi.compress_type = zipfile.ZIP_DEFLATED
            mode = 0o755 if rel.startswith("external/bin/") or rel in EXECUTABLES else 0o644
            zi.external_attr = (0o100000 | mode) << 16
            with open(src, "rb") as f:
                z.writestr(zi, f.read())
    os.replace(path + ".tmp", path)
    # SHA256SUMS: this system's line replaces its old one; others stay
    # (each system's job adds its own).
    sums = os.path.join(a.out, "SHA256SUMS")
    lines = {}
    if os.path.isfile(sums):
        for line in open(sums):
            parts = line.split()
            if len(parts) == 2:
                lines[parts[1]] = parts[0]
    lines[name] = sha256(path)
    lines[hbp_name] = sha256(os.path.join(a.out, hbp_name))
    with open(sums, "w") as f:
        for n in sorted(lines):
            f.write("%s  %s\n" % (lines[n], n))
    print("build-toolkit: %s (%d files, %.1f MiB) for commit %s" % (
        path, len(files), os.path.getsize(path) / 1048576, commit[:12]))


if __name__ == "__main__":
    main()
