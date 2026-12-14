# Building sa3-3ds

The build has two halves, as pmd-red-3ds's does:

1. **Game half** (`make prelink`, Linux or WSL). Builds SAT-R/sa3 with
   `PLATFORM=3ds`: all of the game's C, its data and music, and the port's
   platform core (`port/core`), compiled for the 3DS CPU and partially linked
   into `build/sa3-game.o`. This needs your own ROM and contains game data
   from it: keep it to yourself.
2. **3DS half** (`make 3ds`, devkitPro). Compiles the small 3DS backend
   (`port/3ds/main.c`) and links it with `sa3-game.o` into
   `build/sa3-3ds.3dsx`.

The shareable build (what GitHub Actions makes) is the same without the
ROM's data: see [The shared build](#the-shared-build-github-actions) below.

## Game half (Linux or WSL)

Needs an `arm-none-eabi` GCC (the one you use for pmd-red-3ds's `make prelink`
is fine), host GCC/G++, libpng and Python 3, as sa3 itself does.

```sh
git clone https://github.com/nibbles517/sa3-3ds
cd sa3-3ds
tools/bootstrap.sh                                  # fetch SAT-R/sa3 at the pinned commit, apply the patch
cp /path/to/your-rom.gba build/upstream/baserom_sa3.gba
make prelink                                        # -> build/sa3-game.o
```

The game half is compiled with `-O3` (`OPT_3DS` in sa3's Makefile, from the
patch). To try another level, e.g. `make prelink` after
`make -C build/upstream PLATFORM=3ds tidy`, with
`make -C build/upstream PLATFORM=3ds OPT_3DS=-O2 ...`; the shared build's
`port/romdata.list.xz` fits only the default (remake it if that changes).

After `git pull`, just `make prelink` again: if `patches/sa3.patch` or the
pinned sa3 commit changed, it sets up `build/upstream` again by itself (and builds the game half
from clean, a few minutes). Your ROM stays where it is.


## 3DS half on Windows (devkitPro)

1. In the devkitPro MSYS2 window:

   ```sh
   pacman -Syu
   pacman -S --needed 3ds-dev git make
   ```

2. Get this repository (anywhere without spaces in the path), put
   `sa3-game.o` in its `build` folder, then:

   ```sh
   make 3ds DEVKITPRO=/opt/devkitpro
   ```

   The result is `build/sa3-3ds.3dsx`.

## Running it

- **Azahar:** File → Load File → `sa3-3ds.3dsx`.
- **3DS:** copy it to `SD:/3ds/sa3-3ds/sa3-3ds.3dsx` and start it from the
  Homebrew Launcher. Sound needs `SD:/3ds/dspfirm.cdc`.

