# sa3-3ds

A native Nintendo 3DS port of [SAT-R/sa3](https://github.com/SAT-R/sa3), the
decompilation of *Sonic Advance 3*.

The game's C code is compiled for the 3DS's ARM11 processor instead of running in a
GBA emulator. It uses sa3's own portable build (the one its SDL PC port uses), with
a 3DS platform layer in place of SDL. The approach follows
[pmd-red-3ds](https://github.com/nibbles517/pmd-red-3ds).

**No game data is included.** The `.3dsx` built by GitHub Actions has none of
the ROM's data in it: when it starts, it reads it from your own copy of the game.

**Status:** playable, full speed on New 3DS; Old 3DS models run the game at full
speed but skip drawing some frames. Saves don't work yet. See
[docs/PLAN.md](docs/PLAN.md).

## Playing

You need:

- A 3DS with custom firmware and the Homebrew Launcher (or the Azahar emulator).
- Your own ROM of *Sonic Advance 3* (**Europe**), SHA-1
  `685af3a2dc0f1b3f8922e73ec42c1dc92e210e39`, named **`sa3.gba`**.
- For sound on a 3DS, `SD:/3ds/dspfirm.cdc` (most custom firmware setups already
  have it).

1. Download `sa3-3ds.3dsx`: the latest release, or the newest run under
   Actions > Build (its `sa3-3ds` artifact).
2. Copy it to `SD:/3ds/sa3-3ds/` (or anywhere in `SD:/3ds/`).
3. Put `sa3.gba` in the same folder as the `.3dsx`, or in `SD:/3ds/sa3-3ds/`.
4. Start it from the Homebrew Launcher.

If the ROM is missing, or isn't the Europe release, the port says so and stops.
Other releases, hacks and trimmed ROMs won't work.

Controls and options: [docs/BUILDING.md](docs/BUILDING.md#running-it).

If the game crashes, it saves `crash_NNN.txt` (the crash details) and
`crash_NNN.bmp` (the last picture shown) in `SD:/3ds/sa3-3ds/` and says so on
the bottom screen; press START to quit. Those two files are what to send with
a bug report.

## Goals

1. Playable from start to finish, with the original 240 × 160 game on the top
   screen (1:1 or 1.5x).
2. Full speed on Old 3DS with as little frame skipping as possible.
3. A wide view filling the 400 × 240 top screen in the stages (X switches it).
4. Later: saves, the wide view in more places, and use of the bottom screen.

## Building it yourself

See [docs/BUILDING.md](docs/BUILDING.md). A build of your own needs your ROM and
contains its data: keep it to yourself.

## Credits

- [SAT-R](https://github.com/SAT-R/sa3) for the sa3 decompilation and its portable
  build.
- Kurausukun, camthesaxman, Pidgey and NT_x86 for the pokeemerald `pc_port` code that
  sa3's SDL layer, and so this port's renderer and BIOS functions, come from.
- pmd-red-3ds, whose renderer this port uses, and the projects it credits (Twin
  Embers, pokeemerald-3Ds-dualscreen) for the 3DS porting approach.
