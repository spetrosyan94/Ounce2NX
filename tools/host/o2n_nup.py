#!/usr/bin/env python3
"""Writes a game dump packed as a NUP container (a .nup file, SPEC.md v1 of
https://github.com/a55uka/nup) back out as the dump folder it was packed
from, the layout the rest of Ounce2NX takes:

  OUT/updates/<version>/exefs/  romfs/   an update
  OUT/base/exefs/  romfs/                the base game
  OUT/dlc/<id>/<version>/romfs/          a DLC (add-on content)

One game package is written: the newest update (else the base game), or the
one --version names. An update without a RomFS of its own gets the base
game's, which it runs with. Without --only and --no-dlc, the DLC of that
program comes along (their IDs are the program's + 0x1000 + their index), each in its own
folder; a DLC update goes to its own version folder beside the DLC's, so
the newest version is there to pick. A DLC folder there already that was
not written from this container is left as it is, and a DLC that cannot be
written is named in the result; neither stops the game's.

Every file is checked against the size and SHA-256 the container records
before it takes its name (it is written as NAME.o2n-part first). A run that
stopped part way goes on where it stopped when it is started again with the
same container and folder: OUT/.o2n-nup.json (outside the exefs and romfs
folders, so it is never copied to the console) records what was started. A
package folder that is there already and was not written from this
container is refused.

The table of contents is checked before anything is read through it (SPEC
section 6.1): its SHA-256, the bounds of every record, names that are no
paths, a folder tree without loops or shared folders. Metadata written with
type numbers one too low (some versions of the reference packer) is read
either way.

zstd-compressed files need Python's zstd module: compression.zstd (Python
3.14+) or backports.zstd. 'info' needs it only for a program ID that the
metadata does not carry.

  o2n_nup.py info FILE [--json]
  o2n_nup.py extract FILE OUT [--version N] [--title-id HEX]
                     [--only exefs|romfs] [--no-dlc] [--json]

Exits 0 when done, 1 on an error (its last line 'o2n_nup: error: CODE:
TEXT'), 2 on wrong usage. While extracting it prints 'o2n_nup: progress
DONE TOTAL' lines (bytes); with --json its last line is the result."""

import argparse
import errno
import hashlib
import json
import mmap
import os
import shutil
import struct
import sys
import time
import unicodedata

try:
    from compression import zstd
except ImportError:
    try:
        from backports import zstd
    except ImportError:
        zstd = None

SUPER = struct.Struct("<4sHHQQ32sQQII16s32s")  # 0x80
TOC = struct.Struct("<4sIQQQQQ")  # 0x30
PKG = struct.Struct("<QIIIIBBHIQI20x")  # 0x40
DIR = struct.Struct("<IIIIQ")  # 0x18
FILE = struct.Struct("<IIQQQ32sBBH12x")  # 0x50
TLV = struct.Struct("<HHI")
NO_DIR = 0xFFFFFFFF
BASE, UPDATE, ADDON, ADDON_UPDATE = 0, 1, 2, 3
KINDS = ("base", "update", "addon", "addon_update", "system")
STANDALONE = 1  # package flags bit 0: an update in a container with no base game
# Meta block types (SPEC section 5).
T_NPDM, T_NACP, T_ICON, T_DISPLAY, T_NAME, T_BUILD_ID = 1, 2, 3, 4, 5, 7
NACP_SIZE = 0x4000
ARTIFACTS = {b".listing"}  # dump-tool files (SPEC section 6.3): not game files
PART = ".o2n-part"
MARKER = ".o2n-nup.json"
CHUNK = 4 << 20
ROOM_MARGIN = 64 << 20


class Error(Exception):
    def __init__(self, code, text):
        super().__init__(text)
        self.code, self.text = code, text


def is_image(v):
    return v is not None and (v[:2] == b"\xff\xd8" or v[:4] == b"\x89PNG")


def is_npdm(v):
    return v is not None and v[:4] == b"META" and len(v) >= 0x80


