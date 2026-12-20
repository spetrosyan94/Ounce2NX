# Command line

The desktop app ([gui.md](gui.md)) does all of this for you. These are the
same steps by hand, for a build from source ([building.md](building.md)).
Run `source scripts/env.sh` first in every new shell.

## Set up a game

A dump is a folder with `exefs` and `romfs` side by side, for example
`<dump>/updates/<version>/exefs` and `<dump>/updates/<version>/romfs`.

For a game that already has a profile in `games/`:

```bash
cp games/local.ini.template games/<folder>/local.ini
# edit it: exefs = <dump>/updates/<version>/exefs
```

The dump must be the update the profile names (`version` in
`games/<folder>/profile.ini`, or a folder in `versions/` for a game made
for several updates); another one is refused.

For a game without a profile:

```bash
python3 -I scripts/pack-game.py new <dump>/updates/<version>/exefs "<Name>" <folder>
```

Then build the title and copy everything:

```bash
make game PROFILE=games/<folder>                  # build/games/<Name>.nsp
python3 -I scripts/sdftp.py push-settings         # the settings app
python3 -I scripts/sdftp.py push-game games/<folder>
python3 -I scripts/sdftp.py push-romfs games/<folder>
```

Install `sdmc:/switch/ounce2nx/install/<Name>.nsp` with your NSP installer.
Without a shader pack the game runs but draws nothing.

### A dump in a NUP file

```bash
python3 -I tools/host/o2n_nup.py info <game>.nup
python3 -I tools/host/o2n_nup.py extract <game>.nup <dump> [--version <version>]
```

`extract` writes one update (the newest by default; `0` is the base game) to
`<dump>/updates/<version>/`, and the game's DLC in the file to
`<dump>/dlc/<id>/<version>/romfs`. A file with two programs gives the
Switch 2 one; `--title-id` picks another. zstd needs Python 3.14 or the
`backports.zstd` package (the extractor's Python from `make shader-tools`
has it).

### DLC

DLC dumps go in `dlc/` of the dump folder (`<dump>/dlc/<id>/<version>/romfs`,
as `extract` writes them), or in another folder that `dlc` in `local.ini`
names. To copy them:

```bash
python3 -I scripts/sdftp.py push-dlc games/<folder>
```

The IDs in `local.ini`'s `dlc_off` (separated by spaces) are not copied.
The settings app turns each DLC on or off. Use only DLC you own, dumped
from your console.

## Shader pack

The Switch 1 GPU cannot run Switch 2 shaders, so each one is translated
ahead of time into the game's shader pack. The time, disk space and memory
this takes depend on the game. Keep the outputs outside the checkout.

1. Games that load code at run time (such as Mario Tennis Fever) keep
   shaders in those modules. Start the game once on the console, wait a
   minute, close it, then:

   ```bash
   python3 -I scripts/sdftp.py pull-modules games/<folder>
   ```

   The modules land in `modules/` next to the dump's `exefs`. Fetch them
   again after a game update.

2. Extract the shaders:

   ```bash
   external/shader-venv/bin/python3 -I tools/shaders/o2n_shextract.py \
       <dump>/updates/<version>/exefs <dump>/updates/<version>/romfs <extract dir>
   ```

   With DLC, put `--romfs dlc<index>=<dump>/dlc/<id>/<version>/romfs`
   before the folders for each one (`dlc2` for an ID ending in `002`), so a
   DLC turned on later needs no new pack.

3. Translate, compile and pack them:

   ```bash
   python3 -I tools/shaders/o2n_shbuild.py --profile games/<folder> \
       --pack <pack dir>/shaders.pack <extract dir> <work dir>
   ```

   A rerun continues where it stopped. Options: `-j N` processes at once
   (default: every CPU thread but two), `--mem-gib N` memory for compiles
   (default: the free memory minus 2 GiB), `--best-of-two` builds each shader a second way
   and keeps the better one (much slower, very small gain). Shaders that
   failed are listed in `<work dir>/failed.txt`.

   After a new uam (a new version of Ounce2NX), a rerun compiles only the
   shaders the new uam changes, plus the ones that failed.
   [`tools/shaders/uam/changes.json`](../tools/shaders/uam/changes.json)
   lists, for each uam version, which shaders it can change. With
   `--fix-pack`, a rerun writes only the shaders that differ from the pack
   already there, to `shaders.fix.pack` next to it, and leaves the pack as
   it is. The fix pack holds every change since the pack was written. Once
   the changes pass a quarter of the pack, the whole pack is written again
   and the fix pack removed. Without `--fix-pack`, the whole pack is written
   and a fix pack next to it removed.

   Each build writes `shaders.uam.json` next to the pack: which uam built
   it. The desktop app uses it to tell when a pack chosen by hand needs
   building again.

