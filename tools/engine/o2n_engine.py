#!/usr/bin/env python3
"""The Ounce2NX engine: every step of making and copying a game's title,
for the desktop app (src/gui) or any other front end. It runs the same code
as the command-line scripts (scripts/pack-game.py, scripts/sdftp.py, ...),
imported, and reports in JSON lines on stdout, one object per line.

usage: o2n_engine.py [--repo DIR] [--via WAY] <command> [args]

Commands:
  hello                       the protocol and this checkout
  doctor                      the tools and inputs each step needs, with how
                              to get a missing one on this system
  games                       the game profiles in games/
  state <folder>              what is done for one game and the next step
  set-local <folder> key=value ...
                              the paths on this machine for a game
                              (games/<folder>/local.ini: exefs, icon,
                              shader_pack, movie_pack, dlc) and the
                              player's choices (dlc_off: the IDs of the
                              DLC not to copy, separated by spaces); an
                              empty value removes the key
  movies <folder>             re-encode the game's movies larger than
                              1280x720 or faster than 30 fps into its movie
                              pack (tools/host/o2n_movies.py)
  movies-check <folder>       whether the game's movie pack holds every
                              movie that needs re-encoding (state's
                              "movies" keeps the answer until the pack,
                              the dump or the tool changes)
  build-nsp <folder>          build/games/<name>.nsp (scripts/pack-game.py), or
                              <O2N_OUTPUT>/titles/<name>.nsp
  build-app                   the runtime and the settings app from source
                              (scripts/bootstrap.sh: its checks, borealis,
                              then make app): needs devkitPro; Linux and macOS
  card                        whether the console's SD card can be reached,
                              and which games are on it; when a game's copy
                              record is this card's, parts removed on the
                              console come off it ("dropped"), DLC turned
                              on or off there are taken over and the
                              version the console starts is kept
                              ("followed"; every push does the same first)
  remove <folder> <part>[,<part>...] [--dry-run]
                              delete parts of the game on the card
                              (scripts/sdftp.py rm-game): romfs other dlc
                              code pack fix movies logs settings title,
                              other:<version> or dlc:<ID> (one version or
                              DLC), or all; they come off the copy record
  remove-local <folder> <part>[,<part>...] [--dry-run]
                              delete what the app made for the game on this
                              computer: nsp, pack (its own, never one chosen
                              by hand), work (the shader work files), movies
                              (its movie pack); never the dump or the profile
  push <folder> <what>        copy to the card: game, code, ini, nsp, pack,
                              fix, movies, romfs, dlc (scripts/sdftp.py), or
                              changed: each part
                              that is not on the card as it is here now (see
                              "copied" below; parts removed on the console
                              count as not copied)
  pull <folder> modules       the modules the game saved on the card, next
                              to its dump (scripts/sdftp.py pull-modules)
  pull-logs                   each game's logs and crash reports, into
                              private/logs/<time> (scripts/sdftp.py pull-logs)
  push-settings               the settings app, build/Ounce2NX.nro
  nup-info <file.nup>         what a NUP container holds (tools/host/o2n_nup.py)
  nup <folder> <file.nup> [<parent>]
                              write the update the profile is made for (each
                              one the NUP holds, for a profile of several
                              updates; the newest is chosen) out
                              of a NUP container as a dump folder,
                              <parent>/<name>/updates/<version>/ (<name>:
                              the file's name without .nup; default
                              <parent>: the file's folder), and choose it
                              as the game's dump; the DLC of the game the
                              NUP holds go to <name>/dlc/<id>/<version>/,
                              where the game's page finds them
  dump-root <folder> <path>   choose the game's dump from its dump folder
                              (base/ and updates/<version>/, each with exefs
                              and romfs): the version the profile is made
                              for (for a profile of several updates: the one
                              chosen now while it passes, else the newest
                              good one; state's dump_choices lists the
                              others); an exefs, updates/<n>, updates or
                              base folder picked means the folder it is in
                              (base, updates/<n> or their exefs of a profile
                              of several updates: that update)
  new-game                    gone (error "gone"): a game needs its own
                              patches, which a front end cannot make; a
                              profile comes with Ounce2NX (docs/profile.md)
  adopt-local <checkout>      copy each game's local.ini from another
                              checkout where this one has none, and the
                              profiles made there (pack-game.py new) it lacks
  setup-python                make external/shader-venv (the extractor's
                              Python) from tools/shaders/requirements.txt
  shaders <folder>            build the game's shader pack in the background
                              (extract, translate, compile, pack) in
                              O2N_WORK/<folder> (default: a per-user data
                              folder); it goes on when the front end closes.
                              The pack is written there, or with O2N_OUTPUT
                              set to <O2N_OUTPUT>/packs/<folder>/.
                              O2N_SHADER_JOBS (processes at once),
                              O2N_SHADER_MEM_GIB (memory for compiles) and
                              O2N_SHADER_BEST_OF_TWO=1 (a second version
                              of each shader, the better kept) and
                              O2N_SHADER_FIX_PACK=1 (a rebuild writes only
                              the changed shaders, to shaders.fix.pack beside
                              the pack) become o2n_shbuild.py's -j,
                              --mem-gib, --best-of-two and --fix-pack;
                              unset: its defaults
  job-watch <folder>          follow that build until it ends
  job-status <folder>         its state; job-stop <folder> stops it

Every push also copies the settings app (build/Ounce2NX.nro) when it is
built and the card's differs: it shows only the rows its own code knows.
What push copied is recorded per part in games/<folder>/copied.json
(git-ignored, like local.ini): the title, the game's code, its game.ini,
the shader pack (with its fix pack and storage table), the movie pack, the
game data (romfs) and the DLC that are on. state's "copy" compares that
record with the files now: copied, changed (since the copy), never
(copied), missing (nothing to copy yet). It knows only copies made through
the engine, and what the last card read found: the version the console
starts, for a profile of several ("card_version"; null when not known), and
the parked versions and DLC on the card, which state's remove offers one by
one ("card_items"). While the version the console starts is not the one
chosen here, the code and game.ini count as changed: the next copy switches
the console back. A DLC removed on the console comes off the record: while
it is on here, the next copy sends it again.

DLC (add-on content): state's "dlc" lists the DLC found where local.ini's
dlc points (unset: dlc/ in the game's dump folder), each with its kind:
content (copied when on), unlock (it only unlocks content inside the game:
copied when on, like content) or refused (another game's, or no game dump
to tell). The shader pack reads the RomFS of every DLC with content too, on
or off, so a DLC turned on at the console needs no new pack; a movie check
counts the movies of the DLC with content that are on, which the movie pack
does not cover. A DLC that only unlocks is read by neither.

--repo DIR reads games/ and build/ of another checkout (tests); the scripts
are always this checkout's. --via is sdftp's: ftp (default, or O2N_VIA),
usb, or the folder of a mounted card. The console's address and the keyset
come from the environment, as for the scripts (O2N_FTP_HOST, O2N_KEYS, ...).

Every line is an object with "t", its type:
  hello     {"protocol": "1.0", "engine", "repo", "commit", "version",
             "platform"}: always the first line. A front end refuses a
             protocol whose major number it does not know.
  log       {"level": "info" | "warn", "text"}: what the scripts print
  progress  {"task", "done", "total", "unit", "text"}: a long step; a
            shader translation or compile, and the movie re-encode, add
            "eta" (seconds) and "left" ("about 1 h 35 min left") once the
            tool can judge it
  result    {"data": {...}}: the command's answer
  error     {"code", "text", "fix"}: why the command failed
  end       {"ok": true | false}: always the last line
Log and error texts have IP addresses, console serials and title IDs
replaced (<ip>, <serial>, <tid>), so a pasted log carries none of them.
"""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

PROTOCOL = "1.16"
HERE = os.path.dirname(os.path.abspath(__file__))
OWN_REPO = os.path.dirname(os.path.dirname(HERE))
SCRIPTS = os.path.join(OWN_REPO, "scripts")
REPO = OWN_REPO

# UTF-8 lines whatever the system's code page (Windows pipes default to it).
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except (AttributeError, ValueError):
    pass
_OUT = sys.stdout


def emit(kind, **fields):
    fields = dict({"t": kind}, **fields)
    _OUT.write(json.dumps(fields, ensure_ascii=False) + "\n")
    _OUT.flush()


REDACT = [
    (re.compile(r"\b\d{1,3}(?:\.\d{1,3}){3}\b"), "<ip>"),
    (re.compile(r"\bXA[A-Z]\d{8,}\b"), "<serial>"),
    (re.compile(r"\b(?:0x)?0100[0-9A-Fa-f]{12}\b"), "<tid>"),
    # A DLC's folder is named by its ID (the dump's and the card's dlc/).
    (re.compile(r"([/\\]dlc[/\\])[0-9A-Fa-f]{16}\b"), r"\1<tid>"),
    # The IDs of the DLC turned off (local.ini dlc_off, set-local).
    (re.compile(r"\bdlc_off\b.*"),
     lambda m: re.sub(r"\b[0-9A-Fa-f]{16}\b", "<tid>", m.group(0))),
]


def redact(text):
    for pat, rep in REDACT:
        text = pat.sub(rep, text)
    return text


class Failure(Exception):
    """A typed failure: the command ends with an error line."""

    def __init__(self, code, text, fix=""):
        super().__init__(text)
        self.code, self.text, self.fix = code, text, fix


class LogSink(io.TextIOBase):
    """A text stream whose lines become log lines."""

    def __init__(self, level):
        self.level, self.buf = level, ""

    def writable(self):
        return True

    def write(self, s):
        self.buf += s
        while "\n" in self.buf:
            line, self.buf = self.buf.split("\n", 1)
            if line.strip():
                emit("log", level=self.level, text=redact(line.rstrip()))
        return len(s)

    def flush(self):
        if self.buf.strip():
            emit("log", level=self.level, text=redact(self.buf.rstrip()))
        self.buf = ""


@contextlib.contextmanager
def scripts_output():
    """What the scripts print becomes log lines; their die() (SystemExit
    after a message on stderr) becomes a Failure with that message."""
    out, err = LogSink("info"), LogSink("warn")
    last = []

    class ErrSink(LogSink):
        def write(self, s):
            last.append(s)
            return super().write(s)

    err = ErrSink("warn")
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            yield
    except SystemExit as e:
        out.flush()
        err.flush()
        if e.code in (0, None):
            return
        msg = "".join(last).strip().splitlines()
        text = msg[-1] if msg else "the step stopped (exit %s)" % e.code
        text = re.sub(r"^[a-z\-]+: ", "", text)
        raise Failure("step_failed", redact(text))
    finally:
        out.flush()
        err.flush()


_MODULES = {}


def script(name, file):
    """A script of scripts/ as a module (file names may hold dashes)."""
    if name not in _MODULES:
        if SCRIPTS not in sys.path:
            sys.path.insert(0, SCRIPTS)
        spec = importlib.util.spec_from_file_location(name, os.path.join(SCRIPTS, file))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _MODULES[name] = mod
    return _MODULES[name]


def profile_mod():
    return script("o2n_profile", "o2n_profile.py")


def shbuild_mod():
    """tools/shaders/o2n_shbuild.py of the checkout the builds run from, as a
    module: which uam built a pack and what a newer one changes."""
    if "o2n_shbuild" not in _MODULES:
        spec = importlib.util.spec_from_file_location(
            "o2n_shbuild", os.path.join(REPO, "tools", "shaders", "o2n_shbuild.py"))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _MODULES["o2n_shbuild"] = mod
    return _MODULES["o2n_shbuild"]


# --- this checkout ------------------------------------------------------

SOURCE_FILE = ".o2n-source.json"  # written by o2n_fetch.py into a downloaded checkout


def checkout_source(path):
    """Where a downloaded checkout came from ({owner, repo, ref, commit}), or None."""
    try:
        with open(os.path.join(path, SOURCE_FILE)) as f:
            src = json.load(f)
    except (OSError, ValueError):
        return None
    return src if isinstance(src, dict) else None


def git_commit(path):
    git = shutil.which("git")
    if not git or not os.path.isdir(os.path.join(path, ".git")):
        src = checkout_source(path)
        return (src.get("commit") or "")[:12] or None if src else None
    try:
        r = subprocess.run([git, "-C", path, "rev-parse", "--short=12", "HEAD"],
                           capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None
    return r.stdout.strip() or None


def runtime_version():
    try:
        text = open(os.path.join(REPO, "include", "o2n", "version.h")).read()
    except OSError:
        return None
    m = re.search(r'O2N_VERSION\s+"([^"]+)"', text)
    return m.group(1) if m else None


def platform_name():
    if sys.platform.startswith("linux"):
        return "linux"
    if sys.platform in ("win32", "cygwin"):
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    return sys.platform


# --- doctor -------------------------------------------------------------

def which_any(*names):
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


def devkitpro_dir():
    d = os.environ.get("DEVKITPRO") or ("/opt/devkitpro" if os.name != "nt" else "C:\\devkitPro")
    return d if os.path.isdir(d) else None


def dkp_tool(name):
    for c in (name, name + ".exe"):
        own = os.path.join(REPO, "external", "bin", c)
        if os.path.isfile(own):
            return own  # a prebuilt toolkit
    p = shutil.which(name)
    if p:
        return p
    d = devkitpro_dir()
    if d:
        for c in (name, name + ".exe"):
            q = os.path.join(d, "tools", "bin", c)
            if os.path.isfile(q):
                return q
    return None


def keys_path():
    """The keyset: O2N_KEYS as typed (o2n_profile.user_path), else
    ~/.switch/prod.keys."""
    return profile_mod().user_path(os.environ.get("O2N_KEYS", "")) or \
        os.path.expanduser(os.path.join("~", ".switch", "prod.keys"))


def keys_names(path):
    """The key names in a keyset (never the values)."""
    names = set()
    with open(path, errors="replace") as f:
        for line in f:
            if "=" in line:
                names.add(line.split("=", 1)[0].strip().lower())
    return names


def total_memory():
    """Bytes of RAM, or None."""
    try:
        if sys.platform.startswith("linux"):
            with open("/proc/meminfo") as f:
                for line in f:
                    if line.startswith("MemTotal:"):
                        return int(line.split()[1]) * 1024
        elif os.name == "nt":
            import ctypes

            class MS(ctypes.Structure):
                _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong),
                            ("total", ctypes.c_ulonglong), ("avail", ctypes.c_ulonglong),
                            ("tp", ctypes.c_ulonglong), ("ap", ctypes.c_ulonglong),
                            ("tv", ctypes.c_ulonglong), ("av", ctypes.c_ulonglong),
                            ("ae", ctypes.c_ulonglong)]
            m = MS()
            m.len = ctypes.sizeof(MS)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
                return m.total
        elif sys.platform == "darwin":
            return os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
    except (OSError, ValueError, AttributeError):
        pass
    return None


# How to get each tool, by system. Short and concrete: a command or a page.
FIX = {
    "python": {
        "any": "Python 3.10 or newer: python.org, or your system's package manager",
    },
    "keys": {
        "any": "Dump the keyset of your own console (Lockpick_RCM) and choose the file. "
               "It never leaves this computer",
    },
    "devkitpro": {
        "linux": "devkitPro pacman: devkitpro.org/wiki/Getting_Started, then "
                 "'sudo dkp-pacman -S switch-dev deko3d uam switch-glm'",
        "windows": "The devkitPro installer from devkitpro.org/wiki/Getting_Started "
                   "(select Switch development)",
        "macos": "devkitPro pacman: devkitpro.org/wiki/Getting_Started, then "
                 "'sudo dkp-pacman -S switch-dev deko3d uam switch-glm'",
    },
    # Shown on Setup, beside the Build Ounce2NX itself group.
    "runtime": {
        "any": "Part of a release's prebuilt tools; or build it "
               "from source: Build Ounce2NX itself, or 'make app' (needs "
               "devkitPro, cmake and ninja)",
    },
    "settings_app": {
        "any": "Part of a release's prebuilt tools; or build it "
               "from source: Build Ounce2NX itself, or 'make app' (needs "
               "devkitPro, cmake and ninja)",
    },
    # The same, said on another page.
    "settings_app_elsewhere": {
        "any": "Part of a release's prebuilt tools; or build it "
               "from source: Build Ounce2NX itself under Setup, or 'make app' (needs "
               "devkitPro, cmake and ninja)",
    },
    "hacbrewpack": {
        "linux": "Part of a release's prebuilt tools; or run scripts/build-hacbrewpack.sh "
                 "(needs git, make and a C compiler)",
        "macos": "Run scripts/build-hacbrewpack.sh (needs git, make and a C compiler: "
                 "Xcode's command line tools)",
        "any": "Part of a release's prebuilt tools; or build hacBrewPack and set "
               "O2N_HACBREWPACK to it",
    },
    "switch_tools": {
        "any": "Part of a release's prebuilt tools; or devkitPro's switch-tools",
    },
    "shader_tools": {
        "any": "Part of a release's prebuilt tools; or build them with 'make shader-tools' "
               "(needs a C++ compiler, bison 3, flex, ninja, meson with Python's mako or "
               "Python's venv, and the .NET 10 SDK)",
        "macos": "Build them with 'make shader-tools' (needs Xcode's command line tools and "
                 "'brew install ninja bison dotnet@10')",
    },
    "dotnet": {
        "linux": "The .NET 10 runtime: your package manager, or dot.net",
        "windows": "The .NET 10 runtime from dot.net",
        "macos": "'brew install dotnet@10', or the .NET 10 runtime from dot.net",
    },
    "shader_python": {
        "any": "Set it up: a Python of its own with the packages in "
               "tools/shaders/requirements.txt (downloaded with pip)",
    },
    "work": {
        "any": "A game of 130,000 shaders needs about 25 GB while its pack is built: choose "
               "a work folder on a larger drive",
    },
    "output": {
        "any": "Choose a folder outside the checkout, or its private folder",
    },
    "memory": {
        "any": "Shader packs need 16 GB of memory; with less, build the shader pack on "
               "another computer",
    },
    "ffmpeg": {
        "linux": "ffmpeg with libvpx (VP9): your package manager",
        "windows": "ffmpeg with libvpx (VP9) from ffmpeg.org, on the PATH",
        "macos": "ffmpeg with libvpx (VP9): 'brew install ffmpeg'",
    },
    "usb": {
        "linux": "Install glib2 and gvfs-mtp (gio) for copies over USB; FTP needs nothing",
        "any": "USB copies work only on Linux and macOS so far; use FTP or a card reader",
    },
    "console": {
        "any": "Start an FTP app on the console (for example ftpd) and enter the address "
               "it shows",
    },
    # A card that cannot be reached over the other ways.
    "console_usb": {
        "any": "Start a USB file transfer app (MTP) on the console and plug the cable in",
        "macos": "In hekate on the console, start Tools, USB Tools, SD Card, and plug the "
                 "cable in",
    },
    "console_folder": {
        "any": "Choose the SD card in a card reader, or the folder that stands in for it",
    },
}


def fix_for(key):
    f = FIX.get(key, {})
    return f.get(platform_name()) or f.get("any", "")


def check(cid, title, needed_for, ok, detail, fix_key=None, warn=False, optional=False):
    if ok:
        status = "ok"
    elif warn:
        status = "warn"
    elif optional:
        status = "optional"
    else:
        status = "missing"
    return {"id": cid, "title": title, "for": needed_for, "status": status,
            "detail": detail, "fix": "" if ok else fix_for(fix_key or cid)}


SHADER_PYTHON_PROBE = """import lz4.block
try:
    from compression import zstd
except ImportError:
    from backports import zstd
"""


