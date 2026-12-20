#!/usr/bin/env python3
"""Move Ounce2NX files to and from the console's SD card.

usage: sdftp.py [--via ftp|usb|<URI>|<card folder>] [--tmp DIR] <command> ...

Every command works every way (scripts/o2n_card.py):
  ftp            the console's FTP app (for example ftpd); the default
  usb            the console's USB file transfer app (MTP), with gio (glib2,
                 gvfs-mtp): faster for big files. Any gio URI (mtp://...,
                 file:///...) works the same way. On macOS: the SD card from
                 hekate's USB mass storage, found among the mounted drives.
  <card folder>  the SD card mounted on this computer (a card reader)
O2N_VIA sets the way when --via is not given. Writes are confined to
/switch/ounce2nx/; nothing else on the card is touched. Every file goes to
<name>.part, is checked (size and SHA-256 of sampled ranges; small files and
--full: the whole file; over USB the size, --full reads it back into a
temporary file in --tmp DIR) and only then replaces <name>. A file that is
there already with the same bytes is left alone. Over FTP an interrupted
copy resumes where it stopped; over USB a file is copied whole again.

Configuration comes from the environment (scripts/env.sh loads .env):
  O2N_VIA        the way, as --via (default ftp)
  O2N_FTP_HOST   console address (falls back to O2N_DEVICE_IP)
  O2N_FTP_PORT   default 5000
  O2N_FTP_USER   default "anonymous"
  O2N_FTP_PASS   default ""

Commands:
  ls [remote]                       list a remote directory
  push-game <profile>               upload one game (see scripts/pack-game.py):
                                    its ExeFS modules, games/<folder>/game.ini
                                    and build/games/<name>.nsp to install/;
                                    with shader_pack in the profile also that
                                    file to games/<folder>/shaders.pack, and
                                    its parts (.1.pack, ...) as shaders.N.pack
                                    (streamed and resumable like push-romfs),
                                    and shaders.sbuf from the pack's folder
                                    when it is there; and the settings app
                                    (build/Ounce2NX.nro) when it is built
  push-pack <profile>               upload only the shader pack, as push-game
                                    does (its parts, shaders.sbuf,
                                    shaders.gsfold, the fix pack)
  push-code <profile>               upload only the game's ExeFS modules, as
                                    push-game does
  push-sbuf <profile>               upload only shaders.sbuf from the folder of
                                    the profile's shader_pack (storage slot
                                    corrections: o2n_shpack.py --sbuf-table)
  push-gsfold <profile>             upload only shaders.gsfold from the folder of
                                    the profile's shader_pack (the geometry
                                    shaders the replay folds into plain
                                    draws: tools/shaders/o2n_gsfold.py)
  push-fix <profile>                upload only shaders.fix.pack from the folder
                                    of the profile's shader_pack: rebuilt
                                    modules the runtime takes before the
                                    pack's (push-game sends it too, or removes
                                    the console's copy when there is none)
  push-movies <profile>             upload the profile's movie_pack as
                                    games/<folder>/movies.pack: movies
                                    re-encoded smaller (tools/host/
                                    o2n_movies.py), served over the RomFS's
                                    own bytes (push-game sends it too)
  push-nsp <profile>                upload only build/games/<name>.nsp (or
                                    <O2N_OUTPUT>/titles/<name>.nsp) to install/
                                    (a runtime change; the pack and ExeFS stay)
  push-ini <profile>                upload only games/<folder>/game.ini (memory
                                    settings, patches, romfs_hide from the profile;
                                    game_version when the profile names the
                                    version)
  write-ini <profile> <file>        write that game.ini to a local file only (no
                                    FTP), for checks on the PC
  pull-settings <profile> <dir>     download the game's settings.ini and game.ini
  pull-modules <profile> [dir]      download the modules the runtime saved for
                                    the game (games/<folder>/modules/<build
                                    ID>.nro: each module the game loads with
                                    nn::ro, kept once) into the modules folder
                                    next to the profile's exefs (or dir), where
                                    the shader extractor reads them; of a
                                    profile of several updates only the chosen
                                    update's
  set <profile> <key>=<value> ...   change the game's settings.ini on the card
                                    (settings keys, or option.<name>=on|off)
  draw-dump <profile> <after> <frames>
                                    start a draw dump at the game's next start:
                                    writes drawdump.txt in the game's folder
                                    ("after M frames N"); the forms below also
                                    start with the profile
  draw-dump kept <frames>           ... at the game's first draw into a texture
                                    it finalized before ("on kept frames N")
  draw-dump shader <key> <frames>   ... at the first draw with that shader key
                                    ("on shader K frames N")
  draw-dump size <W>x<H> <frames>   ... at the first write into a texture of
                                    that size ("on size WxH frames N")
  draw-dump sticks <frames>         ... when both sticks of a controller are
                                    pressed in at once ("on sticks frames N");
                                    these read back the textures the dumped
                                    draws used last; kept, shader, size and
                                    sticks may end in 'after M': the event
                                    counts only from present M on
  pull-album [dir] [--last N]       download captures (screenshots, recordings)
                                    from the console's Album that dir lacks, into
                                    private/album by default; --last N: only the
                                    newest N (read only)
  push-settings                     upload build/Ounce2NX.nro (settings app)
  push-exefs <exefs> <game> [ver]   upload a dump's ExeFS modules to
                                    games/<game>/updates/<ver>/exefs
                                    (or games/<game>/base/exefs without ver)
  push-romfs <profile> [--full] [--pack]
                                    copy the dump's RomFS (the romfs folder next
                                    to the profile's exefs) to
                                    games/<folder>/<base|updates/<ver>>/romfs,
                                    only what differs (--full: compare whole
                                    files). --pack, and on its own for a RomFS
                                    of more than 32768 files and empty folders:
                                    pack it first (romfs.o2n-pack next to the
                                    romfs folder, tools/host/o2n_romfs_pack.py)
                                    and copy the pack, a few big files, to
                                    romfs.o2n-pack beside the card's romfs
                                    folder, which it replaces. A file of 4 GiB or more (FAT32
                                    cannot store it) goes as
                                    <name>.o2n-parts/0, 1, ..., which the
                                    runtime reads as one file; over USB each
                                    part is written to a temporary file in
                                    --tmp DIR first (default: the system's),
                                    since an MTP copy sends a whole file
  stage-romfs <profile> <card folder | usb | URI> [--full] [--tmp DIR]
                                    the same as --via <...> push-romfs
  push-dlc <profile> [--full]       copy the game's DLC (add-on content) to
                                    games/<folder>/dlc/<id>/romfs as push-romfs
                                    copies the RomFS (packed when large): those
                                    in the folder local.ini's dlc names (unset:
                                    dlc/ in the game's dump folder) that are
                                    the game's own and are not in dlc_off,
                                    also one that only unlocks content inside
                                    the game. Every other DLC on the card gets
                                    the ending .off (the runtime skips it);
                                    one turned on again is renamed back. A DLC
                                    of another game is never copied
  rm <remote>                       delete one file under /switch/ounce2nx
                                    (not Ounce2NX.nro or card-id)
  rm-game <profile> <part> [<part> ...] [--dry-run] [--yes]
                                    delete parts of the game on the card:
                                    romfs other dlc code pack fix movies logs
                                    settings title, or all (uninstall: the game's
                                    folder and its title file; the installed
                                    title stays; other: every parked version
                                    folder, whole). One parked version:
                                    other:base or other:<update number>, every
                                    parked copy of it; one DLC: dlc:<DLC ID>,
                                    on and off. Lists only without --yes.
                                    docs/usage.md, Removing a game
  pull-logs [dir] [--game <profile>]
                                    download the logs (default
                                    private/logs/<time>): every game's
                                    games/<folder>/logs into <dir>/<folder>
                                    and the shared logs/ (titles built before
                                    each game had its own) into <dir>; with
                                    --game, that game's into <dir> and the
                                    shared ones into <dir>/shared. Plus
                                    Atmosphère crash/fatal reports of the
                                    titles of the profiles in games/ (and
                                    private/games/*.ini; with --game, of that
                                    game) only

A profile of several updates (docs/profile.md): before its code, data or
game.ini goes, the game's other update folders on the card get the ending
.off, so the console boots the chosen one; choosing one again renames it
back. Each update folder on the card with code that the profile is made for
gets its own game.ini with the top one, made for that update from its dump
in the chosen dump's folder (the settings app switches to it); an update
whose dump is not there is skipped.
"""

import contextlib
import glob
import hashlib
import io
import os
import posixpath
import re
import struct
import sys
import time
from ftplib import Error as FtpError, error_temp

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import o2n_card  # noqa: E402 (scripts/o2n_card.py)
import o2n_profile  # noqa: E402 (scripts/o2n_profile.py)

ROOT = "/switch/ounce2nx"
DRAWDUMP_NAME = "drawdump.txt"  # in a game's folder (include/o2n/config.h O2N_DRAWDUMP_NAME)
REPORT_DIRS = ["/atmosphere/crash_reports", "/atmosphere/fatal_reports"]
MODULES = ["main.npdm", "rtld", "main"] + ["subsdk%d" % i for i in range(10)] + ["sdk"]
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def die(msg):
    print("sdftp: " + msg, file=sys.stderr)
    sys.exit(1)


def profile_lines(path):
    """The profile's key lines in reading order (scripts/o2n_profile.py):
    [(at, line)], at '<file> line <n>'."""
    try:
        return o2n_profile.lines(path)
    except o2n_profile.ProfileError as e:
        die(str(e))


owned = o2n_card.owned


# Files FAT32 cannot store (4 GiB or more) go to the card in parts of
# ROMFS_PART bytes: O2N_ROMFS_PARTS_SUFFIX and O2N_ROMFS_PART_MAX in
# include/o2n/romfs.h.
ROMFS_SPLIT = 4 << 30
ROMFS_PART = 0xFFFF0000
PARTS_SUFFIX = ".o2n-parts"
PART_MAX = 64
# A packed RomFS (include/o2n/romfs.h, tools/host/o2n_romfs_pack.py): the
# folder beside the romfs folder's name, its index and its data parts. A
# RomFS folder on the card holds at most ROMFS_FOLDER_MAX files and empty
# folders (ROMFS_MAX_ENTRIES in src/runtime/romfs_boot.c). A RomFS of more
# than ROMFS_PACK_ABOVE goes packed: each file costs a check and a copy of
# its own, over USB a few gio calls, so thousands of small files take far
# longer than the same bytes in a few big ones.
ROMFS_PACK_SUFFIX = ".o2n-pack"
ROMFS_PACK_DIR = "romfs" + ROMFS_PACK_SUFFIX
ROMFS_PACK_INDEX = "index"
ROMFS_FOLDER_MAX = 32768
ROMFS_PACK_ABOVE = 4096


def romfs_units(prof):
    """The dump's RomFS folder, its folder on the card (under ROOT) and what
    goes there (tree_units)."""
    src = os.path.join(os.path.dirname(os.path.normpath(local_path(prof, "exefs"))), "romfs")
    if not os.path.isdir(src):
        die("no romfs folder next to the profile's exefs (%s)" % src)
    sub = "updates/%d/romfs" % prof["version"] if prof["version"] else "base/romfs"
    return src, "%s/games/%s/%s" % (ROOT, prof["folder"], sub), tree_units(src)


def tree_units(src, skip=()):
    """What goes to the card of the RomFS folder src: (local file, card path
    relative to the RomFS folder, offset, size), a big file as its parts;
    smallest first. Files named in skip are left out."""
    units = []
    for dirpath, dirs, names in os.walk(src):
        if sys.platform == "darwin":
            # What macOS leaves in a dump on a FAT or exFAT drive (.DS_Store,
            # ._name: files) is not the game's; other systems do not write them.
            names = [n for n in names if not o2n_card.mac_litter(n)]
        dirs.sort()
        names = [n for n in names if n not in skip]
        for n in sorted(names + dirs):
            if n.endswith(PARTS_SUFFIX):
                die("%s ends in %s, which the runtime reads as a file in parts" %
                    (os.path.join(dirpath, n), PARTS_SUFFIX))
        for n in sorted(names):
            path = os.path.join(dirpath, n)
            rel = os.path.relpath(path, src).replace(os.sep, "/")
            size = os.path.getsize(path)
            if size < ROMFS_SPLIT:
                units.append((path, rel, 0, size))
                continue
            offs = list(range(0, size, ROMFS_PART))
            if len(offs) > PART_MAX:
                die("%s needs %d parts; the runtime reads at most %d" % (rel, len(offs), PART_MAX))
            for k, off in enumerate(offs):
                units.append((path, "%s%s/%d" % (rel, PARTS_SUFFIX, k), off,
                              min(ROMFS_PART, size - off)))
    units.sort(key=lambda u: u[3])
    return units


def romfs_pack_mod():
    sys.path.insert(0, os.path.join(REPO, "tools", "host"))
    import o2n_romfs_pack  # noqa: E402 (tools/host/o2n_romfs_pack.py)
    return o2n_romfs_pack


def romfs_entries(src, skip=()):
    """Files and empty folders of a RomFS folder: what the runtime's walk
    counts against ROMFS_FOLDER_MAX."""
    n = 0
    for dirpath, dirs, names in os.walk(src):
        names = [x for x in names if x not in skip]
        n += len(names) + (0 if dirs or names or dirpath == src else 1)
    return n


def put_retrying(card, path, dest, full, base, size, done, total, what):
    for attempt in range(1, 6):
        try:
            return card.put(path, dest, full, base, size, done, total)
        except (OSError, EOFError, error_temp) as e:
            if attempt == 5 or not card.resumes:
                die("%s: %s; run again to resume (finished files are skipped)" % (what, e))
            print("  connection problem (%s); reconnecting to resume" % e, flush=True)
            time.sleep(10)
            card.reconnect()
    return 0


def push_romfs_pack(card, src, dest, full, skip=()):
    """Packs the RomFS folder src next to itself (romfs.o2n-pack, made again
    only when the folder changed) and copies the pack to the card: its parts,
    then its index (a pack without one is never served), then takes the
    folder form of this version off the card, which it replaces."""
    pk = romfs_pack_mod()
    local = os.path.join(os.path.dirname(os.path.normpath(src)), ROMFS_PACK_DIR)
    try:
        sizes, written = pk.build(src, local, log=lambda m: print(m, flush=True), skip=skip)
    except (pk.Error, OSError) as e:
        die("packing %s: %s" % (src, e))
    if not written:
        print("romfs pack: %s is up to date" % local, flush=True)
    pdest = dest + ROMFS_PACK_SUFFIX
    index = pdest + "/" + ROMFS_PACK_INDEX
    local_index = os.path.join(local, ROMFS_PACK_INDEX)
    # An index that does not describe the new parts goes first: a copy that
    # stops part way then leaves no index, and the runtime serves nothing.
    if card.exists(index) and not card.same(local_index, 0, os.path.getsize(local_index), index,
                                            True):
        card.remove(index)
    total = sum(sizes)
    print("RomFS -> %s on %s (packed: %d part%s, %.2f GiB)" %
          (pdest, card.label, len(sizes), "" if len(sizes) == 1 else "s", total / (1 << 30)),
          flush=True)
    t_start = time.time()
    done = 0
    for k, size in enumerate(sizes):
        done += put_retrying(card, os.path.join(local, str(k)), "%s/%d" % (pdest, k), full, 0,
                             size, done, total, "part %d" % k)
    for name in card.list(pdest):
        if name.isdigit() and int(name) >= len(sizes):
            card.remove("%s/%s" % (pdest, name))  # a part of an earlier, larger pack
    card.put(local_index, index, full=True)
    if card.is_dir(dest):
        print("  removing the RomFS folder %s (the pack replaces it)" % dest, flush=True)
        card.remove_tree(dest)
    print("RomFS done: %.2f GiB in %d min" % (total / (1 << 30), (time.time() - t_start) / 60),
          flush=True)


def push_romfs(card, prof, full, pack=False):
    src = os.path.join(os.path.dirname(os.path.normpath(local_path(prof, "exefs"))), "romfs")
    if not os.path.isdir(src):
        die("no romfs folder next to the profile's exefs (%s)" % src)
    sub = "updates/%d/romfs" % prof["version"] if prof["version"] else "base/romfs"
    push_romfs_tree(card, src, "%s/games/%s/%s" % (ROOT, prof["folder"], sub), full, pack)


