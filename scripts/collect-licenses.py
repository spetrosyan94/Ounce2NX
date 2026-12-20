#!/usr/bin/env python3
"""Puts the licence texts of what a build contains into a folder, with an
index (README.txt) of each part: its version, licence and source.
docs/licences.md says where each build carries the folder.

usage: scripts/collect-licenses.py PART... --out DIR [--gui-build DIR]
       scripts/collect-licenses.py --check-runtime-map MAP

  settings   the settings app (Ounce2NX.nro)
  runtime    the game runtime (o2n-game.nso)
  tools      the prebuilt tools: hacBrewPack, npdmtool, nacptool, uam and
             the shader translator
  gui        the desktop app
  appimage   what the AppImage adds: SDL2 built into the app (--gui-build:
             the app's build folder, for SDL2's Wayland code), Python and
             the AppImage runtime
  macapp     what the macOS app adds: SDL2 built into the app, and Python

Fails when a text is missing. --check-runtime-map fails when the runtime's
link map holds a library this table does not list.
"""
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIC = "third_party/licenses/"
BOREALIS = "external/borealis/"
EXTERN = BOREALIS + "library/lib/extern/"
SDL = EXTERN + "SDL/"
HBP = "external/hacBrewPack-src/"
MBED = "external/mbedtls-src/"
RYU = "third_party/ryujinx-shader/"
PY_SITE = "python/lib/python3.12/site-packages/"