4. Set `shader_pack = <pack dir>/shaders.pack` in `games/<folder>/local.ini`
   and copy it:

   ```bash
   python3 -I scripts/sdftp.py push-pack games/<folder>
   ```

A shader pack holds code made from your dump. Do not share it.

## Movies

Some games ship movies larger than the Switch 1 can decode smoothly. This
re-encodes them to at most 1280x720 (needs `ffmpeg` with libvpx):

```bash
python3 -I tools/host/o2n_movies.py --list <dump>/updates/<version>/romfs <work dir>
python3 -I tools/host/o2n_movies.py [--max 960x540] [--fps 30] \
    <dump>/updates/<version>/romfs <work dir>     # writes <work dir>/movies.pack
```

For a game that loads code at run time, fetch its modules first (as for the
shader pack). Set `movie_pack = <work dir>/movies.pack` in `local.ini`, then
run `sdftp.py push-movies games/<folder>`.

## Copying to the console

`scripts/sdftp.py` writes only under `sdmc:/switch/ounce2nx/`. It uses FTP
by default (`O2N_FTP_HOST` in `.env`). Put `--via usb` before the command for
the console's USB file transfer app (needs `gio` and gvfs-mtp; on macOS:
the SD card from hekate's USB mass storage, Tools, USB Tools, SD Card, found
among the mounted drives), or `--via <folder>` for a card reader. A copy
that stopped can be run again.

| Command | What it does |
|---|---|
| `push-game <profile>` | the game's code, `game.ini`, shader pack, movie pack and title |
| `push-romfs <profile>` | the game's data (only what differs) |
| `push-dlc <profile>` | the game's DLC (only what differs) |
| `push-nsp <profile>` | the title only |
| `push-pack <profile>` | the shader pack only (with its fix pack; unchanged files are skipped) |
| `push-movies <profile>` | the movie pack only |
| `push-ini <profile>` | the game's `game.ini` only (after a profile change) |
| `push-settings` | the settings app |
| `pull-modules <profile>` | the modules the runtime saved |
| `pull-logs [dir] [--game <profile>]` | the logs, into `private/logs/` by default |
| `ls [path]`, `rm <path>` | list or delete under `sdmc:/switch/ounce2nx/` |
| `rm-game <profile> <part> ... [--yes]` | delete parts of a game on the card, or `all` (lists only without `--yes`) |

After a new title (`push-nsp`), install it again. Settings and save data
stay as long as the title ID stays the same.

## Copying by hand

The simplest way without Wi-Fi or USB: put the SD card in a card reader and
let the tools copy to it. In the desktop app choose **SD card folder** on
the **Console** page; on the command line put `--via <card folder>` before each
`sdftp.py` command.

To copy every file yourself, first write the game's `game.ini` (needs no
console):

```bash
python3 -I scripts/sdftp.py write-ini games/<folder> build/game.ini
```

Then copy these to the SD card. `<folder>` is the `folder` key in the
game's `profile.ini`; `<version>` is the dump's update number, such as
`655360` (a base game dump goes into `base/` instead of
`updates/<version>/`).

| On the PC | On the SD card |
|---|---|
| `build/Ounce2NX.nro` | `/switch/ounce2nx/Ounce2NX.nro` |
| `build/games/<Name>.nsp` | `/switch/ounce2nx/install/<Name>.nsp` |
| `build/game.ini` (written above) | `/switch/ounce2nx/games/<folder>/game.ini` |
| from `<dump>/updates/<version>/exefs/`: `main`, `main.npdm`, `rtld`, `sdk` and `subsdk0` to `subsdk9` (those there) | `/switch/ounce2nx/games/<folder>/updates/<version>/exefs/` |
| everything in `<dump>/updates/<version>/romfs/` | `/switch/ounce2nx/games/<folder>/updates/<version>/romfs/` |
| a DLC: everything in `<dump>/dlc/<id>/<version>/romfs/` | `/switch/ounce2nx/games/<folder>/dlc/<id>/romfs/` |
| `shaders.pack` and its parts `shaders.1.pack`, `shaders.2.pack`, ... | `/switch/ounce2nx/games/<folder>/` |
| `movies.pack` (if you made one) | `/switch/ounce2nx/games/<folder>/movies.pack` |

A pack built by the desktop app is in `packs/<folder>/` of the output folder
you chose, or else in the game's work folder (the Shader pack step names
it). Titles are in `titles/` of the output folder, or else `build/games/`.
The AppImage's checkout, with `build/` and `scripts/`, is in
`~/.local/share/ounce2nx/checkouts/`; the macOS app's in
`~/Library/Ounce2NX/checkouts/`.