def push_romfs_tree(card, src, dest, full, pack=False, skip=(), what="RomFS"):
    """The RomFS folder src to dest on the card: as a folder, or packed
    (--pack, or more than ROMFS_PACK_ABOVE files and empty folders)."""
    n = romfs_entries(src, skip)
    if not pack and n > min(ROMFS_PACK_ABOVE, ROMFS_FOLDER_MAX):
        print("%s: %d files and empty folders, more than %d: packed (a few big files copy "
              "far faster)" % (what, n, min(ROMFS_PACK_ABOVE, ROMFS_FOLDER_MAX)), flush=True)
        pack = True
    if pack:
        push_romfs_pack(card, src, dest, full, skip)
        return
    units = tree_units(src, skip)
    pdest = dest + ROMFS_PACK_SUFFIX
    if card.is_dir(pdest):
        print("  removing the packed RomFS %s (the folder replaces it)" % pdest, flush=True)
        card.remove_tree(pdest)
    total = sum(u[3] for u in units)
    parts = sum(1 for u in units if PARTS_SUFFIX + "/" in u[1])
    print("%s -> %s on %s (%d files%s, %.2f GiB)" %
          (what, dest, card.label, len(units),
           ", %d of them parts of big files" % parts if parts else "", total / (1 << 30)),
          flush=True)
    done = 0
    t_start = time.time()
    for path, rel, base, size in units:
        done += put_retrying(card, path, dest + "/" + rel, full, base, size, done, total, rel)
    print("%s done: %.2f GiB in %d min" % (what, total / (1 << 30), (time.time() - t_start) / 60),
          flush=True)


def take_flag(args, flag):
    """(args without flag, whether it was there)."""
    return [a for a in args if a != flag], flag in args


def take_value(args, opt):
    """(args without 'opt VALUE', VALUE or None)."""
    if opt not in args:
        return args, None
    i = args.index(opt)
    if i + 1 >= len(args):
        die("%s needs a value" % opt)
    return args[:i] + args[i + 2:], args[i + 1]


def check_dump(profile, prof):
    """Refuses a dump of another update than the profile is made for (its
    module_id lines): the console's boot would refuse its words. Refuses a
    code file cut short too (a copy that did not finish)."""
    exefs = os.path.expanduser(local_path(prof, "exefs"))
    try:
        names = sorted(os.listdir(exefs))
    except OSError:
        names = []
    for name in names:
        short = o2n_profile.nso_cut_short(os.path.join(exefs, name))
        if short:
            die("%s in %s is cut short: %d of %d bytes. Copy the dump again." %
                (name, exefs, short[0], short[1]))
    try:
        bad = o2n_profile.dump_mismatch(profile, exefs)
    except o2n_profile.ProfileError as e:
        die(str(e))
    if bad:
        die("%s Its %s is another build than module_id names." %
            (o2n_profile.wrong_update(prof["version"]), bad))


def cmd_push_romfs(card, args):
    args, full = take_flag(args, "--full")
    args, pack = take_flag(args, "--pack")
    if len(args) != 1:
        die("usage: push-romfs <profile> [--full] [--pack]")
    prof = read_profile(args[0])
    check_dump(args[0], prof)
    park_updates(card, args[0], prof)
    push_romfs(card, prof, full, pack)


def cmd_stage_romfs(_card, args):
    """push-romfs to the card that args[1] names (the older form of
    --via <card> push-romfs)."""
    args, full = take_flag(args, "--full")
    args, tmpdir = take_value(args, "--tmp")
    if tmpdir is not None and not os.path.isdir(tmpdir):
        die("--tmp needs a folder")
    if len(args) != 2:
        die("usage: stage-romfs <profile> <card folder | usb | URI> [--full] [--tmp DIR]")
    prof = read_profile(args[0])
    check_dump(args[0], prof)
    try:
        card = o2n_card.open_card(args[1], tmpdir or TMPDIR)
    except o2n_card.CardError as e:
        die(str(e))
    try:
        park_updates(card, args[0], prof)
        push_romfs(card, prof, full)
    except o2n_card.CardError as e:
        die(str(e))
    finally:
        card.close()



# --- DLC (add-on content) ---------------------------------------------------
# A DLC's ID is the program's ID + 0x1000 + its index (1 to 0xfff); its dump
# is a RomFS, <id>/<version>/romfs. On the card it is
# games/<folder>/dlc/<id>/romfs (or romfs.o2n-pack); a DLC turned off there
# is <id>.off, which the runtime skips. local.ini says which go: dlc, the
# folder they are found in (unset: dlc/ in the game's dump folder), and
# dlc_off, the IDs the player turned off.
DLC_DIR = "dlc"
DLC_OFF = ".off"
# A DLC of fewer bytes has no data of its own: it only unlocks content
# inside the game (kind "unlock"). It is copied and served like any other;
# the shader and movie scans and the shader pack's DLC record leave it out,
# as it holds nothing for them.
DLC_MIN_BYTES = 64 << 10
# Files dump tools add that are no game files (tools/host/o2n_nup.py
# ARTIFACTS): never copied or counted of a DLC.
DUMP_TOOL_FILES = (".listing",)
DLC_ID_RE = re.compile(r"[0-9a-fA-F]{16}")
DLC_WHY = {"other": "Another game's DLC",
           "no_game": "Choose the game dump first: it says which DLC are this game's"}


def npdm_program_id(exefs):
    """The program ID in the dump's main.npdm (ACI0), or None."""
    try:
        with open(os.path.join(os.path.expanduser(exefs), "main.npdm"), "rb") as f:
            data = f.read(0x10000)
    except (OSError, TypeError):
        return None
    if data[:4] != b"META" or len(data) < 0x80:
        return None
    off = struct.unpack_from("<I", data, 0x70)[0]
    if off + 0x18 > len(data) or data[off:off + 4] != b"ACI0":
        return None
    return struct.unpack_from("<Q", data, off + 0x10)[0]


def dlc_default(exefs):
    """dlc/ in the dump folder of the dump at exefs (<root>/base/exefs or
    <root>/updates/<n>/exefs) when there is one, else ""."""
    v = o2n_profile.dump_version(exefs) if exefs else None
    if v is None:
        return ""
    e = os.path.abspath(os.path.expanduser(exefs)).rstrip("/\\")
    root = os.path.dirname(os.path.dirname(e))
    if v or os.path.basename(os.path.dirname(e)) != "base":
        root = os.path.dirname(root)
    d = os.path.join(root, DLC_DIR)
    return d if os.path.isdir(d) else ""


def dlc_found(path):
    """[(id, version or None, romfs folder)] of the DLC at path: a dump
    folder holding dlc/, a folder of DLC folders named by their IDs, one
    DLC's folder (<version>/romfs or romfs), one of its versions, or its
    romfs; of each DLC the newest version. [] when there are none."""
    def newest(d):
        try:
            vs = [int(n) for n in os.listdir(d)
                  if n.isdigit() and os.path.isdir(os.path.join(d, n, "romfs"))]
        except OSError:
            return None
        if vs:
            return max(vs), os.path.join(d, str(max(vs)), "romfs")
        return (None, os.path.join(d, "romfs")) if os.path.isdir(os.path.join(d, "romfs")) \
            else None

    p = os.path.abspath(os.path.expanduser(path or "")).rstrip("/\\")
    if not path or not os.path.isdir(p):
        return []
    name, up = os.path.basename(p), os.path.dirname(p)
    if DLC_ID_RE.fullmatch(name):
        one = newest(p)
        return [(int(name, 16),) + one] if one else []
    if name.isdigit() and os.path.isdir(os.path.join(p, "romfs")) and \
            DLC_ID_RE.fullmatch(os.path.basename(up)):
        return [(int(os.path.basename(up), 16), int(name), os.path.join(p, "romfs"))]
    if name == "romfs":
        if DLC_ID_RE.fullmatch(os.path.basename(up)):
            return [(int(os.path.basename(up), 16), None, p)]
        top = os.path.dirname(up)
        if os.path.basename(up).isdigit() and DLC_ID_RE.fullmatch(os.path.basename(top)):
            return [(int(os.path.basename(top), 16), int(os.path.basename(up)), p)]
        return []
    if os.path.isdir(os.path.join(p, DLC_DIR)):
        p = os.path.join(p, DLC_DIR)
    out = []
    for n in sorted(os.listdir(p), key=str.lower):
        if DLC_ID_RE.fullmatch(n) and os.path.isdir(os.path.join(p, n)):
            one = newest(os.path.join(p, n))
            if one:
                out.append((int(n, 16),) + one)
    return out


def dlc_tree(romfs):
    """(files, bytes, newest date in ns) of a DLC's RomFS, dump-tool files
    left out."""
    files = size = newest = 0
    for dirpath, _dirs, names in os.walk(romfs):
        for n in names:
            if n in DUMP_TOOL_FILES:
                continue
            st = os.stat(os.path.join(dirpath, n))
            files += 1
            size += st.st_size
            newest = max(newest, st.st_mtime_ns)
    return files, size, newest


def dlc_items(path, program_id, off=()):
    """The DLC at path (dlc_found) for the game whose program ID is
    program_id (None: unknown): [{id, index, version, romfs, files, bytes,
    newest, kind, why, on}]. kind: content; unlock (fewer than DLC_MIN_BYTES:
    only unlocks content inside the game); refused (another game's, or no
    game to tell; why says which). on: the game's own DLC the player did
    not turn off (off: their IDs)."""
    off = {o.lower() for o in off}
    items = []
    for tid, version, romfs in dlc_found(path):
        files, size, newest = dlc_tree(romfs)
        kind, why = "content", ""
        if program_id is None:
            kind, why = "refused", DLC_WHY["no_game"]
        elif tid & ~0xfff != (program_id & ~0xfff) + 0x1000 or not tid & 0xfff:
            kind, why = "refused", DLC_WHY["other"]
        elif size < DLC_MIN_BYTES:
            kind = "unlock"
        items.append({"id": "%016x" % tid, "index": tid & 0xfff, "version": version,
                      "romfs": romfs, "files": files, "bytes": size, "newest": newest,
                      "kind": kind, "why": why,
                      "on": kind != "refused" and "%016x" % tid not in off})
    return items


def dlc_off_list(text):
    """local.ini's dlc_off: the IDs, lower case; ValueError for a word that
    is no ID."""
    ids = []
    for w in (text or "").replace(",", " ").split():
        if not DLC_ID_RE.fullmatch(w):
            raise ValueError("%s is no DLC ID (16 hex digits)" % w)
        ids.append(w.lower())
    return ids


def profile_dlc(prof):
    """(the folder the DLC are found in, dlc_items) for a profile."""
    root = prof.get("dlc") or dlc_default(prof.get("exefs", ""))
    if prof.get("dlc") and not os.path.isdir(os.path.expanduser(prof["dlc"])):
        die("the DLC folder %s is not there (dlc in %s)" % (prof["dlc"], prof["local_ini"]))
    try:
        off = dlc_off_list(prof.get("dlc_off", ""))
    except ValueError as e:
        die("dlc_off in %s: %s" % (prof["local_ini"], e))
    return root, dlc_items(root, npdm_program_id(prof.get("exefs", "")), off)


def dlc_name(d):
    """A DLC's name in a line: "DLC <index>" for the game's own, its ID for
    one that is refused (another game's index says nothing)."""
    return "DLC %s" % (d["id"].upper() if d["kind"] == "refused" else d["index"])


def push_dlc(card, prof, items, full=False):
    """Makes the card's dlc/ hold the DLC that are on, each as its RomFS;
    every other DLC there is turned off (<id>.off), not deleted. A DLC
    turned on again is renamed back first and then brought up to date."""
    top = "%s/games/%s/%s" % (ROOT, prof["folder"], DLC_DIR)
    want = [d for d in items if d["on"]]
    for d in items:
        if not d["on"]:
            print("%s: %s; not copied" % (dlc_name(d), d["why"] or "turned off"), flush=True)
    have = {n.lower(): n for n in card.list(top)}
    ids = {d["id"] for d in want}
    for low, n in sorted(have.items()):
        if DLC_ID_RE.fullmatch(low) and low not in ids:
            off = "%s/%s%s" % (top, low, DLC_OFF)
            if low + DLC_OFF in have:
                print("  removing %s (an older copy of a DLC turned off)" % off, flush=True)
                card.remove_tree("%s/%s" % (top, have[low + DLC_OFF]))
            card.rename("%s/%s" % (top, n), off)
            print("  turned off %s/%s -> %s" % (top, n, off), flush=True)
    for d in want:
        dest = "%s/%s" % (top, d["id"])
        if d["id"] + DLC_OFF in have:
            old = "%s/%s" % (top, have[d["id"] + DLC_OFF])
            if d["id"] in have:
                print("  removing %s (an older copy of a DLC on the card)" % old, flush=True)
                card.remove_tree(old)
            else:
                card.rename(old, dest)
                print("  turned on %s -> %s" % (old, dest), flush=True)
        push_romfs_tree(card, d["romfs"], dest + "/romfs", full, skip=DUMP_TOOL_FILES,
                        what="DLC %d" % d["index"])
    if not want:
        print("DLC: none to copy", flush=True)


def cmd_push_dlc(card, args):
    args, full = take_flag(args, "--full")
    if len(args) != 1:
        die("usage: push-dlc <profile> [--full]")
    prof = read_profile(args[0])
    root, items = profile_dlc(prof)
    if items and npdm_program_id(prof.get("exefs", "")) is None:
        die("the DLC are checked against the game's dump: put exefs in %s" % prof["local_ini"])
    if root:
        print("DLC from %s: %d found" % (root, len(items)), flush=True)
    push_dlc(card, prof, items, full)


def cmd_ls(card, args):
    path = args[0] if args else ROOT
    for name in card.list(path):
        print(posixpath.join(path, name))


# Profile keys copied to game.ini as they are (the runtime checks them).
MEMORY_KEYS = ("memory", "lazy_heap_mib", "lazy_chunk_kib", "lazy_alias", "zram_pools", "zram_hot_backoff", "gpu_map_headroom_mib",
               "ram_compression", "reclaim_urgent_below_mib", "memory_wait_wake", "gpu_map_quick",
               "gpu_map_first",
               "shader_prefetch_mib")
PACK_NAME = "shaders.pack"  # O2N_PACK_NAME in include/o2n/nvn_pack.h
PACK_PART_FMT = "shaders.%d.pack"  # O2N_PACK_PART_FMT
PACK_PARTS = 8  # O2N_PACK_PARTS
PACK_MAGIC = b"O2NSHPK1"
SBUF_NAME = "shaders.sbuf"  # O2N_SBUF_NAME
PACK_FIX_NAME = "shaders.fix.pack"  # O2N_PACK_FIX_NAME
MOVIES_NAME = "movies.pack"  # O2N_ROVL_NAME
MOVIES_MAGIC = b"O2NROVL1"  # O2N_ROVL_MAGIC
SBUF_MAGIC = b"O2NSBUF1"  # O2N_SBUF_MAGIC
GSFOLD_NAME = "shaders.gsfold"  # O2N_GSFOLD_NAME
GSFOLD_MAGIC = b"O2NGSFD1"  # O2N_GSFOLD_MAGIC


def read_profile(path):
    prof = {}
    for _, line in profile_lines(path):  # refuses gone keys (o2n_profile.GONE_KEYS)
        k, v = line.split("=", 1)
        prof[k.strip()] = v.split(" #", 1)[0].strip()
    for k in ("name", "folder", "title_id"):
        if not prof.get(k):
            die("profile %s has no %s" % (path, k))
    prof["local_ini"] = o2n_profile.where_local(path)
    if not re.fullmatch(r"[A-Za-z0-9._\-]{1,64}", prof["folder"]):
        die("profile folder may only use letters, digits and ._-")
    prof["title_id"] = int(prof["title_id"], 0)
    prof["version"] = int(prof.get("version", "0") or "0", 0)
    return prof


def local_path(prof, key):
    """A path from the profile's local.ini (the paths on this machine), for
    the commands that use it; stops when it is not there."""
    if not prof.get(key):
        die("this needs %s: put '%s = <path>' in %s (git-ignored; docs/profile.md)" %
            (key, key, prof["local_ini"]))
    return prof[key]


