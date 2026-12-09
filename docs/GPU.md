# GPU Drawing

pmd-red-3ds's GPU drawing (its docs/GPU.md has the full story), for sa3.

The picture is drawn by a scanline renderer (`port/core/pmd/ppu.c`), on two
cores. On an Old 3DS a 400x240 frame takes about 40 ms of work between them,
mostly waiting on memory (an Old 3DS has no L2 cache), while the GPU sits
idle. With GPU Drawing, each frame that only uses what the drawing list can
express is described instead of drawn, and the GPU draws it; the other
frames are drawn by the renderer exactly as before, frame by frame.

## The drawing list (`port/core/pmd/gpulist.c`)

Each background as rectangles of its decoded map (the background cache:
each layer a 512x512 picture), each sprite as a rectangle of a sprite
texture into which its pixels are coloured, cut by the windows, with alpha
blending through a per-pixel flag (the GPU's stencil). Described line by
line as the frame's interrupts run (`ppu_frame.c`, DrawSplit's first
part: the registers live), so describing costs no extra pass.

For sa3 (`Ppu_ListLine`, `Ppu_ListObjects` in ppu.c):

- brightening or darkening by 0 is no effect (the levels keep one on);
- affine (rotating, scaling) sprites up to 64x64 with double size are made
  into sprite slots as the renderer samples them, keyed by their matrix;
- a layer the game ends down the wide screen (`gPortBgLineEnd`) ends in the
  list too;
- a frame whose palettes, tiles or sprites change down the screen (the
  water's colours, an HBlank DMA) isn't listed.

Not listed yet (the renderer draws them): the framed view (the GBA-sized
picture in the 400x240 screen: menus, the title), the letterboxed view,
zoomed pictures, fades (brightening, darkening), modes 1 and 2 (rotating
backgrounds: the Special Stage, some bosses), larger affine sprites,
semi-transparent sprites in some cases, mosaic sprites, the object window.

## Checking it (host runner)

`SA3HOST_LIST=2 build/sa3host script.txt` describes every frame it can and
draws it from its list in software (`GpuList_Draw`), checking it against the
renderer, pixel by pixel; every 300 frames a `gpu-list:` line gives how many
were listed, how many differed, and why the others weren't.
`SA3HOST_LISTDUMP=<frame>` writes both pictures of a frame that differs.
`SA3HOST_LIST=3` runs as the 3DS does: listed frames aren't drawn by the
renderer, and the picture comes from the list.

Runs so far (the Route 99 hub, acts, bosses, Nonaggression): every gameplay
frame but fades and the larger rotating sprites listed, every listed frame
the renderer's pixel for pixel, and the 3DS's way (`SA3HOST_LIST=3`) the
same pictures as the renderer's.

## The 3DS side (`port/3ds/gpudraw.c`)

pmd-red-3ds's: the textures in linear memory, RGBA5551, written by the CPU
in the GPU's tiled layout, only the tiles that changed and are shown; the
rectangles drawn back to front over the backdrop, transparent texels left
out by the alpha test, blending through the stencil. 1:1 (the wide view)
straight onto the screen; scaled (the GBA-sized picture at 1.5x) into a
canvas first, then the canvas onto the screen, bilinear.
`no-gpu-drawing.txt` in the data folder turns it off.
