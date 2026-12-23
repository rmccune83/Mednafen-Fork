# Mednafen: Saturn GPU renderer fork

This is a fork of [Mednafen](https://mednafen.github.io/) 1.32.1 that adds an experimental OpenGL renderer for the Sega Saturn's VDP1 and an enlarged, higher-resolution output for Saturn games. It also changes the default deinterlacer from weave to adaptive, and adds an optional MCP server so AI assistants can use the debugger. The rest of Mednafen is unchanged.

With the GPU renderer off and `ss.cpu_cache` left at `auto`, the Saturn emulation and savestates match upstream 1.32.1. This was checked in the project's tests. Interlaced pictures differ by default because of the deinterlacer change; see [Adaptive deinterlacer](#adaptive-deinterlacer-default) below.

## What the fork adds

### GPU VDP1 renderer

`ss.vdp1.renderer opengl`

The VDP1 draws sprites and polygons on the GPU, using OpenGL 3.3 core in its own offscreen context. The software VDP1 stays authoritative: the emulated state and savestates do not depend on the GPU.

- At scale 1 the GPU output is only compared against the software renderer, with statistics printed to the console. The picture shown is the software one, so this mode is for checking, not speed.
- If OpenGL cannot be initialized, the core falls back to the software renderer.

### Enlarged output (upscaling)

`ss.vdp1.scale` (1 to 8)

At 2 and above, the picture is that many times larger in each direction. Sprites and polygons are drawn at the higher resolution by the GPU, and the VDP2 layers are enlarged to match.

- VDP2's priority, color calculation, color offset, shadow and windows are still applied by the VDP2 renderer, at the output resolution.
- Interlaced (480-line) and 704-wide modes are handled. Deinterlacing is done per sub-row, so every deinterlacer setting works as it does at 1x.
- Rotated and 8bpp framebuffers, the gradation mode and the 31 kHz modes are shown from the software framebuffer, enlarged.
- Scales 2 to 4 are the ones tested. Scales 5 to 8 build but have had little testing.

### Gap filling

`ss.vdp1.fill_gaps`

Fills single-pixel cracks between polygons in the enlarged picture. This is applied when the picture is displayed; the framebuffer itself is not changed, so later half-transparent or shadow drawing is unaffected.

### Triangle drawing (experimental)

`ss.vdp1.triangles`

Draws opaque sprites and polygons as triangles instead of line by line, which is much faster on the GPU. Polygons that share edges meet without gaps. Sprites and polygons that read the framebuffer (half-transparency, shadow, MSB on) are still drawn line by line.

This has known faults in some games, so it is off by default.

### Mesh blend (enhancement)

`ss.vdp1.mesh_blend`

Games use the VDP1's mesh mode (every other pixel, in a checkerboard) for shadows and see-through effects. With this on, mesh sprites and polygons are drawn half-transparent, averaging each pixel with what is under it.

This is an enhancement and not what the Saturn hardware does.

### Steady polygon edges (enhancement)

`ss.vdp1.subpixel`

The Saturn's VDP1 only accepts whole-pixel positions, so games round the corners of their polygons. In an enlarged picture this makes edges step and wobble while they move, for example where the grass meets the wall in Sega Touring Car Championship. With this on, the emulator follows the games' own calculations on both SH-2 CPUs, works out what was rounded away, and draws polygons, distorted sprites and lines at the positions the game calculated.

- It is not tied to particular games. In the six 3D games tested, 98% or more of the corner coordinates were recovered.
- Corners it cannot recover are drawn as before. That includes games that calculate them with the SCU DSP.
- Normal and scaled sprites, which most 2D games use, are left alone and still move in whole original pixels.
- Holes less than one original pixel wide that nothing was drawn into are filled, because games leave out polygons that round to nothing.
- It slowed emulation by 10 to 13% in the two games measured.

This is an enhancement and not what the Saturn hardware does. The emulated state and savestates are not affected.

### Smooth sprites (enhancement)

`ss.vdp1.sprite_filter`

Enlarging polygons gives them sharper edges, but the artwork of a 2D sprite has no more detail to show, so its slanted and curved edges become stairs of large square pixels. With this on, the corners of the stairs are cut off or filled in, using the edge detection rules of the xBR scaling filter. Only colours that are already in the sprite or next to it are used, so nothing is blurred.

- Characters made of many small sprites are smooth across the joins, as long as the sprites are not zoomed. Zoomed and rotated sprites are smoothed one by one.
- Textures in 3D games are smoothed too. The effect there is small, and dithering in a texture can turn into small waves.
- Background layers (VDP2), which often include text, are not smoothed. Neither are mesh shadows.
- No slowdown was measured at 4x. At 8x it cost up to 14%, in a 640 x 448 interlaced game.

This is an enhancement and not what the Saturn hardware does. The emulated state and savestates are not affected.

### Adaptive deinterlacer (default)

`video.deinterlacer adaptive`

Upstream Mednafen deinterlaces interlaced video with weave by default. This fork defaults to adaptive, which works per pixel:

- Where the picture is not changing, it weaves the two fields together, keeping full vertical detail. Menus, text and status displays stay sharp and do not flicker.
- Where the picture is moving, each pixel of the previous field is kept within the range of the pixels above and below it in the current field, so moving objects do not show combing.

At scales above 1, each sub-row of the enlarged picture is deinterlaced on its own, as with the other deinterlacers.

The other deinterlacers are still available. Set `video.deinterlacer weave` to get upstream's default.

### Full CPU cache emulation for every game (accuracy)

`ss.cpu_cache full`

To save time, Mednafen reads the instructions of most Saturn games straight from memory, at no cost in emulated time. Code then runs faster than on a real Saturn, and a game or patch that forgets to clear the CPU cache after changing its own code still works. Mednafen can emulate the cache completely, but only does so for the games in its internal database. With this on, it does so for every game.

- It is closer to a real Saturn, but not cycle-accurate. Bus, DMA and VDP timing are as approximate as before.
- It is useful for testing translation patches and homebrew, because it shows some faults that would otherwise only appear on a real Saturn.
- It lowered the unthrottled frame rate by 13 to 16% in the four games measured.
- Savestates can be loaded with either setting, whichever one they were saved with.
- "Digital Monster Version S" is known to hang with it, according to Mednafen's own notes.

To use another value for one game, put `ss.cpu_cache auto` (or `full`) in a file named after the game's disc image, for example `pgconfig/Sonic R (USA, Brazil).ss.cfg` in the Mednafen base directory.

### MCP debug server

`mcp.enable 1`

An optional [Model Context Protocol](https://modelcontextprotocol.io/) server lets an AI assistant such as Claude Code use Mednafen's debugger while you play. It was made for translating and reverse engineering Saturn games. The assistant can:

- load and close games, and fast-forward through intros, up to unthrottled
- pause, resume, step, step over, run to an address, run a number of frames, and reset
- set PC, read and write breakpoints (the same ones the debugger overlay, Alt+D, shows)
- read registers of either SH-2, the SCU, CD block, VDP1 and VDP2
- read, write and search memory, including Shift-JIS text
- disassemble, take screenshots, and save and load states
- press controller buttons, also with no window
- log CD reads (which disc file and offset each transfer carried, and what read it), DMA transfers, and every access to a memory range
- dump memory to files and load files into memory
- draw VRAM or any memory as tiles in colour RAM colours (to find a font and its format), show each background layer's map as character numbers, and list the VDP1 sprites with their patterns

The server is off by default. It listens only on 127.0.0.1, so only programs on your computer can connect. To start Mednafen with it and connect Claude Code:

```
mednafen -mcp.enable 1 "game.cue"
claude mcp add --transport http mednafen http://127.0.0.1:8765/mcp
```

The game can be left off the command line. `mednafen -mcp.enable 1` then starts with no game, and the assistant loads one with `load_game`. The port is set by `mcp.port` (default 8765). For a run with no window or sound, see [Without sound, or without a window](Documentation/mcp-server.md#without-sound-or-without-a-window).

The server has no password. While it is on, any program on your computer can connect, and the debugger can read and write emulated memory and save state files to any path. Turn it off when you are not using it. It refuses requests whose `Host` or `Origin` header is not `localhost`, `127.0.0.1` or `[::1]`, which stops web pages in a browser from using it.

The 42 tools, their arguments and their limits are in [Documentation/mcp-server.md](Documentation/mcp-server.md).

## Settings

| Setting | Values | Default | Effect |
|---|---|---|---|
| `ss.vdp1.renderer` | `software`, `opengl` | `software` | Enables the GPU renderer. Needs OpenGL 3.3. |
| `ss.vdp1.scale` | 1 to 8 | `1` | Output size multiplier. At 1, GPU output is only compared, not shown. |
| `ss.vdp1.fill_gaps` | 0 or 1 | `0` | Fills small cracks in the enlarged picture. |
| `ss.vdp1.triangles` | 0 or 1 | `0` | Experimental. Draws opaque sprites and polygons as triangles. |
| `ss.vdp1.mesh_blend` | 0 or 1 | `0` | Draws mesh shadows and see-through effects half-transparent. |
| `ss.vdp1.subpixel` | 0 or 1 | `0` | Keeps the edges of moving polygons from stepping and wobbling in the enlarged picture. |
| `ss.vdp1.sprite_filter` | 0 or 1 | `0` | Smooths the stair-stepped edges in enlarged sprites. |
| `ss.vdp2.rotation_hires` | 0 or 1 | `0` | Draws ground, water and other rotating VDP2 backgrounds at the full output resolution. |
| `ss.vdp2.threads` | 0 to 8 | `1` | Number of CPU threads that draw the enlarged picture. More threads are faster, mostly at 4x and above and with `rotation_hires`, and use more of the processor. 0 picks one for every two logical processors, at most 4. The picture is the same with any number, apart from one rare case described in the milestone log. |
| `ss.cpu_cache` | `auto`, `full` | `auto` | `full` emulates the CPU caches completely for every game, for timing closer to a real Saturn. `auto` does so only for the games in the internal database. |
| `video.deinterlacer` | `weave`, `bob`, `bob_offset`, `blend`, `blend_rg`, `adaptive` | `adaptive` | Deinterlacing for interlaced video. Upstream's default is `weave`. |
| `mcp.enable` | 0 or 1 | `0` | Starts the MCP debug server on 127.0.0.1. Takes effect at startup. |
| `mcp.port` | 1 to 65535 | `8765` | The MCP server's TCP port. |

The `ss.vdp1`, `ss.vdp2` and `ss.cpu_cache` settings take effect when a game is loaded. `fill_gaps`, `triangles`, `mesh_blend`, `subpixel`, `sprite_filter`, `rotation_hires` and `threads` only have an effect with `renderer opengl` and `scale` 2 or above.

Example:

```
mednafen -ss.vdp1.renderer opengl -ss.vdp1.scale 4 -ss.vdp1.fill_gaps 1 "game.cue"
```

Settings given on the command line are saved to `mednafen.cfg`, so they need not be repeated.

## BIOS

BIOS images are not included, and you must supply your own from a Saturn you own. Put them in the `firmware` folder of your Mednafen base directory: `%USERPROFILE%\.mednafen\firmware` on Windows, or `~/.mednafen/firmware` on Linux.

The file names Mednafen expects, and their SHA-256 hashes, are in [Documentation/ss.html](Documentation/ss.html). Japan-region games use `sega_101.bin`; North America and Europe use `mpr-17933.bin`.

## Building

### Windows (MSYS2, MINGW64)

Install the packages in an MSYS2 MINGW64 shell:

```
pacman -S --needed base-devel autoconf automake-wrapper libtool \
    mingw-w64-x86_64-toolchain mingw-w64-x86_64-SDL2 mingw-w64-x86_64-zlib \
    mingw-w64-x86_64-libiconv mingw-w64-x86_64-flac
```

Then, from the repository root:

```
bash mswin/build-msys2.sh          # configure and build
bash mswin/package-msys2.sh        # optional: make a release zip
```

The build goes to a `mednafen-build-msys2` folder next to the repository, and the binary is `mednafen-build-msys2/src/mednafen.exe`. The zip is written to `mednafen-build-msys2/dist`.

On Windows, console output is written to `stdout.txt` and `stderr.txt` next to `mednafen.exe`.

NLS (translations) is disabled in the MSYS2 build, so the translation catalogs are not included.

### Linux

Install the build dependencies (Debian and Ubuntu package names):

```
sudo apt install build-essential pkg-config libsdl2-dev zlib1g-dev \
    libzstd-dev libflac-dev libogg-dev libasound2-dev
```

The checkout has `include/mednafen` as an empty file, where upstream uses a symlink to `../src`. Replace it before building:

```
rm include/mednafen && ln -s ../src include/mednafen
```

Git will show that file as modified. Leave it out of commits unless you mean to change it.

Then build out of tree:

```
mkdir ../build-linux && cd ../build-linux
../Mednafen-Fork/configure        # adjust the path to your clone
make -j"$(nproc)"
./src/mednafen
```

The Linux build compiles and links, and `mednafen -help` runs, but that was before the MCP server was added. The MCP server's files compile; the build with it has not been linked or run. It has not been run with games, so the GPU renderer on Linux is untested.

## Status

| Platform | Built | Run |
|---|---|---|
| Windows 11, x86-64 (GCC 16.2.0, SDL 2.32.10) | Yes | Yes, with the GPU renderer on an Intel UHD Graphics GPU (driver 31.0.101.4502) |
| Linux, x86-64 (GCC 15.2.0, SDL 2.32.10) | Yes | `-help` only |

At scale 1, the GPU renderer's output matched the software VDP1 exactly in Zen Nihon Pro Wres featuring Virtua, Assault Suit Leynos 2, Choro Q Park, Sonic R and Burning Rangers, including the BIOS intro. Savestates were identical to the software renderer's.

## Known limitations

- Triangle drawing has known faults in some games and is off by default.
- Enlarged polygon edges step or wobble while moving unless `ss.vdp1.subpixel` is on, because the Saturn gives polygon corners as whole original pixels. With it on, normal and scaled sprites still move in whole original pixels, and a few stray dots can appear in the first frames after a state is loaded.
- With `ss.vdp1.sprite_filter` on, zoomed sprites whose pattern has rows cut short by end codes are not smoothed, and joins between zoomed sprites can still show steps.
- `ss.vdp2.rotation_hires` is work for the CPU. On a fast desktop with 4 rendering threads (`ss.vdp2.threads 4`), Sonic R and Street Racer ran at full speed at 8x, at 1.5 to 2 times the speed they need. With one thread, the default, 8x is too slow in both. The other VDP2 backgrounds are not redrawn at the higher resolution.
- Horizontal blend (`ss.h_blend`) is not applied above scale 1.
- The light gun crosshair is not adapted to enlarged output.
- If the CPU writes to a framebuffer during a drawing pass, or a pass is aborted, that framebuffer is shown from the software renderer until the next complete pass into it.
- Only the SDL video driver and OpenGL 3.3 are supported.
- The MCP server has been tested on Windows only, with Saturn games, through curl and a Python MCP client. Its breakpoints and access log do not see DMA transfers.

## License

Mednafen is free software, released under the GNU General Public License version 2. See [COPYING](COPYING). The fork's changes are under the same license.

Mednafen is by the Mednafen Team. Upstream source and documentation: <https://mednafen.github.io/>.
