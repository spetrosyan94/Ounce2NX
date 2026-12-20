#!/usr/bin/env python3
"""Re-encodes a game's large WebM movies to a smaller size ahead of time and
packs them as a RomFS overlay (movies.pack, see include/o2n/romfs.h). The
runtime serves the pack's bytes in place of the original movie bytes, so the
console decodes a 1280x720 stream instead of, say, a 2560x1440 one: about a
quarter of the decode time and of the decoder's memory.

Each new movie takes the place of the old one byte for byte: same file, same
offset, same length. The re-encoded WebM comes first; its Segment is made to
run to the old movie's end and an EBML Void element covers what is left, so
the old bytes after it are skipped by any WebM reader. Nothing that lists the
file (the RomFS, an archive's file table) changes. Movies inside a CRA
archive (tools/shaders/o2n_cra.py) are scrambled again, and one 16-byte block
in the Void keeps the archive's per-file checksum what it was.

The video is re-encoded with libvpx VP9 (the codec the runtime decodes), at
most --max in size with the aspect ratio kept, at most --fps frames a second
(else the same frame times), under a bitrate cap (--max-rate Mbit/s; without
it 4 Mbit/s for 1280x720 at 30 fps, scaled with the new video's pixels and
its frame rate above 30), and with key
frames at the original's key frame times; audio is copied unchanged. With
--remote the encodes run on another machine over ssh (--hwdec vaapi decodes
there on its GPU; no GPU encodes VP9 that ffmpeg drives well, so the encode
is libvpx on the CPU). Every movie is checked before it goes into the pack:
the new file, as the game will read it, must hold as many video and audio
packets as the original and the same duration.

  o2n_movies.py [--nro NRO] [--max 1280x720] [--fps 30] [--max-rate 4]
                [--crf 30] [--remote HOST]
                [--hwdec vaapi] [--only PATH]... [--list] [--check PACK] ROMFS WORK

--check PACK says whether an existing pack holds every movie the options
re-encode, at its place in this dump (one JSON line): a pack made with a
lower bar (larger size or higher frame rate) or for another update misses
some. How the movies in it were made (size, frame rate) is not checked.

The modules in the modules folder next to ROMFS (sdftp.py pull-modules)
are read as if given with --nro.

writes WORK/movies.pack (or --pack). sdftp.py push-movies <profile> uploads
it (the profile's movie_pack).
"""
import argparse
import concurrent.futures
import json
import os
import shlex
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "shaders"))
import o2n_cra  # noqa: E402
from o2n_shextract import mac_litter, saved_modules  # noqa: E402

EBML = b"\x1a\x45\xdf\xa3"
SEGMENT = b"\x18\x53\x80\x67"
VOID = 0xEC
VOID_HEADER = 9  # ID, then an 8-byte size
MAGIC = b"O2NROVL1"
HEADER = 0x10
ENTRY = 0x140
PATH_MAX = 0x100
CHECK = 4096
M64 = (1 << 64) - 1


class Error(Exception):
    pass


def fnv64(d):
    h = 0xcbf29ce484222325
    for b in d:
        h = ((h ^ b) * 0x100000001b3) & M64
    return h


# --- EBML -------------------------------------------------------------------------------


def vint(d, p):
    """An EBML size at p: (value, length); all ones is 'unknown'."""
    if p >= len(d):
        raise Error("EBML cut short")
    b, n = d[p], 1
    while n <= 8 and not b & (0x100 >> n):
        n += 1
    if n > 8 or p + n > len(d):
        raise Error("bad EBML size at 0x%x" % p)
    v = b & ((0x100 >> n) - 1)
    for i in range(1, n):
        v = v << 8 | d[p + i]
    return v, n


def segment(d):
    """Where the Segment's size field is (offset, length), where its data
    starts, its size, and whether the size is 'unknown'."""
    if d[:4] != EBML:
        raise Error("not an EBML file")
    size, n = vint(d, 4)
    p = 4 + n + size
    if d[p:p + 4] != SEGMENT:
        raise Error("no Segment after the EBML header")
    size, n = vint(d, p + 4)
    return p + 4, n, p + 4 + n, size, size == (1 << (7 * n)) - 1