def profile_title_ids():
    ids = set()
    for p in (glob.glob(os.path.join(REPO, "games", "*", o2n_profile.PROFILE_NAME)) +
              glob.glob(os.path.join(REPO, "private", "games", "*.ini"))):
        try:  # the title ID alone: a profile without its local.ini counts too
            tid = [line.split("=", 1)[1].split(" #", 1)[0].strip()
                   for _, line in o2n_profile.lines(p)
                   if line.split("=", 1)[0].strip() == "title_id"]
            if tid:
                ids.add("%016x" % int(tid[-1], 0))
        except (o2n_profile.ProfileError, ValueError):
            continue
    return ids


# The new word is a word, or a branch the boot encodes: b:<module>+0x.. / bl:..
PATCH_RE = re.compile(r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) 0x[0-9a-fA-F]{1,8} "
                      r"(?:0x[0-9a-fA-F]{1,8}|bl?:[A-Za-z0-9]{1,15}\+0x[0-9a-fA-F]{0,7}[048cC])"
                      r"( [ -~]{1,63})?")
PATCH_MAX = 512  # O2N_PATCH_MAX in include/o2n/patch.h
# Option sets (include/o2n/config.h): option = <name> on|off <label>; a name
# "<group>:<value>" is one choice of a group (at most one on by default).
OPTION_RE = re.compile(r"((?=[A-Za-z0-9_:]{1,15} )[A-Za-z0-9_]+(?::[A-Za-z0-9_]+)?) (on|off) ([ -~]{1,63})")
OPTION_MAX = 48  # O2N_OPTION_MAX
# Scene sizes (include/o2n/config.h): scene_size = a patch whose new word
# the runtime builds from the player's render settings (value: fixed, dyn,
# fps, floor.lo/floor.hi, live.lo/live.hi, interval, or handheld/docked
# .w/.h, f for a float);
# size_step = the grid of the
# render sizes. The old "size" lines are refused: sizes are settings now.
STEP_RE = re.compile(r"([0-9]{1,3})x([0-9]{1,3})")
SCENE_RE = re.compile(r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) 0x[0-9a-fA-F]{1,8} "
                      r"(0x[0-9a-fA-F]{1,8}|bl?:[A-Za-z0-9]{1,15}\+0x[0-9a-fA-F]{0,7}[048cC]) "
                      r"(fixed|dyn|fpsf?|floor\.lo|floor\.hi|live\.lo|live\.hi|interval|"
                      r"(?:handheld|docked)\.[wh]f?)"
                      r"(?:-([0-9]{1,2})/([0-9]{1,2}))?( [ -~]{1,63})?")
SCENE_SITE_MAX = 128  # O2N_SCENE_SITE_MAX
SCENE_RANK_MAX = 32  # O2N_SCENE_RANK_MAX


PEEK_REG = r"(x([0-9]|[12][0-9]|30)|sp)([+-]0x[0-9a-fA-F]{1,8}|>){0,8}"
PEEK_RE = re.compile(r"[A-Za-z0-9]{1,15}\+0x[0-9a-fA-F]{1,8} " + PEEK_REG +
                     r":0x[0-9a-fA-F]{1,6}")
PROBE_IF_RE = re.compile(r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) " + PEEK_REG +
                         r"(&0x[0-9a-fA-F]{1,16})? (==|!=|>=|<) 0x[0-9a-fA-F]{1,16}")
PROBE_VALUES_RE = re.compile(r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) " + PEEK_REG)
PEEK_MAX = 16  # O2N_PEEK_MAX
PEEK_FILE_MAX = 0x100000  # O2N_PEEK_FILE_MAX
LANG_RE = re.compile(r"[A-Za-z][A-Za-z0-9-]{0,6}")


def read_key_lines(path, key):
    """The values of the profile's '<key> = ...' lines, in order, each with
    where it is (a ' #' comment is cut off)."""
    out = []
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        if k.strip() == key:
            out.append((at, " ".join(v.split(" #", 1)[0].split())))
    return out


def read_stall_dumps(path):
    """The profile's 'stall_dump = ...' lines (see include/o2n/peek.h)."""
    out = []
    for at, v in read_key_lines(path, "stall_dump"):
        m = PEEK_RE.fullmatch(v)
        size = int(v.rsplit(":0x", 1)[1], 16) if m else 0
        if not m or int(v.split("+0x", 1)[1].split()[0], 16) % 4 or size < 8 or \
                size > PEEK_FILE_MAX or size % 8:
            die("%s: stall_dump must be '<module>+0x<offset> <x0..x30 or sp><steps>:0x<size>'"
                " (steps '+0x<n>', '-0x<n>' or '>'; size 8..0x100000, a multiple of 8)" % at)
        out.append(v)
    if len(out) > PEEK_MAX:
        die("%s has %d stall_dump lines; the runtime takes at most %d" % (path, len(out), PEEK_MAX))
    return out


def read_stall_samples(path):
    """The profile's 'stall_samples = <s1> <s2>' value (seconds), or None."""
    lines = read_key_lines(path, "stall_samples")
    if not lines:
        return None
    at, v = lines[-1]
    parts = v.split()
    if len(parts) != 2 or not all(p.isdigit() for p in parts) or \
            not 5 <= int(parts[0]) < int(parts[1]) <= 3600:
        die("%s: stall_samples must be two whole seconds, 5 <= first < second <= 3600" %
            at)
    return "%d %d" % (int(parts[0]), int(parts[1]))


def read_discard_pool(path):
    """The profile's 'nvn_discard_pool = <slot>' value, or None."""
    lines = read_key_lines(path, "nvn_discard_pool")
    if not lines:
        return None
    at, v = lines[-1]
    if not v.strip().isdigit() or not 1 <= int(v) <= 7:
        die("%s: nvn_discard_pool must be a pool slot, 1 to 7" % at)
    return int(v)


def read_barrier_l2(path):
    """The profile's 'gpu_barrier_l2 = on|off|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_barrier_l2")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("on", "off", "alternate"):
        die("%s: gpu_barrier_l2 must be on, off or alternate" % at)
    return v


def read_bind_cache(path):
    """The profile's 'gpu_bind_cache = off|on|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_bind_cache")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on", "alternate"):
        die("%s: gpu_bind_cache must be off, on or alternate" % at)
    return v


def read_gs_fold(path):
    """The profile's 'gpu_gs_fold = off|on|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_gs_fold")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on", "alternate"):
        die("%s: gpu_gs_fold must be off, on or alternate" % at)
    return v


def read_lock_spin(path):
    """The profile's 'lock_spin = off|on|alternate' value, or None."""
    lines = read_key_lines(path, "lock_spin")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on", "alternate"):
        die("%s: lock_spin must be off, on or alternate" % at)
    return v


def read_command_ask(path):
    """The profile's 'nvn_command_ask = driver|remember|spill|alternate' value, or None."""
    lines = read_key_lines(path, "nvn_command_ask")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("driver", "remember", "spill", "alternate"):
        die("%s: nvn_command_ask must be driver, remember, spill or alternate" % at)
    return v


def read_present_pacing(path):
    """The profile's 'present_pacing = off|on' value, or None."""
    lines = read_key_lines(path, "present_pacing")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on"):
        die("%s: present_pacing must be off or on" % at)
    return v


def read_command_min(path):
    """The profile's 'nvn_command_min = 512|1024|2048|4096|8192|16384' value, or None."""
    lines = read_key_lines(path, "nvn_command_min")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("512", "1024", "2048", "4096", "8192", "16384"):
        die("%s: nvn_command_min must be 512, 1024, 2048, 4096, 8192 or 16384" % at)
    return v


def read_render_condition(path):
    """The profile's 'gpu_render_condition = on|off|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_render_condition")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("on", "off", "alternate"):
        die("%s: gpu_render_condition must be on, off or alternate" % at)
    return v


def read_sync_ahead(path):
    """The profile's 'gpu_sync_ahead = off|on|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_sync_ahead")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on", "alternate"):
        die("%s: gpu_sync_ahead must be off, on or alternate" % at)
    return v


def read_frame_ahead(path):
    """The profile's 'gpu_frame_ahead = off|on|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_frame_ahead")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on", "alternate"):
        die("%s: gpu_frame_ahead must be off, on or alternate" % at)
    return v


def read_clear_skip(path):
    """The profile's 'gpu_clear_skip = on|off|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_clear_skip")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("on", "off", "alternate"):
        die("%s: gpu_clear_skip must be on, off or alternate" % at)
    return v


def read_tiled_cache(path):
    """The profile's 'gpu_tiled_cache = off|on|alternate' value, or None."""
    lines = read_key_lines(path, "gpu_tiled_cache")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("off", "on", "alternate"):
        die("%s: gpu_tiled_cache must be off, on or alternate" % at)
    return v


def read_cached_pools(path):
    """The profile's 'gpu_cached_pools = uncached|cached' value, or None."""
    lines = read_key_lines(path, "gpu_cached_pools")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("uncached", "cached"):
        die("%s: gpu_cached_pools must be uncached or cached" % at)
    return v


def read_uncached_pools(path):
    """The profile's 'gpu_uncached_pools = uncached|cached' value, or None."""
    lines = read_key_lines(path, "gpu_uncached_pools")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("uncached", "cached"):
        die("%s: gpu_uncached_pools must be uncached or cached" % at)
    return v


def read_timestamps(path):
    """The profile's 'gpu_timestamps = ns|raw' value, or None."""
    lines = read_key_lines(path, "gpu_timestamps")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("ns", "raw"):
        die("%s: gpu_timestamps must be ns or raw" % at)
    return v


def read_ordered_dither(path):
    """The profile's 'gpu_ordered_dither = keep|flat' value, or None."""
    lines = read_key_lines(path, "gpu_ordered_dither")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("keep", "flat"):
        die("%s: gpu_ordered_dither must be keep or flat" % at)
    return v


def read_bisect(path):
    """The profile's shader bisect: its 'gpu_bisect = <key> ...' keys and
    'gpu_bisect_ms = <ms>' value (docs/profile.md); ([], None) without."""
    keys = []
    for at, v in read_key_lines(path, "gpu_bisect"):
        for w in v.replace(",", " ").split():
            if len(w) != 16 or any(c not in "0123456789abcdefABCDEF" for c in w):
                die("%s: gpu_bisect takes 16-digit shader keys" % at)
            keys.append(w.lower())
    if len(keys) > 256:
        die("%s: gpu_bisect lists %d keys (256 at most)" % (path, len(keys)))
    ms = None
    lines = read_key_lines(path, "gpu_bisect_ms")
    if lines:
        at, v = lines[-1]
        if not v.isdigit() or not 100 <= int(v) <= 60000:
            die("%s: gpu_bisect_ms must be 100-60000" % at)
        ms = int(v)
    return keys, ms


def read_skip(path):
    """The profile's 'gpu_skip = <key> ...' keys (docs/profile.md); [] without."""
    keys = []
    for at, v in read_key_lines(path, "gpu_skip"):
        for w in v.replace(",", " ").split():
            if len(w) != 16 or any(c not in "0123456789abcdefABCDEF" for c in w):
                die("%s: gpu_skip takes 16-digit shader keys" % at)
            keys.append(w.lower())
    if len(keys) > 64:
        die("%s: gpu_skip lists %d keys (64 at most)" % (path, len(keys)))
    return keys


def read_marks(path):
    """The profile's 'gpu_marks = on|off' value (docs/profile.md), or None."""
    lines = read_key_lines(path, "gpu_marks")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("on", "off"):
        die("%s: gpu_marks must be on or off" % at)
    return v


# Diagnostic keys game.ini gets as the profile gives them (docs/profile.md):
# the last line's value, one of these.
CHOICE_KEYS = (("gpu_serialize", ("off", "lists", "calls", "queues", "kick", "own")),
               ("gpu_async_submit", ("on", "off")),
               ("gpu_l2_wait", ("off", "barriers", "lists")),
               ("gpu_list_split", ("on", "off")),
               ("gpu_kick_split", ("on", "off")),
               ("gpu_dry_fence", ("on", "off")),
               ("gpu_replay_rare", ("on", "off")),
               ("gpu_zcull", ("all", "main", "off")),
               ("gpu_target_barrier", ("on", "off", "alternate")),
               ("gpu_swapchain_images", ("game", "2", "3", "4")),
               ("gpu_readback", ("off", "on")),
               ("gpu_copy_check", ("off", "on")),
               ("gpu_frame_wait", ("off", "count", "on")),
               ("gpu_block_reuse", ("off", "on")),
               ("gpu_passthrough_test", ("off", "on")),
               ("zalias_probe", ("off", "on")),
               ("gpu_present_wait", ("service", "game")))


def read_choice(path, key, choices):
    """The profile's last '<key> = <choice>' value, or None."""
    lines = read_key_lines(path, key)
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in choices:
        die("%s: %s must be %s" % (at, key, " or ".join(choices)))
    return v


def read_max_aniso(path, opts):
    """The profile's 'gpu_max_anisotropy = [@<option>] 1|2|4|8|16' lines for
    game.ini: the last plain value, then the last value of each option (an
    option must be declared above)."""
    names = [o.split()[0] for o in opts]
    plain, by_opt = None, {}
    for at, v in read_key_lines(path, "gpu_max_anisotropy"):
        opt = None
        if v.startswith("@"):
            opt, _, v = v[1:].partition(" ")
            if opt not in names:
                die("%s: gpu_max_anisotropy names option %s, which no option line "
                    "above declares" % (at, opt))
        v = v.strip()
        if v not in ("1", "2", "4", "8", "16"):
            die("%s: gpu_max_anisotropy must be [@<option>] 1, 2, 4, 8 or 16" % at)
        if opt:
            by_opt[opt] = v
        else:
            plain = v
    return ([plain] if plain else []) + ["@%s %s" % kv for kv in by_opt.items()]


def read_caller_priority(path):
    """The profile's 'caller_priority = current|own' value, or None."""
    lines = read_key_lines(path, "caller_priority")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("current", "own"):
        die("%s: caller_priority must be current or own" % at)
    return v


def read_spin_sleep(path):
    """The profile's 'spin_sleep = on|off' value, or None."""
    lines = read_key_lines(path, "spin_sleep")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("on", "off"):
        die("%s: spin_sleep must be on or off" % at)
    return v


def read_scene_fxaa(path, opts):
    """The profile's one 'scene_fxaa = [@<option>] on' line for game.ini (an
    option must be declared above), or None."""
    names = [o.split()[0] for o in opts]
    found = read_key_lines(path, "scene_fxaa")
    if not found:
        return None
    at, v = found[0]
    words = v.split()
    if len(found) > 1 or words[-1:] != ["on"] or len(words) > 2 or \
            (len(words) == 2 and not words[0].startswith("@")):
        die("%s: scene_fxaa must be one '[@<option>] on' line" % (found[-1][0]))
    if len(words) == 2 and words[0][1:] not in names:
        die("%s: scene_fxaa names option %s, which no option line above declares"
            % (at, words[0][1:]))
    return v


def read_size_default(path, key):
    """The profile's '<key> = <width>x<height>' value (render, dynamic_floor:
    the settings' defaults for the game), or None."""
    lines = read_key_lines(path, key)
    if not lines:
        return None
    at, v = lines[-1]
    m = re.fullmatch(r"([0-9]+)x([0-9]+)", v)
    if not m or not all(16 <= int(d) <= 4096 for d in m.groups()):
        die("%s: %s must be <width>x<height>, each 16 to 4096" % (at, key))
    return v


def read_dynamic(path):
    """The profile's 'dynamic = on|off' value (the Dynamic resolution
    setting's default for the game), or None."""
    lines = read_key_lines(path, "dynamic")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("on", "off"):
        die("%s: dynamic must be on or off" % at)
    return v


def read_texture_size(path):
    """The profile's 'texture_size = full|2048|1024|512|256|128' value, or None."""
    lines = read_key_lines(path, "texture_size")
    if not lines:
        return None
    at, v = lines[-1]
    v = v.strip()
    if v not in ("full", "2048", "1024", "512", "256", "128"):
        die("%s: texture_size must be full, 2048, 1024, 512, 256 or 128" % at)
    return v


def read_language(path):
    """The profile's 'language = ...' value, or None."""
    lines = read_key_lines(path, "language")
    if not lines:
        return None
    at, v = lines[-1]
    if not LANG_RE.fullmatch(v):
        die("%s: language must be a language code such as en-US" % at)
    return v