def doctor_checks():
    out = []
    v = sys.version_info
    out.append(check("python", "Python", ["all"], v >= (3, 10),
                     "%d.%d.%d" % (v.major, v.minor, v.micro)))

    kp = keys_path()
    if os.path.isfile(kp):
        try:
            names = keys_names(kp)
            ok = "header_key" in names and any(n.startswith("key_area_key_application_")
                                               for n in names)
            detail = kp if ok else "%s has no header_key or application key area keys" % kp
        except OSError as e:
            ok, detail = False, "%s cannot be read (%s)" % (kp, e)
    else:
        ok, detail = False, "no keyset at %s" % kp
    out.append(check("keys", "Console keyset", ["nsp"], ok, detail))

    nso = os.path.join(REPO, "build", "o2n-game.nso")
    out.append(check("runtime", "Ounce2NX runtime", ["nsp"], os.path.isfile(nso),
                     nso if os.path.isfile(nso) else "not built yet (build/o2n-game.nso)"))
    nro = os.path.join(REPO, "build", "Ounce2NX.nro")
    out.append(check("settings_app", "Settings app", ["push"], os.path.isfile(nro),
                     nro if os.path.isfile(nro) else "not built yet (build/Ounce2NX.nro)"))

    hac = os.environ.get("O2N_HACBREWPACK") or os.path.join(REPO, "external", "bin",
                                                            "hacbrewpack")
    if not os.path.isfile(hac) and os.path.isfile(hac + ".exe"):
        hac += ".exe"
    if not os.path.isfile(hac):
        hac = which_any("hacbrewpack") or ""
    hac = os.path.abspath(hac) if hac else ""  # .env names it from the checkout
    out.append(check("hacbrewpack", "hacBrewPack", ["nsp"], bool(hac),
                     hac or "not found"))
    tools = [(n, dkp_tool(n)) for n in ("npdmtool", "nacptool")]
    missing = [n for n, p in tools if not p]
    out.append(check("switch_tools", "npdmtool and nacptool", ["nsp"], not missing,
                     "found" if not missing else "missing: " + ", ".join(missing)))

    dkp = devkitpro_dir()
    gcc = None
    if dkp:
        for c in ("aarch64-none-elf-gcc", "aarch64-none-elf-gcc.exe"):
            q = os.path.join(dkp, "devkitA64", "bin", c)
            if os.path.isfile(q):
                gcc = q
    out.append(check("devkitpro", "devkitPro (devkitA64)", ["source"], bool(gcc),
                     gcc or ("no devkitA64 in %s" % dkp if dkp else "not installed"),
                     optional=True))
    for tool in ("make", "cmake", "ninja"):
        p = which_any(tool)
        out.append(check(tool, tool, ["source"], bool(p), p or "not found",
                         fix_key="devkitpro", optional=True))

    uam = os.path.join(REPO, "external", "bin", "o2n-uam")
    xlate = os.path.join(REPO, "external", "xlate", "o2n_xlate.dll")
    has_uam, has_xlate = os.path.isfile(uam) or os.path.isfile(uam + ".exe"), os.path.isfile(xlate)
    have = [p for p in (uam, uam + ".exe", xlate) if os.path.isfile(p)]
    # The one that is missing is named: a found compiler alone reads as done.
    out.append(check("shader_tools", "Shader translator and compiler", ["shaders"],
                     has_xlate and has_uam,
                     ", ".join(have) if has_xlate and has_uam
                     else "the translator is not built yet" if has_uam
                     else "the compiler is not built yet" if has_xlate
                     else "not built yet"))
    dotnet = which_any("dotnet")
    dver = ""
    if translator_has_runtime():
        dotnet = None  # the translator brings its own
    if dotnet:
        try:
            r = subprocess.run([dotnet, "--list-runtimes"], capture_output=True, text=True,
                               timeout=20)
            vers = re.findall(r"Microsoft\.NETCore\.App (\d+)\.", r.stdout)
            dver = max(vers, key=int) if vers else ""
        except (OSError, subprocess.SubprocessError):
            pass
    # Only a translator built without its own .NET (make shader-tools) needs
    # the system's; the prebuilt one carries it (the row is ready, bundled).
    if translator_has_runtime():
        out.append(check("dotnet", ".NET runtime", ["shaders"], True, "bundled"))
    else:
        out.append(check("dotnet", ".NET runtime", ["shaders"], bool(dver) and int(dver) >= 10,
                         ("version %s" % dver) if dver else (dotnet or "not found")))
    py = shader_python()
    py_ok, py_detail = os.path.isfile(py), py
    if not py_ok:
        py_detail = "not set up yet"
    else:
        # What the extractor imports (o2n_shextract.py): lz4, and zstd.
        try:
            r = subprocess.run([py, "-I", "-c", SHADER_PYTHON_PROBE], capture_output=True,
                               text=True, timeout=60)
            if r.returncode != 0:
                py_ok = False
                last = (r.stderr.strip().splitlines() or ["no output"])[-1]
                py_detail = "%s lacks its packages (%s)" % (py, last)
        except (OSError, subprocess.TimeoutExpired) as e:
            py_ok, py_detail = False, "%s does not start (%s)" % (py, e)
    out.append(check("shader_python", "Shader extractor's Python", ["shaders"], py_ok,
                     py_detail))
    mem = total_memory()
    out.append(check("memory", "Memory", ["shaders"], bool(mem) and mem >= 16 << 30,
                     ("%.0f GB" % (mem / (1 << 30))) if mem else "unknown",
                     warn=bool(mem) and mem < 16 << 30))
    wfree = free_bytes(work_root())
    out.append(check("work", "Room for shader work", ["shaders"],
                     wfree is not None and wfree >= WORK_FREE,
                     ("%.0f GB free in %s" % (wfree / (1 << 30), work_root())) if wfree is not None
                     else "cannot read %s" % work_root(), warn=wfree is not None))
    out_root = profile_mod().output_root()
    why = output_problem()
    out.append(check("output", "Output folder", ["nsp", "shaders"], not why,
                     why or ("%s (titles in titles/, shader packs in packs/)" % out_root
                             if out_root else
                             "not chosen: titles go to %s, shader packs to the work folder" %
                             os.path.join(REPO, "build", "games"))))
    ffmpeg, ffmpeg_why = ffmpeg_check()
    out.append(check("ffmpeg", "ffmpeg with VP9", ["movies"], not ffmpeg_why,
                     ffmpeg_why or ffmpeg, optional=True))
    if platform_name() == "macos":
        # macOS reaches the card itself over USB (hekate's USB mass
        # storage, scripts/o2n_card.py): nothing to install.
        out.append(check("usb", "USB copies (DBI / Hekate)", ["usb"], True,
                         "DBI MTP responder or Hekate USB mass storage",
                         optional=True))
    else:
        gio = which_any("gio") if platform_name() == "linux" else None
        out.append(check("usb", "USB copies (gio)", ["usb"], bool(gio),
                         gio or ("not found" if platform_name() == "linux" else
                                 "not available on this system"), optional=True))
    via = (os.environ.get("O2N_VIA") or "ftp").strip()
    if via == "ftp":
        host = os.environ.get("O2N_FTP_HOST") or os.environ.get("O2N_DEVICE_IP")
        out.append(check("console", "Console address", ["push"], bool(host),
                         ("set in the checkout's .env" if "O2N_FTP_HOST" in FROM_ENV_FILE else
                          "set") if host else "not set"))
    else:
        out.append(check("console", "Console address", ["push"], True,
                         "not needed: copies go over USB" if via in ("usb", "mtp") else
                         "not needed: copies go to a card folder"))
    return out


# --- games --------------------------------------------------------------

def games_dir():
    return os.path.join(REPO, "games")


def profile_dir(folder):
    if not re.fullmatch(r"[A-Za-z0-9._\-]+", folder or "") or folder.startswith("."):
        raise Failure("bad_folder", "%r is not a game folder name" % folder)
    d = os.path.join(games_dir(), folder)
    if not os.path.isfile(os.path.join(d, "profile.ini")):
        raise Failure("no_profile", "games/%s has no profile.ini" % folder,
                      "Pick a game from the list, or make a profile (docs/profile.md)")
    return d


def read_keys(d):
    """The profile's keys as one dict (later lines win), and its patch lines."""
    keys, patches = {}, []
    try:
        for _at, line in profile_mod().lines(d):
            k, v = [x.strip() for x in line.split("=", 1)]
            keys[k] = v
            if k in ("patch", "code", "present_gate", "frame_steps"):
                patches.append(v)
    except profile_mod().ProfileError as e:
        raise Failure("bad_profile", redact(str(e)))
    return keys, patches


def game_info(folder):
    d = profile_dir(folder)
    adopt_copied(folder)
    keys, patches = read_keys(d)
    local = {k: keys.get(k, "") for k in profile_mod().LOCAL_KEYS}
    try:
        version = int(keys.get("version", "0"), 0)
    except ValueError:
        version = None
    several = profile_mod().versions(d)
    vdir = profile_mod().version_dir(d) if several else None
    try:
        names = profile_mod().game_versions(d)
    except profile_mod().ProfileError:
        names = {}
    return {
        "folder": folder,
        "name": keys.get("name", folder),
        "version": version,
        # The game's own name of each version (game_version, such as
        # 1.1.1), by version number as text; a version without one is left
        # out (a front end shows the number).
        "version_names": {str(v): n for v, n in names.items()},
        # A profile still being made: front ends list it only when asked.
        "experimental": keys.get("experimental", "").split(" #", 1)[0].strip().lower() in
        ("1", "yes", "true", "on"),
        # The game needs the console overclocked to play well
        # (overclocking = required): front ends list it apart.
        "overclocking": keys.get("overclocking", "").split(" #", 1)[0].strip() == "required",
        "local": local,
        "has_local": os.path.isfile(os.path.join(d, profile_mod().LOCAL_NAME)),
        # What the chosen movie pack was made with, when the app made it.
        "movie_pack_made": movie_pack_made(os.path.expanduser(local["movie_pack"]))
        if local["movie_pack"] else None,
        # A game whose patches name a module it loads at run time (nro0+...)
        # needs those modules next to its dump before its shaders can be
        # extracted.
        "loads_modules": any(re.search(r"\bnro\d+\+", p) for p in patches),
        "custom_shaders": os.path.isdir(os.path.join(d, "custom_shaders")) or bool(
            vdir and os.path.isdir(os.path.join(vdir, "custom_shaders"))),
        # The versions the profile is made for: versions/<version>/ of a
        # profile of several, else its one version (none when unreadable).
        "versions": several or ([version] if version is not None else []),
        "several_versions": bool(several),
        # The dump folder the chosen exefs is in ("" for an exefs elsewhere).
        "dump_root": dump_root(local["exefs"]),
    }


def cmd_games(_args):
    out = []
    d = games_dir()
    for name in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        if os.path.isfile(os.path.join(d, name, "profile.ini")):
            try:
                out.append(game_info(name))
            except Failure as e:
                out.append({"folder": name, "error": e.text})
    return {"games": out}


def nsp_path(info):
    return profile_mod().nsp_path(REPO, info["name"], info["folder"])


def output_problem():
    """Why the chosen output folder cannot hold titles and packs, or None.
    Packs are private: inside the checkout only in private/, which git
    ignores and make clean keeps (build/ is removed by make clean)."""
    out = profile_mod().output_root()
    if not out:
        return None
    try:
        rel = os.path.relpath(out, REPO)
    except ValueError:  # another drive (Windows): outside the checkout
        return None
    if rel == "." or not (rel == ".." or rel.startswith(".." + os.sep)):
        if rel.split(os.sep)[0] != "private":
            return ("%s is inside the checkout, where git would see the titles and shader "
                    "packs (and make clean empties build): choose a folder outside it, or "
                    "its private folder" % out)
    return None


def check_output():
    why = output_problem()
    if why:
        raise Failure("bad_output", why, "Choose another output folder under Setup.")


def dump_check(info):
    """(ok, detail) for the game's dump."""
    exefs = os.path.expanduser(info["local"].get("exefs") or "")
    if not exefs:
        return False, "Not chosen yet: your dump's folder, with base and updates in it."
    return exefs_check(info, exefs)


def made_for(info):
    """The versions the profile is made for, for messages."""
    return " or ".join(version_name(v, info) for v in info["versions"]) or "another version"


def exefs_check(info, exefs, version=None):
    """(ok, detail) for `exefs` as the game's dump (as `version`, for a
    profile of several versions). info None: a game without a profile yet
    (new-game), only the checks of the files themselves."""
    if os.path.isfile(exefs):
        try:
            with open(exefs, "rb") as f:
                nup = f.read(3) == b"NUP"
        except OSError:
            nup = False
        return False, ("%s is a NUP file: extract it first." % exefs if nup else
                       "%s is a file: choose your dump's folder." % exefs)
    if not os.path.isdir(exefs):
        return False, ("%s is not there. If it is on another drive, connect it, then "
                       "Refresh." % exefs)
    if not os.path.isfile(os.path.join(exefs, "main.npdm")):
        return False, "%s has no main.npdm." % exefs
    romfs = os.path.join(os.path.dirname(exefs.rstrip("/\\")), "romfs")
    if not os.path.isdir(romfs):
        return False, "No romfs folder next to %s." % exefs
    # A copy that did not finish: its module IDs (in the header) still pass,
    # and the shader step fails much later.
    try:
        names = sorted(os.listdir(exefs))
    except OSError:
        names = []
    for name in names:
        short = profile_mod().nso_cut_short(os.path.join(exefs, name))
        if short:
            return False, ("%s in %s is cut short: %d of %d bytes. Copy the dump again." %
                           (name, exefs, short[0], short[1]))
    if info is None:
        return True, exefs
    m = re.search(r"[/\\]updates[/\\](\d+)[/\\]exefs[/\\]?$", exefs)
    if m and info["versions"] and int(m.group(1)) not in info["versions"]:
        return False, ("This dump is update %s; the profile is made for %s." %
                       (m.group(1), made_for(info)))
    if version is None and info["several_versions"]:
        # Which of the profile's versions this dump is. None: it is another
        # build than each of them, or its code cannot be read (then it
        # passes, as a dump of one version's would).
        pm = profile_mod()
        d = profile_dir(info["folder"])
        version = pm.matching_version(d, exefs)
        if version is None:
            try:
                bad = all(pm.dump_mismatch(d, exefs, v) for v in info["versions"])
            except pm.ProfileError as e:
                return False, str(e)
            if bad:
                return False, "This dump is not %s, the ones the profile is made for." % (
                    made_for(info))
            return True, exefs
    wrong = dump_wrong(info, exefs, version)
    if wrong:
        return False, wrong
    return True, exefs


def dump_wrong(info, exefs=None, version=None):
    """What is said when the chosen dump (or `exefs`) is another update than
    the one the profile is made for (its module_id lines; those of
    `version` for a profile of several versions), else None."""
    if exefs is None:
        exefs = os.path.expanduser(info["local"].get("exefs") or "")
    if not exefs or not os.path.isdir(exefs):
        return None
    pm = profile_mod()
    try:
        bad = pm.dump_mismatch(profile_dir(info["folder"]), exefs, version)
    except pm.ProfileError as e:
        return str(e)
    return pm.wrong_update(info["version"] if version is None else version) if bad else None


# --- the dump's folder ---------------------------------------------------
# A dump folder holds base/exefs (the game as sold) and updates/<version>/exefs,
# each with its romfs beside it. The game's dump is the exefs of the version
# the profile is made for.

def dump_root(exefs):
    """The dump folder an exefs is in (<root>/base/exefs or
    <root>/updates/<n>/exefs), or "" for an exefs in another place."""
    if not exefs:
        return ""
    e = os.path.abspath(os.path.expanduser(exefs)).rstrip("/\\")
    up = os.path.dirname(e)
    if os.path.basename(e) != "exefs":
        return ""
    if os.path.basename(up) == "base":
        return os.path.dirname(up)
    if os.path.basename(up).isdigit() and os.path.basename(os.path.dirname(up)) == "updates":
        return os.path.dirname(os.path.dirname(up))
    return ""


def version_name(v, info=None):
    """A version for messages: the game's own name of it when the profile
    has one (game_version), else the base game or the update's number."""
    num = "the base game" if v == 0 else "update %d" % v
    name = (info or {}).get("version_names", {}).get(str(v))
    if name:
        return "version %s (%s)" % (name, num)
    return num


def scan_dump(info, path):
    """(root, candidates, named) for a folder picked as the dump: its dump
    folder (the folder picked, or the one it is in when an exefs,
    updates/<n>, updates or base folder was picked), each version in it, as
    {"version", "exefs", "ok", "detail"}, and the version the folder picked
    names (base, updates/<n> or their exefs; else None). A hand-made exefs
    elsewhere is its own one candidate (version None)."""
    p = os.path.abspath(os.path.expanduser(path)).rstrip("/\\") or path
    if os.path.isfile(os.path.join(p, "main.npdm")) and not dump_root(p):
        ok, detail = exefs_check(info, p)
        return p, [{"version": None, "exefs": p, "ok": ok, "detail": detail}], None
    root = dump_root(p)
    named = profile_mod().dump_version(p) if root else None
    if not root:
        name, up = os.path.basename(p), os.path.dirname(p)
        if name.isdigit() and os.path.basename(up) == "updates":
            root, named = os.path.dirname(up), int(name)
        elif name in ("updates", "base"):
            root, named = up, (0 if name == "base" else None)
        else:
            root = p
    # A hand-made folder holding exefs and romfs itself is one dump.
    own = os.path.join(root, "exefs")
    if os.path.isfile(os.path.join(own, "main.npdm")) and \
            os.path.isdir(os.path.join(root, "romfs")):
        ok, detail = exefs_check(info, own)
        return root, [{"version": None, "exefs": own, "ok": ok, "detail": detail}], None
    places = [(0, os.path.join(root, "base"))]
    upd = os.path.join(root, "updates")
    try:
        places += sorted((int(n), os.path.join(upd, n)) for n in os.listdir(upd) if n.isdigit())
    except OSError:
        pass
    out = []
    sup = info["versions"] if info else []
    for v, d in places:
        exefs = os.path.join(d, "exefs")
        # What looks like a dump: an exefs with main.npdm, its romfs beside
        # it. A version the profile is made for counts whenever its exefs is
        # there, so the checks say what it lacks.
        own = v in sup and os.path.isdir(exefs)
        if not own and not (os.path.isfile(os.path.join(exefs, "main.npdm")) and
                            os.path.isdir(os.path.join(d, "romfs"))):
            continue
        if sup and v not in sup:
            ok, detail = False, "%s; the profile is made for %s." % (
                version_name(v, info)[0].upper() + version_name(v, info)[1:], made_for(info))
        else:
            ok, detail = exefs_check(info, exefs,
                                     v if info and info["several_versions"] else None)
        out.append({"version": v, "exefs": exefs, "ok": ok, "detail": detail})
    return root, out, named


def dump_choices(info):
    """The versions the profile is made for that the chosen dump's folder
    holds, [{"version", "exefs"}] (for a profile of several versions)."""
    root = dump_root(info["local"].get("exefs") or "")
    if not root or not info["several_versions"]:
        return []
    out = []
    for v in info["versions"]:
        d = os.path.join(root, "base") if v == 0 else os.path.join(root, "updates", str(v))
        if os.path.isfile(os.path.join(d, "exefs", "main.npdm")) and \
                os.path.isdir(os.path.join(d, "romfs")):
            out.append({"version": v, "exefs": os.path.join(d, "exefs")})
    return out


def cmd_dump_root(args):
    """Chooses the game's dump from its dump folder: the version the profile
    is made for, when it is there and passes the checks."""
    if len(args) != 2:
        raise Failure("usage", "usage: dump-root <folder> <dump folder>")
    info = game_info(args[0])
    path = os.path.expanduser(args[1])
    if os.path.isfile(path):
        ok, detail = exefs_check(info, path)  # says what the file is
        raise Failure("no_dump", detail)
    if not os.path.isdir(path):
        raise Failure("no_dump", "%s is not there. If it is on another drive, connect it, "
                      "then try again." % path)
    root, cands, named = scan_dump(info, path)
    good = [c for c in cands if c["ok"]]
    pick = None
    if info["several_versions"] and named in info["versions"]:
        # A version's own folder picked: that version, or why not.
        c = next((c for c in cands if c["version"] == named), None)
        if c is None:
            d = os.path.join(root, "base") if named == 0 else \
                os.path.join(root, "updates", str(named))
            c = {"ok": False, "detail": exefs_check(info, os.path.join(d, "exefs"), named)[1]}
        if not c["ok"]:
            raise Failure("bad_dump", c["detail"])
        pick = c
    elif good and info["several_versions"]:
        # The version chosen now while this folder holds it and it passes
        # (the same folder picked again), else the newest; the dump step
        # offers the others (dump_choices).
        now = os.path.abspath(os.path.expanduser(info["local"].get("exefs") or ""))
        pick = next((c for c in good if os.path.abspath(c["exefs"]) == now), None) or \
            max(good, key=lambda c: -1 if c["version"] is None else c["version"])
    elif len(good) == 1:
        pick = good[0]
    if pick:
        cmd_set_local([args[0], "exefs=" + pick["exefs"]])
        return {"root": root, "exefs": pick["exefs"], "version": pick["version"],
                "candidates": cands}
    found = [version_name(c["version"], info) for c in (good if len(good) > 1 else cands)
             if c["version"] is not None]  # (a hand-made exefs has none)
    found = ", ".join(found[:-1]) + " and " + found[-1] if len(found) > 1 else "".join(found)
    if len(good) > 1:
        # Only a profile whose version cannot be read lets several pass.
        raise Failure("several_versions", "%s holds %s; the profile does not say which one it "
                      "is made for." % (root, found), "Set version in the game's profile.ini.")
    if not cands:
        raise Failure("no_dump", "%s holds no dump." % root,
                      "Choose the folder with base and updates in it.")
    want = [c for c in cands if c["version"] in info["versions"] or c["version"] is None or
            not info["versions"]]
    if want:
        raise Failure("bad_dump", want[-1]["detail"])
    raise Failure("no_version", "%s holds %s; the profile is made for %s." % (
        root, found, made_for(info)),
        "Choose a dump of %s, or extract it from a NUP." % made_for(info))


# --- a new game ----------------------------------------------------------


def cmd_new_game(_args):
    """Gone: a game runs only with patches made for it, which no front end
    can make. A profile comes with Ounce2NX (or by hand, docs/profile.md)."""
    raise Failure("gone", "Adding a game here is gone: every game needs its own patches, "
                  "made by hand for it, so only games with a profile in the list can be "
                  "made.", "Pick a game from the list (docs/profile.md has how a profile "
                  "is made).")


def refuse_wrong_dump(info):
    wrong = dump_wrong(info)
    if wrong:
        raise Failure("wrong_update", wrong, "Choose a dump of that update.")


