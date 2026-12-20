# FAQ

### How does it work?

The game's own code runs directly on the Switch 1 CPU. Ounce2NX fills in
what the Switch 1 is missing: a few newer CPU instructions, some system
calls and services, and the graphics.

### Which games work?

Those with a profile in [`games/`](../games/): Pokopia, Mario Tennis
Fever, Fast Fusion, Donkey Kong Bananza (experimental, needs overclocking)
and Mewgenics (experimental).

### Does it work on stock firmware?

No. Each game is installed as an unsigned NSP, which needs Atmosphère with
signature patches.

### Why do I need my console's keys?

Only to pack the title (NSP) on your PC. Reading the dump needs no keys.
Never share your keyset.

### Why does building the shader pack take so long?

Every shader of the game is translated and compiled for the Switch 1 GPU on
your PC, once per game and update. How long that takes depends on the game
and your PC. A build that stops continues where it stopped.

### The screen stays black.

The console has no shader pack for the game yet. Build it and copy it to the
console.

### The game shows the wrong icon, name or version on the home screen.

The home screen caches them, even across a reinstall. Open the **Ounce2NX**
app from the homebrew menu, go to **System**, **HOME menu cache**, press
**Check cache**, empty the cache and restart the console.

### Does it run docked?

Yes. The runtime always draws 1280x720; docked, the console scales that to
the TV. **Console mode** in the settings app picks the mode the game is told
(Handheld by default).

### What is the Ounce2NX app in the homebrew menu for?

It changes each game's settings. It does not start games: each game starts
from the home screen as its own title.

### Does it run on Windows?

In WSL2 with Ubuntu: see the [README](../README.md#windows-wsl2).

### Does it run on macOS?

On macOS 12 or newer with Apple silicon: see the
[README](../README.md#macos). It can also be built from source
([building.md](building.md#macos)). Copies to the console go over FTP, over
USB from hekate (USB mass storage), or a card reader.

### How do I report a problem?

Logs are on by default. If **Log detail** in the game's
**Troubleshooting** settings says **Off**, set it to **Normal** (settings
saved by an older version keep it off). Play until the problem shows, then
fetch the logs (**Console**, fetch logs in the desktop app, or
`sdftp.py pull-logs`). Share `last.log`, never game files.

### Does it support piracy?

No. Use only dumps of games you own, on a console you own. Ounce2NX ships no
keys, no game files and no download links.
