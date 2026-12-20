"""DBI's plain SD storage over MTP. Never select its install endpoints."""
import ctypes
import hashlib
import os
import posixpath
import struct
import tempfile
from contextlib import ExitStack

import o2n_card as card

ROOT_HANDLE = 0xffffffff
CHUNK = 1 << 20
TIMEOUT = 30000


def string(text):
    raw = text.encode("utf-16le")
    if len(raw) > 508 or not text or text in (".", "..") or any(c in text for c in "/\\\0"):
        raise card.CardError("Invalid MTP name")
    return bytes([len(raw) // 2 + 1]) + raw + bytes(2)


def name(data, offset):
    if len(data) <= offset:
        raise card.CardError("Short MTP object")
    end = offset + 1 + 2 * data[offset]
    if end > len(data):
        raise card.CardError("Invalid MTP name length")
    return data[offset + 1:end].decode("utf-16le").rstrip("\0")


def ids(data):
    if len(data) < 4 or len(data) != 4 + struct.unpack_from("<I", data)[0] * 4:
        raise card.CardError("Invalid MTP handle list")
    return struct.unpack_from("<%dI" % (len(data) // 4 - 1), data, 4)


class DbiCard(card.Card):
    label = "DBI USB (SD Card)"
    checks = ("sha256", "sha256")

    def __init__(self, tmpdir=None):
        self.tmpdir = tmpdir
        self.stack = ExitStack()
        self.tx = -1
        self.cache = {}
        try:
            try:
                import libusb_package
                import usb1
            except ImportError as exc:
                raise card.CardError("DBI requires scripts/requirements-mac-usb.txt") from exc
            self.usb = usb1
            usb1.loadLibrary(ctypes.CDLL(str(libusb_package.get_library_path())))
            ctx = self.stack.enter_context(usb1.USBContext())
            devices = [d for d in ctx.getDeviceList() if
                       (d.getVendorID(), d.getProductID()) == (0x057e, 0x201d)]
            if len(devices) != 1:
                raise card.CardError("Connect one Switch and run DBI > Run MTP responder.")
            self.handle = devices[0].open()
            self.stack.callback(self.handle.close)
            self.handle.claimInterface(0)
            self.stack.callback(self.handle.releaseInterface, 0)
            self.op(0x1002, 1)
            stores = [i for i in ids(self.op(0x1004))
                      if name(self.op(0x1005, i), 26) == "1: SD Card"]
            if len(stores) != 1:
                raise card.CardError("DBI storage '1: SD Card' unavailable")
            self.sd = stores[0]
            if not self.is_dir("/switch"):
                raise card.CardError("No switch directory on DBI SD card")
        except Exception as exc:
            self.stack.close()
            if isinstance(exc, card.CardError):
                raise
            raise card.CardError("Cannot open DBI. Close Android File Transfer and other MTP apps: %s" % exc) from exc

    def close(self):
        try:
            self.op(0x1003)
        finally:
            self.stack.close()

    def _write(self, data):
        if self.handle.bulkWrite(1, data, TIMEOUT) != len(data):
            raise card.CardError("Short USB write")

    def _read(self, sink):
        packet = self.handle.bulkRead(0x81, 512, TIMEOUT)
        if not packet:
            packet = self.handle.bulkRead(0x81, 512, TIMEOUT)
        if len(packet) < 12:
            raise card.CardError("Short USB response")
        total, kind, code, tx = struct.unpack_from("<IHHI", packet)
        streaming = kind == 2 and sink is not None
        if tx != self.tx or total < len(packet) or (not streaming and total > 16 << 20):
            raise card.CardError("Invalid MTP packet")
        data = bytearray()
        consume = sink if streaming else data.extend
        consume(packet[12:])
        left = total - len(packet)
        while left:
            block = self.handle.bulkRead(0x81, min(CHUNK, left), TIMEOUT)
            if not block:
                raise card.CardError("Incomplete MTP data")
            consume(block)
            left -= len(block)
        return kind, code, data

    def op(self, code, *params, data=None, source=None, size=0, progress=None, sink=None):
        self.tx += 1

        def header(kind, n):
            return struct.pack("<IHHI", 12 + n, kind, code, self.tx)

        try:
            self._write(header(1, 4 * len(params)) + struct.pack("<%dI" % len(params), *params))
            if data is not None:
                self._write(header(2, len(data)) + data)
                if (12 + len(data)) % 512 == 0:
                    self._write(b"")
            elif source is not None:
                prefix = header(2, size)
                left = size
                while prefix or left:
                    n = min(CHUNK - len(prefix), left)
                    block = source.read(n)
                    if len(block) != n:
                        raise card.CardError("Source changed during transfer")
                    self._write(prefix + block)
                    prefix = b""
                    left -= n
                    progress(n)
                if (12 + size) % 512 == 0:
                    self._write(b"")
            kind, status, result = self._read(sink)
            if kind == 2:
                if status != code:
                    raise card.CardError("Unexpected DBI data response")
                kind, status, _ = self._read(None)
            if kind != 3 or status != 0x2001:
                raise card.CardError("DBI operation %04x failed (%04x)" % (code, status))
            return result
        except self.usb.USBError as exc:
            raise card.CardError("USB connection failed. Restart DBI MTP and retry: %s" % exc) from exc

    def children(self, parent):
        if parent not in self.cache:
            entries = {}
            for i in ids(self.op(0x1007, self.sd, 0, parent)):
                info = self.op(0x1008, i)
                n = name(info, 52)
                string(n)
                if n in entries or struct.unpack_from("<I", info)[0] != self.sd:
                    raise card.CardError("Ambiguous entry on DBI storage")
                entries[n] = (i, struct.unpack_from("<H", info, 4)[0] == 0x3001,
                              struct.unpack_from("<I", info, 8)[0])
            self.cache[parent] = entries
        return self.cache[parent]

    def lookup(self, path):
        entry = (ROOT_HANDLE, True, 0)
        for n in path.strip("/").split("/") if path.strip("/") else ():
            string(n)
            if not entry or not entry[1]:
                return None
            entry = self.children(entry[0]).get(n)
        return entry

    def list(self, path):
        e = self.lookup(path)
        return sorted(self.children(e[0])) if e and e[1] else []

    def size(self, path):
        e = self.lookup(path)
        return e[2] if e and not e[1] else None

    def exists(self, path):
        return self.lookup(path) is not None

    def is_dir(self, path):
        e = self.lookup(path)
        return bool(e and e[1])

    def get(self, path, local):
        e = self.lookup(path)
        if not e or e[1]:
            raise card.CardError("Missing DBI file: " + path)
        with open(local, "wb") as f:
            self.op(0x1009, e[0], sink=f.write)
            if f.tell() != e[2]:
                raise card.CardError("Incomplete DBI read: " + path)

    def _delete(self, path, directory):
        path = card.owned(path)
        e = self.lookup(path)
        if not e or e[1] != directory or (directory and self.list(path)):
            return False
        self.op(0x100b, e[0], 0)
        self.cache.clear()
        return True

    def remove(self, path):
        return self._delete(path, False)

    def rmdir(self, path):
        return self._delete(path, True)

    def _create(self, path, source=None, size=0, progress=None):
        folder, n = posixpath.split(card.owned(path))
        parent = self.lookup(folder)[0]
        directory = source is None
        info = (struct.pack("<IHHI", self.sd, 0x3001 if directory else 0x3000, 0, size)
                + bytes(26) + struct.pack("<IHII", parent, int(directory), 0, 0)
                + string(n) + bytes(3))
        self.cache.pop(parent, None)
        self.op(0x100c, self.sd, parent, data=info)
        if not directory:
            self.op(0x100d, source=source, size=size, progress=progress)

    def mkdirs(self, path):
        current = ""
        for n in card.owned(path).strip("/").split("/"):
            current += "/" + n
            if not self.is_dir(current):
                self._create(current)

    def holds(self, local, base, size, path, full):
        h = hashlib.sha256()
        self.op(0x1009, self.lookup(path)[0], sink=h.update)
        with open(local, "rb") as f:
            return h.hexdigest() == card.file_sha256(f, base, size)

    def rename(self, src, dst):
        raise card.CardError("DBI cannot rename directories. Use FTP or a mounted card for this change.")

    def _backup(self, path):
        fd, backup = tempfile.mkstemp(prefix="ounce2nx-dbi-", dir=self.tmpdir)
        os.close(fd)
        try:
            self.get(path, backup)
        except BaseException:
            os.unlink(backup)
            raise
        return backup

    def put(self, local, path, full=False, base=0, size=None, done_before=0, total=None, quiet=False):
        # DBI rejects both SetObjectPropValue and overwriting an object.
        # Retain a local recovery copy until readback succeeds.
        path = card.owned(path)
        with open(local, "rb") as f:
            length = os.fstat(f.fileno()).st_size
            size = length - base if size is None else size
            if base < 0 or size < 0 or base + size > length or size > 0xffffffff - 12:
                raise card.CardError("Invalid DBI file range")
            progress = card.Progress(posixpath.basename(path), size, done_before,
                                     size if total is None else total)
            if self.same(local, base, size, path, True):
                progress(size)
                return size
            self.mkdirs(posixpath.dirname(path))
            backup = None
            if self.size(path) is not None:
                backup = self._backup(path)
            try:
                if backup and not self.remove(path):
                    raise card.CardError("Cannot remove the previous file")
                f.seek(base)
                self._create(path, f, size, progress)
                if not self.same(local, base, size, path, True):
                    raise card.CardError("DBI readback failed for " + path)
            except (Exception, KeyboardInterrupt) as exc:
                if backup:
                    raise card.CardError("%s. Previous %s saved at %s" % (exc, path, backup)) from exc
                raise
            if backup:
                os.unlink(backup)
            return size