Controls are the GBA's: A jump, B, L, R (or ZL/ZR), START, SELECT, D-pad
or Circle Pad. **Y** switches the picture between 1:1 and 1.5x. **X** switches
the wide view on or off (on at first), from the next area on: the whole
400x240 top screen in each zone's hub, all acts, the hub with the zone warps,
the enemies bonus game and the bosses of Zones 2-5 (elsewhere the GBA's 240x160). It
takes about 2.5x the drawing time of the GBA's size. **Touching the
bottom screen** switches frame skip on or off (on at first), except its
bottom-right corner, which saves a frame dump (below). **HOME** to quit.

**Frame skip:** the game itself always runs 60 frames a second, so it plays and
sounds at full speed; when there isn't time to draw a frame, it isn't drawn
(at most 3 in a row). The bottom screen shows both rates: Speed (the game's)
and Drawn.

**Video:** the GPU puts the picture on the screen and scales it. To have the
CPU copy it instead (as the first builds did), create an empty
`SD:/3ds/sa3-3ds/cpu-video.txt`.

**GPU Drawing:** frames that the drawing list can describe (most of the
gameplay: see docs/GPU.md) are drawn by the GPU instead of the CPU's
renderer; the others are drawn by the renderer, frame by frame. An empty
`SD:/3ds/sa3-3ds/no-gpu-drawing.txt` turns it off (the bottom screen's Video
line says "GPU (drawing)" while it's on). The log's `gpu drawing:` lines give
how many frames the GPU drew, the time writing its textures took, and why
the others weren't.

For a log, create an empty `SD:/3ds/sa3-3ds/debug.txt`: the port then writes
`port.log` next to it, every 5 seconds two lines: the game's and the drawn
frame rates, the milliseconds of game logic and waiting per frame, of drawing
and presenting per drawn frame; then where the drawing time went
(backgrounds, sprites, compositing, the frame's setup, the game's HBlank
interrupts). Full speed is 16.7 ms a frame in all. (The profile costs a
little time itself, so frame rates are a bit lower with `debug.txt`.)
The bottom screen and the log say where the second core's work runs: each
frame it mixes the game's sound, then draws half the picture's lines with
the main core. New 3DS models use core 2; Old 3DS models use 75% of the
system core (core 1), the most that leaves the Home Menu usable. An empty
`SD:/3ds/sa3-3ds/nosyscore.txt` keeps Old 3DS models off the system core:
everything then runs on the main core. The log notes when a frame had to be
drawn on one core (`split:`), and when frame pacing switches between every
frame and every other frame (`pacing:`): where drawing can't keep up, every
other frame is drawn, evenly, rather than an uneven mix.

In a level, each line also gives the level's time as the HUD shows it
(`level 1:23.45`), and any single frame over 40 ms gets a `spike:` line with
the level time and what the frame spent its time on.

**Saves:** not yet. sa3's portable build doesn't save yet (it reports no
flash chip, as its SDL build does). The port loads and writes
`SD:/3ds/sa3-3ds/sa3.sav` as soon as the game writes to its flash image.

## Reporting graphics bugs: frame dumps

Tap the **bottom-right corner** of the bottom screen while the bug is on the
top screen. The next frame is saved as `SD:/3ds/sa3-3ds/dump-000.bin` (then
001, 002…): video memory, palettes, sprites and every line's display
registers. It holds the game's graphics, so keep it private as you would the
ROM. On a PC (Linux or WSL):

    make render_dump
    build/render_dump dump-000.bin out/

draws it with the port's renderer and with the reference GBA renderer
(`port.ppm`, `ref.ppm`, `diff.ppm`), each background and the sprites alone
(`bg0-3.ppm`, `obj.ppm`), and writes `report.txt` (display settings per line
and the list of sprites). If port and reference agree, the bug is in what the
game put in memory, not in the renderer.

## Headless PC runner (Linux x86-64)

After `make prelink`, `tools/host/build.sh` builds `build/sa3host`, the game
with a backend that runs without a screen, driven by a script:

    250 press START
    480 shot menu
    480 dump menu
    482 quit

`build/sa3host script.txt` writes `host-out/menu.ppm` and `host-out/menu.bin`
(a frame dump as above). `press KEYS [n]` holds keys (e.g. `A+RIGHT`) for n
frames. `wide 0|1` sets the wide view as X does. `oam` prints the visible sprites. `spstage N` jumps to zone N's (0-6) Special Stage, as entering one
from a level does. `stage Z A` jumps to zone Z (0-7), act A (2 is the zone's
hub, 3-5 acts 1-3, 7 the boss), `move X Y` puts the player at a world
position, and `entities L` lists level L's (zone × 10 + act) objects. This reproduces most bugs without a 3DS.

## The shared build (GitHub Actions)

`.github/workflows/build.yml` builds a `.3dsx` anyone can have: every push
to `main` makes one (Actions > Build > the run > `sa3-3ds`), and running the
workflow by hand with a version, or pushing a tag `v1.2.3`, makes a release
(notes from `docs/releases/<version>.md` if there is one).

It builds sa3 from a ROM of zeros, then `make prelink-shared` zeroes every
stretch of the game's objects that is the ROM's own bytes, as
`port/romdata.list.xz` lists them (where each is, and where it is in the ROM:
no data). The `.3dsx` copies them back from the player's `sa3.gba` at start
(`port/core/romdata.c`), and checks they are what they should be.

The list fits only objects built exactly as when it was made: sa3's pinned
commit with the patch, `WIDE=0`, and xPack's arm-none-eabi-gcc 14.2.1. Each
section's size and other bytes are checked, so a stale list stops the build
with "remake it". After updating sa3 or changing the patch (not needed for
changes to `port/`), remake it with the ROM in place and xPack's compiler
first on the PATH:

```sh
make romdata-list      # -> port/romdata.list.xz; commit it
```

To try the shared build locally, the same with a ROM of zeros (or yours):

```sh
make prelink-shared                                  # -> build/sa3-game-shared.o
make 3ds PRELINK=build/sa3-game-shared.o
```