def program_id(npdm):
    """The ACI0 program ID of an NPDM, or None."""
    if not is_npdm(npdm):
        return None
    off = struct.unpack_from("<I", npdm, 0x70)[0]
    if off + 0x18 > len(npdm) or npdm[off:off + 4] != b"ACI0":
        return None
    return struct.unpack_from("<Q", npdm, off + 0x10)[0]


def shifted(recs):
    """Whether a meta block uses type numbers one too low (NPDM as 0, icon
    as 2): the content decides where it can, else the markers of such a
    block (a type 0, or a build ID that is not 32 bytes)."""
    for test, at in ((is_image, T_ICON), (is_npdm, T_NPDM),
                     (lambda v: v is not None and len(v) == NACP_SIZE and not is_image(v),
                      T_NACP)):
        low, spec = test(recs.get(at - 1)), test(recs.get(at))
        if low != spec:
            return low
    bid = recs.get(T_BUILD_ID)
    return 0 in recs or (bid is not None and len(bid) != 32)


class Package:
    def __init__(self, nup, index, rec):
        (self.title_id, self.root, self.exefs, self.romfs, self.version, self.kind,
         self.flags, r1, r2, self.meta_off, self.meta_size) = rec
        self.nup, self.index = nup, index
        if self.kind >= len(KINDS):
            raise Error("bad_nup", "package %d is of an unknown kind %d" % (index, self.kind))
        if r1 or r2 or self.flags & ~STANDALONE:
            raise Error("bad_nup", "package %d has reserved fields set" % index)
        self._meta = None

    def meta(self):
        """{type: first payload} in SPEC numbering."""
        if self._meta is None:
            recs, b, p = {}, self.nup.mm[self.meta_off:self.meta_off + self.meta_size], 0
            while p + TLV.size <= len(b):
                t, _r, n = TLV.unpack_from(b, p)
                p += TLV.size
                if p + n > len(b):
                    raise Error("bad_nup", "package %d: a meta record runs past its block" %
                                self.index)
                recs.setdefault(t, bytes(b[p:p + n]))
                p += n
            self._meta = {t + 1: v for t, v in recs.items()} if shifted(recs) else recs
        return self._meta

    def text(self, t):
        v = self.meta().get(t)
        if v is None or is_image(v):
            return ""
        return v.decode("utf-8", "replace").strip("\0").strip()

    def npdm(self):
        """The package's NPDM: exefs/main.npdm, else the meta record."""
        i = self.nup.child(self.exefs, b"main.npdm") if self.exefs != NO_DIR else None
        if i is not None and (self.nup.files[i][5] == 0 or zstd is not None):
            return self.nup.read(i)
        return self.meta().get(T_NPDM)

    def bytes(self):
        return sum(self.nup.tree_bytes(d) for d in (self.exefs, self.romfs) if d != NO_DIR)

    def empty(self):
        return self.nup.tree_bytes(self.root) == 0


