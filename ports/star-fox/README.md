# Star Fox v131072

This is an opt-in source port for Ounce2NX v0.1.7.1. The normal build keeps the upstream runtime and profiles. From a Git checkout of this branch, run:

```sh
fox=$(bash ports/star-fox/prepare.sh) && cd "$fox"
```

The script exports committed sources to a fresh temporary directory and applies both patches there. It excludes local configuration, build products and other game profiles. Use an absolute TMPDIR outside any checkout. Save your changes elsewhere before temporary files expire.

Run `bash ports/star-fox/test.sh` in the export with a host C compiler and Python 3. Follow the exported build instructions with a separate output directory and `games/star-fox`. Keep the settings app, runtime and shader packs separate from your regular installation. Do not distribute this build as a general update.

The packer checks the folder, title ID and version. Boot also checks all seven module IDs before applying game-specific changes. A different game or update needs its own build. See the [hardware test notes](https://github.com/spetrosyan94/star-fox-switch/blob/1.0.2/TESTS.md) for coverage and known limits.