GAME_LOG_RE = re.compile(r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) 0x[0-9a-fA-F]{1,8}( .*)?")
GAME_LOG_MAX = 4  # O2N_GAME_LOG_MAX


def read_game_logs(path):
    """The profile's 'game_log = ...' lines (see include/o2n/gamelog.h)."""
    out = []
    for at, v in read_key_lines(path, "game_log"):
        m = GAME_LOG_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: game_log must be '<module>+0x<offset> 0x<first word> [note]' with a "
                "4-aligned offset" % at)
        out.append(v)
    if len(out) > GAME_LOG_MAX:
        die("%s has %d game_log lines; the runtime takes at most %d" % (path, len(out),
                                                                       GAME_LOG_MAX))
    return out


def read_heap_free(path):
    """The profile's 'heap_free = ...' line (see include/o2n/heapfree.h): off,
    or where the function is. None without one."""
    lines = read_key_lines(path, "heap_free")
    if len(lines) > 1:
        die("%s: a second heap_free line; the runtime takes one" % lines[1][0])
    for at, v in lines:
        m = GAME_LOG_RE.fullmatch(v)
        if v != "off" and (not m or int(m.group(1), 16) % 4 or re.match(r"nro[0-9]+\+", v)):
            die("%s: heap_free must be off or '<module>+0x<offset> 0x<first word> [note]' with a "
                "4-aligned offset, in a module the game starts with" % at)
        return v
    return None


PROBE_MAX = 8  # O2N_PROBE_MAX


CODE_RE = re.compile(r"cave\+0x([0-9a-fA-F]{1,8})((?: (?:0x[0-9a-fA-F]{1,8}|bl?:[A-Za-z0-9]{1,15}"
                     r"\+0x[0-9a-fA-F]{1,8})){1,16})")
CODE_BRANCH_MAX = 32  # O2N_CODE_BRANCH_MAX


def read_code(path):
    """The profile's 'code = cave+0x<offset> <word> ...' lines (made by
    scripts/o2n_cave.py; include/o2n/patch.h), checked as the runtime checks
    them: 4-aligned, at most 16 words a line, inside the cave, each word
    once, at most CODE_BRANCH_MAX branches."""
    out, taken, branches = [], set(), 0
    for at, v in read_key_lines(path, "code"):
        m = CODE_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: code must be 'cave+0x<offset> <word> ...' (0x<hex> or "
                "b:/bl:<module>+0x<offset>, 1 to 16 words, a 4-aligned offset)" % at)
        off = int(m.group(1), 16)
        words = m.group(2).split()
        for i, w in enumerate(words):
            if off + 4 * i >= 0x4000 or off + 4 * i in taken:
                die("%s: code word cave+0x%x is outside the cave or set twice" % (
                    at, off + 4 * i))
            taken.add(off + 4 * i)
            branches += w.startswith("b")
        out.append(v)
    if branches > CODE_BRANCH_MAX:
        die("%s has %d code branches; the runtime takes at most %d" % (
            path, branches, CODE_BRANCH_MAX))
    return out


def read_probes(path):
    """The profile's 'probe = ...', 'probe_if = ...' and 'probe_values = ...'
    lines (see include/o2n/gamelog.h), as three lists."""
    probes, tests, values = [], [], []
    for at, v in read_key_lines(path, "probe"):
        m = GAME_LOG_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: probe must be '<module>+0x<offset> 0x<word there> [note]' with a "
                "4-aligned offset" % at)
        probes.append(v)
    places = {v.split()[0] for v in probes}
    for at, v in read_key_lines(path, "probe_if"):
        m = PROBE_IF_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: probe_if must be '<module>+0x<offset> <register><steps>[&0x<mask>] "
                "<== != >= <> 0x<value>'" % at)
        if v.split()[0] not in places:
            die("%s: probe_if %s has no probe line at that place" % (at,
                                                                             v.split()[0]))
        tests.append(v)
    for at, v in read_key_lines(path, "probe_values"):
        m = PROBE_VALUES_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: probe_values must be '<module>+0x<offset> <register><steps>'" % at)
        if v.split()[0] not in places:
            die("%s: probe_values %s has no probe line at that place" % (at, v.split()[0]))
        values.append(v)
    for what, lst in (("probe", probes), ("probe_if", tests), ("probe_values", values)):
        if len(lst) > PROBE_MAX:
            die("%s has %d %s lines; the runtime takes at most %d" % (path, len(lst), what,
                                                                     PROBE_MAX))
    return probes, tests, values


PRESENT_GATE_RE = re.compile(
    r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) 0x[0-9a-fA-F]{1,8} [wx]([0-9]|1[0-5])"
    r"( max[1-4](?=( |$)))?(?! max)( .*)?")


def read_present_gate(path):
    """The profile's 'present_gate = ...' line (see include/o2n/pgate.h and
    include/o2n/config.h), or None."""
    lines = read_key_lines(path, "present_gate")
    if len(lines) > 1:
        die("%s: a second present_gate line; the runtime takes one" % lines[1][0])
    for at, v in lines:
        m = PRESENT_GATE_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: present_gate must be '<module>+0x<offset> 0x<word there> w<n> "
                "[max<k>] [note]' with a 4-aligned offset, w0 to w15 and k 1 to 4" % at)
        return v
    return None


FRAME_STEPS_RE = re.compile(
    r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) 0x[0-9a-fA-F]{1,8} x([0-9]|1[0-5])"
    r"( max[1-4](?=( |$)))?(?! max)( .*)?")


def read_frame_steps(path):
    """The profile's 'frame_steps = ...' line (see include/o2n/pgate.h and
    include/o2n/config.h), or None."""
    lines = read_key_lines(path, "frame_steps")
    if len(lines) > 1:
        die("%s: a second frame_steps line; the runtime takes one" % lines[1][0])
    for at, v in lines:
        m = FRAME_STEPS_RE.fullmatch(v)
        if not m or int(m.group(1), 16) % 4:
            die("%s: frame_steps must be '<module>+0x<offset> 0x<word there> x<n> "
                "[max<k>] [note]' with a 4-aligned offset, x0 to x15 and k 1 to 4" % at)
        return v
    return None


PGATE_KEEP_MAX = 32  # O2N_PGATE_KEEP_MAX


def read_present_gate_keep(path, gate):
    """The profile's 'present_gate_keep = <key> ...' keys (include/o2n/config.h):
    the compute shaders frames not shown run. They need the gate line."""
    lines = read_key_lines(path, "present_gate_keep")
    keys = []
    for at, v in lines:
        words = v.replace(",", " ").split()
        if not words:
            die("%s: present_gate_keep takes 16-digit compute shader keys" % at)
        for w in words:
            if len(w) != 16 or any(c not in "0123456789abcdefABCDEF" for c in w):
                die("%s: present_gate_keep takes 16-digit compute shader keys" % at)
            keys.append(w.lower())
    if len(keys) > PGATE_KEEP_MAX:
        die("%s: present_gate_keep lists %d keys (%d at most)" % (path, len(keys),
                                                                  PGATE_KEEP_MAX))
    if keys and not gate:
        die("%s: present_gate_keep needs a present_gate line" % lines[0][0])
    return keys


HOLD_PCT = r"([0-9]{1,4})(?:\.([0-9]))?"
SCENE_GPU_TIME_RE = re.compile(
    r"[A-Za-z0-9]{1,15}\+0x([0-9a-fA-F]{1,8}) 0x[0-9a-fA-F]{1,8} x([0-9]|1[0-5])"
    r"(?: over " + HOLD_PCT + r"/([0-9]{1,3}) under " + HOLD_PCT + r"/([0-9]{1,3}) hold " +
    HOLD_PCT + r")?(?!(?: (?:over|under|hold)\b))( .*)?")


def read_scene_aim(path):
    """The profile's 'scene_aim = <percent>' line (50 to 100; see
    docs/profile.md), or None."""
    lines = read_key_lines(path, "scene_aim")
    if len(lines) > 1:
        die("%s: a second scene_aim line; the runtime takes one" % lines[1][0])
    for at, v in lines:
        if not re.fullmatch(r"[0-9]{2,3}", v) or not 50 <= int(v) <= 100:
            die("%s: scene_aim must be a percent from 50 to 100" % at)
        return str(int(v))
    return None


def read_scene_gpu_time(path):
    """The profile's 'scene_gpu_time = ...' line (see include/o2n/config.h and
    include/o2n/gfx.h), or None."""
    lines = read_key_lines(path, "scene_gpu_time")
    if len(lines) > 1:
        die("%s: a second scene_gpu_time line; the runtime takes one" % lines[1][0])
    for at, v in lines:
        m = SCENE_GPU_TIME_RE.fullmatch(v)
        ok = m is not None and int(m.group(1), 16) % 4 == 0
        if ok and m.group(3) is not None:
            pm = [int(m.group(i)) * 10 + int(m.group(i + 1) or 0) for i in (3, 6, 9)]
            counts = [int(m.group(5)), int(m.group(8))]
            ok = all(10 <= x <= 3000 for x in pm) and all(1 <= c <= 255 for c in counts) and \
                pm[1] < pm[2] < pm[0]
        if not ok:
            die("%s: scene_gpu_time must be '<module>+0x<offset> 0x<word there> x<n> "
                "[over <p>/<n> under <p>/<n> hold <p>] [note]' with a 4-aligned offset, x0 to "
                "x15, percents 1 to 300 with at most one decimal, under < hold < over, and "
                "counts 1 to 255" % at)
        return v
    return None


def read_patches(path):
    """The profile's option sets and 'patch = ...' lines, in order (see
    include/o2n/patch.h and include/o2n/config.h): (options, patches). A
    patch's '@<option>' must be declared by an option line above it."""
    out, opts = [], []
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        k = k.strip()
        if k == "option":
            v = " ".join(v.split())
            m = OPTION_RE.fullmatch(v)
            if not m:
                die("%s: option must be '<name> on|off <label>' (name: letters, "
                    "digits, '_', one ':' between a group and a value, at most 15; label at "
                    "most 63 characters)" % at)
            if m.group(1) in [o.split()[0] for o in opts]:
                die("%s: option %s is declared twice" % (at, m.group(1)))
            grp = m.group(1).partition(":")[0] if ":" in m.group(1) else None
            if grp and m.group(2) == "on" and any(
                    o.split()[0].startswith(grp + ":") and o.split()[1] == "on" for o in opts):
                die("%s: group %s already has a member on by default" % (at, grp))
            opts.append(v)
            continue
        if k != "patch":
            continue
        v = " ".join(v.split(" #", 1)[0].split())
        body = v
        if v.startswith("@"):
            name, _, body = v[1:].partition(" ")
            if name not in [o.split()[0] for o in opts]:
                die("%s: patch names option %s, which no option line above "
                    "declares" % (at, name))
        m = PATCH_RE.fullmatch(body)
        if not m or int(m.group(1), 16) % 4:
            die("%s: patch must be '[@<option>] <module>+0x<offset> 0x<old> "
                "0x<new>|b:<module>+0x<offset>|bl:<module>+0x<offset> [note]' with "
                "4-aligned offsets" % at)
        out.append(v)
    if len(out) > PATCH_MAX:
        die("%s has %d patches; the runtime takes at most %d" % (path, len(out), PATCH_MAX))
    if len(opts) > OPTION_MAX:
        die("%s has %d options; the runtime takes at most %d" % (path, len(opts), OPTION_MAX))
    return opts, out


SWAP_RE = re.compile(r"(?:@(\S+) )?([0-9a-fA-F]{16}) ([0-9a-fA-F]{16})(?: .*)?")
SHADER_SWAP_MAX = 128  # O2N_SHADER_SWAP_MAX
DEPTH_OFF_RE = re.compile(r"(?:@(\S+) )?([0-9a-fA-F]{16})(?: .*)?")
SHADER_DEPTH_OFF_MAX = 64  # O2N_SHADER_DEPTH_OFF_MAX


OPTION_NOTE_MAX = 96  # O2N_OPTION_NOTE_MAX


def read_option_extras(path, opts):
    """The profile's 'upscale = <group> [<value>]' line (or None), its
    'note = <option> <text>' lines and which of 'scene_upscale = on' (or
    'window': "window_copy" too) and 'upscale_always = on' it has
    (include/o2n/config.h), checked as the runtime checks them: options and
    groups declared above, once each."""
    upscale, notes, ons = None, [], []
    declared = []
    window = False
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        k = k.strip()
        v = " ".join(v.split(" #", 1)[0].split())
        if k == "option" and v:
            declared.append(v.split()[0])
        elif k == "note":
            name, _, text = v.partition(" ")
            if name not in declared or name not in [o.split()[0] for o in opts]:
                die("%s: note names option %s, which no option line above "
                    "declares" % (at, name))
            if not text or len(text.encode()) >= OPTION_NOTE_MAX:
                die("%s: note must be '<option> <text>', the text under %d bytes"
                    % (at, OPTION_NOTE_MAX))
            if name in [x.split()[0] for x in notes]:
                die("%s: option %s already has a note" % (at, name))
            notes.append(v)
        elif k == "upscale":
            groups = [d.split(":", 1)[0] for d in declared if ":" in d]
            words = v.split()
            if upscale is not None or not 1 <= len(words) <= 2 or words[0] not in groups or \
                    (len(words) == 2 and "%s:%s" % tuple(words) not in declared):
                die("%s: upscale must be one '<group> [<value>]' line naming an "
                    "option group declared above, and with a value its member "
                    "<group>:<value> (used when upscaling is none)" % at)
            upscale = v
        elif k == "scene_upscale":
            if v not in ("on", "window") or k in ons:
                die("%s: scene_upscale must be one 'scene_upscale = on' or "
                    "'scene_upscale = window' line" % at)
            ons.append(k)
            window = v == "window"
        elif k == "upscale_always":
            if v != "on" or k in ons:
                die("%s: %s must be one '%s = on' line" % (at, k, k))
            ons.append(k)
    if window:
        ons.append("window_copy")
    return upscale, notes, ons


def read_shader_swaps(path, opts):
    """The profile's 'shader_swap = [@<option>] <key> <key> [note]' lines
    (include/o2n/config.h); an option must be declared above."""
    out = []
    names = [o.split()[0] for o in opts]
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        if k.strip() != "shader_swap":
            continue
        v = " ".join(v.split(" #", 1)[0].split())
        m = SWAP_RE.fullmatch(v)
        if not m or m.group(2).lower() == m.group(3).lower():
            die("%s: shader_swap must be '[@<option>] <key> <key> [note]' with two "
                "different keys of 16 hex digits" % at)
        if m.group(1) and m.group(1) not in names:
            die("%s: shader_swap names option %s, which no option line above "
                "declares" % (at, m.group(1)))
        out.append(v)
    if len(out) > SHADER_SWAP_MAX:
        die("%s has %d shader_swap lines; the runtime takes at most %d" %
            (path, len(out), SHADER_SWAP_MAX))
    return out


def read_shader_depth_off(path, opts):
    """The profile's 'shader_depth_off = [@<option>] <key> [note]' lines
    (include/o2n/config.h); an option must be declared above, and a key
    named once."""
    out, keys = [], set()
    names = [o.split()[0] for o in opts]
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        if k.strip() != "shader_depth_off":
            continue
        v = " ".join(v.split(" #", 1)[0].split())
        m = DEPTH_OFF_RE.fullmatch(v)
        if not m:
            die("%s: shader_depth_off must be '[@<option>] <key> [note]' with a key of 16 "
                "hex digits" % at)
        if m.group(1) and m.group(1) not in names:
            die("%s: shader_depth_off names option %s, which no option line above "
                "declares" % (at, m.group(1)))
        if m.group(2).lower() in keys:
            die("%s: shader_depth_off names %s a second time" % (at, m.group(2)))
        keys.add(m.group(2).lower())
        out.append(v)
    if len(out) > SHADER_DEPTH_OFF_MAX:
        die("%s has %d shader_depth_off lines; the runtime takes at most %d" %
            (path, len(out), SHADER_DEPTH_OFF_MAX))
    return out