# Each part a build contains: (name, version, licence, source, builds,
# {text in the folder: its file}, note). A version "git:DIR" is that
# checkout's commit, "pacman:PKG" devkitPro's package, "newlib" the
# toolchain's newlib.
PARTS = [
    ("Ounce2NX", "git:.", "MIT", "", ("settings", "runtime", "tools", "gui", "appimage", "macapp"),
     {"Ounce2NX.txt": "LICENSE"}, ""),

    # --- the settings app and the desktop app: borealis and what it carries
    ("borealis", "git:external/borealis", "Apache-2.0", "https://github.com/xfangfang/borealis",
     ("settings", "gui"),
     {"borealis.txt": BOREALIS + "LICENSE", "borealis-NOTICE.txt": BOREALIS + "NOTICE"},
     "Its notification manager (GPL-3.0) is not built in: the apps carry their own "
     "(src/borealis_notify, MIT)."),
    ("nanovg (with fontstash)", "borealis's copy", "Zlib", "https://github.com/memononen/nanovg",
     ("settings", "gui"), {"nanovg.txt": EXTERN + "nanovg/LICENSE"}, ""),
    ("nanovg-deko3d (renderer and fincs' deko3d framework)", "borealis's copy", "Zlib",
     "https://github.com/Adubbz/nanovg-deko3d", ("settings",),
     {"nanovg-deko3d.txt": LIC + "nanovg-deko3d.txt",
      "nanovg-deko3d-framework.txt": LIC + "nanovg-deko3d-framework.txt"}, ""),
    ("stb_image, stb_truetype", "borealis's copy", "MIT or public domain",
     "https://github.com/nothings/stb", ("settings", "gui"), {"stb.txt": LIC + "stb.txt"}, ""),
    ("stb_image 2.34, stb_image_write 1.19 (the icon converter)", "commit 6b5799bae8a1",
     "MIT or public domain", "https://github.com/nothings/stb", ("gui",),
     {"stb.txt": LIC + "stb.txt"}, "Unmodified copies in third_party/stb."),
    ("yoga", "borealis's copy", "MIT", "https://github.com/facebook/yoga", ("settings", "gui"),
     {"yoga.txt": EXTERN + "yoga/LICENSE"}, ""),
    ("{fmt}", "borealis's copy", "MIT", "https://github.com/fmtlib/fmt", ("settings", "gui"),
     {"fmt.txt": EXTERN + "fmt/LICENSE"}, ""),
    ("tweeny", "borealis's copy", "MIT", "https://github.com/mobius3/tweeny", ("settings", "gui"),
     {"tweeny.txt": EXTERN + "tweeny/LICENSE"}, ""),
    ("TinyXML-2", "9.0.0", "Zlib", "https://github.com/leethomason/tinyxml2", ("settings", "gui"),
     {"tinyxml2.txt": LIC + "tinyxml2.txt"}, ""),
    ("libretro-common (compat_strl, encoding_utf, features_cpu)", "borealis's copy", "MIT",
     "https://github.com/libretro/libretro-common", ("settings", "gui"),
     {"libretro-common.txt": LIC + "libretro-common.txt"}, ""),
    ("glad (generated OpenGL loader)", "0.1.27", "public domain", "https://github.com/Dav1dde/glad",
     ("settings", "gui"), {}, "glad's README: its generated code is public domain, WTFPL or CC0."),
    ("Material Icons font", "borealis's copy", "Apache-2.0", "https://github.com/google/material-design-icons",
     ("settings", "gui"), {"Material-Icons.txt": BOREALIS + "resources/material/LICENSE.txt"}, ""),
    ("switch-libpulsar", "borealis's copy", "MIT", "https://github.com/p-sam/switch-libpulsar",
     ("settings",), {"libpulsar.txt": EXTERN + "switch-libpulsar/LICENSE.md"}, ""),
    ("GLM", "0.9.9.7 (devkitPro's switch-glm)", "MIT", "https://github.com/g-truc/glm", ("settings",),
     {"glm.txt": LIC + "glm.txt"}, ""),
    ("IBM Plex fonts", "IBM/plex ba3013d72a84", "OFL-1.1", "https://github.com/IBM/plex", ("gui",),
     {"IBM-Plex.txt": "external/fonts/OFL.txt"}, ""),
    ("portable-file-dialogs", "c12ea8c9a727", "WTFPL", "https://github.com/samhocevar/portable-file-dialogs",
     ("gui",), {"portable-file-dialogs.txt": "external/portable-file-dialogs/COPYING"}, ""),

    # --- devkitPro's libraries, in both Switch programs
    ("libnx", "pacman:libnx", "ISC", "https://github.com/switchbrew/libnx", ("settings", "runtime"),
     {"libnx.txt": LIC + "libnx.txt"}, ""),
    ("deko3d", "pacman:deko3d", "Zlib", "https://github.com/devkitPro/deko3d", ("settings", "runtime"),
     {"deko3d.txt": "third_party/deko3d/LICENSE"},
     "The runtime builds dk_cmdbuf.cpp and maxwell/gpu_3d_zcull.cpp itself, changed by "
     "third_party/deko3d/o2n-deko3d.patch and o2n-deko3d-zcull.patch."),
    ("newlib with devkitPro's libsysbase", "newlib", "BSD-style (see the texts)",
     "https://sourceware.org/newlib/ and https://github.com/devkitPro/buildscripts",
     ("settings", "runtime"),
     {"newlib.txt": LIC + "newlib.txt", "newlib-libgloss.txt": LIC + "newlib-libgloss.txt"},
     "The copyleft parts these texts name are for other targets (linux, sparc, crx, cr16)."),
    ("GCC's runtime libraries (libgcc, libstdc++)", "devkitA64's GCC", "GPL-3.0 with the GCC Runtime Library Exception",
     "https://gcc.gnu.org/", ("settings", "runtime"), {},
     "The exception lets programs built with them carry any licence."),

    # --- the runtime
    ("libvpx (VP8 and VP9 decoders)", "v1.17.0", "BSD-3-Clause, with Google's patent grant",
     "https://chromium.googlesource.com/webm/libvpx", ("runtime",),
     {"libvpx.txt": "third_party/libvpx/LICENSE", "libvpx-PATENTS.txt": "third_party/libvpx/PATENTS",
      "libvpx-AUTHORS.txt": "third_party/libvpx/AUTHORS"}, ""),
    ("AMD FidelityFX Super Resolution 1 (shaders ported to GLSL)", "", "MIT",
     "https://github.com/GPUOpen-Effects/FidelityFX-FSR", ("runtime",),
     {"FSR1.txt": "src/runtime/shaders/LICENSE-FSR1.txt"}, ""),
    ("nxnative (the runtime's video decoder protocol; the shader translator's Ampere decoder "
     "and fixes)", "", "MIT", "",
     ("runtime", "tools"), {"nxnative.txt": RYU + "LICENSE-nxnative.txt"}, ""),

    # --- the prebuilt tools
    ("hacBrewPack", "git:external/hacBrewPack-src", "GPL-2.0", "https://github.com/gayhearts/hacBrewPack",
     ("tools",),
     {"hacBrewPack.txt": HBP + "LICENSE", "hacBrewPack-hactool.txt": HBP + "LICENSES/hactool.LICENSE",
      "hacBrewPack-switch-tools.txt": HBP + "LICENSES/switch-tools.LICENSE",
      "hacBrewPack-ConvertUTF.txt": LIC + "hacBrewPack-ConvertUTF.txt"},
     "Its source: hacbrewpack-source-<commit>.zip, beside the toolkit and in the AppImage."),
    ("Mbed TLS (inside hacBrewPack)", "2.16.12", "Apache-2.0 OR GPL-2.0-or-later",
     "https://github.com/Mbed-TLS/mbedtls", ("tools",),
     {"mbedtls.txt": MBED + "LICENSE", "mbedtls-apache-2.0.txt": MBED + "apache-2.0.txt",
      "mbedtls-gpl-2.0.txt": MBED + "gpl-2.0.txt"},
     "hacBrewPack is built against this release, not against the Apache-2.0-only Mbed TLS 2.6.1 "
     "in its own checkout (scripts/build-hacbrewpack.sh); it is in the same source zip."),
    ("switch-tools (npdmtool, nacptool)", "pacman:switch-tools", "ISC",
     "https://github.com/switchbrew/switch-tools", ("tools",),
     {"switch-tools.txt": LIC + "switch-tools.txt"}, ""),
    ("cJSON (inside npdmtool)", "switch-tools' copy", "MIT", "https://github.com/DaveGamble/cJSON",
     ("tools",), {"cJSON.txt": LIC + "cJSON.txt"}, ""),
    ("uam, with Mesa's code (Ounce2NX's build: tools/shaders/uam/o2n-uam.patch)", "git:external/uam-src",
     "Zlib (uam), MIT (Mesa)", "https://github.com/devkitPro/uam", ("tools",),
     {"uam.txt": "external/uam-src/LICENSE"}, ""),
    ("Ryujinx shader translator (Ryujinx.Graphics.Shader, Ryujinx.Common, Spv.Generator)",
     "1.3.2, as nxnative 4258c22a carries it", "MIT", "", ("tools",),
     {"Ryujinx.txt": RYU + "LICENSE.txt", "Spv.Generator.txt": RYU + "src/Spv.Generator/LICENSE"}, ""),
    ("SPIR-V headers and grammar (inside Spv.Generator)", "Ryujinx's copy", "Khronos' MIT-style notice",
     "https://github.com/KhronosGroup/SPIRV-Headers", ("tools",),
     {"SPIRV-Khronos.txt": LIC + "SPIRV-Khronos.txt"}, ""),
    ("Gommon", "2.8.1.2", "MIT", "https://github.com/GreemDev/Gommon", ("tools",),
     {"Gommon.txt": LIC + "Gommon.txt"}, ""),
    ("Humanizer", "3.0.10", "MIT", "https://github.com/Humanizr/Humanizer", ("tools",),
     {"Humanizer.txt": LIC + "Humanizer.txt"}, ""),
    ("MessagePack for CLI", "1.0.1", "Apache-2.0", "https://github.com/msgpack/msgpack-cli", ("tools",),
     {"MsgPack-Cli.txt": LIC + "MsgPack-Cli.txt"}, ""),
    (".NET runtime (inside the shader translator)", "the .NET 10 runtime", "MIT, and the notices of its parts",
     "https://github.com/dotnet/runtime", ("tools",),
     {"dotnet.txt": "external/xlate/licenses/dotnet-LICENSE.txt",
      "dotnet-ThirdPartyNotices.txt": "external/xlate/licenses/dotnet-ThirdPartyNotices.txt"}, ""),

    # --- the AppImage and the macOS app: SDL2 built into the app
    ("SDL2", "git:" + SDL, "Zlib", "https://github.com/libsdl-org/SDL", ("appimage", "macapp"),
     {"SDL2.txt": SDL + "LICENSE.txt"}, ""),
    ("HIDAPI (inside SDL2)", "SDL2's copy", "BSD-3-Clause (one of its three licences)",
     "https://github.com/libusb/hidapi", ("appimage", "macapp"),
     {"SDL2-hidapi.txt": SDL + "src/hidapi/LICENSE.txt",
      "SDL2-hidapi-bsd.txt": SDL + "src/hidapi/LICENSE-bsd.txt"}, ""),
    ("SDL2's math functions (Sun Microsystems' fdlibm)", "SDL2's copy", "fdlibm's notice", "",
     ("appimage", "macapp"), {"SDL2-libm.txt": LIC + "SDL2-libm.txt"}, ""),
    ("yuv2rgb (inside SDL2)", "SDL2's copy", "BSD-3-Clause", "https://github.com/descampsa/yuv2rgb",
     ("appimage", "macapp"), {"SDL2-yuv2rgb.txt": SDL + "src/video/yuv2rgb/LICENSE"}, ""),
    ("SDL2's qsort (Gareth McCaughan)", "SDL2's copy", "Zlib", "", ("appimage", "macapp"),
     {"SDL2-qsort.txt": LIC + "SDL2-qsort.txt"}, ""),
    ("dlmalloc (inside SDL2)", "2.8.3", "public domain", "", ("appimage", "macapp"), {},
     "Doug Lea released it to the public domain."),
    ("Wayland protocol code (generated into SDL2)", "SDL2's copies", "MIT", "https://gitlab.freedesktop.org/wayland",
     ("appimage",), {"SDL2-wayland-protocols.txt": "{wayland}"}, ""),

    # --- the AppImage and the macOS app: Python
    ("Python", "3.12.16 (python-build-standalone 20261026)", "PSF-2.0",
     "https://github.com/astral-sh/python-build-standalone", ("appimage", "macapp"),
     {"python/LICENSE.cpython.txt": LIC + "python/LICENSE.cpython.txt"},
     "Without its dbm and tkinter modules (and Tcl/Tk)."),
    ("The libraries built into Python: bzip2, expat, libedit, libffi, liblzma, libuuid, mpdecimal, "
     "ncurses, OpenSSL 3, SQLite, zlib, zlib-ng", "python-build-standalone 20261026's", "see the texts",
     "https://github.com/astral-sh/python-build-standalone", ("appimage",),
     {"python/LICENSE.%s.txt" % n: LIC + "python/LICENSE.%s.txt" % n
      for n in ("bzip2", "expat", "libedit", "libffi", "liblzma", "libuuid", "mpdecimal", "ncurses",
                "openssl-3", "sqlite", "zlib", "zlib-ng")}, ""),
    # The macOS build links the system's libedit, ncurses and zlib instead
    # (its PYTHON.json, build_info).
    ("The libraries built into Python: bzip2, expat, libffi, liblzma, libuuid, mpdecimal, "
     "OpenSSL 3, SQLite", "python-build-standalone 20261026's", "see the texts",
     "https://github.com/astral-sh/python-build-standalone", ("macapp",),
     {"python/LICENSE.%s.txt" % n: LIC + "python/LICENSE.%s.txt" % n
      for n in ("bzip2", "expat", "libffi", "liblzma", "libuuid", "mpdecimal", "openssl-3",
                "sqlite")}, ""),
    ("pip", "Python's", "MIT, and the notices of its parts", "https://github.com/pypa/pip",
     ("appimage", "macapp"),
     {}, "Its texts: " + PY_SITE + "pip-*.dist-info/licenses in the bundled Python."),
    ("libusb1", "3.4.0", "LGPL-2.1+", "https://github.com/vpelletier/python-libusb1",
     ("macapp",), {}, "See the bundled Python libusb1 dist-info/licenses."),
    ("libusb-package / libusb", "1.0.30.1", "Apache-2.0 / LGPL-2.1+",
     "https://github.com/pyocd/libusb-package", ("macapp",), {},
     "See the bundled Python libusb_package dist-info/licenses."),
    ("importlib-resources", "7.1.0", "Apache-2.0",
     "https://github.com/python/importlib_resources", ("macapp",), {},
     "See the bundled Python importlib_resources dist-info/licenses."),
    ("lz4 for Python, with the LZ4 library", "4.4.5", "BSD-3-Clause (the module), BSD-2-Clause (LZ4)",
     "https://github.com/python-lz4/python-lz4", ("appimage", "macapp"),
     {"lz4-library.txt": LIC + "lz4-library.txt"},
     "The module's text: " + PY_SITE + "lz4-4.4.5.dist-info/licenses in the bundled Python."),
    ("backports.zstd, with Zstandard", "1.8.1", "PSF-2.0, BSD-3-Clause (Zstandard)",
     "https://github.com/rogdham/backports.zstd", ("appimage", "macapp"), {},
     "Its texts: " + PY_SITE + "backports_zstd-1.8.1.dist-info/licenses in the bundled Python."),

    # --- the AppImage runtime (the program in front of the AppImage)
    ("AppImage type2-runtime", "20251108", "MIT", "https://github.com/AppImage/type2-runtime",
     ("appimage",), {"type2-runtime.txt": LIC + "type2-runtime.txt"}, ""),
    ("libfuse (linked into the AppImage runtime, with type2-runtime's patch)", "3.15.0", "LGPL-2.1",
     "https://github.com/libfuse/libfuse", ("appimage",), {"libfuse.txt": LIC + "libfuse-LGPL-2.1.txt"},
     "Its source and the AppImage runtime's, to rebuild it: usr/share/ounce2nx/source in the AppImage."),
    ("squashfuse (inside the AppImage runtime)", "0.5.2", "BSD-2-Clause", "https://github.com/vasi/squashfuse",
     ("appimage",), {"squashfuse.txt": LIC + "squashfuse.txt"}, ""),
    ("musl (inside the AppImage runtime)", "Alpine 3.21's", "MIT", "https://musl.libc.org/", ("appimage",),
     {"musl.txt": LIC + "musl.txt"}, ""),
    ("Zstandard (inside the AppImage runtime)", "1.5.6", "BSD-3-Clause", "https://github.com/facebook/zstd",
     ("appimage",), {"zstd.txt": LIC + "zstd.txt"}, ""),
    ("zlib (inside the AppImage runtime)", "1.3.1", "Zlib", "https://zlib.net/", ("appimage",),
     {"zlib.txt": LIC + "zlib.txt"}, ""),
]