def fill_to(new, total, block):
    """new (a whole WebM file) made to fill total bytes: its Segment runs to
    total and ends with a Void element that covers the rest, whatever bytes
    are there. Returns the bytes up to the Void's data, padded to block;
    they are the only bytes that change."""
    d = bytearray(new)
    szpos, szlen, data, size, unknown = segment(d)
    if not unknown and data + size != len(d):
        raise Error("bytes after the Segment")
    void_size = total - len(d) - VOID_HEADER
    if void_size < 2 * block:
        raise Error("the new movie (%d bytes) does not fit in the old one's %d" % (len(d), total))
    d += bytes([VOID, 0x01]) + void_size.to_bytes(7, "big")
    if not unknown:
        if szlen != 8:
            raise Error("the Segment's size field is %d bytes, not 8" % szlen)
        d[szpos:szpos + 8] = b"\x01" + (total - data).to_bytes(7, "big")
    d += bytes(-len(d) % block)
    return bytes(d)


def block_sum(plain, word):
    """The sum of one 64-bit word of each 16-byte block (the CRA checksum's
    sum, o2n_cra.unscramble)."""
    n = len(plain) // 16
    q = struct.unpack("<%dQ" % (2 * n), plain[:n * 16])
    return sum(q[word::2]) & M64


def cra_range(path, new, old_plain):
    """The stored bytes for the start of a CRA file whose plain bytes were
    old_plain and become new (a whole WebM): fill_to, one more block in the
    Void whose summed word keeps the checksum, scrambled. Returns (stored,
    plain)."""
    plain = bytearray(fill_to(new, len(old_plain), 16) + bytes(16))
    if len(plain) > len(old_plain) & ~15:
        raise Error("the new movie does not fit in whole blocks of the old one")
    w = o2n_cra.sum_word(path)
    fix = (block_sum(old_plain[:len(plain)], w) - block_sum(bytes(plain), w)) & M64
    struct.pack_into("<Q", plain, len(plain) - 16 + 8 * w, fix)
    plain = bytes(plain)
    stored = o2n_cra.scramble(path, plain)
    back, _ = o2n_cra.unscramble(path, stored)
    if back != plain or block_sum(plain, w) != block_sum(old_plain[:len(plain)], w):
        raise Error("%s: the scrambled range does not read back" % path)
    return stored, plain


# --- the pack ---------------------------------------------------------------------------


def write_pack(out, ranges):
    """ranges: dicts with path, file_size, offset, data (stored bytes),
    check. Sorted by path, then offset, as the runtime wants."""
    ranges = sorted(ranges, key=lambda r: (r["path"], r["offset"]))
    for a, b in zip(ranges, ranges[1:]):
        if a["path"] == b["path"] and a["offset"] + len(a["data"]) > b["offset"]:
            raise Error("ranges overlap in %s" % a["path"])
    at = HEADER + ENTRY * len(ranges)
    at += -at % 16
    head = bytearray(MAGIC + struct.pack("<II", len(ranges), ENTRY))
    for r in ranges:
        p = r["path"].encode()
        if not p or len(p) >= PATH_MAX or p.startswith(b"/"):
            raise Error("bad path %r" % r["path"])
        e = bytearray(ENTRY)
        e[:len(p)] = p
        struct.pack_into("<QQQQQ", e, 0x100, r["file_size"], r["offset"], len(r["data"]), at,
                         r["check"])
        head += e
        r["at"] = at
        at += len(r["data"])
        at += -at % 16
    tmp = out + ".tmp"
    with open(tmp, "wb") as f:
        f.write(head)
        for r in ranges:
            f.seek(r["at"])
            f.write(r["data"])
    os.replace(tmp, out)