def cmd_state(args):
    if len(args) != 1:
        raise Failure("usage", "usage: state <folder>")
    info = game_info(args[0])
    checks = {c["id"]: c for c in doctor_checks()}
    steps = []

    def step(sid, title, ok, detail, needs=()):
        blocked = [n for n in needs if checks.get(n, {}).get("status") not in ("ok", None)]
        steps.append({"id": sid, "title": title,
                      "status": "done" if ok else ("blocked" if blocked else "todo"),
                      "detail": detail,
                      "needs": [checks[n]["title"] for n in blocked]})

    ok, detail = dump_check(info)
    step("dump", "Choose your dump", ok, detail)
    nsp = nsp_path(info)
    built = os.path.isfile(nsp)
    nso = os.path.join(REPO, "build", "o2n-game.nso")
    # The runtime and icon it was built with: pack-game.py records their
    # SHA-256 next to the NSP. A title from before the runtime's record goes
    # by the files' dates; one from before the icon's may lack a chosen icon.
    try:
        with open(nsp + ".json") as f:
            record = json.load(f)
        record = record if isinstance(record, dict) else None
    except (OSError, ValueError):
        record = None
    pack_game = script("pack_game", "pack-game.py")
    stale = False
    if built and os.path.isfile(nso):
        if record is not None and "runtime" in record:
            stale = record["runtime"] != pack_game.sha256_of(nso)
        else:
            stale = os.path.getmtime(nso) > os.path.getmtime(nsp)
    icon = info["local"].get("icon", "")
    icon_stale = ""
    if built and not stale:
        if record is not None:
            if record.get("icon") != pack_game.icon_stamp(icon):
                icon_stale = "The icon changed since the last build: build it again."
        elif icon:
            icon_stale = ("Built before the icon was recorded, so it may lack it: "
                          "build it again.")
    step("nsp", "Build the game's title (NSP)", built and not stale and not icon_stale,
         (nsp if built and not stale and not icon_stale else
          "The runtime changed since the last build: build it again." if stale else
          icon_stale if icon_stale else
          "Not built yet.") +
         ("\nIcon: " + icon if icon else ""),
         needs=("keys", "runtime", "hacbrewpack", "switch_tools"))
    if info["loads_modules"]:
        have = bool(info["local"].get("exefs")) and have_modules(info)
        step("modules", "Start the game once, then fetch its modules", have,
             dump_paths(info)[2] if have else "Not fetched yet.")
    job = read_job(args[0], job_version(args[0]))
    ok, detail, failed = pack_state(info, args[0])
    step("shaders", "Build the shader pack", ok, detail,
         needs=("shader_tools", "dotnet", "shader_python"))
    steps[-1]["failed"] = failed
    # Steps it waits for (cmd_shaders refuses to start without them).
    steps[-1]["waits"] = (["modules"] if info["loads_modules"] and not
                          (info["local"].get("exefs") and have_modules(info)) else [])
    nxt = next((s["id"] for s in steps if s["status"] != "done"), None)
    movies = movies_state(info, args[0])
    movies["unfinished"] = movies_unfinished(args[0], info)
    # What the game needs to run that is not there yet: the front end says
    # so on the game's page and before a copy (it does not stop either).
    warnings = []
    # A pack to build again (another dump, a new compiler) is the step's
    # own message: the game still has one.
    spack = os.path.expanduser(info["local"].get("shader_pack") or "")
    if not spack or not os.path.isfile(spack):
        warnings.append({"id": "shaders", "text": "The game needs its shader pack: without it, "
                         "it does not run."})
    if movies["status"] == "missing":
        warnings.append({"id": "movies", "text": "The game needs its movie pack: " +
                         movies["text"][:-1] + " to play right."})
    elif movies["status"] in ("incomplete", "no_file"):
        warnings.append({"id": "movies", "text": movies["text"] +
                         " The game needs its movie pack to play right."})
    con = checks.get("console", {})
    copy = {"parts": copy_state(info, args[0]),
            "needs": [con["title"]] if con.get("status") not in ("ok", None) else [],
            # The version the console starts (a profile of several), as the
            # last card read found it; None when not known.
            "card_version": card_version(info, args[0])}
    return {"game": info, "steps": steps, "next": nxt, "job": job,
            "movies": movies, "warnings": warnings,
            "work": job_dir(args[0]), "copy": copy, "nsp": nsp_path(info),
            "dump_choices": dump_choices(info),
            "dlc": dlc_state(info),
            "pack_target": profile_mod().pack_path(args[0], work_version(args[0])) or
            os.path.join(job_dir(args[0]), "shaders.pack"),
            # Remove: the card's parts (all offered) and the app's files here.
            "remove": {"card": remove_card_rows(info, args[0]),
                       "local": local_remove_state(args[0], info)}}


def cmd_set_local(args):
    if len(args) < 2:
        raise Failure("usage", "usage: set-local <folder> key=value ...")
    d = profile_dir(args[0])
    pm = profile_mod()
    want = {}
    for a in args[1:]:
        if "=" not in a:
            raise Failure("usage", "%r is not key=value" % a)
        k, v = a.split("=", 1)
        if k not in pm.LOCAL_KEYS:
            raise Failure("bad_key", "%s is not a local.ini key (%s)" %
                          (k, ", ".join(pm.LOCAL_KEYS)))
        if "\n" in v or "\r" in v:
            raise Failure("bad_value", "a value cannot hold a line break")
        if k in pm.UNUSED_LOCAL_KEYS and k not in pm.MOVIE_DEFAULTS:
            # No longer read: only its removal is taken.
            if v:
                raise Failure("bad_key", "%s is no longer used: the settings app picks the "
                              "performance profile" % k)
            want[k] = ""
            continue
        if k in pm.MOVIE_DEFAULTS:
            problem = v and pm.movie_problem(k, v)
            if problem:
                raise Failure("bad_value", problem)
            want[k] = "" if v == pm.MOVIE_DEFAULTS[k] else v
            continue
        if k == "dlc_off":
            try:
                want[k] = " ".join(sorted(set(script("sdftp", "sdftp.py").dlc_off_list(v))))
            except ValueError as e:
                raise Failure("bad_value", "dlc_off: %s" % e)
            continue
        v = pm.user_path(v)
        want[k] = os.path.abspath(v) if v else ""
    if want.get("icon"):
        # The same rule as make game (pack-game.py), told now rather than at
        # the build.
        try:
            with open(want["icon"], "rb") as f:
                problem = script("pack_game", "pack-game.py").icon_problem(f.read())
        except OSError as e:
            raise Failure("bad_icon", "cannot read %s (%s)" % (want["icon"], e.strerror))
        if problem:
            raise Failure("bad_icon", "%s: %s" % (want["icon"], problem),
                          "The icon must be a 256x256 baseline JPEG of at most 128 KiB; "
                          "an image editor exports one (not progressive).")
    # A profile of several versions keeps each version's packs: those of the
    # version chosen before stay with it (packs.json in its work folder),
    # the new one's come back.
    swap = None
    if "exefs" in want and pm.versions(d):
        old_v, new_v = pm.local_version(d), pm.version_for(d, want["exefs"])
        if old_v != new_v:
            keys = read_keys(d)[0]
            back = read_kept(args[0], new_v)
            swap = (old_v, {k: keys[k] for k in PACK_KEYS if keys.get(k)}, new_v)
            for k in PACK_KEYS:
                want.setdefault(k, back.get(k, ""))
    path = os.path.join(d, pm.LOCAL_NAME)
    # The dump before, whose fetched modules may come along.
    was = game_info(args[0])["local"].get("exefs") if want.get("exefs") else ""
    try:
        # A new local.ini starts as the template (games/local.ini.template).
        with open(path if os.path.isfile(path) else pm.TEMPLATE) as f:
            lines = f.read().splitlines()
    except OSError as e:
        raise Failure("no_template", "cannot read %s (%s)" % (e.filename, e.strerror))
    for k, v in want.items():
        # (None: a repeated line of an earlier key, dropped.)
        live = [i for i, l in enumerate(lines) if l is not None and
                re.match(r"\s*%s\s*=" % k, l)]
        # The template's own line for the key: '# key = /path/to/...'.
        tmpl = [i for i, l in enumerate(lines) if l is not None and
                re.match(r"#\s*%s\s*=" % k, l)]
        line = ("%s = %s" % (k, v)) if v else "# %s = " % k
        if live:
            for i in live[1:]:
                lines[i] = None
            lines[live[0]] = line
        elif v and tmpl:
            lines[tmpl[-1]] = line
        elif v:
            lines.append(line)
    text = "\n".join(l for l in lines if l is not None) + "\n"
    tmp = "%s.%d.tmp" % (path, os.getpid())
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, path)
    if swap:
        write_kept(args[0], swap[0], swap[1])
        write_kept(args[0], swap[2], {})
    if was and want.get("exefs"):
        carry_modules(was, want["exefs"])
    return {"local": game_info(args[0])["local"]}


# --- DLC ----------------------------------------------------------------
# The game's DLC (add-on content), found by scripts/sdftp.py's dlc_items in
# the folder local.ini's dlc names, else in dlc/ of the game's dump folder.

def dlc_scan(info):
    """(the folder the DLC are found in, or "", sdftp dlc_items)."""
    sd = script("sdftp", "sdftp.py")
    local = info["local"]
    root = os.path.expanduser(local.get("dlc") or "") or sd.dlc_default(local.get("exefs") or "")
    if not root or not os.path.isdir(root):
        return root, []
    off = [w for w in (local.get("dlc_off") or "").split() if sd.DLC_ID_RE.fullmatch(w)]
    pid = sd.npdm_program_id(dump_paths(info)[0]) if local.get("exefs") else None
    return root, sd.dlc_items(root, pid, off)


def dlc_built(items, on_only=False):
    """What a shader pack holds of the DLC: [[id, version, files, bytes]] of
    every DLC with content, on or off, so one turned on at the console is in
    the pack already (on_only: of the DLC that are on)."""
    return [[d["id"], d["version"], d["files"], d["bytes"]] for d in items
            if d["kind"] == "content" and (d["on"] or not on_only)]


JOB_DLC_ENV = "O2N_JOB_DLC"  # the DLC a shader job reads, as when it started


def job_dlc(info):
    """[(index, romfs folder, dlc_built entry)] of every DLC with content."""
    return [(d["index"], d["romfs"], [d["id"], d["version"], d["files"], d["bytes"]])
            for d in dlc_scan(info)[1] if d["kind"] == "content"]


DLC_PACKAGES = (".nsp", ".nsz")  # files the DLC step does not read


def dlc_packages(root):
    """How many package files (NSP) are in the DLC folder itself."""
    try:
        return sum(1 for e in os.scandir(root)
                   if e.name.lower().endswith(DLC_PACKAGES) and e.is_file())
    except OSError:
        return 0


def dlc_state(info):
    """The DLC for state: {"root", "chosen", "status", "items", "packages"}.
    root: the folder they are found in; chosen: local.ini's dlc ("" when
    the dump folder's dlc/ is taken); status: found, none (no DLC there) or
    missing (the folder chosen is not there); items: id, index, version,
    bytes, files, kind (content, unlock, refused), why (for refused) and
    on (copied; content and unlock alike; every DLC with content is read for
    shaders);
    packages: the package files (NSP) in the folder itself, which are not
    read."""
    chosen = info["local"].get("dlc") or ""
    root, items = dlc_scan(info)
    status = ("missing" if chosen and not os.path.isdir(os.path.expanduser(chosen)) else
              "found" if items else "none")
    return {"root": root, "chosen": chosen, "status": status,
            "items": [{k: d[k] for k in ("id", "index", "version", "bytes", "files", "kind",
                                         "why", "on")} for d in items],
            "packages": dlc_packages(root) if root else 0}


# --- building -----------------------------------------------------------

def cmd_build_nsp(args):
    if len(args) != 1:
        raise Failure("usage", "usage: build-nsp <folder>")
    if REPO != OWN_REPO:
        raise Failure("other_repo", "build-nsp builds in this checkout only")
    d = profile_dir(args[0])
    check_output()
    refuse_wrong_dump(game_info(args[0]))
    emit("progress", task="nsp", done=0, total=1, unit="steps", text="Packing the title")
    pg = script("pack_game", "pack-game.py")
    with scripts_output():
        pg.cmd_pack([d])
    nsp = nsp_path(game_info(args[0]))
    os.sync()  # on the disk before a push: WSL can stop right after the app closes
    emit("progress", task="nsp", done=1, total=1, unit="steps", text="Packed")
    return {"nsp": nsp, "size": os.path.getsize(nsp)}



def build_env():
    """What scripts/env.sh sets for a build: devkitPro on the PATH."""
    env = dict(os.environ)
    dkp = devkitpro_dir()
    env["DEVKITPRO"] = dkp
    env["DEVKITARM"] = os.path.join(dkp, "devkitARM")
    env["DEVKITA64"] = os.path.join(dkp, "devkitA64")
    env["PATH"] = os.pathsep.join([os.path.join(dkp, "tools", "bin"),
                                   os.path.join(dkp, "devkitA64", "bin"), env.get("PATH", "")])
    return env


def stream(argv, env, step):
    """Runs a build step in the checkout, its output as log lines; a
    failure names the last error line. It stays in the engine's process
    group, so a stop ends it too. Its length is unknown (total 0)."""
    emit("progress", task="app", done=0, total=0, unit="steps", text=step)
    tail = []
    first = None  # the first compiler or build tool error: the cause
    last = 0.0
    p = subprocess.Popen(argv, cwd=REPO, env=env, stdin=subprocess.DEVNULL,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         errors="replace")
    for line in p.stdout:
        line = redact(line.rstrip())
        if not line:
            continue
        emit("log", level="info", text=line)
        tail = (tail + [line])[-40:]
        if first is None and re.search(r": (fatal )?error:|^FAILED:|^CMake Error", line):
            first = line
        if time.time() - last > 0.25:
            last = time.time()
            emit("progress", task="app", done=0, total=0, unit="steps",
                 text="%s: %s" % (step, line[:90]))
    rc = p.wait()
    if rc:
        # make's own "*** ... Error 2" lines only repeat that a step failed.
        err = [l for l in tail if re.search(r"error|fail|not found|missing", l, re.I) and
               not re.match(r"\S*make(\[\d+\])?: \*\*\*", l)]
        why = first or (err or tail or ["exit %d" % rc])[-1]
        raise Failure("build_failed", "%s stopped: %s" % (step, why),
                      "The Activity page has its output.")


def cmd_build_app(args):
    """The runtime and the settings app from source: scripts/bootstrap.sh
    checks devkitPro, fetches borealis (once) and ends with make app."""
    if args:
        raise Failure("usage", "usage: build-app")
    if os.name == "nt":
        raise Failure("not_supported", "The app builds Ounce2NX from source on Linux and macOS "
                      "only.", "Build it by hand (docs/building.md).")
    if re.search(r"\s", REPO):
        raise Failure("space_in_path", "make cannot build in a folder whose path has a space: "
                      "%s." % REPO, "Move the checkout to a folder without one.")
    checks = {c["id"]: c for c in doctor_checks()}
    missing = [checks[i]["title"] for i in ("devkitpro", "make", "cmake", "ninja")
               if checks.get(i, {}).get("status") != "ok"]
    if missing:
        raise Failure("no_tools", "Missing: %s." % ", ".join(missing), fix_for("devkitpro"))
    env = build_env()
    stream(["bash", os.path.join("scripts", "bootstrap.sh")], env, "Building")
    made = {"runtime": os.path.join(REPO, "build", "o2n-game.nso"),
            "settings_app": os.path.join(REPO, "build", "Ounce2NX.nro")}
    gone = [p for p in made.values() if not os.path.isfile(p)]
    if gone:
        raise Failure("build_failed", "The build ended without %s." % " and ".join(gone),
                      "The Activity page has its output.")
    emit("progress", task="app", done=1, total=1, unit="steps", text="Built")
    return made


def ffmpeg_check():
    """(ffmpeg's path, None) when ffmpeg and ffprobe are there and ffmpeg
    encodes VP9 (libvpx-vp9); else (None, why)."""
    ffmpeg, ffprobe = which_any("ffmpeg"), which_any("ffprobe")
    if not ffmpeg or not ffprobe:
        return None, "not found" if not ffmpeg else "ffprobe not found"
    try:
        r = subprocess.run([ffmpeg, "-hide_banner", "-encoders"], capture_output=True, text=True,
                           timeout=20)
    except (OSError, subprocess.SubprocessError) as e:
        return None, "%s does not run (%s)" % (ffmpeg, e)
    if "libvpx-vp9" not in r.stdout:
        return None, "%s has no libvpx-vp9 encoder" % ffmpeg
    return ffmpeg, None


def movie_target(folder):
    """Where the movie pack goes: packs/<folder>/movies.pack of the output
    folder, else the game's movie work folder."""
    pack = profile_mod().pack_path(folder, work_version(folder))
    if pack:
        return os.path.join(os.path.dirname(pack), "movies.pack")
    return os.path.join(job_dir(folder), "movies", "movies.pack")


