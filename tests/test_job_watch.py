import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/engine"))
import o2n_engine as engine


class JobWatchTests(unittest.TestCase):
    def test_reconnect(self):
        with tempfile.TemporaryDirectory() as folder:
            log = Path(folder) / engine.JOB_LOG
            log.write_bytes(b'old\n{"t":"progress","done":1}\n{"t":"error","text":"check"}\n'
                            b'{"t":"log","text":"note"}\n{"t":"progress","done":99}\n')
            events = []
            with patch.multiple(engine, profile_dir=lambda _: folder, job_version=lambda _: None,
                                pin_version=lambda *_: None, job_running=lambda _: False,
                                read_job=lambda _: {"log_from": 4, "state": "done"},
                                job_dir=lambda _: folder,
                                emit=lambda t, **kw: events.append((t, kw))), patch("time.sleep"):
                engine.cmd_job_watch(["game"])
            self.assertEqual(events, [("log", {"level": "warn", "text": "check"}),
                                      ("log", {"text": "note"}), ("progress", {"done": 99})])