def read_pack(path):
    """A pack's ranges: [{path, file_size, offset, length, check}]."""
    with open(path, "rb") as f:
        head = f.read(HEADER)
        if len(head) < HEADER or head[:8] != MAGIC:
            raise Error("%s is not a movie pack" % path)
        n, esz = struct.unpack_from("<II", head, 8)
        if esz != ENTRY or n > 1 << 16:
            raise Error("%s: an unknown pack layout" % path)
        table = f.read(ENTRY * n)
    if len(table) < ENTRY * n:
        raise Error("%s is cut short" % path)
    out = []
    for i in range(n):
        e = table[i * ENTRY:(i + 1) * ENTRY]
        fs, off, ln, _at, chk = struct.unpack_from("<QQQQQ", e, 0x100)
        out.append({"path": e[:PATH_MAX].split(b"\0", 1)[0].decode(errors="replace"),
                    "file_size": fs, "offset": off, "length": ln, "check": chk})
    return out


def check_pack(romfs, wanted_movies, pack):
    """How a pack covers the movies to re-encode: each needs a range at its
    place in this dump (file, size, offset, and the check of the original's
    first bytes the runtime compares)."""
    ranges = {(r["path"], r["offset"]): r for r in read_pack(pack)}
    missing, stale = [], []
    for m in wanted_movies:
        r = ranges.get((m.romfs_file, m.offset))
        if r is None:
            missing.append(m.path)
            continue
        with open(os.path.join(romfs, m.romfs_file), "rb") as f:
            f.seek(m.offset)
            orig = f.read(min(r["length"], CHECK))
        if r["file_size"] != m.file_size or r["check"] != fnv64(orig):
            stale.append(m.path)
    return {"wanted": len(wanted_movies), "ranges": len(ranges), "missing": missing,
            "stale": stale}


# --- finding the movies -----------------------------------------------------------------


class Movie:
    def __init__(self, path, romfs_file, file_size, offset, size, entry=None):
        self.path = path              # what to call it: the RomFS path, or archive#path
        self.romfs_file = romfs_file  # the RomFS file that holds it
        self.file_size = file_size
        self.offset = offset          # of its bytes in that file
        self.size = size
        self.entry = entry            # its o2n_cra entry inside an archive, or None
        self.id = path.replace("/", "__").replace("#", "@")
        self.info = {}


def find_movies(romfs, nros):
    # A RomFS folder that is not there, or an archive whose file table no
    # module holds, is an error: "no movies" from it would be a wrong answer
    # (the app takes it as "no movie needs re-encoding").
    if not os.path.isdir(romfs):
        raise Error("%s is not a folder: no RomFS to look in" % romfs)
    out = []
    indexes = []
    for n in nros:
        # A game saves several modules; one holds the archive's file table.
        try:
            with open(n, "rb") as f:
                indexes.append(o2n_cra.Index(f.read()))
        except o2n_cra.Error:
            continue
    for top, dirs, files in os.walk(romfs):
        dirs.sort()
        if sys.platform == "darwin":
            # What macOS leaves in a dump on a FAT or exFAT drive is not the
            # game's; other systems do not write it.
            files = [n for n in files if not mac_litter(n)]
        for name in sorted(files):
            full = os.path.join(top, name)
            rel = os.path.relpath(full, romfs).replace(os.sep, "/")
            size = os.path.getsize(full)
            with open(full, "rb") as f:
                head = f.read(4)
                if head == EBML:
                    out.append(Movie(rel, rel, size, 0, size))
                elif head == o2n_cra.MAGIC:
                    entries = None
                    for ix in indexes:
                        try:
                            entries = ix.files()
                        except o2n_cra.Error:
                            continue
                        if entries and max(e[3] + e[2] for e in entries) <= size:
                            break
                        entries = None
                    if entries is None:
                        raise Error("%s: a CRA archive and no module holds its file table: fetch "
                                    "the game's modules (sdftp.py pull-modules)" % rel)
                    for e in entries:
                        if o2n_cra.head(f, e)[:4] == EBML:
                            out.append(Movie("%s#%s" % (rel, e[1]), rel, size, e[3], e[2], e))
    return out


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        raise Error("%s failed (%d): %s" % (cmd[0], r.returncode, r.stderr.strip()[-600:]))
    return r.stdout


def probe(path):
    j = json.loads(run(["ffprobe", "-v", "error", "-show_entries",
                        "stream=index,codec_type,codec_name,width,height,r_frame_rate,pix_fmt,"
                        "color_range,color_space,color_primaries,color_transfer:"
                        "format=duration", "-of", "json", path]))
    v = [s for s in j.get("streams", []) if s.get("codec_type") == "video"]
    return {"video": v[0] if v else None,
            "audio": [s for s in j.get("streams", []) if s.get("codec_type") == "audio"],
            "duration": float(j.get("format", {}).get("duration") or 0)}