class Nup:
    """A validated NUP container (SPEC section 6.1)."""

    def __init__(self, path):
        self.path = path
        try:
            with open(path, "rb") as f:
                self.mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        except ValueError:
            raise Error("bad_nup", "%s is empty" % path) from None
        except OSError as e:
            raise Error("no_file", "%s: %s" % (path, e.strerror or e)) from None
        try:
            self._read()
        except BaseException:
            self.close()
            raise

    def close(self):
        self.mm.close()

    def __enter__(self):
        return self

    def __exit__(self, *_a):
        self.close()

    def _read(self):
        mm = self.mm
        if len(mm) < SUPER.size or mm[:3] != b"NUP":
            raise Error("bad_nup", "%s is not a NUP file" % self.path)
        (magic, hsize, _hv, toc_off, toc_size, toc_sha, self.blob, fsize, npkg, flags,
         self.uuid, _res) = SUPER.unpack_from(mm)
        if magic[3] != 1:
            raise Error("bad_nup", "NUP format version %d; this reads version 1" % magic[3])
        if hsize < SUPER.size or toc_off != hsize or flags:
            raise Error("bad_nup", "unsupported NUP header")
        if fsize != len(mm):
            raise Error("bad_nup", "the file has %d bytes, its header says %d (copied only "
                        "in part?)" % (len(mm), fsize))
        if self.blob < toc_off + toc_size or self.blob % 16 or self.blob > fsize:
            raise Error("bad_nup", "the table of contents and the data overlap")
        toc = mm[toc_off:toc_off + toc_size]
        if hashlib.sha256(toc).digest() != toc_sha:
            raise Error("bad_nup", "the table of contents does not match its SHA-256 "
                        "(damaged file)")
        self.toc_sha = toc_sha.hex()
        tmagic, tpkg, nd, nf, pool_off, pool_size, _r = TOC.unpack_from(toc)
        need = TOC.size + tpkg * PKG.size + nd * DIR.size + nf * FILE.size
        if (tmagic != b"TOC\x01" or tpkg != npkg or not npkg or len(toc) < need or
                pool_off < need or pool_off + pool_size > len(toc) or (pool_off - need) % 4):
            raise Error("bad_nup", "malformed table of contents")
        pool = toc[pool_off:pool_off + pool_size]

        def name(o, n):
            if o + n > len(pool):
                raise Error("bad_nup", "a name lies outside the string pool")
            return pool[o:o + n]

        p = TOC.size
        self.packages = [Package(self, i, PKG.unpack_from(toc, p + i * PKG.size))
                         for i in range(npkg)]
        p += npkg * PKG.size
        self.ndirs = nd
        self.dirs = []  # (name, first child slot, child count)
        for _ in range(nd):
            o, n, first, count, _r = DIR.unpack_from(toc, p)
            p += DIR.size
            self.dirs.append((name(o, n), first, count))
        self.files = []  # (name, size, sha256, extent offset, extent size, codec)
        for _ in range(nf):
            o, n, size, eoff, esz, sha, codec, cflags, _r = FILE.unpack_from(toc, p)
            p += FILE.size
            nm = name(o, n)
            if codec not in (0, 1) or cflags:
                raise Error("bad_nup", "%r uses codec %d; this reads raw and zstd" %
                            (nm, codec))
            if size and (eoff < self.blob or eoff + esz > fsize or eoff % 16 or not esz or
                         (codec == 0 and esz != size)):
                raise Error("bad_nup", "%r lies outside the file" % nm)
            if not size and (eoff or esz or codec):
                raise Error("bad_nup", "the empty file %r has data" % nm)
            self.files.append((nm, size, sha, eoff, esz, codec))
        self.slots = struct.unpack_from("<%dI" % ((pool_off - p) // 4), toc, p)
        for n, first, count in self.dirs:
            if first + count > len(self.slots):
                raise Error("bad_nup", "folder %r lies outside the table" % n)
        for k in self.packages:
            if (k.root >= nd or any(d != NO_DIR and d >= nd for d in (k.exefs, k.romfs)) or
                    (k.meta_size and k.meta_off + k.meta_size > fsize)):
                raise Error("bad_nup", "package %d lies outside the file" % k.index)
        self._tree()
        self._sizes = {}

    def _tree(self):
        """Every slot names a node; every name is a plain name, once per
        folder; each folder has at most one parent and none contains
        itself."""
        total = self.ndirs + len(self.files)
        parent = [-1] * self.ndirs
        fold = os.name == "nt" or sys.platform == "darwin"  # names that differ in case collide
        for d, (dname, first, count) in enumerate(self.dirs):
            seen = set()
            for s in self.slots[first:first + count]:
                if s >= total:
                    raise Error("bad_nup", "folder %r names node %d, which is not there" %
                                (dname, s))
                nm = self.dirs[s][0] if s < self.ndirs else self.files[s - self.ndirs][0]
                if (not nm or nm in (b".", b"..") or b"/" in nm or b"\\" in nm or
                        b"\0" in nm):
                    raise Error("bad_nup", "%r in folder %r is not a plain name" % (nm, dname))
                if sys.platform == "darwin":
                    # APFS also folds case outside ASCII (Ä/ä, ß/ss) and takes é as
                    # one character and as e plus an accent for the same name:
                    # Unicode's canonical caseless match.
                    key = unicodedata.normalize("NFD", unicodedata.normalize(
                        "NFD", nm.decode("utf-8", "surrogateescape")).casefold())
                else:
                    key = nm.lower() if fold else nm
                if key in seen:
                    raise Error("bad_nup", "folder %r holds %r twice%s" %
                                (dname, nm, " (as names that differ only in case%s, which "
                                 "this system's files do not tell apart)" % (
                                     " or Unicode form" if sys.platform == "darwin" else "")
                                 if fold else ""))
                seen.add(key)
                if s < self.ndirs:
                    if parent[s] != -1 or s == d:
                        raise Error("bad_nup", "folder %r is reached twice (damaged file)" %
                                    self.dirs[s][0])
                    parent[s] = d
        for d in range(self.ndirs):  # a loop: a folder above itself
            seen, cur = set(), d
            while cur != -1:
                if cur in seen:
                    raise Error("bad_nup", "folder %r contains itself (damaged file)" %
                                self.dirs[d][0])
                seen.add(cur)
                cur = parent[cur]

    def children(self, d):
        """[(name, is folder, index)] of folder d, dump-tool files left out."""
        _n, first, count = self.dirs[d]
        out = []
        for s in self.slots[first:first + count]:
            if s < self.ndirs:
                out.append((self.dirs[s][0], True, s))
            elif self.files[s - self.ndirs][0] not in ARTIFACTS:
                out.append((self.files[s - self.ndirs][0], False, s - self.ndirs))
        return out

    def child(self, d, name):
        return next((i for n, isdir, i in self.children(d) if n == name and not isdir), None)

    def walk(self, d, prefix=()):
        """(path parts, file index) of every file under folder d."""
        stack = [(d, prefix)]
        while stack:
            cur, parts = stack.pop()
            for n, isdir, i in self.children(cur):
                if isdir:
                    stack.append((i, parts + (n,)))
                else:
                    yield parts + (n,), i

    def walk_dirs(self, d, prefix=()):
        """The path parts of every folder under folder d (empty ones too)."""
        stack = [(d, prefix)]
        while stack:
            cur, parts = stack.pop()
            for n, isdir, i in self.children(cur):
                if isdir:
                    yield parts + (n,)
                    stack.append((i, parts + (n,)))

    def tree_bytes(self, d):
        if d not in self._sizes:
            self._sizes[d] = sum(self.files[i][1] for _p, i in self.walk(d))
        return self._sizes[d]

    def copy(self, i, out, tick=None):
        """File i to out (a binary file), checked against its size and
        SHA-256; tick(bytes so far) after each piece."""
        nm, size, sha, eoff, esz, codec = self.files[i]
        h, n = hashlib.sha256(), 0
        tick = tick or (lambda n: None)
        view = memoryview(self.mm)
        try:
            if codec == 0:
                for p in range(eoff, eoff + esz, CHUNK):
                    with view[p:min(p + CHUNK, eoff + esz)] as b:
                        h.update(b)
                        out.write(b)
                        n += len(b)
                    tick(n)
            elif size:
                if zstd is None:
                    raise Error("no_zstd", "reading this NUP needs Python's zstd module: "
                                "Python 3.14, or the backports.zstd package")
                d = zstd.ZstdDecompressor()
                try:
                    for p in range(eoff, eoff + esz, CHUNK):
                        with view[p:min(p + CHUNK, eoff + esz)] as b:
                            data = d.decompress(b, CHUNK)
                        while True:
                            h.update(data)
                            out.write(data)
                            n += len(data)
                            if n > size:
                                raise Error("bad_nup", "%r is longer than its size" % nm)
                            tick(n)
                            if d.eof or d.needs_input:
                                break
                            data = d.decompress(b"", CHUNK)
                        if d.eof:
                            break
                except (zstd.ZstdError, EOFError) as e:
                    raise Error("bad_nup", "%r: %s (damaged file)" % (nm, e)) from None
                if not d.eof:
                    n = -1
        finally:
            view.release()
        if n != size or h.digest() != sha:
            raise Error("bad_nup", "%s does not match its size or SHA-256 (damaged file)" %
                        nm.decode("utf-8", "replace"))
        return n

    def read(self, i):
        class Buf(bytearray):
            write = bytearray.extend
        b = Buf()
        self.copy(i, b)
        return bytes(b)

    # ---- what it holds ----

    def real(self):
        """The packages that hold a game version: base games with files and
        updates (a base record with no files means no base game)."""
        return [k for k in self.packages
                if (k.kind == BASE and not k.empty()) or k.kind == UPDATE]

    def label(self):
        """(name, display version) from the metadata: the base game's, else
        the first package's."""
        k = next((k for k in self.packages if k.kind == BASE), self.packages[0])
        return k.text(T_NAME), k.text(T_DISPLAY)


def pid_of(k):
    return program_id(k.npdm())


def pick(nup, version=None, title_id=None):
    """(package, base package or None) to write: the update of `version`
    (0: the base game), else the newest update, else the base game; of the
    program `title_id` when given."""
    real = nup.real()
    if title_id is None:
        # Several programs (a Switch 2 Edition also holds the Switch 1
        # program): the one Switch 2 program (IDs 04...), else name one.
        progs = {pid_of(k) for k in real} - {None}
        s2 = [p for p in progs if p >> 56 == 0x04]
        if len(progs) > 1:
            if len(s2) != 1:
                raise Error("several_programs", "this NUP holds several programs: name one "
                            "with --title-id (%s)" % ", ".join("%016x" % p for p in sorted(progs)))
            title_id = s2[0]
    if title_id is not None:
        mine = [k for k in real if pid_of(k) == title_id]
        loose = [k for k in real if k.kind == BASE and pid_of(k) is None]
        if not mine:
            name = nup.label()[0]
            raise Error("other_game", "this NUP holds another game" +
                        (" (%s)" % name if name else ""))
        real = mine + (loose if len(loose) == 1 else [])
    bases = [k for k in real if k.kind == BASE]
    updates = sorted((k for k in real if k.kind == UPDATE), key=lambda k: k.version)
    if len(bases) > 1:
        raise Error("bad_nup", "this NUP holds %d base games" % len(bases))
    if len({k.version for k in updates}) != len(updates):
        raise Error("bad_nup", "this NUP holds two updates of one version")
    base = bases[0] if bases else None
    name = nup.label()[0]
    this = "this NUP" + (" (%s)" % name if name else "")
    if version == 0:
        if not base:
            raise Error("no_package", "%s holds no base game, only %s" % (this, held(updates)))
        return base, None
    if version is not None:
        k = next((k for k in updates if k.version == version), None)
        if k is None:
            raise Error("no_package", "%s holds no update %d, only %s" %
                        (this, version, held(updates, base)))
        return k, base
    if updates:
        return updates[-1], base
    if base:
        return base, None
    raise Error("no_package", "%s holds no game, only DLC" % this)


def held(updates, base=None):
    parts = (["the base game"] if base else []) + ["update %d" % k.version for k in updates]
    return ", ".join(parts) if parts else "nothing else"


def target_of(k):
    if k.kind in (ADDON, ADDON_UPDATE):
        return "dlc/%016x/%d" % (k.title_id, k.version)
    return os.path.join("updates", str(k.version)) if k.kind == UPDATE else "base"


def addons(nup, k):
    """The DLC packages of k's program that hold a RomFS: one per ID and
    version (a DLC update over a DLC of the same version)."""
    pid = pid_of(k)
    want = (k.title_id if pid is None else pid) & ~0xfff | 0x1000
    found = {}
    for a in nup.packages:
        if (a.kind in (ADDON, ADDON_UPDATE) and a.title_id & ~0xfff == want and
                a.title_id & 0xfff and a.romfs != NO_DIR):
            have = found.get((a.title_id, a.version))
            if have is None or a.kind == ADDON_UPDATE:
                found[(a.title_id, a.version)] = a
    return [found[x] for x in sorted(found)]


def plan(nup, k, base, only=None):
    """([(path under the package folder, file index)], [folder paths]):
    what to write (an empty folder too: a game may list one)."""
    out, dirs = [], []
    if only in (None, "exefs"):
        if k.exefs == NO_DIR or nup.child(k.exefs, b"main.npdm") is None:
            raise Error("no_code", "the %s has no exefs/main.npdm" % what(k))
        out += [((b"exefs",) + p, i) for p, i in nup.walk(k.exefs)]
        dirs += [(b"exefs",)] + [(b"exefs",) + p for p in nup.walk_dirs(k.exefs)]
    if only in (None, "romfs"):
        romfs = k.romfs if k.romfs != NO_DIR else base.romfs if base else NO_DIR
        if romfs == NO_DIR:
            raise Error("no_romfs", "the %s has no romfs, and no base game here has one" %
                        what(k))
        out += [((b"romfs",) + p, i) for p, i in nup.walk(romfs)]
        dirs += [(b"romfs",)] + [(b"romfs",) + p for p in nup.walk_dirs(romfs)]
    return out, dirs


def what(k):
    if k.kind in (ADDON, ADDON_UPDATE):
        return "DLC %d" % (k.title_id & 0xfff)
    return "update %d" % k.version if k.kind == UPDATE else "base game"


def say(text):
    print("o2n_nup: " + text, flush=True)


def gib(n):
    return "%.2f GiB" % (n / 2 ** 30)


def load_marker(out):
    try:
        with open(os.path.join(out, MARKER), encoding="utf-8") as f:
            d = json.load(f)
        return d if isinstance(d, dict) else {}
    except (OSError, ValueError):
        return {}


def save_marker(out, d):
    path = os.path.join(out, MARKER)
    with open(path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(d, f, indent=1, sort_keys=True)
    os.replace(path + ".tmp", path)


def drop_parts(folder):
    for top, _dirs, names in os.walk(folder):
        for n in names:
            if n.endswith(PART):
                os.remove(os.path.join(top, n))


def free_room(path):
    p = os.path.abspath(path)
    while not os.path.isdir(p):
        up = os.path.dirname(p)
        if up == p:
            break
        p = up
    return shutil.disk_usage(p).free


def tree_plan(nup, d, top):
    """plan()'s lists for folder d written as `top`."""
    return ([((top,) + p, i) for p, i in nup.walk(d)],
            [(top,)] + [(top,) + p for p in nup.walk_dirs(d)])


def extract(nup, out, version=None, title_id=None, only=None, with_dlc=True):
    k, base = pick(nup, version, title_id)
    files, dirs = plan(nup, k, base, only)
    rel = target_of(k)
    folder = os.path.join(out, rel)
    ident = {"size": len(nup.mm), "toc_sha256": nup.toc_sha}
    marker = load_marker(out)
    started = set(marker.get("started", [])) if marker.get("nup") == ident else set()
    if os.path.lexists(folder) and rel not in started:
        raise Error("exists", "%s is there already and was not written from this NUP" %
                    folder)
    # (rel, package, files, folders): the game first, then its DLC.
    jobs, dlc = [(rel, k, files, dirs)], []
    for a in addons(nup, k) if only is None and with_dlc else []:
        arel = target_of(a)
        if os.path.lexists(os.path.join(out, arel)) and arel not in started:
            say("%s: %s is there already and was not written from this NUP; left as it is" %
                (what(a), os.path.join(out, arel)))
            dlc.append(dlc_item(out, a, error="exists"))
            continue
        jobs.append((arel,) + (a,) + tree_plan(nup, a.romfs, b"romfs"))
    total = sum(nup.files[i][1] for j in jobs for _p, i in j[2])
    when = os.stat(nup.path).st_mtime_ns

    def done_already(top, parts, i):
        p = os.path.join(top, *(x.decode("utf-8", "surrogateescape") for x in parts))
        try:
            return os.path.getsize(p) == nup.files[i][1] and not os.path.islink(p)
        except OSError:
            return False

    left = 0
    for jrel, _a, jfiles, _d in jobs:
        top = os.path.join(out, jrel)
        if jrel in started:
            drop_parts(top)
        left += sum(nup.files[i][1] for p, i in jfiles
                    if not (jrel in started and done_already(top, p, i)))
    room = free_room(out)
    if left + ROOM_MARGIN > room:
        raise Error("no_room", "it needs %s in %s, %s is free" % (gib(left), out, gib(room)))
    os.makedirs(out, exist_ok=True)
    if not started >= {j[0] for j in jobs}:
        marker = {"nup": ident, "started": sorted(started | {j[0] for j in jobs}),
                  "done": marker.get("done", []) if started else []}
        save_marker(out, marker)
    marker.setdefault("done", [])
    done, last, written = 0, 0.0, 0

    def tick(n):
        nonlocal last
        now = time.monotonic()
        if now - last >= 0.25:
            say("progress %d %d" % (done + n, total))
            last = now

    def write(jrel, a, jfiles, jdirs):
        nonlocal done, written
        top = os.path.join(out, jrel)
        mine = jrel in started
        say("%s, %s: %d files, %s -> %s" % (os.path.basename(nup.path), what(a), len(jfiles),
                                            gib(sum(nup.files[i][1] for _p, i in jfiles)), top))
        for parts in jdirs:
            d = os.path.join(top, *(x.decode("utf-8", "surrogateescape") for x in parts))
            if os.path.lexists(d) and not os.path.isdir(d):
                raise Error("exists", "%s is there and is no folder" % d)
            os.makedirs(d, exist_ok=True)
        n = 0
        for parts, i in jfiles:
            size = nup.files[i][1]
            path = os.path.join(top, *(x.decode("utf-8", "surrogateescape") for x in parts))
            if not (mine and done_already(top, parts, i)):
                os.makedirs(os.path.dirname(path), exist_ok=True)
                if os.path.isdir(path) and not os.path.islink(path):
                    raise Error("exists", "%s is a folder" % path)
                try:
                    with open(path + PART, "wb") as f:
                        nup.copy(i, f, tick)
                except BaseException:
                    try:
                        os.remove(path + PART)
                    except OSError:
                        pass
                    raise
                os.replace(path + PART, path)
                # The NUP's date: the same file written again looks the same
                # (a pack's record of its dump compares dates).
                os.utime(path, ns=(when, when))
                written += 1
                n += 1
            done += size
            tick(0)
        for d in set(jrel + "/" + p[0].decode() for p, _i in jfiles):
            if d not in marker["done"]:
                marker["done"].append(d)
        marker["done"].sort()
        save_marker(out, marker)
        return n

    write(*jobs[0])
    for j in jobs[1:]:
        size, before = sum(nup.files[i][1] for _p, i in j[2]), done
        try:
            dlc.append(dlc_item(out, j[1], files=len(j[2]), written=write(*j), size=size))
        except (Error, OSError) as e:
            # Half a DLC is none: it goes, and the next run writes it again.
            say("%s: not written: %s" % (what(j[1]), e))
            shutil.rmtree(os.path.join(out, j[0]), ignore_errors=True)
            done = before + size
            dlc.append(dlc_item(out, j[1], error="io"))
    dlc.sort(key=lambda d: (d["id"], d["version"]))
    say("progress %d %d" % (total, total))
    say("wrote %d of %d files, %s in all" % (written, sum(len(j[2]) for j in jobs),
                                             gib(total)))
    return {"folder": folder, "exefs": os.path.join(folder, "exefs"), "kind": KINDS[k.kind],
            "version": k.version, "files": len(files), "written": written,
            "bytes": sum(nup.files[i][1] for _p, i in files), "dlc": dlc}


def dlc_item(out, a, files=0, written=0, size=0, error=""):
    return {"id": "%016x" % a.title_id, "index": a.title_id & 0xfff, "version": a.version,
            "folder": os.path.join(out, target_of(a)), "files": files, "written": written,
            "bytes": size, "error": error}


def info(nup):
    name, display = nup.label()
    pk = []
    for k in nup.packages:
        pid = pid_of(k) if k.kind in (BASE, UPDATE) else None
        pk.append({"index": k.index, "kind": KINDS[k.kind], "title_id": "%016x" % k.title_id,
                   "program_id": "%016x" % pid if pid is not None else "",
                   "version": k.version, "standalone": bool(k.flags & STANDALONE),
                   "exefs": k.exefs != NO_DIR, "romfs": k.romfs != NO_DIR,
                   "bytes": k.bytes(), "empty": k.empty()})
    return {"name": name, "display_version": display, "size": len(nup.mm), "packages": pk,
            "zstd": zstd is not None}


def main(argv=None):
    ap = argparse.ArgumentParser(prog="o2n_nup.py", description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("info", help="what the NUP holds")
    a.add_argument("file")
    a.add_argument("--json", action="store_true")
    a = sub.add_parser("extract", help="write one package out as a dump folder")
    a.add_argument("file")
    a.add_argument("out")
    a.add_argument("--version", type=int, help="the update's version number; 0: the base game")
    a.add_argument("--title-id", help="the program's ID (16 hex digits)")
    a.add_argument("--only", choices=("exefs", "romfs"))
    a.add_argument("--no-dlc", action="store_true", help="write the game alone")
    a.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    try:
        tid = None
        if getattr(args, "title_id", None):
            try:
                tid = int(args.title_id, 16)
            except ValueError:
                raise Error("usage", "--title-id takes 16 hex digits") from None
        with Nup(args.file) as nup:
            if args.cmd == "info":
                d = info(nup)
                if args.json:
                    print(json.dumps(d), flush=True)
                    return 0
                print("%s%s, %s" % (d["name"] or os.path.basename(args.file),
                                    " " + d["display_version"] if d["display_version"] else "",
                                    gib(d["size"])))
                for p in d["packages"]:
                    print("  %d %-12s %s%s%s%s%s" % (
                        p["index"], p["kind"] + (" %d" % p["version"] if p["kind"] == "update"
                                                 else ""),
                        p["program_id"] or p["title_id"], " exefs" if p["exefs"] else "",
                        " romfs" if p["romfs"] else "",
                        " (no files)" if p["empty"] else " " + gib(p["bytes"]),
                        " standalone" if p["standalone"] else ""))
                return 0
            r = extract(nup, args.out, args.version, tid, args.only, not args.no_dlc)
            if args.json:
                print(json.dumps(r), flush=True)
            return 0
    except Error as e:
        say("error: %s: %s" % (e.code, e.text))
        return 1
    except OSError as e:
        # A folder that cannot be written (a read-only drive) and a full
        # drive have their own codes: another folder helps there.
        code = ("no_write" if e.errno in (errno.EACCES, errno.EPERM, errno.EROFS) else
                "no_room" if e.errno in (errno.ENOSPC, getattr(errno, "EDQUOT", errno.ENOSPC))
                else "io")
        if code == "no_write" and e.filename:
            say("error: no_write: cannot write to %s" % e.filename)
        else:
            say("error: %s: %s%s" % (code, e.strerror or e, ": " + e.filename if e.filename
                                     else ""))
        return 1


if __name__ == "__main__":
    sys.exit(main())