BUILDS = ("settings", "runtime", "tools", "gui", "appimage", "macapp")

# The libraries the runtime links (app/build/game/o2n-game.map): each one a
# part above.
RUNTIME_LIBS = {
    "libo2nvpx.a": "libvpx", "libdeko3d.a": "deko3d", "libnx.a": "libnx",
    "libg.a": "newlib", "libc.a": "newlib", "libm.a": "newlib", "libsysbase.a": "newlib",
    "libgcc.a": "GCC", "libstdc++.a": "GCC", "libsupc++.a": "GCC",
}


# The translator's files (external/xlate): its own and its packages' (parts
# above), and .NET's, which dotnet-ThirdPartyNotices.txt covers.
XLATE_OWN = {"o2n_xlate", "o2n_xlate.exe", "o2n_xlate.dll", "o2n_xlate.deps.json",
             "o2n_xlate.runtimeconfig.json", "Ryujinx.Graphics.Shader.dll", "Ryujinx.Common.dll",
             "Spv.Generator.dll", "Gommon.dll", "Humanizer.dll", "Humanizer.resources.dll",
             "MsgPack.dll", "dotnet-LICENSE.txt", "dotnet-ThirdPartyNotices.txt"}
XLATE_DOTNET = re.compile(r"^(lib)?(System\.|Microsoft\.|mscorlib\.|netstandard\.|WindowsBase\.|"
                          r"coreclr\.|clrjit\.|clrgc|hostfxr\.|hostpolicy\.|mscordaccore|mscordbi\.|"
                          r"createdump)")