def read_scene(path, opts):
    """The profile's 'size_step' and 'scene_size' lines
    (include/o2n/config.h), checked as the runtime checks them:
    (step or None, sites)."""
    sites, step = [], None
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        k = k.strip()
        v = " ".join(v.split(" #", 1)[0].split())
        if k == "size":
            die("%s: size lines are gone: render sizes are settings now (render, "
                "upscaling, dynamic, dynamic_floor). Delete the size lines and their "
                "options (docs/profile.md)" % at)
        elif k == "size_step":
            m = STEP_RE.fullmatch(v)
            if step is not None or not m or not all(1 <= int(x) <= 512 for x in m.groups()):
                die("%s: size_step must be one '<width>x<height>' line, each 1..512"
                    % at)
            step = v
        elif k == "scene_size":
            m = SCENE_RE.fullmatch(v)
            ok = m is not None and int(m.group(1), 16) % 4 == 0
            if ok and m.group(4) is not None:
                rank, ranks = int(m.group(4)), int(m.group(5))
                ok = m.group(3).startswith(("handheld", "docked")) and \
                    1 <= ranks <= SCENE_RANK_MAX and rank <= ranks
            branch = ok and not m.group(2).startswith("0x")
            ok = ok and (not branch or m.group(3) in ("fixed", "dyn"))
            w = int(m.group(2), 16) if ok and not branch else 0
            if ok and m.group(3).startswith("live."):
                # Half of the live scene size's address: a data word.
                ok = w == 0
            elif ok and m.group(3).startswith("floor."):
                # A movz or movk at shift 0 (lo) or 16 (hi); no data word.
                ok = (w & 0x7f800000) in (0x52800000, 0x72800000) and \
                    (w >> 21) & 3 == (1 if m.group(3) == "floor.hi" else 0)
            elif ok and m.group(3) not in ("fixed", "dyn") and w != 0:
                # A movz at shift 0 (16 with f); for a size also a movk at
                # its own shift (a 32-bit one only at 0 or 16).
                hw = (w >> 21) & 3
                flt = m.group(3).endswith("f")
                movk = (w & 0x7f800000) == 0x72800000 and (w >> 31 or hw < 2)
                ok = ((w & 0x7f800000) == 0x52800000 and hw == (1 if flt else 0)) or \
                    (movk and not flt and m.group(3).startswith(("handheld", "docked")))
            if not ok:
                die("%s: scene_size must be '<module>+0x<offset> 0x<old> 0x<new> "
                    "fixed|dyn|fps[f]|floor.lo|floor.hi|live.lo|live.hi|interval|handheld.w|"
                    "handheld.h|docked.w|docked.h[f][-<rank>/<ranks>] [note]' (4-aligned; "
                    "the new word a movz shifted by 0, or by 16 with f, a movk for a size, "
                    "or 0 for a data word; for floor.lo/hi a movz or movk shifted by 0/16; "
                    "for live.lo/hi 0 (a data word); or "
                    "b:/bl:<module>+0x.. on "
                    "fixed and dyn; ranks only on sizes, rank 0..ranks, ranks 1..%d)"
                    % (at, SCENE_RANK_MAX))
            sites.append(v)
    if len(sites) > SCENE_SITE_MAX:
        die("%s has %d scene_size lines; the runtime takes at most %d" %
            (path, len(sites), SCENE_SITE_MAX))
    return step, sites


# A profile of several updates: the game's other update folders on the card
# get this ending while one is chosen. The runtime boots the highest
# all-digit folder under updates/ (else base/), and picks the exefs and the
# romfs on their own (src/common/dump.c), so any other active one would mix
# in. A parked folder is skipped; choosing its update again renames it back,
# and the copy then finds its files there already.
PARKED = ".off"


def park_updates(card, profile, prof):
    """Before the code or data of a profile of several updates goes: only the
    chosen update's folder stays active in the game's folder on the card;
    the others are parked, and the chosen one comes back if a copy parked it.
    A rename the card refuses stops the copy before anything is sent. A
    profile of one update: nothing."""
    if not o2n_profile.versions(profile):
        return
    top = "%s/games/%s" % (ROOT, prof["folder"])
    want = "updates/%d" % prof["version"] if prof["version"] else "base"
    here = ["base"] if "base" in card.list(top) else []
    here += ["updates/" + n for n in card.list(top + "/updates") if n.isdigit()]

    def rename(src, dst):
        try:
            card.rename("%s/%s" % (top, src), "%s/%s" % (top, dst))
        except (OSError, EOFError, FtpError, o2n_card.CardError) as e:
            die("cannot rename %s/%s to %s on the card (%s)" % (top, src,
                                                               posixpath.basename(dst), e))

    for sub in here:
        if sub == want:
            continue
        dst, k = sub + PARKED, 2
        while card.exists("%s/%s" % (top, dst)):  # never over an earlier one
            dst, k = "%s%s-%d" % (sub, PARKED, k), k + 1
        rename(sub, dst)
        print("  parked   %s (as %s)" % (sub, posixpath.basename(dst)))
    if want not in here and card.exists("%s/%s%s" % (top, want, PARKED)):
        rename(want + PARKED, want)
        print("  restored %s" % want)


def push_exefs(card, exefs, game, version, hide=()):
    """Copies the ExeFS modules, except those in hide (exefs_hide)."""
    if not re.fullmatch(r"[A-Za-z0-9 ._()\-]+", game) or game in (".", ".."):
        die("game name may only use letters, digits, space and ._()-")
    sub = "updates/%d/exefs" % version if version else "base/exefs"
    files = [m for m in MODULES
             if m not in hide and os.path.isfile(os.path.join(exefs, m))]
    if "main" not in files or "main.npdm" not in files:
        die("%s does not look like an ExeFS (main and main.npdm required)" % exefs)
    dest = "%s/games/%s/%s" % (ROOT, game, sub)
    print("ExeFS -> %s" % dest)
    for m in files:
        card.put(os.path.join(exefs, m), dest + "/" + m, full=True)


def cmd_push_exefs(card, args):
    if len(args) < 2:
        die("usage: push-exefs <exefs dir> <game name> [update version]")
    push_exefs(card, args[0], args[1], int(args[2]) if len(args) > 2 else 0)


ROMFS_HIDE_MAX = 16   # O2N_ROMFS_HIDE_MAX
ROMFS_HIDE_LEN = 160  # O2N_ROMFS_HIDE_LEN, with the terminator


def read_romfs_hide(path, prof):
    """The profile's 'romfs_hide = ...' lines (include/o2n/config.h), each a path
    relative to the dump's romfs folder (next to exefs) that must exist there."""
    out, romfs = [], None
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        if k.strip() != "romfs_hide":
            continue
        v = v.split(" #", 1)[0].strip()
        parts = v.split("/")
        if (not v or len(v.encode()) >= ROMFS_HIDE_LEN or
                any(c in ("", ".", "..") for c in parts)):
            die("%s: romfs_hide must be 'dir/file' relative to the romfs folder "
                "(no leading or trailing '/', no '.' or '..'), under %d bytes" %
                (at, ROMFS_HIDE_LEN))
        if romfs is None:
            romfs = os.path.join(os.path.dirname(os.path.normpath(local_path(prof, "exefs"))),
                                 "romfs")
        # Each part as listed, not os.path.exists: that ignores case on macOS
        # and Windows, the console does not.
        here = romfs
        for c in parts:
            try:
                names = os.listdir(here)
            except OSError:
                names = []
            if c not in names:
                die("%s: romfs_hide %s is not in %s" % (at, v, romfs))
            here = os.path.join(here, c)
        out.append(v)
    if len(out) > ROMFS_HIDE_MAX:
        die("%s has %d romfs_hide lines; the runtime takes at most %d" %
            (path, len(out), ROMFS_HIDE_MAX))
    return out


def read_exefs_hide(path):
    """The profile's 'exefs_hide = ...' lines (include/o2n/config.h): subsdk
    modules the runtime leaves out of the load."""
    out = []
    for at, line in profile_lines(path):
        k, v = line.split("=", 1)
        if k.strip() != "exefs_hide":
            continue
        v = v.split(" #", 1)[0].strip()
        if not re.fullmatch(r"subsdk[0-9]", v) or v in out:
            die("%s: exefs_hide must name a module subsdk0..subsdk9, each once" % at)
        out.append(v)
    return out


def check_hidden_modules(profile, hide, lines):
    """Dies when a patch, code or scene line names a module exefs_hide leaves
    out: the runtime would not find it."""
    for v in lines:
        m = re.search(r"\b(subsdk[0-9])\+0x", v)
        if m and m.group(1) in hide:
            die("%s: '%s' names %s, which exefs_hide leaves out" % (profile, v, m.group(1)))


def push_ini(card, profile):
    """Writes games/<folder>/game.ini from the profile. A profile of several
    versions first parks the versions not chosen (park_updates: the chosen
    version's game.ini must never go over another active version), and each
    version folder on the card the profile is made for gets its own game.ini,
    made for that version, which the settings app switches to. The version
    folders' own go first: the settings app puts the active version's own
    over the top one when they differ, so a copy stopped in between leaves
    the new text."""
    prof = read_profile(profile)
    folder, text = ini_text(profile)
    top = "%s/games/%s" % (ROOT, folder)
    if o2n_profile.versions(profile):
        park_updates(card, profile, prof)
        for sub, data in version_inis(card, profile, prof, top, text):
            card.put_bytes(data, "%s/%s/game.ini" % (top, sub))
    card.put_bytes(text, top + "/game.ini")


def card_versions(card, top):
    """[(version, folder)] of the version folders with code in the game's
    folder on the card: base and updates/<n>, parked ones (.off, .off-2, ...)
    too."""
    out = [(0, n) for n in card.list(top) if n == "base" or n.startswith("base" + PARKED)]
    for n in card.list(top + "/updates"):
        m = re.fullmatch(r"([0-9]+)(\.off.*)?", n)
        if m:
            out.append((int(m.group(1)), "updates/" + n))
    return [(v, sub) for v, sub in out if card.size("%s/%s/exefs/main" % (top, sub)) is not None]


def version_dump(prof, version):
    """(the exefs of `version` in the dump folder of the chosen dump, or None
    when it is not there; that dump folder, or "")."""
    exefs = os.path.expanduser(prof.get("exefs") or "")
    if not exefs or o2n_profile.dump_version(exefs) is None:
        return None, ""
    up = os.path.dirname(os.path.abspath(exefs).rstrip("/\\"))
    root = os.path.dirname(up) if os.path.basename(up) == "base" else \
        os.path.dirname(os.path.dirname(up))
    d = os.path.join(root, "base") if version == 0 else os.path.join(root, "updates",
                                                                       str(version))
    ok = os.path.isdir(os.path.join(d, "exefs")) and os.path.isdir(os.path.join(d, "romfs"))
    return (os.path.join(d, "exefs") if ok else None), root


def version_ini(profile, prof, v):
    """(the game.ini of version `v`, another than the chosen one, or None;
    why not). It is made through the version pin (o2n_profile.PIN_ENV) with
    that version's own dump, for the romfs_hide checks."""
    what = "the base game" if v == 0 else "update %d" % v
    exefs, root = version_dump(prof, v)
    if exefs is None:
        return None, ("%s is not in %s" % (what, root) if root else
                      "the chosen dump is in no dump folder, so %s is not there" % what)
    name = os.path.basename(os.path.normpath(o2n_profile.profile_folder(profile)))
    keep = os.environ.get(o2n_profile.PIN_ENV)
    os.environ[o2n_profile.PIN_ENV] = "%s:%d" % (name, v)
    said = io.StringIO()
    try:
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(said):
            return ini_text(profile, exefs)[1], ""
    except SystemExit:
        why = (said.getvalue().strip().splitlines() or ["its profile cannot be read"])[-1]
        return None, why[len("sdftp: "):] if why.startswith("sdftp: ") else why
    finally:
        if keep is None:
            os.environ.pop(o2n_profile.PIN_ENV, None)
        else:
            os.environ[o2n_profile.PIN_ENV] = keep


def other_version_inis(profile):
    """[(version, bytes)]: the game.ini of each version the profile is made
    for other than the chosen one that can be made now (version_ini), for the
    copy record's stamp of game.ini."""
    prof = read_profile(profile)
    return [(v, data) for v in o2n_profile.versions(profile) if v != prof["version"]
            for data in [version_ini(profile, prof, v)[0]] if data is not None]


def version_inis(card, profile, prof, top, text):
    """[(folder, bytes)]: each version folder on the card the profile is made
    for, with that version's game.ini (the chosen version's is `text`, the top
    one; another's is version_ini's). One whose dump is not there, or whose
    game.ini cannot be made, is skipped with one line."""
    vs = o2n_profile.versions(profile)
    made, out = {prof["version"]: text}, []
    for v, sub in card_versions(card, top):
        if v not in vs:
            continue
        if v not in made:
            made[v], why = version_ini(profile, prof, v)
            if made[v] is None:
                print("  skipped  %s/game.ini (%s)" % (sub, why), flush=True)
        if made[v] is not None:
            out.append((sub, made[v]))
    return out