FAT32 cannot store a file of 4 GiB or more. Put such a RomFS file on the
card as a folder `<name>.o2n-parts` holding parts `0`, `1`, ... of
4294901760 bytes each (the last one shorter), at most 10 parts with the
command below. The game sees them as one file:

```bash
mkdir "<name>.o2n-parts"
split -b 4294901760 -d -a 1 "<name>" "<name>.o2n-parts/"
```

Then install `/switch/ounce2nx/install/<Name>.nsp` with your NSP installer.

The other direction, also by hand:

- Game modules (for the shader pack): copy
  `/switch/ounce2nx/games/<folder>/modules/*.nro` from the card into
  `<dump>/updates/<version>/modules/`.
- Logs: `/switch/ounce2nx/games/<folder>/logs/` (each game's own).

## Settings app

Start **Ounce2NX** from the homebrew menu. It lists the games; each has
**Graphics**, **Game options**, **Console**, **Extras**,
**Troubleshooting**, **Version and DLC** and **Details**. A change applies
at the game's next start. It does not start games: each game starts from
the home screen.

**Game options** holds each game's own rows, such as **Texture detail**
(how sharp textures are, lower leaves more memory free) and the sizes of
its shadow maps.

**Console** has **Console mode**, the mode the game is told: **Handheld**
(the default), **Docked** or **Auto** (the console's own). With Handheld, a
docked console shows the game as in handheld mode, scaled to the TV.
**Performance profile** picks the clocks in handheld mode, shown by the
system's name and number, such as
**Cpu1020MhzGpu460MhzEmc1600Mhz (0x92220007)**.

**Version and DLC** shows when the SD card holds more than one version of
the game, or a DLC. **Game version** picks the version that starts. Back up
your save first: a save played on a newer version may not load on an older
one. Each DLC row turns that DLC on or off.

**System** shows the last run's result and **HOME menu cache**: after a new
icon, name or version, press **Check cache**, empty the cache and restart
the console. **Delete logs** deletes the logs of every game.

**Reset to defaults** on a game's page sets all of its settings back to
their defaults: it deletes the game's `settings.ini`, so the game starts as
after a fresh install.

**Remove** at the bottom of a game's page deletes the game's files on the
SD card. **Remove files** lets you pick parts: game data, each version of
the game other than the one that starts, each DLC, game code, shader pack,
shader fix pack, movie pack, logs, settings, and the title file in
`install/`. **Uninstall game** deletes all of them. Then delete the
installed title in System Settings > Data Management.

The settings are saved per game in
`sdmc:/switch/ounce2nx/games/<folder>/settings.ini`
(`config/settings.ini.example`):

| Setting | Values | Meaning |
|---|---|---|
| `render` | `1280x720` or a smaller 16:9 size | the size the game draws at |
| `upscaling` | `none` or one of the game's methods | how a smaller picture is brought to 1280x720 |
| `fps_limit` | `off`, `20` to `60` | the highest frame rate (default 30) |
| `dynamic` | `off`, `on` | lower the resolution when the game cannot hold the limit |
| `dynamic_floor` | a size below `render` | how far dynamic resolution may go |
| `texture_size` | `full`, `2048`, `1024`, `512`, `256`, `128` | the largest texture size; smaller saves memory |
| `fourth_core` | `off`, `service`, `on` | use the console's fourth core: `service` for Ounce2NX's graphics thread, `on` also for game threads that ask for it |
| `ram_compression` | `off`, `on` | when memory runs short, pack away memory the game is not using |
| `console_mode` | `handheld`, `docked`, `auto` | the mode the game is told (default `handheld`) |
| `performance_profile` | `0x92220007`, `0x92220008`, `0x00020004`, `0x00010000` | the clocks in handheld mode (default `0x92220007`) |
| `option` | `<name> on` or `<name> off` | one of the game's options |
| `overlay` | `off`, `on` | a status strip at the bottom of the screen |
| `video_capture` | `off`, `on` | allow video recording (sets 96 MiB aside) |
| `log_level` | `off`, `error`, `info`, `debug`, `trace` | how much goes into the log (default `info`) |
| `diagnostics` | `off`, `on` | rendering dumps; slow, leave off to play |

## Logs

Logs are on by default. **Log detail** in the game's **Troubleshooting**
settings turns them off or up. Settings saved by an older version keep
them off until it is set to **Normal**. To fetch them:

```bash
python3 -I scripts/sdftp.py pull-logs --game <profile>
```

Each game keeps its logs in `games/<folder>/logs/` on the SD card.
`last.log` is the latest start, `prev.log` the one before.