# Texts in third_party/licenses cut from lines of a file the build has
# (third_party/licenses/README.md): they must still be those lines wherever
# that file is there, since a new pin can move or change them. A list: the
# same lines in each of several files.
EXTRACTS = {
    "libretro-common.txt": (EXTERN + "libretro-common/compat/compat_strl.c", 1, 21),
    "stb.txt": [(BOREALIS + "library/include/borealis/extern/nanovg/stb_image.h", 7945, 7984),
                ("third_party/stb/stb_image.h", 7772, 7811),
                ("third_party/stb/stb_image_write.h", 1892, 1931)],
    "SDL2-libm.txt": (SDL + "src/libm/e_pow.c", 1, 9),
    "SDL2-qsort.txt": (SDL + "src/stdlib/SDL_qsort.c", 112, 133),
    "hacBrewPack-ConvertUTF.txt": (HBP + "src/ConvertUTF.c", 1, 21),
    "SPIRV-Khronos.txt": (RYU + "src/Spv.Generator/spirv.cs", 1, 23),
}


def die(msg):
    sys.exit("collect-licenses: " + msg)


def check_extracts():
    """The texts of EXTRACTS whose file is there; their names."""
    checked = []
    for name, where in EXTRACTS.items():
        seen = False
        for src, first, last in where if isinstance(where, list) else [where]:
            full = os.path.join(ROOT, *src.split("/"))
            if not os.path.isfile(full):
                continue
            with open(full, "rb") as f:
                lines = f.read().splitlines(keepends=True)
            with open(os.path.join(ROOT, *LIC.split("/"), name), "rb") as f:
                text = f.read()
            if b"".join(lines[first - 1:last]) != text:
                die("third_party/licenses/%s is no longer lines %d-%d of %s: copy them again"
                    % (name, first, last, src))
            seen = True
        if seen:
            checked.append(name)
    return checked