def head_info(romfs, m, scratch):
    """The movie's video size from its first 64 KiB."""
    with open(os.path.join(romfs, m.romfs_file), "rb") as f:
        f.seek(m.offset)
        d = f.read(min(m.size, 1 << 16) & ~15)
    if m.entry:
        d, _ = o2n_cra.unscramble(m.entry[1], d)
    tmp = os.path.join(scratch, "head.webm")
    with open(tmp, "wb") as f:
        f.write(d)
    return probe(tmp)


def packets(path):
    """Video and audio packet counts, and key frame times of the video."""
    out = run(["ffprobe", "-v", "error", "-show_entries", "packet=stream_index,pts_time,flags",
               "-of", "csv=p=0", path])
    info = probe(path)
    vi = info["video"]["index"]
    counts, keys = {}, []
    for line in out.splitlines():
        f = line.split(",")
        if len(f) < 3:
            continue
        si = int(f[0])
        counts[si] = counts.get(si, 0) + 1
        if si == vi and "K" in f[2]:
            keys.append(f[1])
    return counts, keys, info


# --- extract, encode, check -------------------------------------------------------------


def extract(romfs, m, src):
    """The movie's plain bytes to src (kept between runs)."""
    if os.path.isfile(src) and os.path.getsize(src) == m.size:
        return
    with open(os.path.join(romfs, m.romfs_file), "rb") as f:
        if m.entry:
            d = o2n_cra.read(f, m.entry)  # checks the archive's checksum
        else:
            f.seek(m.offset)
            d = f.read(m.size)
    with open(src + ".tmp", "wb") as f:
        f.write(d)
    os.replace(src + ".tmp", src)


# The bitrate cap without --max-rate: 4 Mbit/s for a 1280x720 video at 30 fps,
# scaled with the new video's pixels and, above 30, its frames a second, so
# every size gets as many bits a pixel.
AUTO_KBPS = 4000
# The largest --max: a larger decode is unlikely to keep up on the console.
MAX_SIZE = (1280, 720)
AUTO_PIXELS = 1280 * 720
AUTO_FPS = 30


