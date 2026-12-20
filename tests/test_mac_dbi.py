"""DBI packet and file safety checks without USB hardware."""
import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import o2n_dbi as dbi


class DBITests(unittest.TestCase):
    def setUp(self):
        self.sd = object.__new__(dbi.DbiCard)
        self.sd.tx = 0
        self.sd.tmpdir = None
        self.sd.handle = Mock()
        self.sd.usb = Mock(USBError=OSError)

    def test_names(self):
        for text in ("Проверка.bin", "🍌"):
            self.assertEqual(dbi.name(dbi.string(text), 0), text)
        for text in ("..", "", "a/b", "a\x00b", "a"*255):
            with self.assertRaises(dbi.card.CardError):
                dbi.string(text)

    def test_packet_boundary(self):
        self.sd.handle.bulkRead.side_effect = [b"", struct.pack("<IHHI", 12, 3, 0x2001, 1)]
        self.sd._write = Mock()
        self.sd.op(0x100d, source=io.BytesIO(bytes(500)), size=500, progress=Mock())
        self.assertEqual([len(c.args[0]) for c in self.sd._write.call_args_list], [12, 512, 0])

    def test_wrong_transaction_and_truncation(self):
        for tx in (0, 1):
            self.sd.handle.bulkRead.side_effect = [struct.pack("<IHHI", 15, 2, 0x1009, tx), b""]
            with self.assertRaises(dbi.card.CardError):
                self.sd._read(None)

    def test_write_limits(self):
        with tempfile.NamedTemporaryFile() as f:
            for path in ("/Nintendo/a", dbi.card.ROOT + "/test"):
                with self.assertRaises(dbi.card.CardError):
                    self.sd.put(f.name, path, size=1)
        self.sd.handle.bulkWrite.assert_not_called()

    def test_retain_original_on_bad_readback(self):
        self.sd.same = Mock(return_value=False)
        self.sd.size = Mock(return_value=3)
        self.sd.mkdirs = Mock()
        self.sd.remove = Mock(return_value=True)
        self.sd._create = Mock()
        self.sd.get = Mock(side_effect=lambda src, dest: Path(dest).write_bytes(b"old"))
        with tempfile.NamedTemporaryFile() as f:
            with self.assertRaisesRegex(dbi.card.CardError, "readback failed") as error:
                self.sd.put(f.name, dbi.card.ROOT + "/test")
            saved = Path(self.sd.get.call_args.args[1])
            self.addCleanup(saved.unlink)
            self.assertIn(str(saved), str(error.exception))
            self.assertEqual(saved.read_bytes(), b"old")

    def test_refuse_wrong_storage_and_duplicate_names(self):
        self.sd.sd = 7
        self.sd.cache = {}
        handles = struct.pack("<III", 2, 8, 9)
        info = bytes(48) + dbi.string("folder")
        for store in (7, 8):
            entry = struct.pack("<I", store) + info
            self.sd.op = Mock(side_effect=[handles, entry, entry])
            with self.assertRaises(dbi.card.CardError):
                self.sd.children(1)
            self.assertFalse(self.sd.cache)

    def test_streamed_readback(self):
        self.sd.lookup = Mock(return_value=(42, False, 4))
        self.sd.op = Mock(side_effect=lambda *args, sink: (sink(b"ab"), sink(b"cd")))
        with tempfile.NamedTemporaryFile() as f:
            f.write(b"_abcd_")
            f.flush()
            self.assertTrue(self.sd.holds(f.name, 1, 4, "sample", True))
            self.assertFalse(self.sd.holds(f.name, 0, 4, "sample", True))

    def test_reject_short_usb_write(self):
        self.sd.handle.bulkWrite.return_value = 1
        with self.assertRaisesRegex(dbi.card.CardError, "Short USB write"):
            self.sd._write(b"partial")

    def test_incomplete_backup_leaves_original_in_place(self):
        self.sd.same = Mock(return_value=False)
        self.sd.size = Mock(return_value=3)
        self.sd.mkdirs = Mock()
        self.sd.get = Mock(side_effect=dbi.card.CardError("disconnected"))
        self.sd.remove = Mock()
        with tempfile.TemporaryDirectory() as folder, tempfile.NamedTemporaryFile() as f:
            self.sd.tmpdir = folder
            with self.assertRaisesRegex(dbi.card.CardError, "disconnected"):
                self.sd.put(f.name, dbi.card.ROOT + "/test")
            self.sd.remove.assert_not_called()
            self.assertEqual(list(Path(folder).iterdir()), [])

    def test_oversized_response_is_never_streamed(self):
        self.sd.handle.bulkRead.return_value = struct.pack("<IHHI", 1 << 30, 3, 0x2001, 0)
        with self.assertRaisesRegex(dbi.card.CardError, "Invalid MTP packet"):
            self.sd._read(Mock())
        self.sd.handle.bulkRead.assert_called_once()