def ini_text(profile, exefs=None):
    """The game.ini the console gets from the profile: (folder, bytes).
    exefs: the dump to check romfs_hide against (default: local.ini's)."""
    prof = read_profile(profile)
    if exefs:
        prof["exefs"] = exefs
    options, patches = read_patches(profile)
    hide = read_romfs_hide(profile, prof)
    info = ("# Written by scripts/sdftp.py push-game. The installed title with this\n"
            "# title_id boots this folder.\nname = %s\ntitle_id = 0x%016x\n" %
            (prof["name"], prof["title_id"]))
    if prof.get("game_version"):
        # The settings app names the version by it.
        info += ("# The game's own name of this version (docs/profile.md).\n"
                 "game_version = %s\n" % prof["game_version"])
        print("game.ini: game_version = %s" % prof["game_version"])
    mem = [(k, prof[k]) for k in MEMORY_KEYS if prof.get(k)]
    if mem:
        info += "# Memory settings from the profile (docs/profile.md).\n"
        info += "".join("%s = %s\n" % kv for kv in mem)
        print("game.ini: %s" % ", ".join("%s = %s" % kv for kv in mem))
    if options:
        info += ("# Option sets from the profile (include/o2n/config.h); the settings app\n"
                 "# turns them on or off.\n")
        info += "".join("option = %s\n" % v for v in options)
        print("game.ini: option(s) %s" % ", ".join(
            "%s (%s)" % tuple(v.split()[:2]) for v in options))
        upscale, notes, ons = read_option_extras(profile, options)
        if upscale:
            info += ("# The option group that picks how the game upscales its scene.\n"
                     "upscale = %s\n" % upscale)
        if "scene_upscale" in ons:
            sv = "window" if "window_copy" in ons else "on"
            info += ("# The runtime's upscalers replace the game's stretch of its scene.\n"
                     "scene_upscale = %s\n" % sv)
            print("game.ini: scene_upscale = %s" % sv)
        if "upscale_always" in ons:
            info += ("# The game upscales its scene at every render size; the picture is\n"
                     "# the render size.\nupscale_always = on\n")
            print("game.ini: upscale_always = on")
        if notes:
            info += "# What the settings app says under a row for these choices.\n"
            info += "".join("note = %s\n" % v for v in notes)
            print("game.ini: %d note(s)%s" % (len(notes), ", upscale = " + upscale if upscale else ""))
    if patches:
        info += "# Word patches from the profile (include/o2n/patch.h).\n"
        info += "".join("patch = %s\n" % v for v in patches)
        print("game.ini: %d patch(es)" % len(patches))
    code = read_code(profile)
    if code:
        info += ("# Code for the cave, assembled by scripts/o2n_cave.py "
                 "(include/o2n/patch.h).\n")
        info += "".join("code = %s\n" % v for v in code)
        print("game.ini: %d code line(s)" % len(code))
    swaps = read_shader_swaps(profile, options)
    if swaps:
        info += ("# Shaders loaded as replacements from the pack while their option is on\n"
                 "# (include/o2n/config.h).\n")
        info += "".join("shader_swap = %s\n" % v for v in swaps)
        print("game.ini: %d shader_swap line(s)" % len(swaps))
    depth_off = read_shader_depth_off(profile, options)
    if depth_off:
        info += ("# Pixel shaders loaded without their depth output while their option is on\n"
                 "# (include/o2n/config.h).\n")
        info += "".join("shader_depth_off = %s\n" % v for v in depth_off)
        print("game.ini: %d shader_depth_off line(s)" % len(depth_off))
    step, sites = read_scene(profile, options)
    if step is not None or sites:
        info += ("# The render size grid and the words built from the render settings\n"
                 "# (include/o2n/config.h).\n")
        if step is not None:
            info += "size_step = %s\n" % step
        info += "".join("scene_size = %s\n" % v for v in sites)
        print("game.ini: size_step %s, %d scene_size line(s)" % (step, len(sites)))
    exefs_hide = read_exefs_hide(profile)
    if exefs_hide:
        check_hidden_modules(profile, exefs_hide, patches + code + sites)
        info += "# ExeFS modules the runtime leaves out (include/o2n/config.h).\n"
        info += "".join("exefs_hide = %s\n" % v for v in exefs_hide)
        print("game.ini: exefs_hide %s" % ", ".join(exefs_hide))
    if hide:
        info += "# RomFS paths the runtime leaves out (include/o2n/config.h).\n"
        info += "".join("romfs_hide = %s\n" % v for v in hide)
        print("game.ini: romfs_hide %s" % ", ".join(hide))
    perf = read_key_lines(profile, "performance_profile")
    if perf:
        at, v = perf[-1]
        p = o2n_profile.perf_profile_value(v.strip())
        if not p:
            die("%s: performance_profile must be %s" % (at, " or ".join(o2n_profile.PERF_PROFILES)))
        info += ("# The default of the game's Performance profile row: the clocks the\n"
                 "# runtime asks for in handheld mode (docs/profile.md).\n"
                 "performance_profile = %s\n" % p)
        print("game.ini: performance_profile = %s" % p)
    lang = read_language(profile)
    if lang:
        info += "# The language the game is told to use (docs/profile.md).\nlanguage = %s\n" % lang
        print("game.ini: language = %s" % lang)
    logs = read_game_logs(profile)
    if logs:
        info += "# The game's debug print, sent to the log (include/o2n/gamelog.h).\n"
        info += "".join("game_log = %s\n" % v for v in logs)
        print("game.ini: %d game_log line(s)" % len(logs))
    heap = read_heap_free(profile)
    if heap:
        info += "# What the game's heaps free is given back or not (include/o2n/heapfree.h).\n"
        info += "heap_free = %s\n" % heap
        print("game.ini: heap_free = %s" % heap.split()[0])
    probes, tests, values = read_probes(profile)
    if probes:
        info += "# Probes and their tests (include/o2n/gamelog.h).\n"
        info += "".join("probe = %s\n" % v for v in probes)
        info += "".join("probe_if = %s\n" % v for v in tests)
        info += "".join("probe_values = %s\n" % v for v in values)
        print("game.ini: %d probe line(s), %d probe_if line(s), %d probe_values line(s)" % (
            len(probes), len(tests), len(values)))
    gate = read_present_gate(profile)
    if gate:
        info += "# The present gate (include/o2n/pgate.h): the runtime picks the frames shown.\n"
        info += "present_gate = %s\n" % gate
        print("game.ini: present gate at %s" % gate.split()[0])
    keep = read_present_gate_keep(profile, gate)
    if keep:
        info += "# The compute shaders frames not shown run (include/o2n/config.h).\n"
        info += "present_gate_keep = %s\n" % " ".join(keep)
        print("game.ini: frames not shown run %d compute shader(s)" % len(keep))
    aim = read_scene_aim(profile)
    if aim:
        info += ("# The share of a frame the game's resolution controller aims for "
                 "(docs/profile.md).\n")
        info += "scene_aim = %s\n" % aim
        print("game.ini: scene_aim = %s" % aim)
    steps = read_frame_steps(profile)
    if steps:
        info += ("# Frame steps (include/o2n/pgate.h): the runtime gives each such frame "
                 "its steps of the game.\n")
        info += "frame_steps = %s\n" % steps
        print("game.ini: frame steps at %s" % steps.split()[0])
    sgt = read_scene_gpu_time(profile)
    if sgt:
        info += ("# The game's resolution controller gets the runtime's GPU time "
                 "(include/o2n/gfx.h).\n")
        info += "scene_gpu_time = %s\n" % sgt
        print("game.ini: scene GPU time at %s" % sgt.split()[0])
    samples = read_stall_samples(profile)
    if samples:
        info += "# When the stall report samples a presenting game (docs/profile.md).\n"
        info += "stall_samples = %s\n" % samples
        print("game.ini: stall_samples = %s" % samples)
    discard = read_discard_pool(profile)
    if discard:
        info += "# A diagnostic: this NVN pool discards textures that are not render targets.\n"
        info += "nvn_discard_pool = %d\n" % discard
        print("game.ini: nvn_discard_pool = %d" % discard)
    l2 = read_barrier_l2(profile)
    if l2:
        info += "# Whether game barriers flush the GPU's L2 cache (docs/profile.md).\n"
        info += "gpu_barrier_l2 = %s\n" % l2
        print("game.ini: gpu_barrier_l2 = %s" % l2)
    bc = read_bind_cache(profile)
    if bc:
        info += "# Whether draws send only the bindings that changed (docs/profile.md).\n"
        info += "gpu_bind_cache = %s\n" % bc
        print("game.ini: gpu_bind_cache = %s" % bc)
    gf = read_gs_fold(profile)
    if gf:
        info += ("# Whether draws through pass-through geometry shaders go once per viewport "
                 "with no geometry stage (docs/profile.md).\n")
        info += "gpu_gs_fold = %s\n" % gf
        print("game.ini: gpu_gs_fold = %s" % gf)
    ls = read_lock_spin(profile)
    if ls:
        info += ("# Whether the call gate checks a game lock for a few microseconds before\n"
                 "# the kernel's wait for it (docs/profile.md).\n")
        info += "lock_spin = %s\n" % ls
        print("game.ini: lock_spin = %s" % ls)
    na = read_command_ask(profile)
    if na:
        info += ("# What the runtime asks the game's command memory callback for\n"
                 "# (docs/profile.md).\n")
        info += "nvn_command_ask = %s\n" % na
        print("game.ini: nvn_command_ask = %s" % na)
    nm = read_command_min(profile)
    if nm:
        info += ("# The least command memory the device reports and the runtime asks\n"
                 "# the game's callback for (docs/profile.md).\n")
        info += "nvn_command_min = %s\n" % nm
        print("game.ini: nvn_command_min = %s" % nm)
    pp = read_present_pacing(profile)
    if pp:
        info += ("# Whether the presenting thread sleeps after each present so the next\n"
                 "# frame begins later (docs/profile.md).\n")
        info += "present_pacing = %s\n" % pp
        print("game.ini: present_pacing = %s" % pp)
    cs = read_clear_skip(profile)
    if cs:
        info += "# Whether a clear that repeats the last one is left out (docs/profile.md).\n"
        info += "gpu_clear_skip = %s\n" % cs
        print("game.ini: gpu_clear_skip = %s" % cs)
    rc = read_render_condition(profile)
    if rc:
        info += ("# Whether the game's conditional rendering (its occlusion tests) reaches\n"
                 "# the GPU (docs/profile.md).\n")
        info += "gpu_render_condition = %s\n" % rc
        print("game.ini: gpu_render_condition = %s" % rc)
    sa = read_sync_ahead(profile)
    if sa:
        info += ("# Whether sync waits of frames that are not shown are answered before\n"
                 "# the GPU is done (docs/profile.md).\n")
        info += "gpu_sync_ahead = %s\n" % sa
        print("game.ini: gpu_sync_ahead = %s" % sa)
    fa = read_frame_ahead(profile)
    if fa:
        info += ("# Whether the game's frame fence wait is answered once the GPU has its\n"
                 "# frame and passed the one before (docs/profile.md).\n")
        info += "gpu_frame_ahead = %s\n" % fa
        print("game.ini: gpu_frame_ahead = %s" % fa)
    tc = read_tiled_cache(profile)
    if tc:
        info += "# Whether the game's tiled cache actions reach the GPU (docs/profile.md).\n"
        info += "gpu_tiled_cache = %s\n" % tc
        print("game.ini: gpu_tiled_cache = %s" % tc)
    cp = read_cached_pools(profile)
    if cp:
        info += "# How the game's CPU-cached memory pools are mapped for the CPU (docs/profile.md).\n"
        info += "gpu_cached_pools = %s\n" % cp
        print("game.ini: gpu_cached_pools = %s" % cp)
    up = read_uncached_pools(profile)
    if up:
        info += "# How the GPU maps the game's GPU-uncached memory pools (docs/profile.md).\n"
        info += "gpu_uncached_pools = %s\n" % up
        print("game.ini: gpu_uncached_pools = %s" % up)
    ts = read_timestamps(profile)
    if ts:
        info += "# The unit of GPU counter report timestamps (docs/profile.md).\n"
        info += "gpu_timestamps = %s\n" % ts
        print("game.ini: gpu_timestamps = %s" % ts)
    dither = read_ordered_dither(profile)
    if dither:
        info += "# Whether ordered-dither tables in shader constants stay (docs/profile.md).\n"
        info += "gpu_ordered_dither = %s\n" % dither
        print("game.ini: gpu_ordered_dither = %s" % dither)
    tsize = read_texture_size(profile)
    if tsize:
        info += "# The Texture size setting's default (docs/profile.md).\n"
        info += "texture_size = %s\n" % tsize
        print("game.ini: texture_size = %s" % tsize)
    for key, what in (("render", "Render resolution"), ("dynamic_floor", "Lowest resolution")):
        size = read_size_default(profile, key)
        if size:
            info += "# The %s setting's default (docs/profile.md).\n" % what
            info += "%s = %s\n" % (key, size)
            print("game.ini: %s = %s" % (key, size))
    dyn = read_dynamic(profile)
    if dyn:
        info += "# The Dynamic resolution setting's default (docs/profile.md).\n"
        info += "dynamic = %s\n" % dyn
        print("game.ini: dynamic = %s" % dyn)
    aniso = read_max_aniso(profile, options)
    if aniso:
        info += ("# The most anisotropic filtering a sampler gets, some lines only while\n"
                 "# their option is on (docs/profile.md).\n")
        info += "".join("gpu_max_anisotropy = %s\n" % v for v in aniso)
        print("game.ini: gpu_max_anisotropy = %s" % ", ".join(aniso))
    pr = read_caller_priority(profile)
    if pr:
        info += "# The priority a game thread gets back after a wait for the graphics service.\n"
        info += "caller_priority = %s\n" % pr
        print("game.ini: caller_priority = %s" % pr)
    sl = read_spin_sleep(profile)
    if sl:
        info += "# Whether a game thread that only waits for a spinlock sleeps between its tries.\n"
        info += "spin_sleep = %s\n" % sl
        print("game.ini: spin_sleep = %s" % sl)
    fxaa = read_scene_fxaa(profile, options)
    if fxaa:
        info += ("# FXAA on the DLSS stand-in's input, with an option only while it is on\n"
                 "# (docs/profile.md).\n")
        info += "scene_fxaa = %s\n" % fxaa
        print("game.ini: scene_fxaa = %s" % fxaa)
    bkeys, bms = read_bisect(profile)
    if bkeys:
        info += ("# A diagnostic: shaders whose work is left out in phases "
                 "(docs/profile.md).\n")
        info += "".join("gpu_bisect = %s\n" % " ".join(bkeys[i:i + 16])
                        for i in range(0, len(bkeys), 16))
        if bms:
            info += "gpu_bisect_ms = %d\n" % bms
        print("game.ini: gpu_bisect with %d shader(s)%s" %
              (len(bkeys), ", %d ms a phase" % bms if bms else ""))
    skeys = read_skip(profile)
    if skeys:
        info += "# A diagnostic: shaders whose work is left out (docs/profile.md).\n"
        info += "".join("gpu_skip = %s\n" % " ".join(skeys[i:i + 16])
                        for i in range(0, len(skeys), 16))
        print("game.ini: gpu_skip with %d shader(s)" % len(skeys))
    marks = read_marks(profile)
    if marks:
        info += "# A diagnostic: a GPU timestamp before each draw and dispatch (docs/profile.md).\n"
        info += "gpu_marks = %s\n" % marks
        print("game.ini: gpu_marks = %s" % marks)
    for key, choices in CHOICE_KEYS:
        v = read_choice(profile, key, choices)
        if v:
            info += "# A diagnostic (docs/profile.md).\n%s = %s\n" % (key, v)
            print("game.ini: %s = %s" % (key, v))
    fc = read_choice(profile, "fourth_core", ("off", "on", "service"))
    if fc in ("on", "service"):
        info += ("# What of the game's process runs on the console's core 3\n"
                 "# (docs/profile.md).\nfourth_core = %s\n" % fc)
        print("game.ini: fourth_core = %s" % fc)
    dumps = read_stall_dumps(profile)
    if dumps:
        info += "# Memory the stall report shows (include/o2n/peek.h).\n"
        info += "".join("stall_dump = %s\n" % v for v in dumps)
        print("game.ini: %d stall_dump line(s)" % len(dumps))
    check_all_written(profile, info)
    return prof["folder"], info.encode()


# Keys for the NSP and shader pack builds and this machine, not for the
# console's game.ini.
BUILD_ONLY_KEYS = frozenset(o2n_profile.TITLE_KEYS + o2n_profile.LOCAL_KEYS +
                            o2n_profile.SHADER_BUILD_KEYS)


def check_all_written(profile, info):
    """Stops when a key of the profile has no line in the game.ini: each key
    needs its own reader here, and one without would be left out without a
    word."""
    written = {line.split("=", 1)[0].strip() for line in info.splitlines()
               if line and not line.startswith("#") and "=" in line}
    lost = {}
    for at, line in profile_lines(profile):
        k = line.split("=", 1)[0].strip()
        if k not in written and k not in BUILD_ONLY_KEYS:
            lost.setdefault(k, at)
    if lost:
        die("game.ini would leave out %s: scripts/sdftp.py does not write %s; add %s to "
            "ini_text" % (", ".join("%s (%s)" % (k, at) for k, at in sorted(lost.items())),
                          "it" if len(lost) == 1 else "them",
                          "it" if len(lost) == 1 else "them"))


def cmd_push_ini(card, args):
    if len(args) != 1:
        die("usage: push-ini <profile>")
    check_swap_targets(args[0])
    push_ini(card, args[0])


def pack_parts(pack):
    """The pack and its parts (o2n_shpack.py --part-mib): <pack>, then
    <pack without .pack>.N.pack while they exist."""
    base = pack[:-5] if pack.endswith(".pack") else pack
    parts = [pack]
    while len(parts) < PACK_PARTS and os.path.isfile("%s.%d.pack" % (base, len(parts))):
        parts.append("%s.%d.pack" % (base, len(parts)))
    return parts


def pack_keys(path):
    """The keys in a shader pack's index (include/o2n/nvn_pack.h)."""
    with open(path, "rb") as f:
        head = f.read(16)
        if len(head) < 16 or head[:8] != PACK_MAGIC:
            die("%s is not a shader pack (tools/host/o2n_shpack.py)" % path)
        count = struct.unpack_from("<I", head, 8)[0]
        index = f.read(16 * count)
    if len(index) < 16 * count:
        die("%s: its index is cut short" % path)
    return {struct.unpack_from("<Q", index, 16 * i)[0] for i in range(count)}


def check_swap_targets(profile):
    """Every shader_swap replacement must be in the packs the console gets
    from the profile's shader_pack folder (its parts and shaders.fix.pack),
    or its option silently runs the game's own shader. Stops otherwise;
    without the pack on this machine there is nothing to check."""
    prof = read_profile(profile)
    options, _ = read_patches(profile)
    swaps = [SWAP_RE.fullmatch(v) for v in read_shader_swaps(profile, options)]
    pack = os.path.expanduser(prof.get("shader_pack") or "")
    if not swaps or not pack or not os.path.isfile(pack):
        return
    files = pack_parts(pack)
    fix = os.path.join(os.path.dirname(pack), PACK_FIX_NAME)
    if os.path.isfile(fix):
        files.append(fix)
    have = set()
    for f in files:
        have |= pack_keys(f)
    missing = ["%s (%s)" % (m.group(3).lower(), "@" + m.group(1) if m.group(1) else "always")
               for m in swaps if int(m.group(3), 16) not in have]
    if missing:
        die("shader_swap replacement(s) %s are in neither the shader pack nor %s in %s; "
            "build the pack with tools/shaders/o2n_shbuild.py --profile %s (docs/usage.md)" %
            (", ".join(sorted(set(missing))), PACK_FIX_NAME, os.path.dirname(pack), profile))


