"""Run with python3 -m unittest discover -s tests."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import o2n_card as card


class MacCardTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.volumes = Path(temp.name)
        self.sd = self.volumes / "NO NAME"
        (self.sd / "switch").mkdir(parents=True)

    def detect(self):
        with patch("os.path.ismount", return_value=True):
            return card.ums_card(str(self.volumes))

    def test_choose_existing_installation(self):
        self.assertEqual(self.detect(), str(self.sd))
        (self.volumes / "Other" / "switch").mkdir(parents=True)
        with self.assertRaises(card.CardError):
            self.detect()
        (self.sd / "switch/ounce2nx").mkdir()
        self.assertEqual(self.detect(), str(self.sd))
        (self.volumes / "Other/switch/ounce2nx").mkdir()
        with self.assertRaises(card.CardError):
            self.detect()

    def test_copy(self):
        src = self.volumes / "test.bin"
        src.write_bytes(bytes(range(256)) * 9000)
        (self.sd / "switch/ounce2nx").mkdir()
        target = "/switch/ounce2nx/test.bin"
        with patch.object(sys, "platform", "darwin"), patch.object(card, "ums_card", return_value=str(self.sd)):
            mounted = card.open_card("usb")
            mounted.put(str(src), target, full=True)
            self.assertEqual((self.sd / "switch/ounce2nx/test.bin").read_bytes(), src.read_bytes())
            self.assertEqual(mounted.list(card.ROOT), ["test.bin"])
