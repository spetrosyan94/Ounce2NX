"""Run from test-macapp.sh with a local, isolated checkout and a logged-in desktop."""
import os
import subprocess
import sys
from pathlib import Path

app, repo, python = map(Path, sys.argv[1:])
root = Path.home()
config = root / "Library/Application Support/Ounce2NX/desktop.ini"
config.parent.mkdir(parents=True, exist_ok=True)
config.write_text(f"via = ftp\npython = {python}\n")
script = root / "navigation.txt"
script.write_text("""wait 2000
shot games
press down
press a
wait 600
shot setup
press down
press a
wait 600
shot console
press down
press a
wait 600
shot activity
press down
press a
wait 600
shot settings
press up 2
press a
wait 600
press right 2
press a
wait 800
shot dbi
quit
""")
env = dict(os.environ, O2N_GUI_REPO=str(repo), O2N_UI_SCRIPT=str(script),
           O2N_UI_SHOTS=str(root))
subprocess.run([app / "Contents/MacOS/Ounce2NX"], env=env, timeout=60, check=True)
if "via = mtp" not in config.read_text().splitlines():
    sys.exit("DBI selection was not saved")

# Check the active sidebar row on the rendered frames. Logical height is 720.
frames = set()
for index, page in enumerate(("games", "setup", "console", "activity", "settings", "dbi")):
    with (root / (page + ".ppm")).open("rb") as f:
        if f.readline().strip() != b"P6":
            sys.exit("Invalid screenshot")
        w, h = map(int, f.readline().split())
        f.readline()
        pixels = f.read()
    row = 2 if page == "dbi" else index
    at = 3 * (w * int((82 + 36 * row) * h / 720) + int(145 * h / 720))
    if len(pixels) != w * h * 3 or pixels[at:at+3] != bytes((35, 43, 48)):
        sys.exit(f"Missing active sidebar row on {page}")
    # Require distinct content beyond the sidebar.
    left = int(240 * h / 720)
    frames.add(hash(b"".join(pixels[3 * (w*y + left):3 * w * (y+1)]
                             for y in range(0, h, 4))))
if len(frames) != 6:
    sys.exit("Unexpected duplicate UI frames")
print("macOS UI: five pages and DBI selection passed")