def target_size(w, h, mw, mh):
    s = min(mw / w, mh / h, 1.0)
    return max(2, int(w * s) // 2 * 2), max(2, int(h * s) // 2 * 2)


def rate(r):
    """A frame rate "num/den" as a number (0 when unknown)."""
    try:
        n, d = (r or "0/1").split("/")
        return int(n) / int(d) if int(d) else 0.0
    except ValueError:
        return 0.0


def out_fps(a, v):
    """The new video's frames a second (0 when unknown)."""
    r = rate(v.get("r_frame_rate"))
    return a.fps if a.fps and r > a.fps + 0.01 else r


def cap_kbps(a, v):
    """The video bitrate cap in kbit/s for a movie with video v (0: none):
    --max-rate when given, else AUTO_KBPS scaled to the new size and rate."""
    if a.max_rate is not None:
        return int(round(a.max_rate * 1000))
    w, h = target_size(v["width"], v["height"], a.max[0], a.max[1])
    return int(round(AUTO_KBPS * w * h / AUTO_PIXELS * max(1.0, out_fps(a, v) / AUTO_FPS)))


def wanted(a, v):
    """Whether a movie is re-encoded: larger than --max, or faster than
    --fps when that is given."""
    return v["width"] > a.max[0] or v["height"] > a.max[1] or \
        bool(a.fps) and rate(v.get("r_frame_rate")) > a.fps + 0.01


def ffmpeg_args(a, info, keys, src, dst):
    v = info["video"]
    w, h = target_size(v["width"], v["height"], a.max[0], a.max[1])
    vf = "scale=%d:%d:flags=lanczos,format=yuv420p" % (w, h)
    if a.fps and rate(v.get("r_frame_rate")) > a.fps + 0.01:
        vf = "fps=%d," % a.fps + vf
    kbps = cap_kbps(a, v)
    cmd = ["ffmpeg", "-hide_banner", "-nostdin", "-y", "-loglevel", "error"]
    if a.hwdec == "vaapi":
        cmd += ["-hwaccel", "vaapi", "-hwaccel_device", a.vaapi_device]
    cmd += ["-i", src, "-map", "0", "-c:a", "copy", "-fps_mode", "passthrough",
            "-vf", vf,
            "-c:v", "libvpx-vp9", "-b:v", "%dk" % kbps if kbps else "0",
            "-crf", str(a.crf), "-deadline", "good",
            "-cpu-used", str(a.speed), "-row-mt", "1", "-tile-columns", "2",
            "-threads", str(a.threads), "-g", "600", "-auto-alt-ref", "1", "-lag-in-frames", "25"]
    if keys:
        cmd += ["-force_key_frames", ",".join(keys)]
    # The new video is YUV 4:2:0 (format=yuv420p): an RGB source's tags
    # ("gbr", full range) do not describe it, so it keeps scale's defaults.
    rgb = v.get("color_space") == "gbr"
    for k, opt in (("color_range", "-color_range"), ("color_space", "-colorspace"),
                   ("color_primaries", "-color_primaries"), ("color_transfer", "-color_trc")):
        if v.get(k) and v[k] != "unknown" and not rgb:
            cmd += [opt, v[k]]
    cmd += ["-f", "webm", dst]
    return cmd, (w, h)


def encode_opts(a, m, src):
    """What an encode of src is made with: an earlier one is kept when its
    dst + .json holds the same."""
    return {"max": list(a.max), "crf": a.crf, "speed": a.speed, "fps": a.fps,
            "max_rate": cap_kbps(a, m.info["video"]) / 1000, "src": os.path.getsize(src)}


def kept(a, m, src, dst):
    """Whether an earlier encode of src to dst is kept (same options)."""
    try:
        with open(dst + ".json") as f:
            return json.load(f) == encode_opts(a, m, src) and os.path.isfile(dst)
    except (OSError, ValueError):
        return False


def encode(a, m, src, dst):
    """src re-encoded to dst, here or on --remote; an earlier encode is kept
    when it was made from this src with the same options (dst + .json)."""
    if kept(a, m, src, dst):
        return
    encode_now(a, m, src, dst)
    with open(dst + ".json", "w") as f:
        json.dump(encode_opts(a, m, src), f)


class TimeLeft:
    """The time left of encodes whose costs (the source sizes) are given,
    from the time the finished ones took: shown once 1% of the work is done.
    Encodes run side by side, so the first ones to end may make it short or
    long; the largest start first, which keeps it on the long side."""

    def __init__(self, costs):
        self.total, self.spent, self.t0 = float(sum(costs)), 0.0, time.monotonic()

    def done(self, cost):
        self.spent += cost

    def text(self, now=None):
        """", about N s left" for the encoded line, or ""."""
        took = (now if now is not None else time.monotonic()) - self.t0
        if self.total <= 0 or self.spent < 0.01 * self.total or self.spent >= self.total:
            return ""
        return ", about %d s left" % round(took * (self.total - self.spent) / self.spent)


def encode_now(a, m, src, dst):
    _counts, keys, info = packets(src)
    if not a.remote:
        cmd, _ = ffmpeg_args(a, info, keys, src, dst + ".part")
        run(cmd)
        os.replace(dst + ".part", dst)
        return
    rdir = a.remote_dir.rstrip("/")
    rsrc, rdst = "%s/src/%s" % (rdir, m.id), "%s/enc/%s" % (rdir, m.id)
    run(["ssh", "-o", "BatchMode=yes", a.remote, "mkdir -p %s %s" % (
        shlex.quote(rdir + "/src"), shlex.quote(rdir + "/enc"))])
    have = subprocess.run(["ssh", "-o", "BatchMode=yes", a.remote,
                           "stat -c %%s %s" % shlex.quote(rsrc)], capture_output=True, text=True)
    if have.returncode or have.stdout.strip() != str(os.path.getsize(src)):
        run(["scp", "-q", src, "%s:%s" % (a.remote, rsrc)])
    cmd, _ = ffmpeg_args(a, info, keys, rsrc, rdst + ".part")
    run(["ssh", "-o", "BatchMode=yes", a.remote,
         " ".join(shlex.quote(c) for c in cmd) + " && mv %s %s" % (
             shlex.quote(rdst + ".part"), shlex.quote(rdst))])
    run(["scp", "-q", "%s:%s" % (a.remote, rdst), dst + ".part"])
    os.replace(dst + ".part", dst)


def build_range(romfs, m, src, dst, work, fps):
    """The pack range for movie m: checked as the game will read it."""
    old = open(src, "rb").read()
    new = open(dst, "rb").read()
    if m.entry:
        stored, plain = cra_range(m.entry[1], new, old)
    else:
        plain = fill_to(new, len(old), 16)
        stored = plain
    # The file as the game reads it: the range, then the old bytes.
    check = os.path.join(work, "check.webm")
    with open(check, "wb") as f:
        f.write(plain)
        f.write(old[len(plain):])
    try:
        got, _k, ginfo = packets(check)
        want, _k, winfo = packets(src)
    finally:
        os.remove(check)
    # Audio packets as in the original; video frames as many, or for a lower
    # --fps as many as the duration at that rate holds.
    gv, wv = ginfo["video"]["index"], winfo["video"]["index"]
    ga = sorted(n for i, n in got.items() if i != gv)
    wa = sorted(n for i, n in want.items() if i != wv)
    src_fps = rate(winfo["video"].get("r_frame_rate"))
    expect = want.get(wv, 0)
    if fps and src_fps > fps + 0.01:
        expect = round(expect * fps / src_fps)
    if ga != wa or abs(got.get(gv, 0) - expect) > max(2, expect // 200):
        raise Error("%s: packets %s, the original has %s (video frames expected %d)" % (
            m.path, got, want, expect))
    if abs(ginfo["duration"] - winfo["duration"]) > 0.1:
        raise Error("%s: %.3f s, the original %.3f s" % (m.path, ginfo["duration"],
                                                        winfo["duration"]))
    with open(os.path.join(romfs, m.romfs_file), "rb") as f:
        f.seek(m.offset)
        orig = f.read(min(len(stored), CHECK))
    return {"path": m.romfs_file, "file_size": m.file_size, "offset": m.offset,
            "data": stored, "check": fnv64(orig), "new": len(new), "info": ginfo}



def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("romfs", help="the dump's romfs folder")
    ap.add_argument("work", help="work folder (originals, encodes; kept between runs)")
    ap.add_argument("--nro", action="append", default=[],
                    help="a module holding a CRA archive's file table (o2n_cra.py)")
    ap.add_argument("--max", default="1280x720",
                    help="largest video size, at most 1280x720 (the default)")
    ap.add_argument("--crf", type=int, default=30, help="libvpx-vp9 quality (default 30)")
    ap.add_argument("--speed", type=int, default=2, help="libvpx -cpu-used (default 2)")
    ap.add_argument("--fps", type=int, default=0,
                    help="highest frame rate: faster movies are re-encoded too, with this "
                         "many frames a second (default: kept)")
    ap.add_argument("--max-rate", type=float, default=None,
                    help="video bitrate cap in Mbit/s (constrained quality); 0: none; default: "
                         "4 for 1280x720 at 30 fps, scaled with the new video's pixels and its "
                         "frame rate above 30")
    ap.add_argument("--threads", type=int, default=8, help="threads per encode (default 8)")
    ap.add_argument("--jobs", type=int, default=2, help="encodes at once (default 2)")
    ap.add_argument("--remote", help="ssh host to encode on")
    ap.add_argument("--remote-dir", default="o2n-movies",
                    help="its work folder (default ~/o2n-movies)")
    ap.add_argument("--hwdec", choices=("none", "vaapi"), default="none",
                    help="decode on the GPU (where the encode runs)")
    ap.add_argument("--vaapi-device", default="/dev/dri/renderD128")
    ap.add_argument("--only", action="append", default=[], help="only this movie (repeatable)")
    ap.add_argument("--list", action="store_true", help="list the movies and stop")
    ap.add_argument("--pack", help="output (default WORK/movies.pack)")
    ap.add_argument("--check", metavar="PACK",
                    help="whether PACK holds every movie these options re-encode, for this "
                         "dump; prints one line 'o2n_movies: check: {json}' and stops")
    a = ap.parse_args()
    try:
        a.max = tuple(int(x) for x in a.max.lower().split("x"))
        assert len(a.max) == 2 and min(a.max) >= 16
    except (ValueError, AssertionError):
        ap.error("--max takes WxH")
    if a.max[0] > MAX_SIZE[0] or a.max[1] > MAX_SIZE[1]:
        ap.error("--max takes at most %dx%d" % MAX_SIZE)
    if a.max_rate is not None and not 0 <= a.max_rate <= 100:
        ap.error("--max-rate takes 0..100 (Mbit/s)")
    for sub in ("src", "enc"):
        os.makedirs(os.path.join(a.work, sub), exist_ok=True)
    a.nro += saved_modules(a.romfs, a.nro)
    movies = find_movies(a.romfs, a.nro)
    big = []
    for m in movies:
        m.info = head_info(a.romfs, m, a.work)
        v = m.info["video"]
        if not v:
            continue
        if a.only and m.path not in a.only and m.path.split("#")[-1] not in a.only:
            continue
        if wanted(a, v):
            big.append(m)
    print("o2n_movies: %d WebM movies, %d larger than %dx%d%s (%.1f MiB)" % (
        len(movies), len(big), a.max[0], a.max[1],
        " or faster than %d fps" % a.fps if a.fps else "", sum(m.size for m in big) / 2**20))
    for m in big:
        v = m.info["video"]
        print("  %-60s %4dx%-4d %s  %.1f MiB" % (m.path, v["width"], v["height"],
                                                v["r_frame_rate"], m.size / 2**20))
    if a.check:
        try:
            r = check_pack(a.romfs, big, a.check)
        except (OSError, Error) as e:
            print("o2n_movies: %s" % e, file=sys.stderr)
            return 1
        r["movies"] = len(movies)
        print("o2n_movies: check: %s" % json.dumps(r, sort_keys=True))
        return 0
    if a.list or not big:
        return 0
    paths = {m.id: (os.path.join(a.work, "src", m.id), os.path.join(a.work, "enc", m.id))
             for m in big}
    for m in big:
        extract(a.romfs, m, paths[m.id][0])
    # Encodes kept from an earlier run end at once and do not count toward
    # the time left; the others go largest first.
    old = {m.id for m in big if kept(a, m, *paths[m.id])}
    if old:
        print("o2n_movies: %d of %d kept from an earlier run" % (len(old), len(big)))
    order = sorted(big, key=lambda m: (m.id not in old, -m.size))
    left = TimeLeft([m.size for m in big if m.id not in old])
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as ex:
        jobs = {ex.submit(encode, a, m, *paths[m.id]): m for m in order}
        failed = 0
        for j in concurrent.futures.as_completed(jobs):
            try:
                j.result()
                if jobs[j].id not in old:
                    left.done(jobs[j].size)
                print("  encoded %s%s" % (jobs[j].path, left.text()))
            except Error as e:
                failed += 1
                print("o2n_movies: %s: %s" % (jobs[j].path, e), file=sys.stderr)
    if failed:
        print("o2n_movies: %d encode(s) failed; no pack written" % failed, file=sys.stderr)
        return 1
    ranges = []
    for m in big:
        r = build_range(a.romfs, m, *paths[m.id], a.work, a.fps)
        v = r["info"]["video"]
        print("  %-60s -> %dx%d %s, %.1f MiB (was %.1f), checked" % (
            m.path, v["width"], v["height"], v.get("r_frame_rate"), r["new"] / 2**20,
            m.size / 2**20))
        ranges.append(r)
    out = a.pack or os.path.join(a.work, "movies.pack")
    write_pack(out, ranges)
    print("o2n_movies: %s: %d range(s), %.1f MiB" % (out, len(ranges),
                                                     os.path.getsize(out) / 2**20))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (Error, o2n_cra.Error) as e:
        print("o2n_movies: %s" % e, file=sys.stderr)
        sys.exit(1)
