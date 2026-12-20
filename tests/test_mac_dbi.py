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
        self.sd.mkdirs = self.sd.remove = self.sd._create = Mock()
        self.sd.get = Mock(side_effect=lambda src, dest: Path(dest).write_bytes(b"old"))
        with tempfile.NamedTemporaryFile() as f:
            with self.assertRaisesRegex(dbi.card.CardError, "readback failed") as error:
                self.sd.put(f.name, dbi.card.ROOT + "/test")
            saved = Path(self.sd.get.call_args.args[1])
            self.addCleanup(saved.unlink)
            self.assertIn(str(saved), str(error.exception))
            self.assertEqual(saved.read_bytes(), b"old")
