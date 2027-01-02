# Sonic Advance 3 port for the 3DS!

A native Nintendo 3DS port of [SAT-R/sa3](https://github.com/SAT-R/sa3), the
decompilation of *Sonic Advance 3*.

## AI DISCLAIMER!
- You can pretty much tell this was all done with AI. The truth is, I wanted to experience my all time favorite childhood game, with a wider view, even better experience, on a console I enjoy. I don't think there's anything wrong with that, though I will never claim to be an expert on how it works. Not even in the slightest. The experts are those credited below, and it's because of them that this is even remotely possible. Don't thank me. Thank them.

## Features

- **Pretty much the entire game!**
- **Increased Resolution Options**
  - **3DS**: 400x240, Widescreen allows you to see more of the game in front, behind, above, and below!
  - **Fit**: 320x240, more screen real-estate like above, but perfect for the bottom screen.
  - **GBA**: 240x160, just like the original game. Can also scale the image on to the screen by pressing Y.
- **Stereoscopic 3D**: Similar to the M2 ports 3D Classic Sonic The Hedgehog 1 and 2, though not as robust.
- **Extras**:
  - **Altar Emerald Time Attack**: Altar Emerald Boss is now selectable in BOSS Time Attacks.
  - **Quit to Main Menu**: Hubs now have the option to leave the game, which results in the Game Over screen and returns you to the demo/main menu.
  - You can bring your own save file!

## Performance

- **New 3DS:** Full Speed 100% of the time
- **Old 3DS:** Full Speed 97% of the time, with some frame skipping
  - ***Note***: enabling 3D can result in performance drops, especially on Old 3DS

## Issues

- Multiplayer is completely disabled
- Some graphical issues every now and then, though pretty rare
- Sound/Music has slight hitches if 60fps is not consistent. Doesn't happen in N3DS but can happen sometimes on O3DS
- Gemerl and other robots/bosses may behave oddly in bigger screen sizes.
- You tell me...

## To play...

- 3DS with custom firmware
- *Sonic Advance 3* (**Europe**) ROM with the following SHA-256
  `685af3a2dc0f1b3f8922e73ec42c1dc92e210e39`, named **`sa3.gba`**.
- Make sure *dspfirm* has been dumped or you won't have sound
- `SD:/3ds/sa3-3ds/sa3.gba` (or anywhere in `SD:/3ds/`)


## Credits

- [SAT-R](https://github.com/SAT-R/sa3) for the sa3 decompilation and its portable
  build.
- Kurausukun, camthesaxman, Pidgey and NT_x86 for the pokeemerald `pc_port` code
  that sa3's SDL layer, and so this port's renderer and BIOS functions, come from.
- Twin Embers and pokeemerald-3Ds-dualscreen for the 3DS porting approach.