def check_xlate():
    unknown = []
    for _, _, names in os.walk(os.path.join(ROOT, "external", "xlate")):
        unknown += [n for n in names if n not in XLATE_OWN and not XLATE_DOTNET.match(n)
                    and n != ".o2n-stamp" and not n.endswith(".pdb")]
    if unknown:
        die("the shader translator carries %s, which this table does not list"
            % ", ".join(sorted(set(unknown))[:8]))


def run(argv):
    try:
        return subprocess.run(argv, capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def version(v):
    if v.startswith("git:"):
        c = run(["git", "-C", os.path.join(ROOT, v[4:]), "rev-parse", "HEAD"])
        return "commit " + c[:12] if c else "its checkout"
    if v.startswith("pacman:"):
        for pm in ("dkp-pacman", "pacman"):
            out = run([pm, "-Q", v[7:]])
            if out:
                return out.split()[-1] + " (devkitPro)"
        return "devkitPro's"
    if v == "newlib":
        h = os.path.join(os.environ.get("DEVKITPRO", "/opt/devkitpro"),
                         "devkitA64", "aarch64-none-elf", "include", "_newlib_version.h")
        try:
            m = re.search(r'_NEWLIB_VERSION\s+"([^"]+)"', open(h).read())
        except OSError:
            m = None
        return (m.group(1) if m else "devkitA64's") + " (devkitA64)"
    return v


def wayland_notices(gui_build):
    """The notice at the top of each generated Wayland protocol file."""
    files = sorted(glob.glob(os.path.join(gui_build, "**", "wayland-generated-protocols", "*.c"),
                             recursive=True))
    if not files:
        die("no generated Wayland protocol code under " + gui_build)
    out = []
    for f in files:
        lines = open(f, encoding="utf-8").read().split("\n")
        # Line 1 names wayland-scanner; the notice is the next comment.
        start = next((i for i in range(1, len(lines)) if lines[i].startswith("/*")), None)
        end = next((i for i in range(start or 0, len(lines)) if lines[i].rstrip().endswith("*/")), None)
        if start is None or end is None or "Permission" not in "\n".join(lines[start:end]):
            die(f + " starts with no licence notice")
        out.append(os.path.basename(f) + ":\n" + "\n".join(lines[start:end + 1]) + "\n")
    return "\n".join(out)


def collect(builds, outdir, gui_build):
    check_extracts()
    if "tools" in builds:
        check_xlate()
    parts = [p for p in PARTS if set(p[4]) & set(builds)]
    os.makedirs(outdir, exist_ok=True)
    index = ["The licences of what this build of Ounce2NX contains (" + ", ".join(builds) + ").",
             "Each text named here is in this folder.", ""]
    for name, ver, lic, url, _, texts, note in parts:
        for dst, src in texts.items():
            path = os.path.join(outdir, *dst.split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            if src == "{wayland}":
                if not gui_build:
                    die("the appimage part needs --gui-build")
                with open(path, "w", encoding="utf-8") as f:
                    f.write(wayland_notices(gui_build))
                continue
            full = os.path.join(ROOT, *src.split("/"))
            if not os.path.isfile(full):
                die("%s: %s is missing" % (name, src))
            shutil.copyfile(full, path)
        index.append(name)
        line = "  " + ", ".join(x for x in (version(ver), lic) if x)
        index.append(line)
        if url:
            index.append("  " + url)
        if texts:
            index.append("  " + ", ".join(texts))
        if note:
            index.append("  " + note)
        index.append("")
    with open(os.path.join(outdir, "README.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(index))


def check_runtime_map(path):
    try:
        text = open(path, encoding="utf-8", errors="replace").read()
    except OSError as e:
        die("%s cannot be read (%s)" % (path, e))
    libs = {os.path.basename(m) for m in re.findall(r"(\S+\.a)\(", text)}
    unknown = sorted(libs - set(RUNTIME_LIBS))
    if unknown:
        die("the runtime links %s, which scripts/collect-licenses.py does not list" % ", ".join(unknown))
    print("collect-licenses: the runtime links " + ", ".join(sorted(libs)))


def main(argv):
    if argv[:1] == ["--check-runtime-map"] and len(argv) == 2:
        check_runtime_map(argv[1])
        return
    builds, outdir, gui_build = [], None, None
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ("--out", "--gui-build") and i + 1 < len(argv):
            if a == "--out":
                outdir = argv[i + 1]
            else:
                gui_build = argv[i + 1]
            i += 2
        elif a in BUILDS:
            builds.append(a)
            i += 1
        else:
            sys.exit(__doc__)
    if not builds or not outdir:
        sys.exit(__doc__)
    collect(builds, outdir, gui_build)


if __name__ == "__main__":
    main(sys.argv[1:])