def push_sbuf(card, prof, required):
    """shaders.sbuf next to the profile's shader pack, if it is there."""
    src = os.path.join(os.path.dirname(os.path.expanduser(prof.get("shader_pack", ""))),
                       SBUF_NAME)
    if not os.path.isfile(src):
        if required:
            die("no %s next to the profile's shader_pack" % src)
        return
    with open(src, "rb") as f:
        data = f.read()
    if data[:8] != SBUF_MAGIC or len(data) < 16 or (len(data) - 16) % 48:
        die("%s is not a storage slot table (tools/host/o2n_shpack.py --sbuf-table)" % src)
    card.put_bytes(data, "%s/games/%s/%s" % (ROOT, prof["folder"], SBUF_NAME))


def push_gsfold(card, prof, required):
    """shaders.gsfold next to the profile's shader pack, if it is there."""
    src = os.path.join(os.path.dirname(os.path.expanduser(prof.get("shader_pack", ""))),
                       GSFOLD_NAME)
    if not os.path.isfile(src):
        if required:
            die("no %s next to the profile's shader_pack" % src)
        return
    with open(src, "rb") as f:
        data = f.read()
    if data[:8] != GSFOLD_MAGIC or len(data) < 16 or (len(data) - 16) % 128:
        die("%s is not a geometry shader fold table (tools/shaders/o2n_gsfold.py)" % src)
    card.put_bytes(data, "%s/games/%s/%s" % (ROOT, prof["folder"], GSFOLD_NAME))


def push_fix(card, prof, required):
    """shaders.fix.pack next to the profile's shader pack; without one, the
    console's copy is removed unless required (it would replace the pack's
    entries with older modules)."""
    src = os.path.join(os.path.dirname(os.path.expanduser(prof.get("shader_pack", ""))),
                       PACK_FIX_NAME)
    remote = "%s/games/%s/%s" % (ROOT, prof["folder"], PACK_FIX_NAME)
    if not os.path.isfile(src):
        if required:
            die("no %s next to the profile's shader_pack" % src)
        if card.remove(remote):
            print("  removed stale %s" % PACK_FIX_NAME)
        return
    with open(src, "rb") as f:
        if f.read(8) != PACK_MAGIC:
            die("%s is not a shader pack (tools/host/o2n_shpack.py)" % src)
    # Compared whole: a fix pack rebuilt with one module changed keeps its
    # size, and the sampled ranges may miss that module.
    card.put(src, remote, full=True)


def push_movies(card, prof):
    """The profile's movie_pack to games/<folder>/movies.pack."""
    src = os.path.expanduser(prof["movie_pack"])
    try:
        with open(src, "rb") as f:
            magic = f.read(8)
    except OSError as e:
        die("cannot read the profile's movie_pack %s (%s)" % (src, e))
    if magic != MOVIES_MAGIC:
        die("%s is not a RomFS overlay pack (tools/host/o2n_movies.py)" % src)
    card.put(src, "%s/games/%s/%s" % (ROOT, prof["folder"], MOVIES_NAME))


def cmd_push_movies(card, args):
    if len(args) != 1:
        die("usage: push-movies <profile>")
    prof = read_profile(args[0])
    local_path(prof, "movie_pack")
    push_movies(card, prof)


def cmd_push_fix(card, args):
    if len(args) != 1:
        die("usage: push-fix <profile>")
    prof = read_profile(args[0])
    local_path(prof, "shader_pack")
    check_swap_targets(args[0])
    push_fix(card, prof, True)


def cmd_push_gsfold(card, args):
    if len(args) != 1:
        die("usage: push-gsfold <profile>")
    push_gsfold(card, read_profile(args[0]), True)


def cmd_push_sbuf(card, args):
    if len(args) != 1:
        die("usage: push-sbuf <profile>")
    prof = read_profile(args[0])
    local_path(prof, "shader_pack")
    push_sbuf(card, prof, True)


def cmd_push_game(card, args):
    if len(args) != 1:
        die("usage: push-game <profile>")
    prof = read_profile(args[0])
    nsp, safe = nsp_of(args[0])
    check_swap_targets(args[0])
    check_dump(args[0], prof)
    park_updates(card, args[0], prof)
    push_exefs(card, local_path(prof, "exefs"), prof["folder"], prof["version"],
               read_exefs_hide(args[0]))
    push_ini(card, args[0])
    if prof.get("shader_pack"):
        push_pack(card, prof)
    if prof.get("movie_pack"):
        push_movies(card, prof)
    card.put(nsp, "%s/install/%s.nsp" % (ROOT, safe), full=True)
    push_settings_app(card)


def push_pack(card, prof):
    """The shader pack, its parts, its storage and fold tables and its fix
    pack."""
    parts = pack_parts(os.path.expanduser(prof["shader_pack"]))
    for n, part in enumerate(parts):
        with open(part, "rb") as f:
            if f.read(8) != PACK_MAGIC:
                die("%s is not a shader pack (tools/host/o2n_shpack.py)" % part)
        name = PACK_NAME if n == 0 else PACK_PART_FMT % n
        card.put(part, "%s/games/%s/%s" % (ROOT, prof["folder"], name))
    push_sbuf(card, prof, False)
    push_gsfold(card, prof, False)
    push_fix(card, prof, False)
    # Higher parts left from an earlier, larger pack would still be read.
    for n in range(len(parts), PACK_PARTS):
        if card.remove("%s/games/%s/%s" % (ROOT, prof["folder"], PACK_PART_FMT % n)):
            print("  removed stale %s" % (PACK_PART_FMT % n))


def cmd_push_pack(card, args):
    if len(args) != 1:
        die("usage: push-pack <profile>")
    prof = read_profile(args[0])
    local_path(prof, "shader_pack")
    check_swap_targets(args[0])
    push_pack(card, prof)


def cmd_push_code(card, args):
    if len(args) != 1:
        die("usage: push-code <profile>")
    prof = read_profile(args[0])
    check_swap_targets(args[0])
    check_dump(args[0], prof)
    park_updates(card, args[0], prof)
    push_exefs(card, local_path(prof, "exefs"), prof["folder"], prof["version"],
               read_exefs_hide(args[0]))


def nsp_of(profile):
    prof = read_profile(profile)
    safe = o2n_profile.title_name(prof["name"], prof["folder"])
    nsp = o2n_profile.nsp_path(REPO, prof["name"], prof["folder"])
    if not os.path.isfile(nsp):
        die("%s not found; run 'make game PROFILE=%s'" % (nsp, profile))
    return nsp, safe


def cmd_push_nsp(card, args):
    if len(args) != 1:
        die("usage: push-nsp <profile>")
    nsp, safe = nsp_of(args[0])
    card.put(nsp, "%s/install/%s.nsp" % (ROOT, safe), full=True)


def cmd_push_settings(card, args):
    if not push_settings_app(card):
        die("%s not found; run 'make'" % os.path.join(REPO, "build", "Ounce2NX.nro"))


def push_settings_app(card):
    """The settings app, when it is built (False: it is not). It reads
    game.ini with the runtime's own code and shows only the rows it knows,
    so every game copy brings it up to date; the same file is left alone."""
    local = os.path.join(REPO, "build", "Ounce2NX.nro")
    if not os.path.isfile(local):
        return False
    card.put(local, ROOT + "/Ounce2NX.nro", full=True)
    return True


def cmd_rm(card, args):
    if len(args) != 1:
        die("usage: rm <remote file>")
    path = owned(args[0])
    if path == ROOT:
        die("refusing to remove %s itself" % ROOT)
    if path in (ROOT + "/Ounce2NX.nro", ROOT + "/card-id"):
        die("refusing to remove %s: the settings app and the card's ID stay" % path)
    if card.size(path) is None:
        print("  absent   %s" % path)
        return
    card.remove(path)
    print("  removed  %s" % path)


# Remove: a game's parts on the card, or all of it. The same parts, order and
# guard as the settings app (include/o2n/remove.h, src/common/remove.c).
RM_PARTS = ("romfs", "other", "dlc", "code", "pack", "fix", "movies", "logs", "settings",
            "title")
RM_TITLES = {"romfs": "Game data", "other": "Other versions", "dlc": "DLC", "code": "Game code",
             "pack": "Shader pack",
             "fix": "Shader fix pack", "movies": "Movie pack", "logs": "Logs",
             "settings": "Settings", "title": "Title (NSP)", "all": "Uninstall game"}
WARM_NAME = "shaders-warm.txt"  # O2N_WARM_NAME
TITLE_NOTE = "Delete the title in System Settings > Data Management."
FOLDER_RE = r"[A-Za-z0-9._\-]{1,64}"
TITLE_RE = r"[A-Za-z0-9 ._()\-]+"


def rm_allowed(folder, title, path):
    """True only for games/<folder>, a path inside it without empty, '.' or
    '..' parts, and install/<title>.nsp(.part) (o2n_remove_allowed)."""
    if not re.fullmatch(FOLDER_RE, folder or "") or folder in (".", ".."):
        return False
    game = "%s/games/%s" % (ROOT, folder)
    if path == game:
        return True
    if path.startswith(game + "/"):
        rest = path[len(game) + 1:].split("/")
        return all(p not in ("", ".", "..") for p in rest)
    if not title or not re.fullmatch(TITLE_RE, title) or title in (".", ".."):
        return False
    nsp = "%s/install/%s.nsp" % (ROOT, title)
    return path in (nsp, nsp + ".part")


def rm_item(p):
    """("other", version) for other:base or other:<update number> (0 the
    base game), ("dlc", ID in lower case) for dlc:<DLC ID>; else None."""
    m = re.fullmatch(r"other:(base|[0-9]{1,10})", p)
    if m:
        return ("other", 0 if m.group(1) == "base" else int(m.group(1)))
    m = re.fullmatch(r"dlc:([0-9a-fA-F]{16})", p)
    return ("dlc", m.group(1).lower()) if m else None


def rm_title(p):
    """A part or a single version or DLC, for lines."""
    item = rm_item(p)
    if item is None:
        return RM_TITLES[p]
    if item[0] == "dlc":
        return "DLC %d" % (int(item[1], 16) & 0xFFF)
    return "Other versions (%s)" % ("base game" if item[1] == 0 else "update %d" % item[1])


def dlc_folder_id(name):
    """The ID of a folder in dlc/: <id>, or <id>.off when turned off; in
    lower case, else None."""
    plain = name[:-len(DLC_OFF)] if name.endswith(DLC_OFF) else name
    return plain.lower() if DLC_ID_RE.fullmatch(plain) else None


def rm_items(card, folder):
    """What of a game on the card can be removed one by one (o2n_remove_items):
    {"parked": the parked versions (0 the base game, else the update's
    number), "dlc": the DLC IDs, on or off}, each in ascending order."""
    game = "%s/games/%s" % (ROOT, folder)
    parked = {parked_number(v) for v in version_folders(card, game)} - {None}
    dlc = {dlc_folder_id(n) for n in card.list(game + "/" + DLC_DIR)} - {None}
    return {"parked": sorted(parked), "dlc": sorted(dlc)}


def version_folders(card, game):
    """base, base.off* and each folder in updates/."""
    return ([game + "/" + n for n in card.list(game) if n == "base" or n.startswith("base.off")] +
            ["%s/updates/%s" % (game, n) for n in card.list(game + "/updates")])


def rm_targets(card, folder, title, parts):
    """[(part, path)] of the parts that are on the card, in the order they
    go; 'all' is the title file and the whole folder. A path inside a folder
    already listed is not listed again (Other versions goes first). Single
    versions and DLC (rm_item) list as their part, other and dlc."""
    game = "%s/games/%s" % (ROOT, folder)
    out = []
    items = [x for x in (rm_item(p) for p in parts) if x]
    versions = {v for k, v in items if k == "other"}
    dlcs = {v for k, v in items if k == "dlc"}
    whole = {p for p in parts if rm_item(p) is None}
    parts = whole | ({"other"} if versions else set()) | ({"dlc"} if dlcs else set())

    def add(part, d, names, have):
        for n in names:
            p = d + "/" + n
            if n in have and all(p != q and not p.startswith(q + "/") for _, q in out):
                out.append((part, p))

    def with_parts(*names):
        return [x for n in names for x in (n, n + ".part")]

    nsp = [title + ".nsp"] if title else []
    if "all" in parts:
        add("all", ROOT + "/install", with_parts(*nsp), card.list(ROOT + "/install"))
        add("all", ROOT + "/games", [folder], card.list(ROOT + "/games"))
        return out
    top = card.list(game)
    folders = []
    if "romfs" in parts or "code" in parts or "other" in parts:
        folders = version_folders(card, game)
    if "other" in parts:
        # First, so the parts below skip what is inside these folders.
        for v in folders:
            if parked_version(v) and ("other" in whole or parked_number(v) in versions):
                d, n = v.rsplit("/", 1)
                add("other", d, [n], [n])
    for part in RM_PARTS:
        if part not in parts:
            continue
        if part in ("romfs", "code"):
            for v in folders:
                # A version's own game.ini (a profile of several) goes with
                # its code.
                add(part, v, ["romfs", ROMFS_PACK_DIR] if part == "romfs" else
                    ["exefs", "game.ini"], card.list(v))
            if part == "code":
                add(part, game, ["modules"], top)
        elif part == "dlc" and "dlc" in whole:
            add(part, game, [DLC_DIR], top)
        elif part == "dlc":
            names = card.list(game + "/" + DLC_DIR)
            add(part, game + "/" + DLC_DIR, sorted(n for n in names if dlc_folder_id(n) in dlcs),
                names)
        elif part == "pack":
            add(part, game, with_parts(PACK_NAME, *[PACK_PART_FMT % k
                                                    for k in range(1, PACK_PARTS)],
                                       PACK_FIX_NAME, SBUF_NAME, GSFOLD_NAME, WARM_NAME),
                top)
        elif part == "fix":
            add(part, game, with_parts(PACK_FIX_NAME), top)
        elif part == "movies":
            add(part, game, with_parts(MOVIES_NAME), top)
        elif part == "logs":
            add(part, game, ["logs", DRAWDUMP_NAME], top)
        elif part == "settings":
            add(part, game, with_parts("settings.ini"), top)
        elif part == "title":
            add(part, ROOT + "/install", with_parts(*nsp), card.list(ROOT + "/install"))
    return out


def parked_version(path):
    """A parked version folder (park_updates): base.off*, or
    updates/<digits>.off*."""
    return parked_number(path) is not None


def parked_number(path):
    """The version of a parked version folder: 0 for base.off*, the number
    of updates/<digits>.off*; None for any other folder."""
    d, n = path.rsplit("/", 1)
    if n.startswith("base" + PARKED):
        return 0
    m = re.fullmatch(r"(\d+)\.off.*", n) if d.endswith("/updates") else None
    return int(m.group(1)) if m else None


def remove_game(card, folder, title, parts, dry=False, done=None):
    """Deletes the parts of a game on the card: [(part, path)] of what was
    there (with dry, only that list). Stops at the first file that does not
    go (CardError); run again, it goes on. done(path) after each file."""
    targets = rm_targets(card, folder, title, parts)
    for _, path in targets:
        if not rm_allowed(folder, title, path):
            raise o2n_card.CardError("%s: not a file of this game" % path)
    if dry:
        return targets
    for _, path in targets:
        card.remove_tree(path, done)
    game = "%s/games/%s" % (ROOT, folder)
    if any(part == "dlc" for part, _ in targets) and card.exists(game + "/" + DLC_DIR) and \
            not card.list(game + "/" + DLC_DIR):
        # The last DLC removed one by one.
        card.rmdir(game + "/" + DLC_DIR)
    if any(part in ("romfs", "code", "other") for part, _ in targets):
        # Version folders and updates/ left empty.
        for v in version_folders(card, game):
            if not card.list(v):
                card.rmdir(v)
        if card.exists(game + "/updates") and not card.list(game + "/updates"):
            card.rmdir(game + "/updates")
    return targets


