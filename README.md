# sa3-3ds

A native Nintendo 3DS port of [SAT-R/sa3](https://github.com/SAT-R/sa3), the
decompilation of *Sonic Advance 3*.

The game's C code is compiled for the 3DS's own processor: it isn't running in a
GBA emulator. It uses sa3's portable build (the one its SDL PC port uses), with a
3DS platform layer in place of SDL.

**No game data is included.** The `.3dsx` has none of the ROM's data in it: when
it starts, it reads it from your own copy of the game.

## Features

- **The whole game, start to finish**, at 60 frames a second.
- **Three screen sizes**, chosen in the game's Settings menu (R):
  - **3DS**: the full 400 × 240 top screen. Stages, hubs, bosses, menus and
    cutscenes are widened to fill it.
  - **Fit**: 320 × 240, with the same widened scenes.
  - **GBA**: the original 240 × 160. **Y** switches it between 1:1 and 1.5x.
- **Top or bottom screen**, also in Settings (L): the game can be played on
  either one.
- **Stereoscopic 3D** with the 3D slider: each layer of the picture sits at its
  own depth. The backdrop is deep, the level and the characters sit near the
  screen, and the HUD floats in front.
- **Saves**: the game saves to `SD:/3ds/sa3-3ds/sa3.sav` as it normally would,
  Time Attack records included.
- **GPU drawing**: almost every frame is drawn by the 3DS's GPU.

## Performance

- **New 3DS / New 2DS XL:** full speed essentially all the time.
- **Old 3DS / 2DS:** full speed about 99% of the time. In the rare moments it
  falls behind, it skips drawing a frame now and then, so the game itself keeps
  playing and sounding at full speed.
- **3D:** turning the 3D slider up draws every frame twice. New 3DS models keep
  up; Old 3DS models drop some frames with 3D on.

## Not in this release

- **Multiplayer** isn't implemented yet and is disabled.

## Playing

You need:

- A 3DS with custom firmware and the Homebrew Launcher (or the Azahar emulator).
- Your own ROM of *Sonic Advance 3* (**Europe**), SHA-1
  `685af3a2dc0f1b3f8922e73ec42c1dc92e210e39`, named **`sa3.gba`**.
- For sound on a 3DS, `SD:/3ds/dspfirm.cdc` (most custom firmware setups already
  have it).

1. Download `sa3-3ds.3dsx` from the latest release.
2. Copy it to `SD:/3ds/sa3-3ds/` (or anywhere in `SD:/3ds/`).
3. Put `sa3.gba` in the same folder as the `.3dsx`, or in `SD:/3ds/sa3-3ds/`.
4. Start it from the Homebrew Launcher.

If the ROM is missing, or isn't the Europe release, the port says so and stops.
Other releases, hacks and trimmed ROMs won't work.

## Controls

| 3DS | Game |
|---|---|
| A / B | A / B |
| D-pad or Circle Pad | D-pad |
| L or ZL, R or ZR | L, R |
| START / SELECT | START / SELECT |
| Y | GBA size: 1:1 or 1.5x |
| HOME | the HOME Menu (quit from there) |

In the Settings menu, **R** changes the screen size and **L** switches between
the top and bottom screens. Both are saved at once.

## Reporting bugs

If the game crashes, it saves `crash_NNN.txt` (the crash details) and
`crash_NNN.bmp` (the last picture shown) in `SD:/3ds/sa3-3ds/`, and says so on
the bottom screen; press START to quit. Please attach those two files to a bug
report.

For slowdowns or other problems, create an empty `SD:/3ds/sa3-3ds/debug.txt`.
The port then writes a log, `port.log`, next to it and shows its status on the
other screen. Attach that log to your report.

## Credits

- [SAT-R](https://github.com/SAT-R/sa3) for the sa3 decompilation and its portable
  build.
- Kurausukun, camthesaxman, Pidgey and NT_x86 for the pokeemerald `pc_port` code
  that sa3's SDL layer, and so this port's renderer and BIOS functions, come from.
- Twin Embers and pokeemerald-3Ds-dualscreen for the 3DS porting approach.