def cmd_movies(args):
    """Re-encodes the game's movies larger than 1280x720 or faster than 30
    fps (movie_options) with
    tools/host/o2n_movies.py into a movie pack, chosen as the game's
    movie_pack. The options it was made with go next to it (.json)."""
    if len(args) != 1:
        raise Failure("usage", "usage: movies <folder>")
    folder = args[0]
    profile_dir(folder)
    pin_version(folder)
    info = game_info(folder)
    ok, detail = dump_check(info)
    if not ok:
        raise Failure("no_dump", detail, "Choose the dump first.")
    if info["loads_modules"] and not have_modules(info):
        # Movies in an archive are found through the modules' file tables.
        raise Failure("no_modules", "The game's modules are not fetched yet.",
                      "Fetch them first (step 3).")
    ffmpeg, why = ffmpeg_check()
    if why:
        raise Failure("no_ffmpeg", "ffmpeg with VP9: %s." % why, fix_for("ffmpeg"))
    check_output()
    _exefs, romfs, _mods = dump_paths(info)
    work = os.path.join(job_dir(folder), "movies")
    out = movie_target(folder)
    os.makedirs(work, exist_ok=True)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    # The bitrate cap follows the size and frame rate (o2n_movies.py
    # AUTO_KBPS).
    made = movie_options()
    opts = ["--max", made["size"], "--fps", made["fps"]]
    tool = movies_tool()
    jobs = max(1, min(2, (os.cpu_count() or 2) // 4))
    # -u: its lines as they come (the progress), not when it ends.
    argv = [sys.executable, "-I", "-u", tool, "--jobs", str(jobs),
            "--threads", str(max(1, min(8, (os.cpu_count() or 2) // jobs)))] + opts + \
        ["--pack", out, romfs, work]
    total, done, first, found = 0, 0, None, None
    # Removed when the run ends well; a stop leaves it (movies_unfinished).
    run_mark = os.path.join(work, MOVIES_RUN_NAME)
    with open(run_mark + ".tmp", "w") as f:
        json.dump(movies_run_key(info), f)
    os.replace(run_mark + ".tmp", run_mark)
    emit("progress", task="movies", done=0, total=0, unit="movies", text="Looking for movies")
    p = subprocess.Popen(argv, cwd=REPO, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors="replace")
    for line in p.stdout:
        line = redact(line.rstrip())
        if not line:
            continue
        emit("log", level="info", text=line)
        m = re.match(r"o2n_movies: (\d+) WebM movies, (\d+) larger", line)
        if m:
            found, total = int(m.group(1)), int(m.group(2))
        extra = {}
        if line.startswith("  encoded "):
            done += 1
            secs = re.search(r", about (\d+) s left$", line)
            if secs:
                extra = {"eta": int(secs.group(1)), "left": time_left_text(int(secs.group(1)))}
        if first is None and line.startswith("o2n_movies: ") and not m and \
                " range(s), " not in line:
            first = line[len("o2n_movies: "):]
        emit("progress", task="movies", done=done, total=total, unit="movies",
             text="Re-encoding" if total else "Looking for movies", **extra)
    rc = p.wait()
    if rc:
        raise Failure("movies_failed", "Re-encoding stopped: %s" % (first or "exit %d" % rc),
                      "The Activity page has its output.")
    if os.path.isfile(out) or not total:
        os.remove(run_mark)
    if not total:
        # Nothing to re-encode with these options: the app's own older pack
        # goes too (the next copy takes it off the card), so the game plays
        # its own movies. A pack chosen by hand stays.
        if os.path.abspath(os.path.expanduser(version_local(folder)["movie_pack"] or "")) == \
                os.path.abspath(out):
            for f in (out, out + ".json"):
                if os.path.isfile(f):
                    os.remove(f)
            choose_pack(folder, "movie_pack", "")
        save_movies_check(folder, game_info(folder),
                          {"movies": found, "wanted": 0, "missing": [], "stale": []})
        return dict(made, count=0, movies=found, pack=None)
    if not os.path.isfile(out):
        raise Failure("movies_failed", "The re-encode ended without %s." % out,
                      "The Activity page has its output.")
    with open(out + ".json.tmp", "w") as f:
        json.dump(made, f)
    os.replace(out + ".json.tmp", out + ".json")
    choose_pack(folder, "movie_pack", out)
    # What it re-encoded is all that needs it (the same rule as the check).
    save_movies_check(folder, game_info(folder),
                      {"movies": found, "wanted": total, "missing": [], "stale": []})
    return dict(made, count=total, movies=found, pack=out)


def movie_options(_keys=None):
    """The movie re-encode's size and frame rate: always the largest size
    and 30 fps (the console's decoder keeps up with no more; a game shows
    at most 30 pictures a second with frame steps). local.ini's movie_size
    and movie_fps of older apps are not read."""
    pm = profile_mod()
    return {"size": pm.MOVIE_DEFAULTS["movie_size"], "fps": pm.MOVIE_DEFAULTS["movie_fps"]}


MOVIES_CHECK_NAME = "check.json"  # in the game's movie work folder
# A re-encode that has not ended (stopped, failed, or the app closed): its
# finished movies are kept, so the next run goes on from them.
MOVIES_RUN_NAME = "run.json"


def movies_run_key(info):
    """What a re-encode's kept movies hold for: the dump's RomFS and the
    options."""
    return {"romfs": dump_paths(info)[1], "options": movie_options()}


def movies_unfinished(folder, info):
    """Whether a re-encode of this dump with these options started and did
    not end: the front end offers to continue it."""
    try:
        with open(os.path.join(job_dir(folder), "movies", MOVIES_RUN_NAME)) as f:
            return json.load(f) == movies_run_key(info)
    except (OSError, ValueError):
        return False


def movies_tool():
    return os.environ.get("O2N_MOVIES") or os.path.join(REPO, "tools", "host", "o2n_movies.py")


def movies_check_path(folder):
    return os.path.join(job_dir(folder), "movies", MOVIES_CHECK_NAME)


def movies_check_key(info):
    """What a movie check's answer holds for: the chosen pack (path, size
    and date), the dump and its modules, the options and the tool."""
    pack = os.path.expanduser(info["local"].get("movie_pack") or "")
    pack = os.path.abspath(pack) if pack else ""
    romfs = dump_paths(info)[1]
    cra = os.path.join(REPO, "tools", "shaders", "o2n_cra.py")
    key = {"pack": pack, "pack_file": file_stamp(pack) if pack else None,
           "romfs": romfs, "romfs_files": tree_stamp(romfs), "dump": dump_stamp(info),
           "options": movie_options(), "tool": [file_sum(movies_tool()), file_sum(cra)]}
    # Only with DLC on, so answers from before DLC stay. The check counts
    # the movies of the DLC that are on.
    dlc = dlc_built(dlc_scan(info)[1], on_only=True)
    if dlc:
        key["dlc"] = dlc
    return key


def tree_stamp(top):
    """A folder's file count, total size and newest date: a RomFS put back
    or extracted again at the same place is checked again."""
    n = size = newest = 0
    for d, _, files in os.walk(top):
        for name in files:
            try:
                st = os.stat(os.path.join(d, name))
            except OSError:
                continue
            n, size, newest = n + 1, size + st.st_size, max(newest, int(st.st_mtime))
    return [n, size, newest]


def save_movies_check(folder, info, result):
    path = movies_check_path(folder)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".tmp", "w") as f:
        json.dump({"key": movies_check_key(info), "result": result}, f)
    os.replace(path + ".tmp", path)


def movies_state(info, folder):
    """The movie pack, for state: {"status", "text", "wanted", "missing"}.
    status: complete, incomplete (it lacks movies, or was made for another
    dump), missing (movies need re-encoding and no pack is chosen),
    not_needed (no movie needs it), no_file (the chosen pack is not there),
    unknown (not checked for this pack and dump: movies-check; "check" is
    a short id of what a check would hold for)."""
    pack = os.path.expanduser(info["local"].get("movie_pack") or "")
    if pack and not os.path.isfile(pack):
        return {"status": "no_file", "wanted": None, "missing": None,
                "text": "%s is not there. If it is on another drive, connect it, then "
                        "Refresh." % pack}
    result, key = None, None
    if dump_check(info)[0]:
        key = movies_check_key(info)
        try:
            with open(movies_check_path(folder)) as f:
                kept = json.load(f)
            if isinstance(kept, dict) and kept.get("key") == key:
                result = kept.get("result")
        except (OSError, ValueError):
            pass
    if not isinstance(result, dict):
        # "check": what a check would hold for, in short: a front end checks
        # again when it changes (another pack file, dump, RomFS or tool).
        return {"status": "unknown", "wanted": None, "missing": None, "text": "",
                "check": hashlib.sha1(json.dumps(key, sort_keys=True).encode()).hexdigest()[:16]
                if key else ""}
    try:
        wanted = int(result.get("wanted") or 0)
        lack = len(result.get("missing") or []) + len(result.get("stale") or [])
    except (TypeError, ValueError):
        return {"status": "unknown", "wanted": None, "missing": None, "text": ""}
    out = movies_answer(info, pack, wanted, lack)
    # The DLC's movies: the movie pack holds the game's alone.
    dlc = result.get("dlc_wanted")
    if isinstance(dlc, int) and dlc > 0:
        out["dlc_wanted"] = dlc
        out["dlc_text"] = "%d DLC movie%s need%s re-encoding: the movie pack does not " \
            "cover DLC." % (dlc, "" if dlc == 1 else "s", "s" if dlc == 1 else "")
    return out


def movies_answer(info, pack, wanted, lack):
    """movies_state's answer from a check: wanted movies need re-encoding,
    lack of them are not in the pack."""
    if wanted == 0:
        return {"status": "not_needed", "wanted": 0, "missing": 0,
                "text": "No movie of this game needs re-encoding."}
    if not pack:
        return {"status": "missing", "wanted": wanted, "missing": wanted,
                "text": "%d movie%s of this game need%s re-encoding." % (
                    wanted, "" if wanted == 1 else "s", "s" if wanted == 1 else "")}
    if lack:
        return {"status": "incomplete", "wanted": wanted, "missing": lack,
                "text": "The movie pack lacks %d of the %d movies that need re-encoding: "
                        "re-encode it." % (lack, wanted)}
    # The check sees where the movies are, not how they were made: the
    # app's record beside the pack says that (an older app's 960x540, or
    # Original fps). A pack without a record is taken as it is.
    made = info.get("movie_pack_made")
    if made and made != movie_options():
        return {"status": "incomplete", "wanted": wanted, "missing": 0,
                "text": "The movie pack was made at %s, %s: re-encode it (%s at 30 fps)." % (
                    made["size"], "original frame rates" if made["fps"] == "original" else
                    made["fps"] + " fps", movie_options()["size"])}
    return {"status": "complete", "wanted": wanted, "missing": 0,
            "text": "All %d movies that need re-encoding are in the pack." % wanted}


def cmd_movies_check(args):
    """Checks the chosen movie pack against the dump: every movie larger
    than 1280x720 or faster than 30 fps must be in it (o2n_movies.py
    --check); with no pack, how many need it (--list). The answer is kept
    until the pack, the dump or the tool changes."""
    if len(args) != 1:
        raise Failure("usage", "usage: movies-check <folder>")
    folder = args[0]
    profile_dir(folder)
    pin_version(folder)
    info = game_info(folder)
    ok, detail = dump_check(info)
    if not ok:
        raise Failure("no_dump", detail, "Choose the dump first.")
    if info["loads_modules"] and not have_modules(info):
        raise Failure("no_modules", "The game's modules are not fetched yet.",
                      "Fetch them first (step 3).")
    if not which_any("ffprobe"):
        raise Failure("no_ffmpeg", "ffmpeg with VP9: ffprobe not found.", fix_for("ffmpeg"))
    pack = os.path.expanduser(info["local"].get("movie_pack") or "")
    if pack and not os.path.isfile(pack):
        return movies_state(info, folder)
    _exefs, romfs, _mods = dump_paths(info)
    work = os.path.join(job_dir(folder), "movies", "check")
    os.makedirs(work, exist_ok=True)
    made = movie_options()
    argv = [sys.executable, "-I", "-u", movies_tool(), "--max", made["size"],
            "--fps", made["fps"]] + (["--check", pack] if pack else ["--list"]) + [romfs, work]
    emit("progress", task="movies-check", done=0, total=0, unit="movies",
         text="Checking the movies")
    r = subprocess.run(argv, cwd=REPO, stdin=subprocess.DEVNULL, capture_output=True,
                       text=True, errors="replace")
    result, first = None, None
    for line in (r.stdout + "\n" + r.stderr).splitlines():
        if line.strip():
            emit("log", level="info", text=redact(line.rstrip()))
        if line.startswith("o2n_movies: check: "):
            try:
                result = json.loads(line[len("o2n_movies: check: "):])
            except ValueError:
                pass
        m = re.match(r"o2n_movies: (\d+) WebM movies, (\d+) larger", line)
        if m and not pack:
            result = {"movies": int(m.group(1)), "wanted": int(m.group(2)), "missing": [],
                      "stale": []}
        if first is None and line.startswith("o2n_movies: ") and not m and \
                not line.startswith("o2n_movies: check: "):
            first = line[len("o2n_movies: "):]
    if r.returncode or result is None:
        raise Failure("movies_failed", "The movie check stopped: %s" % redact(
            first or "exit %d" % r.returncode), "The Activity page has its output.")
    # The DLC that are on: how many of their movies need re-encoding (the
    # movie pack does not cover them; None when one could not be read).
    dlc = [d for d in dlc_scan(info)[1] if d["on"] and d["kind"] == "content"]
    if dlc:
        result["dlc_wanted"] = 0
    for d in dlc:
        dwork = os.path.join(job_dir(folder), "movies", "check-dlc-%d" % d["index"])
        os.makedirs(dwork, exist_ok=True)
        r = subprocess.run([sys.executable, "-I", "-u", movies_tool(), "--max", made["size"],
                            "--fps", made["fps"], "--list", d["romfs"], dwork], cwd=REPO,
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           errors="replace")
        m = re.search(r"^o2n_movies: \d+ WebM movies, (\d+) larger", r.stdout, re.M)
        if r.returncode or not m:
            emit("log", level="warn", text="DLC %d: its movies could not be checked" %
                 d["index"])
            result["dlc_wanted"] = None
            break
        result["dlc_wanted"] += int(m.group(1))
    save_movies_check(folder, info, result)
    return movies_state(info, folder)


def movie_pack_made(pack):
    """The options a movie pack was made with (the app's .json), or None."""
    try:
        with open(pack + ".json") as f:
            d = json.load(f)
        return {"size": str(d["size"]), "fps": str(d["fps"])}
    except (OSError, ValueError, KeyError, TypeError):
        return None


# --- NUP containers -----------------------------------------------------

ZSTD_PROBE = """try:
    from compression import zstd
except ImportError:
    from backports import zstd
"""

# What to do about each error of tools/host/o2n_nup.py.
NUP_FIX = {
    "bad_nup": "The file is damaged or not a NUP: copy it again.",
    "no_file": "Choose the NUP file again.",
    "no_room": "Free room on that drive, or extract to another folder.",
    "exists": "Extract to another folder.",
    "no_write": "Extract to another folder.",
    "no_package": "Choose a NUP of the update the profile is made for.",
    "other_game": "Choose this game's NUP.",
    "several_programs": "Extract it with tools/host/o2n_nup.py --title-id (docs/usage.md).",
    "no_code": "Choose a NUP with the game's code.",
    "no_romfs": "Choose a NUP with the game's data.",
}


def nup_python(need_zstd=True):
    """A Python that reads zstd, as tools/host/o2n_nup.py needs: this one,
    else the shader extractor's (backports.zstd); else None (or this one
    when zstd is not needed)."""
    try:
        exec(compile(ZSTD_PROBE, "probe", "exec"), {})
        return sys.executable
    except Exception:
        pass
    py = shader_python()
    if py != sys.executable and os.path.isfile(py):
        try:
            if subprocess.run([py, "-I", "-c", ZSTD_PROBE], capture_output=True,
                              stdin=subprocess.DEVNULL, timeout=60).returncode == 0:
                return py
        except (OSError, subprocess.SubprocessError):
            pass
    return None if need_zstd else sys.executable


def nup_tool(argv, progress=None, need_zstd=True):
    """tools/host/o2n_nup.py's JSON result; its error as a Failure."""
    py = nup_python(need_zstd)
    if py is None:
        raise Failure("no_zstd", "Reading a NUP needs Python's zstd module.",
                      "Set up the shader extractor's Python under Setup (it has zstd), or "
                      "use Python 3.14.")
    tool = os.environ.get("O2N_NUP") or os.path.join(OWN_REPO, "tools", "host", "o2n_nup.py")
    p = subprocess.Popen([py, "-I", "-u", tool] + argv + ["--json"], cwd=REPO,
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors="replace")
    result, error = None, None
    for line in p.stdout:
        line = line.rstrip()
        m = re.match(r"o2n_nup: progress (\d+) (\d+)$", line)
        if m:
            if progress:
                progress(int(m.group(1)), int(m.group(2)))
            continue
        if line.startswith("{"):
            try:
                result = json.loads(line)
                continue
            except ValueError:
                pass
        if line:
            m = re.match(r"o2n_nup: error: (\w+): (.*)", line)
            if m:
                error = (m.group(1), m.group(2))  # the failure says it (once)
                continue
            emit("log", level="info", text=redact(line))
    rc = p.wait()
    if rc or result is None:
        code, text = error or ("nup_failed", "o2n_nup.py ended with exit %d" % rc)
        raise Failure(code, text[:1].upper() + text[1:] + ".",
                      NUP_FIX.get(code, "The Activity page has its output."))
    return result


def cmd_nup_info(args):
    """What a NUP container holds (o2n_nup.py info)."""
    if len(args) != 1:
        raise Failure("usage", "usage: nup-info <file.nup>")
    return nup_tool(["info", os.path.abspath(os.path.expanduser(args[0]))], need_zstd=False)


def nup_folder_name(nup):
    """The folder a NUP is written to: the file's name without .nup (a
    file without that suffix gets " (extracted)", not its own name)."""
    name = os.path.basename(nup)
    if name.lower().endswith(".nup") and len(name) > 4:
        return name[:-4]
    return name + " (extracted)"


def cmd_nup(args):
    """Writes the update the profile is made for out of a NUP container as a
    dump folder (o2n_nup.py extract): <parent>/<name>/updates/<version>/exefs
    and romfs, <name> the file's name without .nup, <parent> by default the
    file's folder. The
    code is checked against the profile's module_id lines before the RomFS
    is written. The new exefs folder becomes the game's dump."""
    if len(args) not in (2, 3):
        raise Failure("usage", "usage: nup <folder> <file.nup> [<parent folder>]")
    folder = args[0]
    info = game_info(folder)
    nup = os.path.abspath(os.path.expanduser(args[1]))
    if os.path.isdir(nup):
        raise Failure("no_file", "%s is a folder, not a NUP file." % nup, NUP_FIX["no_file"])
    if not os.path.isfile(nup):
        raise Failure("no_file", "%s is not there." % nup, NUP_FIX["no_file"])
    parent = os.path.abspath(os.path.expanduser(args[2])) if len(args) == 3 else \
        os.path.dirname(nup)
    out = os.path.join(parent, nup_folder_name(nup))
    pm = profile_mod()
    emit("progress", task="nup", done=0, total=0, unit="bytes", text="Reading the NUP")
    weight = {}
    if info["several_versions"]:
        # Each version the profile is made for that the NUP holds (none: the
        # newest, and the tool says what the NUP holds).
        held = nup_tool(["info", nup], need_zstd=False)["packages"]
        for p in held:
            if p["kind"] in ("base", "update") and not p["empty"]:
                v = 0 if p["kind"] == "base" else p["version"]
                if v in info["versions"]:
                    weight[v] = weight.get(v, 0) + max(1, p["bytes"])
        vers = sorted(weight)
        if not vers:
            have = sorted({0 if p["kind"] == "base" else p["version"] for p in held
                           if p["kind"] in ("base", "update") and not p["empty"]})
            names = [version_name(v, info) for v in have]
            names = ", ".join(names[:-1]) + " and " + names[-1] if len(names) > 1 else \
                "".join(names) or "no game"
            raise Failure("no_package", "This NUP holds %s; the profile is made for %s." % (
                names, made_for(info)), "Choose a NUP of %s." % made_for(info))
    else:
        vers = [info["version"]]
    made = {}  # version: the package folder this run made (removed on a wrong update)
    new_out = not os.path.lexists(out)  # then all of it is this run's

    def sel(v):
        return ["--version", str(v)] if v is not None else []

    def refuse_wrong(r, v):
        try:
            bad = pm.dump_mismatch(profile_dir(folder), r["exefs"],
                                   v if info["several_versions"] else None)
        except pm.ProfileError as e:
            raise Failure("bad_profile", str(e))
        if bad:
            if new_out:
                shutil.rmtree(out, ignore_errors=True)
            else:
                for m in made.values():
                    shutil.rmtree(m, ignore_errors=True)
                    try:
                        os.rmdir(os.path.dirname(m))  # updates/, when empty
                    except OSError:
                        pass
            raise Failure("wrong_update", "%s Its %s is another build." %
                          (pm.wrong_update(v).replace("This dump", "This NUP"), bad),
                          NUP_FIX["no_package"])

    # The code of each first, so nothing large is written for another build.
    for v in vers:
        target = None if v is None else os.path.join(out, "updates", str(v)) if v else \
            os.path.join(out, "base")
        fresh = target is not None and not os.path.lexists(target)
        r = nup_tool(["extract", nup, out, "--only", "exefs"] + sel(v))
        if fresh:
            made[v] = r["folder"]
        refuse_wrong(r, v)
    total = sum(weight.values())
    before, results = 0, []
    for v in vers:
        last = v == vers[-1]

        def progress(done, whole, v=v, before=before):
            if len(vers) == 1:
                emit("progress", task="nup", done=done, total=whole, unit="bytes",
                     text="Extracting")
            else:  # each version's share of the whole
                emit("progress", task="nup", done=before + weight[v] * done // max(1, whole),
                     total=total, unit="bytes", text="Extracting")
        # The DLC once, with the last version.
        r = nup_tool(["extract", nup, out] + sel(v) + ([] if last else ["--no-dlc"]), progress)
        refuse_wrong(r, v)  # NRO modules are checked through the RomFS
        results.append(r)
        before += weight.get(v, 0)
    r = results[-1]  # the newest
    cmd_set_local([folder, "exefs=" + r["exefs"]])
    return {"exefs": r["exefs"], "root": dump_root(r["exefs"]), "folder": r["folder"],
            "bytes": sum(x["bytes"] for x in results),
            "written": sum(x["written"] for x in results),
            "versions": [x["version"] for x in results],
            # The DLC written beside the game (index, version, error: exists
            # or io for one that was not).
            "dlc": [{k: x.get(k) for k in ("index", "version", "error")}
                    for x in r.get("dlc") or []]}


def cmd_adopt_local(args):
    """Copies each game's local.ini from another checkout where this one has
    none (the paths of a dump and a pack stay when the checkout changes),
    and each profile it lacks that was used there (one made by new-game,
    which only that checkout has): its whole folder."""
    if len(args) != 1:
        raise Failure("usage", "usage: adopt-local <other checkout>")
    other = os.path.abspath(os.path.expanduser(args[0]))
    if other == REPO:
        return {"copied": []}
    src_games = os.path.join(other, "games")
    if not os.path.isdir(src_games):
        raise Failure("bad_folder", "%s has no games folder." % other)
    copied = []
    for folder in sorted(os.listdir(os.path.join(REPO, "games"))):
        mine = os.path.join(REPO, "games", folder)
        theirs = os.path.join(src_games, folder, "local.ini")
        if (os.path.isfile(os.path.join(mine, "profile.ini")) and os.path.isfile(theirs) and
                not os.path.exists(os.path.join(mine, "local.ini"))):
            shutil.copyfile(theirs, os.path.join(mine, "local.ini.tmp"))
            os.replace(os.path.join(mine, "local.ini.tmp"), os.path.join(mine, "local.ini"))
            # What was copied to the card from this computer comes along.
            rec = os.path.join(src_games, folder, COPIED_NAME)
            if os.path.isfile(rec) and not os.path.exists(os.path.join(mine, COPIED_NAME)):
                shutil.copyfile(rec, os.path.join(mine, COPIED_NAME))
            copied.append(folder)
    profiles = []
    for folder in sorted(os.listdir(src_games)):
        theirs, mine = os.path.join(src_games, folder), os.path.join(REPO, "games", folder)
        if (re.fullmatch(r"[A-Za-z0-9._\-]+", folder) and not folder.startswith(".") and
                os.path.isfile(os.path.join(theirs, "profile.ini")) and
                os.path.isfile(os.path.join(theirs, "local.ini")) and not os.path.exists(mine)):
            tmp = mine + ".tmp"
            shutil.rmtree(tmp, ignore_errors=True)
            shutil.copytree(theirs, tmp)
            os.replace(tmp, mine)
            profiles.append(folder)
    return {"copied": copied, "profiles": profiles}


def cmd_setup_python(args):
    """Makes external/shader-venv for the shader extractor: a venv of this
    Python with tools/shaders/requirements.txt. A venv records its own path,
    so it is made in place; the old one comes back when this fails."""
    venv = os.path.join(REPO, "external", "shader-venv")
    req = os.path.join(REPO, "tools", "shaders", "requirements.txt")
    if not os.path.isfile(req):
        raise Failure("no_requirements", "%s is missing." % req)
    py = os.path.join(venv, "Scripts", "python.exe") if os.name == "nt" else \
        os.path.join(venv, "bin", "python3")
    old = venv + ".old"
    if os.path.isdir(old):
        shutil.rmtree(old)
    if os.path.isdir(venv):
        os.replace(venv, old)
    steps = [("venv", [sys.executable, "-m", "venv", venv],
              "Install your system's venv package (python3-venv on Debian and Ubuntu)."),
             ("pip", [py, "-m", "pip", "install", "--disable-pip-version-check", "--no-input",
                      "-r", req], "Check the network: pip downloads the packages.")]
    try:
        for name, argv, fix in steps:
            emit("log", level="info", text="%s: %s" % (name, " ".join(
                os.path.basename(a) if os.path.isabs(a) else a for a in argv)))
            r = subprocess.run(argv, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                               errors="replace", cwd=REPO)
            out = (r.stdout + r.stderr).splitlines()
            for line in out:
                if line.strip():
                    emit("log", level="info", text=redact(line))
            if r.returncode != 0:
                last = next((l for l in reversed(out) if l.strip()), "exit %d" % r.returncode)
                raise Failure("setup_failed", redact("%s failed: %s" % (name, last)), fix)
    except BaseException:
        shutil.rmtree(venv, ignore_errors=True)
        if os.path.isdir(old):
            os.replace(old, venv)
        raise
    shutil.rmtree(old, ignore_errors=True)
    return {"python": py}


# --- the shader pack: a job that outlives the front end -----------------
#
# 'shaders' starts 'job-run' in its own process group and returns once the
# job holds <work>/<game>/job.lock. The job keeps that lock for its whole
# life, so "running" means "the lock is held", whatever job.json says (a
# reboot leaves "running" there). Only the lock holder writes job.json while
# it runs; job-stop writes it after the job has ended.

JOB_FILE = "job.json"
JOB_LOG = "job.log"
JOB_LOCK = "job.lock"
LOG_KEEP = 20 << 20  # a longer job log is moved to job.log.1 at the next build
# Free space a game's shader work wants: about 25 GB for 130,000 shaders
# (docs/usage.md, "Shader pack").
WORK_FREE = 30 << 30


def default_work_root():
    """A per-user data folder, outside the checkout (make clean removes build/)."""
    if os.name == "nt":
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~\\AppData\\Local")
        return os.path.join(base, "Ounce2NX", "work")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Application Support/Ounce2NX/work")
    base = os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    return os.path.join(base, "ounce2nx", "work")


def work_root():
    """Where shader packs are built (O2N_WORK, else default_work_root())."""
    w = profile_mod().user_path(os.environ.get("O2N_WORK", "")) or default_work_root()
    return os.path.abspath(os.path.expanduser(w))


def work_version(folder):
    """The version whose builds are in use, for a profile of several
    versions: the chosen dump's, or the one this process is pinned to
    (pin_version); None for a profile of one version."""
    return profile_mod().chosen_version(os.path.join(games_dir(), folder))


def pin_version(folder, version=None):
    """Keeps this process and the tools it starts on `version` (default: the
    one in use now) while the choice changes, so a build's folders and its
    pack stay that version's. Returns the version (None: one version)."""
    v = work_version(folder) if version is None else version
    if v is not None:
        os.environ[profile_mod().PIN_ENV] = "%s:%d" % (folder, v)
    return v


def job_dir(folder, version=None):
    """The game's work folder; <folder>/<version> for one version of a
    profile of several (default: the one in use), except the version whose
    builds the folder held before the profile was made for several
    (root_version): its stay where they are."""
    d = os.path.join(work_root(), folder)
    v = work_version(folder) if version is None else version
    return d if v is None or v == root_version(folder) else os.path.join(d, str(v))


# A profile made for one update can later be made for several. Its work
# folder then holds that update's builds directly (<work>/<game>/build, ...)
# and its copy record names no update. Both stay that update's: the one the
# chosen dump is when this is first seen, kept in <work>/<game>/version.json
# (the other updates get <work>/<game>/<update>/), and the record's game code
# gets that update. Without this the new profile would build the pack again,
# re-encode the movies and call the copied code changed. Nothing is moved,
# so a checkout of before still finds its files.
ROOT_VERSION_FILE = "version.json"
_root_versions = {}


def root_version(folder):
    """The update whose builds the game's work folder holds directly, for a
    profile made for several that was made for one before; else None."""
    if folder in _root_versions:
        return _root_versions[folder]
    pm = profile_mod()
    d = os.path.join(games_dir(), folder)
    root = os.path.join(work_root(), folder)
    marker = os.path.join(root, ROOT_VERSION_FILE)
    v = None
    try:
        with open(marker) as f:
            v = json.load(f).get("version")
        v = v if isinstance(v, int) else None
    except (OSError, ValueError, AttributeError):
        try:
            several = pm.versions(d)
        except pm.ProfileError:
            several = []
        loose = [n for n in (os.listdir(root) if several and os.path.isdir(root) else [])
                 if not n.isdigit() and n != ROOT_VERSION_FILE]
        if loose:
            exefs = pm.local_exefs(d)
            v = pm.matching_version(d, os.path.expanduser(exefs)) if exefs else None
            if v is None:
                return None  # no dump chosen yet: decided once there is one
            tmp = "%s.%d.tmp" % (marker, os.getpid())
            with open(tmp, "w") as f:
                json.dump({"version": v}, f)
            os.replace(tmp, marker)
    _root_versions[folder] = v
    return v


def adopt_copied(folder):
    """A copy record made while the profile was made for one update: its
    game code gets the update it was (copy_now records it since)."""
    pm = profile_mod()
    d = os.path.join(games_dir(), folder)
    try:
        if not pm.versions(d):
            return
    except pm.ProfileError:
        return
    doc = read_copied_doc(folder)
    code = doc.get("parts", {}).get("code") if isinstance(doc.get("parts"), dict) else None
    stamp = code.get("stamp") if isinstance(code, dict) else None
    if not isinstance(stamp, list) or any(isinstance(e, list) and e and e[0] == "version"
                                          for e in stamp):
        return
    v = root_version(folder)
    if v is None:
        exefs = pm.local_exefs(d)
        v = pm.matching_version(d, os.path.expanduser(exefs)) if exefs else None
    if v is not None:
        code["stamp"] = [["version", v]] + stamp
        save_copied(folder, doc["parts"], doc.get("card"))


def job_version(folder):
    """The version whose shader job to follow or stop: the one building now
    (one build at a time per game), else the one in use. None for a
    profile of one version."""
    pm = profile_mod()
    vs = pm.versions(os.path.join(games_dir(), folder))
    if not vs:
        return None
    now = work_version(folder)
    for v in [now] + [x for x in vs if x != now]:
        if job_running(folder, v):
            return v
    return now


PACK_KEYS = ("shader_pack", "movie_pack")
# The dump a shader job builds from: the one chosen when it was started
# (the choice may change before the job reads it).
JOB_DUMP_ENV = "O2N_JOB_EXEFS"
KEPT_FILE = "packs.json"  # a version's packs while another one is chosen


def read_kept(folder, version):
    try:
        with open(os.path.join(job_dir(folder, version), KEPT_FILE)) as f:
            kept = json.load(f)
    except (OSError, ValueError):
        return {}
    return {k: str(kept.get(k) or "") for k in PACK_KEYS} if isinstance(kept, dict) else {}


def write_kept(folder, version, kept):
    d = job_dir(folder, version)
    path = os.path.join(d, KEPT_FILE)
    if not kept:
        if os.path.isfile(path):
            os.remove(path)
        return
    os.makedirs(d, exist_ok=True)
    tmp = path + ".%d.tmp" % os.getpid()
    with open(tmp, "w") as f:
        json.dump(kept, f, indent=1)
    os.replace(tmp, path)


def version_local(folder):
    """The pack keys of the version this process works for: local.ini's
    while it is the chosen one, else those kept with it (choose_pack)."""
    pm = profile_mod()
    d = profile_dir(folder)
    v = pm.chosen_version(d)
    if v is not None and v != pm.local_version(d):
        kept = read_kept(folder, v)
        return {k: kept.get(k, "") for k in PACK_KEYS}
    keys = read_keys(d)[0]
    return {k: keys.get(k, "") for k in PACK_KEYS}


def choose_pack(folder, key, value):
    """Makes `value` the game's `key` (shader_pack, movie_pack) at the end of
    a build: in local.ini, or, when the version the build ran for is no
    longer the chosen one, kept with that version until it is chosen
    again."""
    pm = profile_mod()
    d = profile_dir(folder)
    v = pm.chosen_version(d)
    if v is not None and v != pm.local_version(d):
        kept = read_kept(folder, v)
        kept[key] = os.path.abspath(os.path.expanduser(value)) if value else ""
        write_kept(folder, v, {k: x for k, x in kept.items() if x})
        return
    cmd_set_local([folder, "%s=%s" % (key, value)])


def free_bytes(path):
    p = path
    while p and not os.path.exists(p):
        up = os.path.dirname(p)
        if up == p:
            break
        p = up
    try:
        return shutil.disk_usage(p).free
    except OSError:
        return None


class JobLock:
    """The exclusive lock on <dir>/job.lock (flock; on Windows a byte-range
    lock). The system drops it when its holder ends, however it ends."""

    def __init__(self, d):
        self.path = os.path.join(d, JOB_LOCK)
        self.f = None

    def acquire(self):
        try:
            f = open(self.path, "a+b")
        except OSError:
            return False
        try:
            if os.name == "nt":
                import msvcrt
                f.seek(0)
                msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            f.close()
            return False
        self.f = f
        return True

    def release(self):
        if not self.f:
            return
        if os.name == "nt":
            import msvcrt
            try:
                self.f.seek(0)
                msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
            except OSError:
                pass
        self.f.close()
        self.f = None


def job_running(folder, version=None):
    d = job_dir(folder, version)
    if not os.path.isfile(os.path.join(d, JOB_LOCK)):
        return False
    lock = JobLock(d)
    if lock.acquire():
        lock.release()
        return False
    return True


def read_job_file(folder, version=None):
    try:
        with open(os.path.join(job_dir(folder, version), JOB_FILE)) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def read_job(folder, version=None):
    job = read_job_file(folder, version)
    running = job_running(folder, version)
    if job is None:
        return {"state": "running"} if running else None
    if running:
        job["state"] = "running"
    elif job.get("state") == "running":
        job["state"] = "stopped"  # ended without saying so (a reboot, a kill)
    return job


def write_job(folder, version=None, **fields):
    d = job_dir(folder, version)
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, JOB_FILE)
    job = read_job_file(folder, version) or {}
    job.update(fields)
    tmp = path + ".%d.tmp" % os.getpid()
    with open(tmp, "w") as f:
        json.dump(job, f, indent=1)
    os.replace(tmp, path)
    return job


def tool_paths():
    """The extractor, the builder and the extractor's Python (tests swap
    them with O2N_SHEXTRACT, O2N_SHBUILD and O2N_SHADER_PYTHON)."""
    tools = os.path.join(REPO, "tools", "shaders")
    return (os.environ.get("O2N_SHEXTRACT") or os.path.join(tools, "o2n_shextract.py"),
            os.environ.get("O2N_SHBUILD") or os.path.join(tools, "o2n_shbuild.py"),
            shader_python())


def shader_python():
    """The extractor's Python: O2N_SHADER_PYTHON, else external/shader-venv
    (setup-python), else this Python when it has the extractor's packages
    (the AppImage's own Python does)."""
    if os.environ.get("O2N_SHADER_PYTHON"):
        return os.environ["O2N_SHADER_PYTHON"]
    venv = os.path.join(REPO, "external", "shader-venv")
    vpy = os.path.join(venv, "Scripts", "python.exe") if os.name == "nt" else \
        os.path.join(venv, "bin", "python3")
    if os.path.isfile(vpy):
        return vpy
    try:
        exec(compile(SHADER_PYTHON_PROBE, "probe", "exec"), {})
        return sys.executable
    except Exception:
        return vpy


def translator_has_runtime():
    """The translator in external/xlate carries the .NET runtime (a
    self-contained build, as in the prebuilt tools): no .NET needed."""
    x = os.path.join(REPO, "external", "xlate")
    return any(os.path.isfile(os.path.join(x, n))
               for n in ("libcoreclr.so", "coreclr.dll", "libcoreclr.dylib"))


def dump_paths(info):
    exefs = os.path.abspath(os.path.expanduser(info["local"].get("exefs") or ""))
    base = os.path.dirname(exefs.rstrip("/\\"))
    return exefs, os.path.join(base, "romfs"), os.path.join(base, "modules")


def file_stamp(path):
    try:
        st = os.stat(path)
    except OSError:
        return None
    return [st.st_size, st.st_mtime_ns]


HASHES_NAME = "hashes.json"  # in the work folder: {path: [size, mtime_ns, sha1]}
_hashes = None


def file_sum(path):
    """The sha1 of a file, or None when it cannot be read. Kept in the work
    folder's hashes.json by path, size and date, so a large file is read
    once, not at every state."""
    global _hashes
    path = os.path.abspath(path)
    st = file_stamp(path)
    if st is None:
        return None
    cache = os.path.join(work_root(), HASHES_NAME)

    def load():
        try:
            with open(cache) as f:
                data = json.load(f)
        except (OSError, ValueError):
            return {}
        return data if isinstance(data, dict) else {}

    if _hashes is None:
        _hashes = load()
    kept = _hashes.get(path)
    if isinstance(kept, list) and len(kept) == 3 and kept[:2] == st:
        return kept[2]
    h = hashlib.sha1()
    try:
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
    except OSError:
        return None
    if file_stamp(path) != st:  # changed while it was read
        return None
    digest = h.hexdigest()
    _hashes[path] = st + [digest]
    # Other engines may have added theirs meanwhile; entries whose file is
    # gone or changed are dropped.
    merged = dict(load(), **_hashes)
    _hashes = {k: v for k, v in merged.items()
               if isinstance(v, list) and len(v) == 3 and file_stamp(k) == v[:2]}
    try:
        # Only into a work folder there already (not made for a cache).
        tmp = "%s.%d.tmp" % (cache, os.getpid())
        with open(tmp, "w") as f:
            json.dump(_hashes, f)
        os.replace(tmp, cache)
    except OSError:
        pass  # only a cache: read again next time
    return digest


def is_module(name):
    """A module the runtime saved: <build ID>.nro. ._<name> is the AppleDouble
    file macOS writes beside it on a FAT or exFAT drive, on any system."""
    return name.endswith(".nro") and not name.startswith("._")


def code_stamp(exefs, mdir):
    """What a pack is made from, by content: the dump's code and the modules
    in `mdir`, wherever they are (a moved or extracted copy is the same)."""
    mods = sorted([n, file_sum(os.path.join(mdir, n))]
                  for n in (os.listdir(mdir) if os.path.isdir(mdir) else []) if is_module(n))
    return {"main": file_sum(os.path.join(exefs, "main")),
            "npdm": file_sum(os.path.join(exefs, "main.npdm")), "modules": mods}


def dump_stamp(info):
    exefs, _, mdir = dump_paths(info)
    return code_stamp(exefs, mdir)


def place_stamp(info):
    """The record before content stamps (still written at the end of a build
    an older engine started): the dump's folder and its files' sizes and
    dates."""
    exefs, _, mdir = dump_paths(info)
    mods = sorted([n] + (file_stamp(os.path.join(mdir, n)) or [])
                  for n in (os.listdir(mdir) if os.path.isdir(mdir) else []) if is_module(n))
    return {"exefs": exefs, "main": file_stamp(os.path.join(exefs, "main")),
            "npdm": file_stamp(os.path.join(exefs, "main.npdm")), "modules": mods}


def old_stamp(stamp):
    return isinstance(stamp, dict) and "exefs" in stamp


def same_dump(stamp, info):
    """Whether something recorded with `stamp` was made from this dump and
    these modules (a record of either kind)."""
    if old_stamp(stamp):
        return stamp == place_stamp(info)
    return stamp == dump_stamp(info)


def upgrade_built_stamp(folder, info):
    """Rewrites an old record of the finished pack by content while the dump
    is still where it was, so the pack stays when the dump moves later.
    Skipped while a build holds the job folder."""
    lock = JobLock(job_dir(folder))
    if not lock.acquire():
        return
    try:
        built = (read_job_file(folder) or {}).get("built") or {}
        if old_stamp(built.get("stamp")) and same_dump(built["stamp"], info):
            write_job(folder, built=dict(built, stamp=dump_stamp(info)))
    except OSError:
        pass
    finally:
        lock.release()


def carry_modules(old, new):
    """Copies the fetched modules beside the dump at `old` to beside the dump
    at `new` when both hold the same code (a moved or extracted copy of one
    dump). It never fails its caller: modules not copied are fetched again."""
    old, new = (os.path.abspath(os.path.expanduser(p)).rstrip("/\\") for p in (old, new))
    odir = os.path.join(os.path.dirname(old), "modules")
    ndir = os.path.join(os.path.dirname(new), "modules")
    if old == new or odir == ndir or not os.path.isdir(odir):
        return
    names = sorted(n for n in os.listdir(odir) if is_module(n))
    missing = [n for n in names if not os.path.exists(os.path.join(ndir, n))]
    if not missing:
        return
    for n in ("main", "main.npdm"):
        here = file_sum(os.path.join(old, n))
        if here is None or here != file_sum(os.path.join(new, n)):
            return  # another version, or the old dump is gone
    try:
        os.makedirs(ndir, exist_ok=True)
        for n in missing:
            part = os.path.join(ndir, n + ".part")
            shutil.copyfile(os.path.join(odir, n), part)
            os.replace(part, os.path.join(ndir, n))
    except OSError as e:
        emit("log", level="warn", text="Modules not copied from %s: %s" % (
            odir, e.strerror or e))
        return
    emit("log", level="info", text="Copied %d module%s from %s" % (
        len(missing), "" if len(missing) == 1 else "s", odir))


def file_hash(path):
    h = hashlib.sha1()
    try:
        with open(path, "rb") as f:
            h.update(f.read())
    except OSError:
        return None
    return h.hexdigest()


def have_modules(info):
    _, _, mdir = dump_paths(info)
    return os.path.isdir(mdir) and any(is_module(n) for n in os.listdir(mdir))


def uam_changed(folder, built):
    """True if the uam the builds use now would build the pack recorded in
    built differently (o2n_shbuild.py uam_reaches). A record from before
    the uam was recorded goes by the work dir's tools.json, which names the
    uam of its last build."""
    uam = os.path.join(REPO, "external", "bin", "o2n-uam")
    old, old_id = built.get("uam"), built.get("uam_id")
    if not old:
        old, old_id = read_tools_stamp(os.path.join(job_dir(folder), "build"))
    if not old or not os.path.isfile(uam):
        return False
    try:
        return bool(shbuild_mod().uam_reaches(uam, old, old_id))
    except Exception:  # a broken checkout: no advice rather than no state
        return False


def read_tools_stamp(build_dir):
    """(uam hash, uam source id) of the work dir's last build, by its
    tools.json (o2n_shbuild.py); (None, None) without one."""
    try:
        with open(os.path.join(build_dir, "tools.json")) as f:
            tools = json.load(f)
        return tools.get("uam") or None, tools.get("uam_id") or None
    except (OSError, ValueError, AttributeError):
        return None, None


def keep_built_uam(folder, build_dir):
    """Writes the uam of the finished pack into its record when the record
    has none (a pack from before the uam was recorded), while tools.json
    still names it: the build about to start rewrites tools.json before its
    compiles, and one that stops must leave the pack's own uam."""
    built = (read_job_file(folder) or {}).get("built") or {}
    if not built or built.get("uam"):
        return
    uam, uam_id = read_tools_stamp(build_dir)
    if uam:
        write_job(folder, built=dict(built, uam=uam, **({"uam_id": uam_id} if uam_id else {})))


PACK_CHECK_NAME = "pack-check.json"


def chosen_pack_advice(folder, pack):
    """Why a pack chosen by hand needs building again, or None. Its
    shaders.uam.json (o2n_shbuild.py) names the uam that built it; a pack
    from before that record is checked for shaders a uam before the dFdy fix
    built (o2n_shpack.py old_dfdy_count), once per pack file."""
    uam = os.path.join(REPO, "external", "bin", "o2n-uam")
    try:
        sb = shbuild_mod()
        old, old_id = sb.read_uam_record(pack)
        if old:
            if os.path.isfile(uam) and sb.uam_reaches(uam, old, old_id):
                return "The shader compiler changed since this pack was built: build it again."
            return None
        sig = []
        d = os.path.dirname(os.path.abspath(pack))
        for name in sorted(os.listdir(d)):
            if name.startswith("shaders.") and name.endswith(".pack"):
                st = os.stat(os.path.join(d, name))
                sig.append([name, st.st_size, st.st_mtime_ns])
        check = os.path.join(job_dir(folder), PACK_CHECK_NAME)
        try:
            with open(check) as f:
                doc = json.load(f)
        except (OSError, ValueError):
            doc = {}
        if not (isinstance(doc, dict) and doc.get("pack") == os.path.abspath(pack)
                and doc.get("sig") == sig and isinstance(doc.get("old_dfdy"), int)):
            sys.path.insert(0, os.path.join(REPO, "tools", "host"))
            try:
                import o2n_shpack
            finally:
                sys.path.pop(0)
            doc = {"pack": os.path.abspath(pack), "sig": sig,
                   "old_dfdy": o2n_shpack.old_dfdy_count(pack)}
            os.makedirs(job_dir(folder), exist_ok=True)
            with open(check + ".tmp", "w") as f:
                json.dump(doc, f)
            os.replace(check + ".tmp", check)
    except Exception:  # an unreadable pack or a broken checkout: no advice
        return None
    if doc["old_dfdy"]:
        n = doc["old_dfdy"]
        return ("Built before a shader compiler fix (%d shader%s): build it again." %
                (n, "" if n == 1 else "s"))
    return None


def pack_state(info, folder):
    """(ok, detail, failed) of the game's shader pack: built by the app from
    this dump and these modules, or chosen by hand."""
    pack = os.path.expanduser(info["local"].get("shader_pack") or "")
    if not pack:
        return False, "Not built yet.", 0
    if not os.path.isfile(pack):
        return False, ("%s is not there. If it is on another drive, connect it, then "
                       "Refresh." % pack), 0
    built = ((read_job_file(folder) or {}).get("built")) or {}
    if built.get("pack") and os.path.abspath(built["pack"]) == os.path.abspath(pack):
        if not same_dump(built.get("stamp"), info):
            return False, ("%s was built from another dump or other modules: build it again." %
                           pack), 0
        if old_stamp(built.get("stamp")):
            upgrade_built_stamp(folder, info)
        have = built.get("dlc") or []
        if any(e not in have for e in dlc_built(dlc_scan(info)[1])):
            # A DLC added or changed since the build.
            return False, "The DLC changed since the last build: build it again.", \
                int(built.get("failed") or 0)
        if uam_changed(folder, built):
            # A rebuild compiles only the shaders the new uam changes
            # (tools/shaders/uam/changes.json).
            return False, ("The shader compiler changed since the last build: build it "
                           "again."), int(built.get("failed") or 0)
        return True, pack, int(built.get("failed") or 0)
    advice = chosen_pack_advice(folder, pack)
    if advice:
        return False, advice, 0
    return True, pack, 0


# --- what was copied to the card -------------------------------------------

COPIED_NAME = "copied.json"
COPY_PARTS = ("title", "code", "ini", "pack", "movies", "romfs", "dlc")
COPY_TITLES = {"title": "Title (NSP)", "code": "Game code", "ini": "Game patches (game.ini)",
               "pack": "Shader pack", "movies": "Movie pack", "romfs": "Game data",
               "dlc": "DLC"}


def copied_path(folder):
    return os.path.join(profile_dir(folder), COPIED_NAME)


def read_copied_doc(folder):
    try:
        with open(copied_path(folder)) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def read_copied(folder):
    parts = read_copied_doc(folder).get("parts")
    return parts if isinstance(parts, dict) else {}


def save_copied(folder, parts, card, removed_title=True, card_version=True, card_items=True):
    """removed_title: the title's record from before its file was removed
    on the card (drop_copied), so a copy of the same title asks for no
    reinstall; True keeps the one recorded, None drops it. card_version: the
    version the console starts (card_active_version); card_items: the
    parked versions and DLC on the card (sdftp.py rm_items). For both, True
    keeps the one recorded while the card is the same, None drops it."""
    path = copied_path(folder)
    old = read_copied_doc(folder)
    if removed_title is True:
        removed_title = old.get("removed_title")
    if card_version is True:
        card_version = old.get("card_version") if old.get("card") == card else None
    if card_items is True:
        card_items = old.get("card_items") if old.get("card") == card else None
    doc = {"parts": parts}
    if card:
        doc["card"] = card
    if isinstance(removed_title, dict) and "title" not in parts:
        doc["removed_title"] = removed_title
    if isinstance(card_version, int) and not isinstance(card_version, bool):
        doc["card_version"] = card_version
    if isinstance(card_items, dict):
        doc["card_items"] = card_items
    # One file per process: two writing at once each replace the record
    # whole.
    tmp = "%s.%d.tmp" % (path, os.getpid())
    with open(tmp, "w") as f:
        json.dump(doc, f, indent=1, sort_keys=True)
    os.replace(tmp, path)


def write_copied(folder, now, parts, extra=None):
    """Records `parts` as copied, with what they are now."""
    done = read_copied(folder)
    t = int(time.time())
    for p in parts:
        if now.get(p) is not None:
            done[p] = dict({"stamp": now[p], "time": t}, **((extra or {}).get(p, {})))
    save_copied(folder, done, read_copied_doc(folder).get("card"))


# switch/ounce2nx/card-id on the SD card: which card the copy record is for.
CARD_ID_NAME = "card-id"


def card_id(sd, card):
    """The SD card's ID, written on its first copy."""
    path = "%s/%s" % (sd.ROOT, CARD_ID_NAME)
    data = card.read(path)
    cid = data.decode("ascii", "replace").strip() if data else ""
    if not re.fullmatch(r"[0-9a-f]{32}", cid):
        cid = os.urandom(16).hex()
        card.put_bytes((cid + "\n").encode(), path)
    return cid


def same_card(folder, cid):
    """False when the record is for another SD card; then it starts over
    (nothing counts as copied). A record from before card IDs is taken as
    this card's."""
    old = read_copied_doc(folder).get("card")
    if old and old != cid:
        save_copied(folder, {}, cid, None)
        return False
    if not old:
        save_copied(folder, read_copied(folder), cid)
    return True


def game_ini_hash(folder):
    """The game.ini push would write now (sdftp.py ini_text), hashed. A
    profile of several versions adds each other version's own game.ini
    (sdftp.py other_version_inis), so a change to another version's words is
    copied too: the settings app switches to that one."""
    sd = script("sdftp", "sdftp.py")
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            _, text = sd.ini_text(profile_dir(folder))
            others = sd.other_version_inis(profile_dir(folder))
    except BaseException:  # a profile it refuses: nothing to compare
        return None
    h = hashlib.sha1(text)
    for v, data in others:
        h.update(b"\0%d\0" % v + data)
    return h.hexdigest()


def copy_now(info, folder):
    """Each part as push would copy it now; None: nothing to copy."""
    sd = script("sdftp", "sdftp.py")
    exefs, romfs, _ = dump_paths(info)
    # A dump of another update is not sent: the console would refuse it.
    have_dump = (bool(info["local"].get("exefs")) and os.path.isdir(exefs) and
                 not dump_wrong(info))
    # Only the files push copies (sdftp MODULES): others in the folder are
    # not the game's code.
    code = sorted([n] + (file_stamp(os.path.join(exefs, n)) or [])
                  for n in os.listdir(exefs) if n in sd.MODULES) if have_dump else None
    if code is not None and info["several_versions"]:
        # Each update has its own folder on the card: another one chosen
        # is not on it, though its files may have the same sizes and dates.
        code = [["version", info["version"]]] + code
    now = {
        "title": file_stamp(nsp_path(info)),
        "code": code,
        "ini": game_ini_hash(folder),
        "romfs": romfs if have_dump and os.path.isdir(romfs) else None,
        "pack": None, "movies": None,
    }
    pack = os.path.expanduser(info["local"].get("shader_pack") or "")
    if pack and os.path.isfile(pack):
        pdir = os.path.dirname(os.path.abspath(pack))
        now["pack"] = ([os.path.abspath(pack)] + [file_stamp(p) for p in sd.pack_parts(pack)] +
                       [file_stamp(os.path.join(pdir, sd.PACK_FIX_NAME)),
                        file_stamp(os.path.join(pdir, sd.SBUF_NAME))])
        # Only when it is there, so records made before the table stay equal.
        if os.path.isfile(os.path.join(pdir, sd.GSFOLD_NAME)):
            now["pack"].append(file_stamp(os.path.join(pdir, sd.GSFOLD_NAME)))
    movies = os.path.expanduser(info["local"].get("movie_pack") or "")
    if movies and os.path.isfile(movies):
        now["movies"] = [os.path.abspath(movies), file_stamp(movies)]
    now["dlc"] = dlc_copy_stamp(info, folder, have_dump)
    return now


def dlc_copy_stamp(info, folder, have_dump):
    """The DLC part as push-dlc would copy it now: [[id, version, files,
    bytes, newest]] of the DLC that are on; [] for none after a copy with
    some (the card's are turned off then); None: nothing to copy, or the
    DLC or the game's dump not there to tell."""
    chosen = os.path.expanduser(info["local"].get("dlc") or "")
    if not have_dump or (chosen and not os.path.isdir(chosen)):
        return None
    stamp = [[d["id"], d["version"], d["files"], d["bytes"], d["newest"]]
             for d in dlc_scan(info)[1] if d["on"]]
    old = read_copied(folder).get("dlc")
    return stamp if stamp or (isinstance(old, dict) and old.get("stamp")) else None


def title_icon(info):
    """The icon built into the title (pack-game.py's <name>.nsp.json)."""
    try:
        with open(nsp_path(info) + ".json") as f:
            return json.load(f).get("icon")
    except (OSError, ValueError, AttributeError):
        return None


def copied_code_stamp(stamp, modules):
    """A game code copy record's stamp with only the files push copies (and the version
    entry): records from before the stamp left the other files out still
    list them."""
    if not isinstance(stamp, list):
        return stamp
    return [e for e in stamp
            if isinstance(e, list) and e and (e[0] == "version" or e[0] in modules)]


def card_version(info, folder):
    """The version the console starts, as the last card read found it
    (card_active_version), for a profile of several versions; else None."""
    v = read_copied_doc(folder).get("card_version") if info["several_versions"] else None
    return v if isinstance(v, int) and not isinstance(v, bool) else None


def copy_state(info, folder, now=None):
    now = now if now is not None else copy_now(info, folder)
    done = read_copied(folder)
    modules = script("sdftp", "sdftp.py").MODULES
    # The console starts another version than the one chosen here (switched
    # in the settings app): the next copy switches it back, so the code and
    # game.ini count as changed (push-ini parks and restores the folders).
    cv = card_version(info, folder)
    switched = cv is not None and info["version"] is not None and cv != info["version"]
    parts = []
    for pid in COPY_PARTS:
        cur, old = now.get(pid), done.get(pid)
        if cur is None:
            if pid == "movies" and isinstance(old, dict):
                status = "removed"  # copied before, none now: off the card
            elif pid in ("pack", "movies") or (
                    pid == "dlc" and not (isinstance(old, dict) and old.get("stamp"))):
                continue  # none chosen or built: not part of the game yet
            else:
                status = "missing"
        elif not isinstance(old, dict):
            status = "never"
        elif (copied_code_stamp(old.get("stamp"), modules) if pid == "code"
              else old.get("stamp")) != cur:
            status = "changed"
        else:
            status = "copied"
        if status == "copied" and switched and pid in ("code", "ini"):
            status = "changed"
        parts.append({"id": pid, "title": COPY_TITLES[pid], "status": status,
                      "time": old.get("time") if isinstance(old, dict) else None})
    return parts


def job_failure_from_log(log, start):
    """The error the job wrote last, from its log."""
    try:
        with open(log, "rb") as f:
            f.seek(start)
            lines = f.read().decode("utf-8", "replace").splitlines()
    except OSError:
        return "The build ended at once."
    for line in reversed(lines):
        try:
            o = json.loads(line)
        except ValueError:
            continue
        if o.get("t") == "error":
            return o.get("text") or "The build ended at once."
    return (lines[-1] if lines else "") or "The build ended at once."


def cmd_shaders(args):
    """Starts building the game's shader pack in the background."""
    if len(args) != 1:
        raise Failure("usage", "usage: shaders <folder>")
    folder = args[0]
    profile_dir(folder)
    info = game_info(folder)
    ok, why = dump_check(info)
    if not ok:
        raise Failure("no_dump", why, "Choose the dump first.")
    if job_running(folder, job_version(folder)):
        raise Failure("running", "The shader pack is being built already.")
    # The job (started below) keeps this dump and its version.
    exefs = info["local"].get("exefs") or ""
    pm = profile_mod()
    pin_version(folder, pm.version_for(profile_dir(folder), exefs)
                if info["several_versions"] else None)
    os.environ[JOB_DUMP_ENV] = exefs
    os.environ[JOB_DLC_ENV] = json.dumps(job_dlc(info))
    check_output()
    if info["loads_modules"] and not have_modules(info):
        raise Failure("no_modules", "This game loads code at run time, and some of its shaders "
                      "are in that code.", "Fetch the modules first (the step above).")
    if not os.environ.get("O2N_SHBUILD"):
        checks = {c["id"]: c for c in doctor_checks()}
        missing = [checks[i]["title"] for i in ("shader_tools", "dotnet", "shader_python")
                   if checks[i]["status"] != "ok"]
        if missing:
            raise Failure("no_tools", "Missing: %s." % ", ".join(missing),
                          "Set them up under Setup.")
    d = job_dir(folder)
    os.makedirs(d, exist_ok=True)
    free = free_bytes(d)
    log = os.path.join(d, JOB_LOG)
    if os.path.isfile(log) and os.path.getsize(log) > LOG_KEEP:
        os.replace(log, log + ".1")
    start = os.path.getsize(log) if os.path.isfile(log) else 0
    run_id = "%x-%x" % (int(time.time() * 1000), os.getpid())
    argv = [sys.executable, "-I", "-X", "utf8", os.path.abspath(__file__), "--repo", REPO, "job-run",
            "shaders", folder, run_id]
    out = open(log, "ab")
    kw = {"stdin": subprocess.DEVNULL, "stdout": out, "stderr": subprocess.STDOUT,
          "cwd": REPO}
    if os.name == "nt":
        # Its own group, outside the front end's job object: it keeps
        # running when the app closes.
        kw["creationflags"] = 0x00000008 | 0x00000200 | 0x01000000
    else:
        kw["start_new_session"] = True
    try:
        p = subprocess.Popen(argv, **kw)
    except OSError:
        if os.name != "nt":
            raise
        # A job object that allows no breakaway: the build then ends with
        # the app.
        kw["creationflags"] &= ~0x01000000
        p = subprocess.Popen(argv, **kw)
    out.close()
    # Back only once the job runs: a watch started right after must not
    # find the last build's state.
    deadline = time.time() + 30
    while (read_job_file(folder) or {}).get("id") != run_id:
        if p.poll() is not None:
            raise Failure("job_failed", redact(job_failure_from_log(log, start)),
                          "The Activity page has its output.")
        if time.time() > deadline:
            raise Failure("job_failed", "The build did not start within 30 s.")
        time.sleep(0.1)
    mem = total_memory()
    return {"started": True, "dir": d, "free": free,
            "low_space": free is not None and free < WORK_FREE,
            "low_memory": bool(mem) and mem < 16 << 30}


PROGRESS = [
    (re.compile(r"o2n_shextract: (\d+)/(\d+) files"), "extract", "files",
     "Part 1 of 3, finding the shaders"),
    (re.compile(r"o2n_shbuild: translated (\d+) of (\d+)(?:, about (\d+) s left)?"), "translate",
     "shaders", "Part 2 of 3, translating"),
    (re.compile(r"o2n_shbuild: compiled (\d+) of (\d+)(?:, about (\d+) s left)?"), "compile",
     "sources", "Part 3 of 3, compiling"),
    # o2n_shbuild's second version of each shader (without one translator step)
    (re.compile(r"o2n_shbuild: second version: translated (\d+) of (\d+)(?:, about (\d+) s left)?"),
     "translate", "shaders", "Part 3 of 3, second version: translating"),
    (re.compile(r"o2n_shbuild: second version: compiled (\d+) of (\d+)(?:, about (\d+) s left)?"),
     "compile", "sources", "Part 3 of 3, second version: compiling"),
]


def time_left_text(secs, this_part=False):
    """"about 1 h 35 min left": rounded to 5 minutes from 10 minutes on."""
    secs = max(int(secs), 0)
    if secs < 60:
        t = "less than a minute"
    else:
        m = (secs + 30) // 60
        if m >= 10:
            m = (m + 2) // 5 * 5
        h, m = divmod(m, 60)
        t = "about " + " ".join(x for x in ("%d h" % h if h else "", "%d min" % m if m else "")
                                if x)
    return t + " left" + (" in this part" if this_part else "")


def run_tool(folder, step, argv):
    write_job(folder, step=step)
    emit("log", level="info", text=redact("%s: %s" % (step, " ".join(
        os.path.basename(a) if os.path.isabs(a) and a.endswith(".py") else a for a in argv))))
    p = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True, errors="replace", cwd=REPO)
    last = ""
    for line in p.stdout:
        line = line.rstrip()
        if not line:
            continue
        last = line
        for pat, task, unit, text in PROGRESS:
            m = pat.search(line)
            if m:
                extra = {}
                if m.lastindex and m.lastindex >= 3 and m.group(3):
                    # The compile follows a translation; the first
                    # version's compile is not the last part when a second
                    # version follows.
                    more = task == "translate" or (
                        os.environ.get("O2N_SHADER_BEST_OF_TWO", "").strip() == "1" and
                        "second version" not in text)
                    extra = {"eta": int(m.group(3)),
                             "left": time_left_text(int(m.group(3)), more)}
                emit("progress", task=task, done=int(m.group(1)), total=int(m.group(2)),
                     unit=unit, text=text, **extra)
                break
        else:
            emit("log", level="info", text=redact(line))
    rc = p.wait()
    if rc != 0:
        raise Failure("tool_failed", redact("%s stopped (exit %d): %s" % (step, rc, last)),
                      "The Activity page has its output.")


def summary_skipped(path):
    """The 'skipped:' lines of the extractor's summary.txt: [(count, why)]."""
    out, inside = [], False
    try:
        with open(path) as f:
            for line in f:
                if line.startswith("skipped:"):
                    inside = True
                elif inside and line.startswith("  "):
                    n, _, why = line.strip().partition(" ")
                    if n.isdigit():
                        out.append((int(n), why))
                elif inside:
                    break
    except OSError:
        pass
    return out


def build_options():
    """The front end's shader build settings as o2n_shbuild.py options: a
    value that is unset or not a positive number leaves its default."""
    out = []
    jobs = os.environ.get("O2N_SHADER_JOBS", "").strip()
    if jobs.isdigit() and int(jobs) > 0:
        out += ["-j", str(int(jobs))]
    mem = os.environ.get("O2N_SHADER_MEM_GIB", "").strip()
    try:
        if mem and float(mem) > 0:
            out += ["--mem-gib", mem]
    except ValueError:
        pass
    if os.environ.get("O2N_SHADER_BEST_OF_TWO", "").strip() == "1":
        out.append("--best-of-two")
    if os.environ.get("O2N_SHADER_FIX_PACK", "").strip() == "1":
        out.append("--fix-pack")
    return out


def cmd_job_run(args):
    """The job itself (started by 'shaders'; its output is the job log)."""
    if len(args) != 3 or args[0] != "shaders":
        raise Failure("usage", "usage: job-run shaders <folder> <id>")
    folder, run_id = args[1], args[2]
    profile_dir(folder)
    pin_version(folder)  # the version the start chose (inherited), else now
    d = job_dir(folder)
    os.makedirs(d, exist_ok=True)
    lock = JobLock(d)
    if not lock.acquire():
        raise Failure("running", "The shader pack is being built already.")
    awake = None
    if sys.platform == "darwin":
        # A build takes hours; a Mac left alone would sleep and stop it.
        # caffeinate holds the system awake while this process lives (-w),
        # and it is a child of this process, not the job's command itself:
        # job-stop signals this process's group.
        try:
            awake = subprocess.Popen(["/usr/bin/caffeinate", "-i", "-w", str(os.getpid())],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        except OSError:
            pass
    try:
        log = os.path.join(d, JOB_LOG)
        write_job(folder, id=run_id, kind="shaders", state="running", pid=os.getpid(),
                  started=time.time(), ended=None,
                  log_from=os.path.getsize(log) if os.path.isfile(log) else 0,
                  step="start", error="", fix=None, failed=None, skipped=0, pack="")
        info = game_info(folder)
        if os.environ.get(JOB_DUMP_ENV):
            info["local"]["exefs"] = os.environ[JOB_DUMP_ENV]
        exefs, romfs, _ = dump_paths(info)
        stamp = dump_stamp(info)
        try:
            dlc = [(int(i), str(r), e) for i, r, e in json.loads(os.environ[JOB_DLC_ENV])]
        except (KeyError, ValueError, TypeError):
            dlc = job_dlc(info)
        extract_dir = os.path.join(d, "extract")
        build_dir = os.path.join(d, "build")
        keep_built_uam(folder, build_dir)
        # Into the output folder when one is chosen (kept for this build
        # even if the choice changes meanwhile).
        pack = profile_mod().pack_path(folder, work_version(folder)) or \
            os.path.join(d, "shaders.pack")
        os.makedirs(os.path.dirname(pack), exist_ok=True)
        extract, build, vpy = tool_paths()
        if not os.path.isfile(vpy):
            vpy = sys.executable
        # The extraction is kept while the dump, its modules and the
        # extractor are the same.
        want = {"dump": stamp, "extractor": file_hash(extract)}
        if dlc:  # only with DLC, so extractions from before DLC stay
            want["dlc"] = [e for _i, _r, e in dlc]
        stamp_file = os.path.join(extract_dir, "stamp.json")
        try:
            with open(stamp_file) as f:
                had = json.load(f)
            kept = (isinstance(had, dict) and had.get("extractor") == want["extractor"] and
                    same_dump(had.get("dump"), info) and
                    had.get("dlc", []) == want.get("dlc", []) and
                    os.path.isfile(os.path.join(extract_dir, "summary.txt")))
        except (OSError, ValueError):
            had, kept = None, False
        if kept and had != want:
            # A record of the dump's place: by content from now on.
            with open(stamp_file + ".tmp", "w") as f:
                json.dump(want, f)
            os.replace(stamp_file + ".tmp", stamp_file)
        if kept:
            emit("log", level="info", text="extract: kept (the dump%s and the extractor are "
                 "the same as last time)" % (", its DLC" if dlc else ""))
        else:
            if os.path.isfile(stamp_file):
                os.unlink(stamp_file)
            run_tool(folder, "extract", [vpy, "-I", extract] +
                     [x for i, r, _e in dlc for x in ("--romfs", "dlc%d=%s" % (i, r))] +
                     [exefs, romfs, extract_dir])
            with open(stamp_file + ".tmp", "w") as f:
                json.dump(want, f)
            os.replace(stamp_file + ".tmp", stamp_file)
        skipped = summary_skipped(os.path.join(extract_dir, "summary.txt"))
        for n, why in skipped:
            emit("log", level="warn", text="extract skipped %d: %s" % (n, why))
        write_job(folder, skipped=sum(n for n, _ in skipped))
        try:
            with open(os.path.join(extract_dir, "shaders.tsv")) as f:
                found = sum(1 for _ in f) - 1  # the header line
        except OSError:
            found = 0
        if found <= 0:
            raise Failure("no_shaders", "The extractor found no shaders in the dump.",
                          "It does not read this game's shader files yet.")
        run_tool(folder, "build", [sys.executable, "-I", build, "--profile",
                                   profile_dir(folder), "--pack", pack] + build_options() +
                 [extract_dir, build_dir])
        failed = 0
        try:
            with open(os.path.join(build_dir, "failed.txt")) as f:
                failed = sum(1 for l in f if l.strip())
        except OSError:
            pass
        choose_pack(folder, "shader_pack", pack)
        ended = time.time()
        built = {"pack": pack, "stamp": stamp, "failed": failed, "ended": ended}
        if dlc:
            built["dlc"] = [e for _i, _r, e in dlc]
        uam, uam_id = read_tools_stamp(build_dir)  # the uam that built it
        built.update({k: v for k, v in (("uam", uam), ("uam_id", uam_id)) if v})
        write_job(folder, state="done", step="done", failed=failed, pack=pack, ended=ended,
                  built=built)
        return {"pack": pack, "failed": failed}
    except Failure as e:
        write_job(folder, state="failed", error=e.text, fix=e.fix or None, ended=time.time())
        raise
    except Exception as e:
        write_job(folder, state="failed", error=redact(str(e)), ended=time.time())
        raise
    finally:
        lock.release()
        if awake:
            awake.terminate()
            awake.wait()


def cmd_job_status(args):
    if len(args) != 1:
        raise Failure("usage", "usage: job-status <folder>")
    profile_dir(args[0])
    pin_version(args[0], job_version(args[0]))
    return {"job": read_job(args[0])}


def cmd_job_watch(args):
    """Follows the job log from the job's start until it ends: its progress
    and log lines, then the job's state as the result."""
    if len(args) != 1:
        raise Failure("usage", "usage: job-watch <folder>")
    folder = args[0]
    profile_dir(folder)
    pin_version(folder, job_version(folder))
    job = read_job(folder)
    if not job:
        raise Failure("no_job", "No shader pack has been built here yet.")
    log = os.path.join(job_dir(folder), JOB_LOG)
    pos = job.get("log_from", 0)
    buf = b""
    while True:
        alive = job_running(folder)
        try:
            with open(log, "rb") as f:
                f.seek(pos)
                chunk = f.read()
        except OSError:
            chunk = b""
        pos += len(chunk)
        buf += chunk
        # On reconnect the log can contain tens of thousands of updates.
        # Split once and only repaint the latest progress in each batch.
        lines = buf.split(b"\n")
        buf = lines.pop()
        latest = None
        for line in lines:
            try:
                o = json.loads(line.decode("utf-8", "replace"))
            except ValueError:
                o = {"t": "log", "level": "warn", "text": line.decode("utf-8", "replace")}
            t = o.get("t")
            if t == "progress":
                latest = o
            elif t == "log":
                emit(t, **{k: v for k, v in o.items() if k != "t"})
            elif t == "error":
                emit("log", level="warn", text=o.get("text", ""))
        if latest:
            emit("progress", **{k: v for k, v in latest.items() if k != "t"})
        if not alive and not chunk:
            break
        time.sleep(0.5)
    job = read_job(folder)
    if job.get("state") == "failed":
        raise Failure("job_failed", job.get("error") or "The build stopped.",
                      job.get("fix") or "The Activity page has its output.")
    if job.get("state") == "stopped":
        raise Failure("job_stopped", "The build was stopped before it ended.",
                      "Build again: it continues where it stopped.")
    return {"job": job}


def cmd_job_stop(args):
    if len(args) != 1:
        raise Failure("usage", "usage: job-stop <folder>")
    folder = args[0]
    profile_dir(folder)
    pin_version(folder, job_version(folder))
    if not job_running(folder):
        return {"stopped": False}
    # The holder writes its own ID first thing; until then, wait.
    deadline = time.time() + 10
    job = read_job_file(folder) or {}
    while job.get("state") != "running" and time.time() < deadline:
        time.sleep(0.1)
        job = read_job_file(folder) or {}
    pid = int(job.get("pid") or 0)
    if not pid or not job_running(folder):
        return {"stopped": False}
    if os.name == "nt":
        subprocess.run(["taskkill", "/T", "/F", "/PID", str(pid)], capture_output=True)
    else:
        import signal
        try:
            os.killpg(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        deadline = time.time() + 15
        while job_running(folder) and time.time() < deadline:
            time.sleep(0.2)
        if job_running(folder):
            try:
                os.killpg(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
    deadline = time.time() + 10
    while job_running(folder) and time.time() < deadline:
        time.sleep(0.2)
    if job_running(folder):
        raise Failure("stop_failed", "The build did not stop.")
    write_job(folder, state="stopped", ended=time.time())
    return {"stopped": True}


# --- the card -----------------------------------------------------------

class CardProgress:
    """o2n_card's progress, as progress lines: at most four a second over
    all files (files found the same on the card come many a second), and
    the line that ends a copy (a file, or all of the game data)."""

    last = 0.0  # when the last line went, for any file

    def __init__(self, name, size, done_before, total):
        self.name, self.size, self.before, self.total = name, size, done_before, total
        self.sent, self.skip = 0, 0

    def __call__(self, n):
        self.sent += n
        now = time.time()
        done = self.before + self.skip + self.sent
        if now - CardProgress.last < 0.25 and done < self.total:
            return
        CardProgress.last = now
        emit("progress", task="copy", done=done, total=self.total, unit="bytes",
             text=self.name)


def open_card(via):
    sd = script("sdftp", "sdftp.py")
    sd.REPO = REPO  # build/ and games/ of the checkout read (--repo)
    oc = sd.o2n_card
    oc.Progress = CardProgress
    via = via or os.environ.get("O2N_VIA")
    try:
        return sd, oc.open_card(via)
    except oc.CardError as e:
        # What helps depends on the way: FTP, USB or a card folder.
        way = (via or "ftp").strip()
        if way == "mtp" and sys.platform == "darwin":
            fix = "Start DBI MTP and close Android File Transfer on the Mac."
        else:
            fix = fix_for("console" if way == "ftp" else
                          "console_usb" if way in ("usb", "mtp") else "console_folder")
        raise Failure("no_card", redact(str(e)), fix)


def with_card(via, fn):
    sd, card = open_card(via)
    try:
        with scripts_output():
            return fn(sd, card)
    except sd.o2n_card.CardError as e:
        raise Failure("card_error", redact(str(e)))
    finally:
        try:
            card.close()
        except Exception:
            pass


def cmd_card(args, via):
    def fn(sd, card):
        root = sd.ROOT if hasattr(sd, "ROOT") else "/switch/ounce2nx"
        games = sorted(n for n in card.list(root + "/games")) if card.exists(root) else []
        names = [posixpath_base(g) for g in games]
        dropped, followed = reconcile_copied(sd, card, names) if card.exists(root) else ({}, {})
        return {"reachable": True, "ounce2nx": card.exists(root), "games": names,
                "dropped": dropped, "followed": followed}
    return with_card(via, fn)


def reconcile_copied(sd, card, on_card, folders=None):
    """Brings each game's copy record (or those of `folders`) up to the
    card, when the record is this card's: parts removed on the console (the
    settings app's Remove) come off it, DLC turned on or off there are taken
    over (follow_dlc) and the version the console starts is kept
    (card_active_version). Returns (dropped, followed): {folder: [parts]}
    and {folder: {"dlc_on", "dlc_off", "card_version"}} of what changed.
    Reads the card only."""
    cid = read_card_id(sd, card)
    out, followed = {}, {}
    d = games_dir()
    if folders is None:
        folders = sorted(os.listdir(d)) if os.path.isdir(d) else []
    for folder in folders:
        if not os.path.isfile(os.path.join(d, folder, "profile.ini")):
            continue
        done = read_copied(folder) if os.path.isfile(copied_path(folder)) else {}
        if not cid or read_copied_doc(folder).get("card") != cid:
            continue
        try:
            prof = sd.read_profile(os.path.join(d, folder))
        except SystemExit:
            continue
        if not done:
            # Nothing on the record (an uninstall): only what is left on the
            # card to remove one by one, and the version it starts.
            items = sd.rm_items(card, prof["folder"]) if prof["folder"] in on_card else \
                {"parked": [], "dlc": []}
            got = {}
            cv = card_active_version(sd, card, prof["folder"]) \
                if sd.o2n_profile.versions(os.path.join(d, folder)) and \
                prof["folder"] in on_card else None
            if set_card_version(folder, cv):
                got["card_version"] = cv
            if set_card_items(folder, items):
                got["card_items"] = items
            if got:
                followed[folder] = got
            continue
        title = sd.o2n_profile.title_name(prof["name"], prof["folder"])
        # A stopped copy's .part file and the modules the game saved are not
        # the copied part.
        parts = [p for p in sd.RM_PARTS if p != "fix"] if prof["folder"] in on_card else ["title"]
        have = {p for p, path in sd.rm_targets(card, prof["folder"], title, parts)
                if not path.endswith(".part") and not path.endswith("/modules")}
        several = bool(sd.o2n_profile.versions(os.path.join(d, folder)))
        if prof["folder"] in on_card:
            names = card.list("%s/games/%s" % (sd.ROOT, prof["folder"]))
            if "game.ini" in names:
                have.add("ini")
            if "shaders.pack" not in names:
                have.discard("pack")
            if several:
                # The code and data copied are one version's: they count
                # only while its own folder (active or parked) holds them.
                for part, subs in (("code", ("exefs",)), ("romfs", ("romfs", sd.ROMFS_PACK_DIR))):
                    v = copied_version(sd, done.get(part), part)
                    if v is not None and not version_holds(sd, card, prof["folder"], v, subs):
                        have.discard(part)
                # The game.ini copied goes into the code's version folder
                # too (the settings app switches to it): without it there,
                # the patches are due again.
                v = copied_version(sd, done.get("code"), "code")
                if v is not None and not version_holds(sd, card, prof["folder"], v,
                                                       ("game.ini",)):
                    have.discard("ini")
        gone = [p for p in COPY_PARTS if p in done and p not in have]
        if gone:
            drop_copied(folder, gone)
            out[folder] = gone
        got = {}
        items = sd.rm_items(card, prof["folder"]) if prof["folder"] in on_card else \
            {"parked": [], "dlc": []}
        if prof["folder"] in on_card:
            try:
                got = follow_dlc(sd, card, folder, prof["folder"], game_info(folder))
            except Failure:
                got = {}
            # A DLC removed on the console (neither <id> nor <id>.off left)
            # goes again with the next copy.
            rec = read_copied(folder).get("dlc")
            stamp = rec.get("stamp") if isinstance(rec, dict) else None
            ids = [e[0] for e in stamp if isinstance(e, list) and e and e[0] not in items["dlc"]] \
                if isinstance(stamp, list) else []
            if ids and drop_copied_dlc(folder, ids):
                out[folder] = out.get(folder, []) + ([] if "dlc" in out.get(folder, []) else
                                                     ["dlc"])
        cv = card_active_version(sd, card, prof["folder"]) \
            if several and prof["folder"] in on_card else None
        if set_card_version(folder, cv):
            got["card_version"] = cv
        if set_card_items(folder, items):
            got["card_items"] = items
        if got:
            followed[folder] = got
    return out, followed


# --- following the console -------------------------------------------------
# The settings app switches a game's version and turns its DLC on or off on
# the card. The card read (card, and each push before it copies) takes that
# over when the copy record is this card's: a DLC turned on or off, unless
# a change made here waits for its copy, and the version the console starts
# (card_version). The version chosen here never follows the card: a copy
# switches the console back.

def card_active_version(sd, card, folder):
    """The version of the game the console starts, as the runtime picks it
    (src/common/dump.c): the highest updates/<n> (digits only) with
    exefs/main, else base with exefs/main; None when there is neither."""
    top = "%s/games/%s" % (sd.ROOT, folder)
    best = None
    for n in card.list(top + "/updates"):
        if re.fullmatch(r"[0-9]+", n) and int(n) <= 0xFFFFFFFF and \
                (best is None or int(n) > best) and \
                card.size("%s/updates/%s/exefs/main" % (top, n)) is not None:
            best = int(n)
    if best is None and card.size(top + "/base/exefs/main") is not None:
        best = 0
    return best


def set_card_version(folder, version):
    """Keeps the version the console starts in the copy record; True when it
    changed."""
    doc = read_copied_doc(folder)
    if doc.get("card_version") == version:
        return False
    save_copied(folder, read_copied(folder), doc.get("card"), card_version=version)
    return True


def set_card_items(folder, items):
    """Keeps the parked versions and DLC on the card (sdftp.py rm_items) in
    the copy record; True when they changed."""
    doc = read_copied_doc(folder)
    if doc.get("card_items") == items:
        return False
    save_copied(folder, read_copied(folder), doc.get("card"), card_items=items)
    return True


def card_items(folder):
    """The parked versions and DLC on the card as the last card read found
    them: {"parked": [numbers], "dlc": [IDs]}; None when not known."""
    items = read_copied_doc(folder).get("card_items")
    if not isinstance(items, dict):
        return None
    parked = items.get("parked")
    dlc = items.get("dlc")
    if not isinstance(parked, list) or not isinstance(dlc, list) or \
            not all(isinstance(v, int) and not isinstance(v, bool) and v >= 0 for v in parked) or \
            not all(isinstance(i, str) and re.fullmatch(r"[0-9a-f]{16}", i) for i in dlc):
        return None
    return {"parked": parked, "dlc": dlc}


def drop_copied_dlc(folder, ids):
    """Takes single DLC off the copy record (removed from the card): while
    they are on here, the DLC part is due again. True when one was there."""
    done = read_copied(folder)
    rec = done.get("dlc")
    stamp = rec.get("stamp") if isinstance(rec, dict) else None
    if not isinstance(stamp, list):
        return False
    keep = [e for e in stamp if not (isinstance(e, list) and e and e[0] in ids)]
    if len(keep) == len(stamp):
        return False
    done["dlc"] = dict(rec, stamp=keep)
    save_copied(folder, done, read_copied_doc(folder).get("card"))
    return True


def copied_version(sd, part, pid):
    """The version a copy record's code or data part was copied from (a
    profile of several versions), else None."""
    stamp = part.get("stamp") if isinstance(part, dict) else None
    if pid == "code" and isinstance(stamp, list):
        v = next((e[1] for e in stamp if isinstance(e, list) and len(e) == 2 and
                  e[0] == "version"), None)
        return v if isinstance(v, int) else None
    if pid == "romfs" and isinstance(stamp, str):
        return sd.o2n_profile.dump_version(os.path.join(os.path.dirname(stamp), "exefs"))
    return None


def version_holds(sd, card, folder, version, names):
    """Whether one of the version's folders on the card (base or
    updates/<n>, parked ones too) holds one of `names`."""
    top = "%s/games/%s" % (sd.ROOT, folder)
    if version == 0:
        subs = [n for n in card.list(top) if n == "base" or n.startswith("base" + sd.PARKED)]
    else:
        subs = ["updates/" + n for n in card.list(top + "/updates")
                if n == str(version) or n.startswith("%d%s" % (version, sd.PARKED))]
    return any(n in card.list("%s/%s" % (top, sub)) for sub in subs for n in names)


def follow_dlc(sd, card, folder, game, info):
    """Takes over the DLC turned on or off on the console. Each DLC has
    three states: the copy record's (on: in the DLC part's stamp),
    local.ini's (dlc_off) and the card's (<id>: on, <id>.off: off). Where
    local.ini matches the record and the card differs, local.ini and the
    record take the card's (no copy is due for it); where local.ini differs
    from the record, the change made here waits for its copy. Returns
    {"dlc_on": [...], "dlc_off": [...]} of the DLC taken over."""
    rec = read_copied(folder).get("dlc")
    stamp = rec.get("stamp") if isinstance(rec, dict) else None
    if not isinstance(stamp, list):
        return {}
    items = [x for x in dlc_scan(info)[1] if x["kind"] != "refused"]
    names = {n.lower() for n in card.list("%s/games/%s/%s" % (sd.ROOT, game, sd.DLC_DIR))}
    old = {e[0]: e for e in stamp if isinstance(e, list) and e and isinstance(e[0], str)}
    on, off = [], []
    for x in items:
        i = x["id"]
        at = True if i in names else False if i + sd.DLC_OFF in names else None
        if at is None or x["on"] != (i in old) or at == (i in old):
            continue
        (on if at else off).append(i)
    if not on and not off:
        return {}
    # local.ini as it is now, not as it was before the card was read: a DLC
    # ticked or unticked here meanwhile keeps its choice.
    now_off = read_keys(profile_dir(folder))[0].get("dlc_off") or ""
    words = [w.lower() for w in now_off.replace(",", " ").split() if sd.DLC_ID_RE.fullmatch(w)]
    cmd_set_local([folder, "dlc_off=" + " ".join(sorted(
        {w for w in words if w not in on} | set(off)))])
    # In the order dlc_copy_stamp gives; a DLC kept on keeps its entry, so
    # one changed here since still shows as changed.
    found = {x["id"] for x in items}
    new = [[x["id"], x["version"], x["files"], x["bytes"], x["newest"]] if x["id"] in on
           else old[x["id"]] for x in items if x["id"] in on or (x["id"] in old and
                                                               x["id"] not in off)]
    new += [e for i, e in old.items() if i not in found]
    done = read_copied(folder)
    done["dlc"] = dict(done["dlc"], stamp=new)
    save_copied(folder, done, read_copied_doc(folder).get("card"))
    return {k: v for k, v in (("dlc_on", on), ("dlc_off", off)) if v}


def posixpath_base(p):
    return p.rstrip("/").rsplit("/", 1)[-1]


PUSH = {
    "game": "cmd_push_game", "ini": "cmd_push_ini", "nsp": "cmd_push_nsp",
    "fix": "cmd_push_fix", "movies": "cmd_push_movies", "romfs": "cmd_push_romfs",
    "pack": "cmd_push_pack", "code": "cmd_push_code", "dlc": "cmd_push_dlc",
}


# The parts each push copies (recorded in copied.json); fix alone records
# nothing, since the pack's record holds the pack and its fix pack together.
PUSH_RECORDS = {"game": ("title", "code", "ini", "pack", "movies"), "nsp": ("title",),
                "ini": ("ini",), "movies": ("movies",), "romfs": ("romfs",), "fix": (),
                "pack": ("pack",), "code": ("code",), "dlc": ("dlc",)}


def changed_pushes(parts):
    """The pushes that bring the card up to date, cheapest first covered."""
    st = {p["id"]: p["status"] for p in parts}
    stale = ("never", "changed")
    # Without the dump (a drive not connected) the rest still goes: a new
    # title or game.ini needs no dump.
    # Each part on its own: a new pack needs no new title on the console,
    # and goes while the title is not built.
    todo = [push for pid, push in (("code", "code"), ("title", "nsp"), ("ini", "ini"),
                                   ("pack", "pack"), ("movies", "movies"), ("romfs", "romfs"),
                                   ("dlc", "dlc"))
            if st.get(pid) in stale]
    if st.get("movies") == "removed":
        todo.append("unmovies")
    if not todo and st.get("title") == "missing":
        raise Failure("no_nsp", "The title is not built yet.", "Build the title first.")
    return todo


def remove_movies(sd, card, d, folder):
    """Takes the movie pack off the card (none is chosen any more) and out
    of the copy record."""
    path = "%s/games/%s/%s" % (sd.ROOT, read_keys(d)[0].get("folder", folder), sd.MOVIES_NAME)
    if card.exists(path):
        card.remove(path)
    done = read_copied(folder)
    done.pop("movies", None)
    save_copied(folder, done, read_copied_doc(folder).get("card"))


# --- Remove ------------------------------------------------------------------
# Card parts (sdftp.py rm-game, the settings app's Remove) and the copy record
# parts each takes off: a removed part counts as not copied. fix takes the
# pack's record, which holds the pack and its fix pack together.
REMOVE_RECORDS = {"romfs": ("romfs",), "other": (), "dlc": ("dlc",), "code": ("code",),
                  "pack": ("pack",),
                  "fix": ("pack",),
                  "movies": ("movies",), "logs": (), "settings": (), "title": ("title",),
                  "all": COPY_PARTS}
# "other": offered only for a profile of several versions (remove_titles).
REMOVE_TITLES = (("romfs", "Game data"), ("other", "Other versions"), ("dlc", "DLC"),
                 ("code", "Game code"),
                 ("pack", "Shader pack"),
                 ("fix", "Shader fix pack"), ("movies", "Movie pack"), ("logs", "Logs"),
                 ("settings", "Settings"), ("title", "Title (NSP)"))


def remove_card_rows(info, folder):
    """The rows of Remove for the card: each part, but a row for each parked
    version and each DLC the last card read found (other:<version>,
    dlc:<ID>); while that is not known, Other versions (a profile of several
    versions) and DLC whole."""
    items = card_items(folder)
    rows = []
    for p, t in REMOVE_TITLES:
        if p == "other" and items is not None:
            for v in items["parked"]:
                name = info.get("version_names", {}).get(str(v))
                rows.append({"id": "other:%s" % ("base" if v == 0 else v),
                             "title": "Version " + name if name else
                             "Base game" if v == 0 else "Update %d" % v})
        elif p == "dlc" and items is not None:
            rows += [{"id": "dlc:" + i, "title": "DLC %d" % (int(i, 16) & 0xFFF)}
                     for i in items["dlc"]]
        elif p != "other" or info["several_versions"]:
            rows.append({"id": p, "title": t})
    return rows


def read_card_id(sd, card):
    """The SD card's ID, or None: never written here."""
    data = card.read("%s/%s" % (sd.ROOT, CARD_ID_NAME))
    cid = data.decode("ascii", "replace").strip() if data else ""
    return cid if re.fullmatch(r"[0-9a-f]{32}", cid) else None


def record_is_cards(folder, cid):
    """The copy record is this card's (or from before card IDs)."""
    old = read_copied_doc(folder).get("card")
    return not old or (cid is not None and old == cid)


def drop_copied(folder, parts, keep_title=True):
    """keep_title False: an uninstall, after which the installed title is
    deleted too (a copy then asks for an install)."""
    done = read_copied(folder)
    if any(p in done for p in parts) or not keep_title:
        title = done.get("title") if "title" in parts else True
        title = title if keep_title else None
        for p in parts:
            done.pop(p, None)
        save_copied(folder, done, read_copied_doc(folder).get("card"),
                    title if isinstance(title, dict) or title is None else True)


def remove_parts(args):
    """The parts asked for; a single version or DLC is other:<version> or
    dlc:<ID> (sdftp.py rm_item)."""
    if len(args) != 2:
        raise Failure("usage", "usage: remove <folder> <part>[,<part>...] [--dry-run]; parts: "
                      "%s, or all; other:<version> and dlc:<ID> one version or DLC" %
                      " ".join(p for p in REMOVE_RECORDS if p != "all"))
    sd = script("sdftp", "sdftp.py")
    parts = [p.lower() if p.startswith("dlc:") else p for p in args[1].split(",") if p]
    if not parts or any(p not in REMOVE_RECORDS and sd.rm_item(p) is None for p in parts) or \
            ("all" in parts and len(parts) > 1):
        raise Failure("usage", "Parts: %s, or all alone; other:<version> and dlc:<ID> one "
                      "version or DLC." % ", ".join(p for p in REMOVE_RECORDS if p != "all"))
    return parts


def cmd_remove(args, via):
    """Deletes parts of a game on the card (sdftp.py rm-game) and takes them
    off the copy record when it is this card's. The app's dialog is the
    question: no --yes here. --dry-run: only what would go."""
    dry = "--dry-run" in args
    args = [a for a in args if a != "--dry-run"]
    parts = remove_parts(args)
    folder = args[0]
    d = profile_dir(folder)

    def fn(sd, card):
        prof = sd.read_profile(d)
        title = sd.o2n_profile.title_name(prof["name"], prof["folder"])
        if dry:
            targets = sd.remove_game(card, prof["folder"], title, parts, dry=True)
            return {"would": [{"part": p, "path": path} for p, path in targets]}
        ours = record_is_cards(folder, read_card_id(sd, card))
        if ours:
            # Off the record first: a removal that stops shows them as not
            # copied, and the next copy sends them again. Game code of a
            # profile of several versions takes each version's own game.ini;
            # a single DLC only its own entry. A single version: the card
            # read below finds what it held.
            records = [r for p in parts if p in REMOVE_RECORDS for r in REMOVE_RECORDS[p]]
            if "code" in parts and sd.o2n_profile.versions(d):
                records.append("ini")
            drop_copied(folder, records, keep_title="all" not in parts)
            drop_copied_dlc(folder, [i for k, i in (sd.rm_item(p) or ("", "") for p in parts)
                                     if k == "dlc"])
        count = [0]

        def done(path):
            count[0] += 1
            if count[0] % 25 == 1:
                emit("progress", task="remove", done=count[0], total=0, unit="files",
                     text="Removing")
        targets = sd.remove_game(card, prof["folder"], title, parts, done=done)
        if ours:
            # The code and data of a removed version, and what is left to
            # remove one by one (state's remove).
            reconcile_copied(sd, card, card.list(sd.ROOT + "/games"), [folder])
        return {"removed": [{"part": p, "path": path} for p, path in targets],
                "files": count[0], "record": ours, "title_note": "all" in parts}
    res = with_card(via, fn)
    res["game"] = folder
    return res


# Parts on this computer: only what the app made. Never the dump, its
# modules or the game's profile.
LOCAL_PARTS = ("nsp", "pack", "work", "movies")
LOCAL_TITLES = {"nsp": "Title (NSP)", "pack": "Shader pack", "work": "Shader work files",
                "movies": "Movie pack"}
PACK_FILES = (["shaders.pack"] + ["shaders.%d.pack" % k for k in range(1, 8)] +
              ["shaders.fix.pack", "shaders.sbuf", "shaders.gsfold", "shaders.uam.json"])


def app_folders(folder):
    """The folders the app writes for a game: its work folder (every
    version's) and its packs in the output folder."""
    out = [os.path.join(work_root(), folder)]
    root = profile_mod().output_root()
    if root:
        out.append(os.path.join(root, "packs", folder))
    return [os.path.realpath(p) for p in out]


def game_versions(folder):
    return profile_mod().versions(os.path.join(games_dir(), folder)) or [None]


def local_targets(folder, info, parts):
    """[(part, path)] of the app's files for these parts that exist. Each
    path is checked to lie in the app's folders for the game (the title:
    the title file and its .json), and outside the dump."""
    out = []

    def add(part, path):
        if os.path.lexists(path) and all(path != q for _, q in out):
            out.append((part, path))

    versions = game_versions(folder)
    if "nsp" in parts:
        nsp = nsp_path(info)
        add("nsp", nsp)
        add("nsp", nsp + ".json")
    if "pack" in parts:
        for v in versions:
            built = ((read_job_file(folder, v) or {}).get("built") or {}).get("pack")
            dirs = {job_dir(folder, v)}
            if built:
                dirs.add(os.path.dirname(os.path.abspath(built)))
            p = profile_mod().pack_path(folder, v)
            if p:
                dirs.add(os.path.dirname(p))
            for d in sorted(dirs):
                # A pack recorded outside the app's folders now (another
                # output folder since) is left alone.
                if any(os.path.realpath(d) == a or os.path.realpath(d).startswith(a + os.sep)
                       for a in app_folders(folder)):
                    for n in PACK_FILES:
                        add("pack", os.path.join(d, n))
    if "work" in parts:
        for v in versions:
            jd = job_dir(folder, v)
            add("work", os.path.join(jd, "build"))
            ex = os.path.join(jd, "extract")
            # The image formats learned from console runs stay
            # (o2n_shbuild.py known_images).
            for n in sorted(os.listdir(ex)) if os.path.isdir(ex) else []:
                if n != "shader-images.txt":
                    add("work", os.path.join(ex, n))
            for n in sorted(os.listdir(jd)) if os.path.isdir(jd) else []:
                if n.startswith(JOB_LOG):
                    add("work", os.path.join(jd, n))
            # The check of a pack chosen by hand, made again when needed.
            add("work", os.path.join(jd, PACK_CHECK_NAME))
    if "movies" in parts:
        for v in versions:
            add("movies", os.path.join(job_dir(folder, v), "movies"))
            p = profile_mod().pack_path(folder, v)
            if p:
                m = os.path.join(os.path.dirname(p), "movies.pack")
                add("movies", m)
                add("movies", m + ".json")
    allowed = app_folders(folder)
    nsp = os.path.realpath(nsp_path(info))
    # dump_paths gives the current folder when no dump is chosen.
    dump = [os.path.realpath(p) for p in dump_paths(info)] \
        if info["local"].get("exefs") else []
    for part, path in out:
        real = os.path.realpath(os.path.dirname(path))
        real = os.path.join(real, os.path.basename(path))
        inside = any(real.startswith(a + os.sep) for a in allowed) or \
            (part == "nsp" and real in (nsp, nsp + ".json"))
        if not inside or any(real == x or real.startswith(x + os.sep) or
                             x.startswith(real + os.sep) for x in dump):
            raise Failure("not_ours", "%s is not a file the app made for this game." % path)
    return out


def local_remove_state(folder, info):
    """The app's files for a game on this computer, by part, that exist."""
    try:
        targets = local_targets(folder, info, LOCAL_PARTS)
    except Failure:
        return []
    return [{"id": part, "title": LOCAL_TITLES[part],
             "paths": [p for x, p in targets if x == part]}
            for part in LOCAL_PARTS if any(x == part for x, _ in targets)]


def remove_local_path(path):
    """A file, a link (never followed) or a folder."""
    if os.path.isdir(path) and not os.path.islink(path):
        shutil.rmtree(path)
    else:
        os.remove(path)


def cmd_remove_local(args):
    """Deletes what the app made for a game on this computer: its title, its
    own shader pack (never one chosen by hand), the shader work files, its
    movie pack. --dry-run: only what would go."""
    dry = "--dry-run" in args
    args = [a for a in args if a != "--dry-run"]
    if len(args) != 2:
        raise Failure("usage", "usage: remove-local <folder> <part>[,<part>...] [--dry-run]; "
                      "parts: %s" % " ".join(LOCAL_PARTS))
    folder = args[0]
    parts = [p for p in args[1].split(",") if p]
    if not parts or any(p not in LOCAL_PARTS for p in parts):
        raise Failure("usage", "Parts: %s." % ", ".join(LOCAL_PARTS))
    profile_dir(folder)
    info = game_info(folder)
    if any(p in parts for p in ("pack", "work", "movies")) and \
            any(job_running(folder, v) for v in game_versions(folder)):
        raise Failure("job_running", "A build of this game is running.", "Stop it first.")
    targets = local_targets(folder, info, parts)
    if dry:
        return {"would": [{"part": p, "path": path} for p, path in targets], "game": folder}
    gone = []
    for part, path in targets:
        remove_local_path(path)
        gone.append({"part": part, "path": path})
    if "work" in parts:
        # Nothing left to continue: the job keeps only what it built.
        for v in game_versions(folder):
            job = read_job_file(folder, v)
            path = os.path.join(job_dir(folder, v), JOB_FILE)
            if job is None:
                continue
            if job.get("built"):
                with open(path + ".tmp", "w") as f:
                    json.dump({"built": job["built"]}, f, indent=1)
                os.replace(path + ".tmp", path)
            else:
                os.remove(path)
    # A pack or movie pack chosen from what went is chosen no more. Its copy
    # stays on the card: off the record, or the next copy would take the
    # movie pack off the card (copy_state "removed").
    removed = [os.path.abspath(x["path"]) for x in gone]
    for key, record in (("shader_pack", "pack"), ("movie_pack", "movies")):
        chosen = version_local(folder).get(key) or ""
        c = os.path.abspath(os.path.expanduser(chosen)) if chosen else ""
        if c and any(c == r or c.startswith(r + os.sep) for r in removed):
            choose_pack(folder, key, "")
            drop_copied(folder, [record])
    return {"removed": gone, "game": folder}


def cmd_push(args, via):
    if len(args) != 2 or (args[1] not in PUSH and args[1] != "changed"):
        raise Failure("usage", "usage: push <folder> <%s|changed>" % "|".join(PUSH))
    folder = args[0]
    d = profile_dir(folder)
    info = game_info(folder)
    before = read_copied(folder)
    # The title copied before its file was removed on the card.
    removed_title = read_copied_doc(folder).get("removed_title")
    todo = changed_pushes(copy_state(info, folder)) if args[1] == "changed" else [args[1]]
    if args[1] == "game" and any(p["id"] == "movies" and p["status"] == "removed"
                                 for p in copy_state(info, folder)):
        todo.append("unmovies")
    if any(p in ("game", "code", "romfs", "dlc") for p in todo):
        refuse_wrong_dump(info)

    sent = []

    def fn(sd, card):
        nonlocal todo, before, removed_title, info
        game = sd.read_profile(d)["folder"]
        if not same_card(folder, card_id(sd, card)):
            # Another SD card than the last copy: it gets everything.
            emit("log", level="info", text="Another SD card than the last copy: the record "
                                           "starts over.")
            before = {}
            removed_title = None
            if args[1] == "changed":
                todo = changed_pushes(copy_state(info, folder))
        elif any(reconcile_copied(sd, card, card.list(sd.ROOT + "/games"), [folder])):
            # Parts removed on the console go again; DLC turned on or off
            # there are taken over, and another version started there is
            # switched back.
            info = game_info(folder)
            if args[1] == "changed":
                todo = changed_pushes(copy_state(info, folder))
                if any(p in ("code", "romfs", "dlc") for p in todo):
                    refuse_wrong_dump(info)
        # The parked versions and DLC change with the copy: until it has
        # ended, Remove offers them whole (a copy stopped half way).
        set_card_items(folder, None)
        # What was sent, not found the same on the card already.
        send = card.send

        def counted(local, base, size, part, progress):
            sent.append(part)
            return send(local, base, size, part, progress)
        card.send = counted
        for push in todo:
            if push == "unmovies":
                remove_movies(sd, card, d, folder)
                continue
            # What is here before the copy: a file that changes while it
            # goes (a build ending) then shows as changed since the copy.
            now = copy_now(info, folder)
            icon = title_icon(info)
            getattr(sd, PUSH[push])(card, [d])
            write_copied(folder, now, PUSH_RECORDS[push], {"title": {"icon": icon}})
        if info["several_versions"]:
            # The copy parks and restores version folders.
            set_card_version(folder, card_active_version(sd, card, game))
        set_card_items(folder, sd.rm_items(card, game))
        # The settings app goes with every copy (push-game sends it itself):
        # it shows only the rows its own code knows, so one older than the
        # runtime hides new ones. The same file is left alone.
        if "game" not in todo:
            sd.push_settings_app(card)
        return None
    with_card(via, fn)
    # A title that was sent is installed again on the console, unless it is
    # the one copied before (its file removed on the console since).
    title = any("/install/" in p for p in sent)
    old = before.get("title") if isinstance(before.get("title"), dict) else \
        removed_title if isinstance(removed_title, dict) else None
    same = old is not None and old.get("stamp") == copy_now(info, folder).get("title")
    left = [p["id"] for p in copy_state(info, folder) if p["status"] == "missing"]
    return {"pushed": todo, "game": folder, "missing": left, "reinstall": title and not same,
            "settings_app": any(p.rstrip("/").split("/")[-1].startswith("Ounce2NX.nro")
                                for p in sent),
            "first_title": title and old is None,
            # The home menu keeps the old icon until its cache is emptied.
            "icon_changed": title and old is not None and old.get("icon") != title_icon(info)}


PULL = {"modules": "cmd_pull_modules"}


def cmd_pull_logs(args, via):
    """The runtime's logs and the system's crash reports for these games, into
    private/logs/<time> of the checkout (sdftp.py pull-logs): each game's in
    its folder's name, the shared logs of older titles at the top. "files":
    the paths under "dir"."""
    dest = os.path.join(REPO, "private", "logs", time.strftime("%Y%m%d-%H%M%S"))

    def fn(sd, card):
        sd.cmd_pull_logs(card, [dest])
        names = sorted(os.path.relpath(os.path.join(r, n), dest)
                       for r, _, ns in os.walk(dest) for n in ns)
        return {"dir": dest, "files": names}
    return with_card(via, fn)


def cmd_pull(args, via):
    if len(args) != 2 or args[1] not in PULL:
        raise Failure("usage", "usage: pull <folder> <%s>" % "|".join(PULL))
    d = profile_dir(args[0])
    info = game_info(args[0])
    ok, why = dump_check(info) if args[1] == "modules" else (True, "")
    if not ok:
        raise Failure("no_dump", why, "Choose the dump first: the modules go next to it.")

    def fn(sd, card):
        count = None
        if args[1] == "modules":
            src = "%s/games/%s/%s" % (sd.ROOT, sd.read_profile(d)["folder"], sd.MODULE_DIR)
            fix = ("Install the title on the console, start the game and let it run for a "
                   "minute (without a shader pack it draws nothing), then fetch again. If it "
                   "ran and none appear: turn on the log in the settings app "
                   "(Troubleshooting), start the game again, then fetch the logs on the "
                   "Console page.")
            if not any(is_module(n) for n in card.list(src)):
                raise Failure("no_modules_yet",
                              "The console has saved no modules for this game yet.", fix)
            count = sd.pull_modules(card, d)
            if not count:  # a profile of several updates: another update's only
                raise Failure("no_modules_yet",
                              "The console has saved no modules for this update yet.", fix)
        else:
            getattr(sd, PULL[args[1]])(card, [d])
        return {"pulled": args[1], "game": args[0], "count": count,
                "dir": dump_paths(info)[2] if args[1] == "modules" else None}
    return with_card(via, fn)


def cmd_push_settings(_args, via):
    nro = os.path.join(REPO, "build", "Ounce2NX.nro")
    if not os.path.isfile(nro):
        raise Failure("no_settings_app", "The settings app is not built yet (%s)." % nro,
                      fix_for("settings_app_elsewhere"))
    def fn(sd, card):
        sd.cmd_push_settings(card, [])
        return {"pushed": "settings"}
    return with_card(via, fn)


# --- main ---------------------------------------------------------------

FROM_ENV_FILE = set()


def load_env_file(repo):
    """The checkout's .env (scripts/env.sh reads it too): its keys where the
    environment has none, so the front end's own settings win."""
    try:
        with open(os.path.join(repo, ".env")) as f:
            text = f.read()
    except OSError:
        return
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("export "):
            line = line[7:].strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = [x.strip() for x in line.split("=", 1)]
        if len(v) >= 2 and v[0] == v[-1] and v[0] in "'\"":
            v = v[1:-1]
        if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", k) and k not in os.environ:
            os.environ[k] = os.path.expanduser(os.path.expandvars(v))
            FROM_ENV_FILE.add(k)


COMMANDS = {
    "hello": lambda a: {},
    "doctor": lambda a: {"checks": doctor_checks(), "platform": platform_name()},
    "games": cmd_games,
    "state": cmd_state,
    "set-local": cmd_set_local,
    "build-nsp": cmd_build_nsp,
    "build-app": cmd_build_app,
    "movies": cmd_movies,
    "movies-check": cmd_movies_check,
    "nup-info": cmd_nup_info,
    "nup": cmd_nup,
    "dump-root": cmd_dump_root,
    "new-game": cmd_new_game,
    "adopt-local": cmd_adopt_local,
    "setup-python": cmd_setup_python,
    "shaders": cmd_shaders,
    "job-run": cmd_job_run,
    "job-status": cmd_job_status,
    "job-watch": cmd_job_watch,
    "job-stop": cmd_job_stop,
    "remove-local": cmd_remove_local,
}
CARD_COMMANDS = {"card": cmd_card, "push": cmd_push, "pull": cmd_pull,
                 "pull-logs": cmd_pull_logs, "push-settings": cmd_push_settings,
                 "remove": cmd_remove}


def take(args, opt):
    if opt in args:
        i = args.index(opt)
        if i + 1 >= len(args):
            raise Failure("usage", "%s needs a value" % opt)
        v = args[i + 1]
        return args[:i] + args[i + 2:], v
    return args, None


def main(argv):
    global REPO
    ok = False
    try:
        args, repo = take(list(argv), "--repo")
        args, via = take(args, "--via")
        if repo:
            REPO = os.path.abspath(repo)
        # As from scripts/env.sh in the checkout: relative paths in .env and
        # the scripts' own defaults are the checkout's.
        os.chdir(REPO)
        os.environ.setdefault("O2N_ROOT", REPO)
        load_env_file(REPO)
        if via:
            # The way the front end chose, for the checks as for the copies.
            os.environ["O2N_VIA"] = via
        emit("hello", protocol=PROTOCOL, engine="o2n-engine", repo=REPO,
             commit=git_commit(REPO), source=checkout_source(REPO),
             version=runtime_version(), platform=platform_name())
        if not args or (args[0] not in COMMANDS and args[0] not in CARD_COMMANDS):
            raise Failure("usage", "commands: " + ", ".join(list(COMMANDS) + list(CARD_COMMANDS)))
        if args[0] in COMMANDS:
            data = COMMANDS[args[0]](args[1:])
        else:
            data = CARD_COMMANDS[args[0]](args[1:], via)
        emit("result", data=data)
        ok = True
    except Failure as e:
        emit("error", code=e.code, text=e.text, fix=e.fix)
    except KeyboardInterrupt:
        emit("error", code="stopped", text="stopped", fix="")
    except Exception as e:  # a bug: say where, keep the protocol
        import traceback
        emit("error", code="internal", text=redact("%s: %s" % (type(e).__name__, e)),
             fix=redact(traceback.format_exc(limit=4)))
    emit("end", ok=ok)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