def rm_parts(words):
    parts = []
    for w in words:
        for p in w.split(","):
            if p not in RM_PARTS + ("all",) and rm_item(p) is None:
                die("%s: a part is one of %s, or all; other:<base or update number> and "
                    "dlc:<DLC ID> a single version or DLC" % (p, " ".join(RM_PARTS)))
            parts.append(p.lower() if p.startswith("dlc:") else p)
    if "all" in parts and len(parts) > 1:
        die("all is the whole game: give it alone")
    return parts


def cmd_rm_game(card, args):
    args, dry = take_flag(args, "--dry-run")
    args, yes = take_flag(args, "--yes")
    if len(args) < 2:
        die("usage: rm-game <profile> <part> [<part> ...] [--dry-run] [--yes]; parts: %s, "
            "or all" % " ".join(RM_PARTS))
    prof = read_profile(args[0])
    parts = rm_parts(args[1:])
    title = o2n_profile.title_name(prof["name"], prof["folder"])
    if not (dry or yes):
        print("  (a dry run: give --yes to delete)")
        dry = True
    targets = remove_game(card, prof["folder"], title, parts, dry=dry)
    for part, path in targets:
        print("  %s %s  (%s)" % ("would remove" if dry else "removed ", path, RM_TITLES[part]))
    if not targets:
        print("  nothing of %s on the card" % ", ".join(rm_title(p) for p in parts))
    if "all" in parts and targets and not dry:
        print("  " + TITLE_NOTE)


def cmd_write_ini(_card, args):
    if len(args) != 2:
        die("usage: write-ini <profile> <file>")
    _, text = ini_text(args[0])
    parent = os.path.dirname(args[1])
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(args[1], "wb") as f:
        f.write(text)
    print("  wrote    %s (%d bytes)" % (args[1], len(text)))


def cmd_pull_settings(card, args):
    if len(args) != 2:
        die("usage: pull-settings <profile> <dir>")
    folder = read_profile(args[0])["folder"]
    os.makedirs(args[1], exist_ok=True)
    for name in ("settings.ini", "game.ini"):
        remote = "%s/games/%s/%s" % (ROOT, folder, name)
        if card.size(remote) is None:
            print("  absent   %s" % remote)
            continue
        local = os.path.join(args[1], name)
        card.get(remote, local)
        print("  %s (%d bytes)" % (local, os.path.getsize(local)))


MODULE_DIR = "modules"  # include/o2n/config.h O2N_MODULE_DIR


def module_problem(path, name, size):
    """Why a downloaded module is not the one its name says, or None: an NRO
    of that size whose build ID starts with the name's 32 hex digits (the
    runtime names it so, src/runtime/ro.c)."""
    with open(path, "rb") as f:
        head = f.read(0x60)
    if os.path.getsize(path) != size:
        return "got %d of %d bytes" % (os.path.getsize(path), size)
    if len(head) < 0x60 or head[0x10:0x14] != b"NRO0":
        return "not an NRO (no NRO0 magic)"
    if struct.unpack_from("<I", head, 0x18)[0] != size:
        return "its header gives another size"
    if head[0x40:0x50].hex() != name[:-len(".nro")]:
        return "its build ID is not the one in its name"
    return None


def pull_modules(card, profile, dest=None):
    """The modules the runtime saved, into dest (default: the modules folder
    next to the profile's exefs); how many of them are this update's (0: of
    a profile of several updates, only another update's are saved)."""
    prof = read_profile(profile)
    dest = dest if dest is not None else os.path.join(
        os.path.dirname(os.path.normpath(local_path(prof, "exefs"))), MODULE_DIR)
    src = "%s/games/%s/%s" % (ROOT, prof["folder"], MODULE_DIR)
    names = [n for n in card.list(src) if n.endswith(".nro") and not o2n_card.mac_litter(n)]
    if not names:
        die("no modules in %s: the runtime saves each module the game loads with nn::ro "
            "there when the game starts; start it once on the console, then run this again "
            "(a game that loads none needs none). If it has run and this stays empty, turn on "
            "the log (settings app, Troubleshooting) and look for 'is not saved' in "
            "pull-logs" % src)
    # A profile of several updates: the folder holds what each update that ran
    # saved; only this update's come (the SHA-256s its romfs .nrr lists,
    # the only modules nn::ro loads for it). Without an .nrr: all.
    keep = o2n_profile.nrr_hashes(os.path.join(os.path.dirname(os.path.normpath(
        os.path.expanduser(local_path(prof, "exefs")))), "romfs")) \
        if o2n_profile.versions(profile) else None

    def ours(path):
        if keep is None:
            return True
        with open(path, "rb") as f:
            return hashlib.sha256(f.read()).hexdigest() in keep

    os.makedirs(dest, exist_ok=True)
    got = 0
    for name in names:
        remote = src + "/" + name
        local = os.path.join(dest, name)
        size = card.size(remote)
        if os.path.exists(local) and module_problem(local, name, size) is None:
            if ours(local):
                print("  have     %s" % local)
                got += 1
            continue
        card.get(remote, local + ".part")
        why = module_problem(local + ".part", name, size)
        if why:
            os.unlink(local + ".part")
            die("%s: %s" % (remote, why))
        if not ours(local + ".part"):
            os.unlink(local + ".part")
            print("  skipped  %s (another update's)" % name)
            continue
        os.replace(local + ".part", local)
        print("  %s (%d bytes)" % (local, size))
        got += 1
    if got:
        print("  %d module(s) in %s; keep them private like the dump they come from" % (
            got, dest))
    return got


def cmd_pull_modules(card, args):
    if len(args) not in (1, 2):
        die("usage: pull-modules <profile> [dir]")
    if not pull_modules(card, args[0], args[1] if len(args) == 2 else None):
        prof = read_profile(args[0])
        die("no modules of %s in %s/games/%s/%s yet: start the game with it on the console, "
            "then run this again" % ("update %d" % prof["version"] if prof["version"] else
                                     "the base game", ROOT, prof["folder"], MODULE_DIR))


# The keys o2n_config_load reads (src/common/config.c); options are
# "option = <name> on|off" lines.
SETTINGS_KEYS = ("log_level", "svc_trace", "ipc_trace", "boot_stop", "retry_stop", "overlay",
                 "video_capture", "render", "upscaling", "dynamic", "dynamic_floor",
                 "texture_size", "ram_compression", "fourth_core", "console_mode",
                 "performance_profile", "docked_output", "fps_limit", "diagnostics",
                 "draw_timing", "draw_dump_sticks")


def cmd_set(card, args):
    if len(args) < 2 or any("=" not in a for a in args[1:]):
        die("usage: set <profile> <key>=<value> ... (option.<name>=on|off for an option)")
    remote = "%s/games/%s/settings.ini" % (ROOT, read_profile(args[0])["folder"])
    declared = [o.split()[0] for o in read_patches(args[0])[0]]
    edits = []
    for a in args[1:]:
        key, value = (x.strip() for x in a.split("=", 1))
        if key.startswith("option."):
            name = key[len("option."):]
            if value not in ("on", "off") or name not in declared:
                die("%s: an option the profile declares, on or off" % a)
            # As the settings app does: a group's choice writes every member,
            # so it also holds against a member that is on by default.
            group = name.split(":")[0] + ":" if ":" in name else None
            for other in declared:
                if group and value == "on" and other != name and other.startswith(group):
                    edits.append(("option", other, "off"))
            edits.append(("option", name, value))
        elif key in SETTINGS_KEYS:
            edits.append((key, None, value))
        else:
            die("%s: not a setting (%s, or option.<name>)" % (key, ", ".join(SETTINGS_KEYS)))
    data = card.read(remote) or b""
    lines = data.decode("utf-8", "replace").splitlines()
    for key, name, value in edits:
        if name:
            pat = re.compile(r"\s*option\s*=\s*%s\s" % re.escape(name))
            new = "option = %s %s" % (name, value)
        else:
            pat = re.compile(r"\s*%s\s*=" % re.escape(key))
            new = "%s = %s" % (key, value)
        hits = [i for i, l in enumerate(lines) if pat.match(l + " ")]
        if hits:
            lines[hits[0]] = new
            lines = [l for i, l in enumerate(lines) if i not in hits[1:]]
        else:
            lines.append(new)
        print("  %s" % new)
    card.put_bytes(("\n".join(lines) + "\n").encode(), remote)


def draw_dump_text(args):
    """drawdump.txt for the arguments, or None when they are wrong. The
    kept, shader, size and sticks forms may end in 'after M': the event then
    counts only from present M on."""
    after = ""
    if (len(args) >= 4 and args[0] in ("kept", "shader", "size", "sticks") and
            args[-2] == "after" and args[-1].isdigit() and int(args[-1])):
        after, args = " after %d" % int(args[-1]), args[:-2]
    elif "after" in args[1:]:
        return None
    text = draw_dump_form(args)
    return text[:-1] + after + "\n" if text and after else text


def draw_dump_form(args):
    if len(args) == 2 and all(a.isdigit() for a in args) and int(args[1]):
        return "after %s frames %s\n" % tuple(args)
    if len(args) == 2 and args[0] in ("kept", "sticks") and args[1].isdigit() and int(args[1]):
        return "on %s frames %s\n" % tuple(args)
    if (len(args) == 3 and args[0] == "shader" and re.fullmatch(r"[0-9a-fA-F]{16}", args[1]) and
            int(args[1], 16) and args[2].isdigit() and int(args[2])):
        return "on shader %s frames %s\n" % (args[1].lower(), args[2])
    m = re.fullmatch(r"([1-9][0-9]{0,4})x([1-9][0-9]{0,4})", args[1]) if len(args) == 3 else None
    if m and args[0] == "size" and args[2].isdigit() and int(args[2]):
        return "on size %sx%s frames %s\n" % (m.group(1), m.group(2), args[2])
    return None


def cmd_draw_dump(card, args):
    text = draw_dump_text(args[1:]) if args else None
    if not text:
        die("usage: draw-dump <profile> <after M presents> <for N presents> | kept <N> | "
            "shader <16 hex digits> <N> | size <W>x<H> <N> | sticks <N>; the last four may "
            "end in 'after <M>'")
    remote = "%s/games/%s/%s" % (ROOT, read_profile(args[0])["folder"], DRAWDUMP_NAME)
    card.put_bytes(text.encode(), remote)
    print("  wrote %s (a title built before each game had its own logs reads %s/%s: "
          "build the title again)" % (remote, ROOT, DRAWDUMP_NAME))


def log_sources(card, game):
    """(card folder, local subfolder) pairs of the logs to fetch: the game's
    own (o2n_log_dir) and the shared logs/ of older titles, or every game's."""
    if game:
        return [("%s/games/%s/logs" % (ROOT, read_profile(game)["folder"]), ""),
                (ROOT + "/logs", "shared")]
    out = [(ROOT + "/logs", "")]
    for f in sorted(card.list(ROOT + "/games")):
        out.append(("%s/games/%s/logs" % (ROOT, f), f))
    return out


def album_roots(card):
    """The console's Album folders: the system's and each emuMMC's."""
    roots = []
    for base in ["/emuMMC/" + n for n in card.list("/emuMMC")] + [""]:
        album = base + "/Nintendo/Album"
        if card.list(album):
            roots.append(album)
    return roots


def cmd_pull_album(card, args):
    last = None
    if "--last" in args:
        i = args.index("--last")
        if i + 1 >= len(args) or not args[i + 1].isdigit():
            die("usage: pull-album [dir] [--last N]")
        last = int(args[i + 1])
        args = args[:i] + args[i + 2:]
    dest = args[0] if args else os.path.join(REPO, "private", "album")
    roots = album_roots(card)
    if not roots:
        die("no Album folder found (/Nintendo/Album, /emuMMC/*/Nintendo/Album)")
    found = []  # (name, folder); names start with the capture time
    for root in roots:
        for y in card.list(root):
            ydir = root + "/" + y
            for m in card.list(ydir):
                mdir = ydir + "/" + m
                for d in card.list(mdir):
                    day = mdir + "/" + d
                    found += [(n, day) for n in card.list(day)]
    found.sort()
    if last is not None:
        found = found[-last:] if last else []
    os.makedirs(dest, exist_ok=True)
    got = 0
    for name, day in found:
        local = os.path.join(dest, name)
        if os.path.exists(local):
            continue
        card.get("%s/%s" % (day, name), local + ".part")
        os.replace(local + ".part", local)
        got += 1
        print("  %s (%d bytes)" % (local, os.path.getsize(local)))
    print("  %d new capture(s) from %s" % (got, ", ".join(roots)))


def cmd_pull_logs(card, args):
    args, game = take_value(args, "--game")
    dest = args[0] if args else os.path.join(REPO, "private", "logs",
                                             time.strftime("%Y%m%d-%H%M%S"))
    got = 0
    for src, sub in log_sources(card, game):
        names = [n for n in card.list(src) if not n.endswith(".part")]
        if not names:
            continue
        to = os.path.join(dest, sub) if sub else dest
        os.makedirs(to, exist_ok=True)
        for n in names:
            card.get("%s/%s" % (src, n), os.path.join(to, n))
            print("  %s/%s (%d bytes)" % (to, n, os.path.getsize(os.path.join(to, n))))
            got += 1
    if not got:
        print("  no logs on the card yet")
    os.makedirs(dest, exist_ok=True)
    # Atmosphère's reports, newest three per directory: for the profiles'
    # titles, and for system programs from the last two days (a GPU driver
    # that stops takes the whole system down, and its report names
    # nvservices, not the game). Report names start with the Unix time.
    ids = {"%016x" % read_profile(game)["title_id"]} if game else profile_title_ids()
    since = time.time() - 2 * 86400

    def system_recent(n):
        parts = n.split("_", 1)
        try:
            return (len(parts) == 2 and parts[1].lower().startswith("0100000000000")
                    and int(parts[0]) >= since)
        except ValueError:
            return False

    for rdir in REPORT_DIRS:
        reports = [n for n in card.list(rdir) if not n.startswith(".")]
        ours = sorted(n for n in reports if any(t in n.lower() for t in ids))
        system = sorted(n for n in reports if system_recent(n))
        for n in ours[-3:] + system[-3:]:
            local = os.path.join(dest, posixpath.basename(rdir) + "-" + n)
            card.get("%s/%s" % (rdir, n), local)
            print("  %s (%d bytes)" % (local, os.path.getsize(local)))


COMMANDS = {"ls": cmd_ls, "push-game": cmd_push_game, "push-nsp": cmd_push_nsp,
            "push-ini": cmd_push_ini, "push-sbuf": cmd_push_sbuf, "push-gsfold": cmd_push_gsfold,
            "push-fix": cmd_push_fix,
            "push-movies": cmd_push_movies, "push-pack": cmd_push_pack,
            "push-code": cmd_push_code,
            "push-settings": cmd_push_settings,
            "push-exefs": cmd_push_exefs, "push-romfs": cmd_push_romfs,
            "push-dlc": cmd_push_dlc, "rm": cmd_rm,
            "rm-game": cmd_rm_game,
            "pull-logs": cmd_pull_logs, "pull-modules": cmd_pull_modules,
            "write-ini": cmd_write_ini,
            "pull-settings": cmd_pull_settings, "set": cmd_set, "draw-dump": cmd_draw_dump,
            "pull-album": cmd_pull_album, "stage-romfs": cmd_stage_romfs}
OFFLINE = ("write-ini", "stage-romfs")  # no card connection (stage-romfs opens its own)
TMPDIR = None  # --tmp: room for whole-file copies over USB


def main():
    global TMPDIR
    args = sys.argv[1:]
    args, via = take_value(args, "--via")
    args, TMPDIR = take_value(args, "--tmp")
    if TMPDIR is not None and not os.path.isdir(TMPDIR):
        die("--tmp needs a folder")
    if not args or args[0] not in COMMANDS:
        print(__doc__.strip())
        sys.exit(2)
    if args[0] in OFFLINE:
        COMMANDS[args[0]](None, args[1:])
        return
    try:
        card = o2n_card.open_card(via or os.environ.get("O2N_VIA"), TMPDIR)
    except o2n_card.CardError as e:
        die(str(e))
    try:
        COMMANDS[args[0]](card, args[1:])
    except o2n_card.CardError as e:
        die(str(e))
    finally:
        card.close()


if __name__ == "__main__":
    main()
