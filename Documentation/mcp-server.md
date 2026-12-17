# MCP debug server

Mednafen can run a [Model Context Protocol](https://modelcontextprotocol.io/) server so an AI assistant, such as Claude Code, can use the debugger while a game runs. It was written for translating and reverse engineering Saturn games: finding text in memory, catching the code that reads it, and checking the result on screen.

The server works through Mednafen's own debugger, so it needs a build with the debugger (the default; `--enable-debugger`). The tools are generic and use each system's debugger interface. Only the Saturn has been tested.

## Setup

1. Start Mednafen with the server on:

   ```
   mednafen -mcp.enable 1 "game.cue"
   ```

   The console (`stdout.txt` on Windows) shows `MCP server listening on http://127.0.0.1:8765/mcp`. Settings given on the command line are saved, so `-mcp.enable 1` is needed only once; set it back to 0 to turn the server off.

   The game can be left out: with the server on, `mednafen -mcp.enable 1` (or just `mednafen` once it is saved) starts with no game and waits for the assistant to call `load_game`. No window opens until a game is loaded. Without the server, a missing game is still an error, and a game named on the command line that fails to load still makes Mednafen exit.

2. Add the server to Claude Code once:

   ```
   claude mcp add --transport http mednafen http://127.0.0.1:8765/mcp
   ```

   Other MCP clients that support the Streamable HTTP transport can connect to the same address.

| Setting | Default | Effect |
|---|---|---|
| `mcp.enable` | `0` | Starts the server when Mednafen starts. |
| `mcp.port` | `8765` | TCP port. The address is `http://127.0.0.1:<port>/mcp`. |

### Without sound, or without a window

- No sound: add `-sound 0`.
- No window (headless): set the environment variable `SDL_VIDEODRIVER=dummy` and use the software video driver. In PowerShell:

  ```
  $env:SDL_VIDEODRIVER = "dummy"; mednafen -video.driver softfb -sound 0 -mcp.enable 1 "game.cue"
  ```

  Mednafen then opens no window, and the server and screenshots work as usual (tested 2026-12-16). Settings given on the command line are saved, so the next normal start keeps `-video.driver softfb` too: give `-video.driver default` to switch back. Headless, your keyboard and controllers do nothing, but the MCP input tools (`press_buttons`, `hold_buttons`) work. The GPU VDP1 renderer can't be used, since it needs an OpenGL context.

### Security

- The server listens on 127.0.0.1 only, so other computers cannot reach it.
- Requests whose `Host` or `Origin` header is not `localhost`, `127.0.0.1` or `[::1]` are refused, which stops web pages in a browser from using it (DNS rebinding).
- There is no password. Any program running on your computer can connect while the server is on, and the debugger can read and write emulated memory and save state files to any path. Leave it off when you are not using it.

## Tools

Addresses can be numbers or strings. Use a `0x` prefix for hex (`"0x06004000"`): a bare string is taken as hex only if it has 8 digits or a letter A to F.

### Running and stopping

| Tool | What it does |
|---|---|
| `get_status` | System, game, frame number, speed, running or stopped (when stopped: PC, the next instructions, CPU registers), and the breakpoints. With no game loaded, says so. |
| `pause` | Stops the CPU and enters the debugger's stepping mode. Picture and sound stop while paused. |
| `resume` | Lets the game run. |
| `step` | Executes 1 to 1,000,000 instructions on the followed CPU. Stops early at a breakpoint. |
| `step_over` | As `step`, but runs a `bsr`, `bsrf` or `jsr` call to completion (stops after the delay slot). |
| `run_to` | Runs until an address is reached (a one-shot breakpoint), then stops. |
| `wait_for_break` | Waits until the CPU stops at a breakpoint or a `run_to` target. |
| `run_frames` | Runs a number of frames, then pauses. |
| `set_active_cpu` | Saturn: chooses the master or slave SH-2. Stepping, breakpoints, pause, registers and disassembly all use that CPU. |
| `reset` | Reset, or power cycle with `hard`. |
| `fast_forward` | Changes the speed: `"max"` (the default) runs as fast as the computer can; a number from 0.25 to 15 is a multiplier (1 is normal); `enabled` false goes back to normal. |

### Loading games

| Tool | What it does |
|---|---|
| `load_game` | Loads and starts a game from an absolute `path` (`.cue`, `.ccd`, `.toc`, `.m3u` or a ROM file), closing the running one first. `system` forces a module, e.g. `ss`. Returns the game's name and system, or Mednafen's error messages. |
| `close_game` | Closes the game. Mednafen keeps running with no game until `load_game` (or until you exit). |

- Loading runs on Mednafen's main thread, as a game named on the command line does: the window is closed and reopened, and the game thread restarts. Load errors are returned to the assistant instead of being shown in a popup.
- After a failed load no game is loaded, and Mednafen waits for another `load_game`.
- After `close_game` the window stays open, showing the last frame, until the next game. Closing it then exits Mednafen.
- A new game starts with normal speed and no breakpoints, logs or buttons held by MCP. Tools other than `get_status`, `load_game` and `close_game` return an error while no game is loaded.
- A `.cue` inside a `.zip` doesn't load: extract the archive first.

**Fast-forward.** `fast_forward` applies whenever the game runs, including `run_frames` and `press_buttons`, so `fast_forward` then `run_frames` gets through intros quickly. At `"max"` the sound is muted and the window shows a frame about every 16 ms of real time; the other frames are emulated but not drawn. The frame that ends a `run_frames` or `press_buttons` call is always drawn, so a `screenshot` afterwards shows it. With a multiplier, frames are drawn as with Mednafen's own fast-forward key (`ffspeed`), and the `ffnosound` setting applies. Your own fast-forward and slow-forward keys override the MCP speed while they are active.

### Breakpoints

| Tool | What it does |
|---|---|
| `add_breakpoint` | `pc` (execution), `read` or `write` (a byte range). |
| `remove_breakpoint` | Removes the breakpoints of a type that start at an address. |
| `list_breakpoints` | Lists them. |
| `clear_breakpoints` | Removes all, or all of one type. |

These are the debugger overlay's breakpoint lists: what the assistant sets shows in the overlay (Alt+D), and the reverse.

### Inspecting and changing state

| Tool | What it does |
|---|---|
| `get_registers` | A register group, or all. Saturn groups: `sh2` (default), `sh2_periph_scsp`, `scu_cdb_vdp1`, `vdp2`. `cpu` picks the SH-2. |
| `set_register` | Sets a register by name. |
| `list_memory_spaces` | Memory spaces, their sizes, and (Saturn) where each appears on the CPU bus. |
| `read_memory` | Up to 64 KiB as a hex dump, as text in the game's encoding, or as one hex string. |
| `write_memory` | Hex bytes, or text encoded in the game's encoding. Reads back and warns if the area did not take the write. |
| `search_memory` | Bytes (with `??` for any byte) or text. Up to 32 MiB per search. |
| `disassemble` | From an address or PC. `=>` marks PC, `*` marks PC breakpoints. |
| `screenshot` | The emulated picture as a PNG, without the overlay. `downscale` shrinks it by averaging. `path` saves the PNG to a file (see below). |
| `save_state`, `load_state` | Slot 0 to 9 (the emulator's own slots) or a file path. |

### Controller input

| Tool | What it does |
|---|---|
| `list_inputs` | Controller ports, the controller on each, its button names, and buttons held by MCP. |
| `press_buttons` | Presses buttons for some frames (default 6), then releases them, and can keep running for `wait_frames`. Or plays a `sequence` of steps, each with its buttons and frames; a step with no buttons just waits. |
| `hold_buttons` | Holds buttons down until `release_buttons`. Doesn't change whether the emulator is running. |
| `release_buttons` | Releases held buttons: some, all on a port, or all. |

The Saturn pad's buttons are `up`, `down`, `left`, `right`, `a`, `b`, `c`, `x`, `y`, `z`, `start`, `ls` and `rs`. Ports are numbered from 1. Without multitaps, ports 1 and 2 are the console's two controller ports.

- Injected buttons are added to your own controller and keyboard input in Mednafen's normal input path, so the game reads them like real presses. They work whether or not the Mednafen window has focus, and with no window.
- A press starts on the next emulated frame and lasts the given number of frames. Pressing the same button in two steps in a row is seen as one long press: put a step without buttons between them, e.g. `[{"buttons":["a"],"frames":6},{"frames":10},{"buttons":["a"],"frames":6}]`.
- If the emulator is paused, `press_buttons` runs it for the sequence and pauses again afterwards (`pause_after` changes this), so it can be used between stepping and breakpoints. Started while paused, the first step can be up to a frame shorter, since the pause can be mid-frame.
- A breakpoint hit during a sequence stops it, releases its buttons and reports where it stopped. To find the code that reacts to a button, set a breakpoint and press the button.
- `press_buttons` and `hold_buttons` keep separate sets of buttons, so the end of a press doesn't release a button that `hold_buttons` holds.
- Only buttons are supported, not analog sticks, mice or light guns.

### Tracing data: memory files, CD and DMA log, access log

| Tool | What it does |
|---|---|
| `dump_memory` | Writes memory to a file: by default a whole space, e.g. `workramh` (1 MiB) or `vdp2vram`. Up to 64 MiB. |
| `load_memory` | Writes a file into memory, e.g. a translated script block or patched font, to test without rebuilding the disc. Up to 16 MiB. Reports bytes that didn't take. |
| `event_log_start` | Saturn: logs CD events, DMA events, or both, each line stamped with the frame number. |
| `event_log_read` | Reads the event log, oldest first, with an optional text `filter`. Lines are removed once read unless `keep` is true. |
| `event_log_stop` | Stops event logging; what was logged stays readable. |
| `access_log_start` | Saturn: logs every read or write by either SH-2's instructions to one or more address ranges, with values, without stopping. |
| `access_log_read` | `summary` (one line per accessing instruction: count, address range, last value, frames, disassembly) or `entries` (single accesses). |
| `access_log_stop` | Stops access logging. |

Paths for `dump_memory` and `load_memory` must be absolute.

**CD events** are the CD block's commands that change what is read (Play, Seek, Read File, Change Directory, and so on), and one line per transfer of sector data to the Saturn:

```
[frame 941] CD: command: Play; Start=0x80015e, End=0x80003f, Mode=0x00 (start FAD 0x00015E = /TIT_SCR1.BIN+0x0)
[frame 1123] CD: transfer to host: FAD 0x00015E-0x00019C = /TIT_SCR1.BIN+0x0-0x1F027; 63 sector(s) in 63 transfers, 0x1F028 bytes read by master SH-2 (fetch PC 0x06010106; the copy loop is just before it)
```

- Sectors are given as FADs (LBA + 150) and named by the disc's ISO9660 file and offset, read from the disc when first needed.
- Consecutive transfers that continue each other, by the same reader, are merged into one line, since many games read a file one sector per transfer. A merged line is written when another CD command is logged, or when the log is read.
- The reader is what read the data from the CD block: an SCU DMA level and its destination, an SH-2 DMA channel and its destination, or an SH-2's copy loop. For a copy loop the line gives the fetch PC, a few instructions after the loop's read; to find the exact instruction, and with it the destination register, log reads of the data register (`0x25818000`-`0x25818003`) with `access_log_start`.

**DMA events** are every SCU DMA transfer (level, source, destination, length, write add, start factor, indirect table entries) and every SH-2 DMA channel start. DMA from the CD data register is marked `(source: CD data register)`. Games run several DMAs a frame, for example to upload VDP1 command tables, so use `filter` when reading.

**The access log** watches both SH-2s, unlike breakpoints, and records the value each access read or wrote. It uses the same prediction of each instruction's accesses as the read and write breakpoints, so DMA accesses are not seen. It needs the debugger's per-instruction hook, so emulation is slower while it is on. It keeps the newest 100,000 single accesses, while the summary counts all of them. The event log keeps the newest 20,000 lines.

### Graphics: tiles, layers, sprites

| Tool | What it does |
|---|---|
| `view_tiles` | Draws memory as a sheet of tiles (PNG). Default: VDP2 VRAM, 8x8 cells, 4bpp, in colour RAM colours. Any space, format and tile size. |
| `vdp2_layers` | Saturn: the screen mode, colour RAM mode, and each background layer's settings. With `layer`: that layer's map on screen as a grid of character numbers, and an image of the layer alone. |
| `vdp1_sprites` | Saturn: the VDP1 command table, the list of sprites, polygons and lines in drawing order, with position, size, pattern address and colour mode. `image` adds a sheet of the sprites' patterns. |

These answer two questions: is the text drawn as tiles or as sprites, and where is the font and what format is it in.

**Tiles or sprites.** Take a `screenshot`, then call `vdp2_layers` with no layer to see which layers are on. Then:

- `vdp2_layers` with a `layer` gives its map as character numbers, with the most common entry (likely blank) shown as `.`. Text drawn as tiles shows up as runs of character numbers where the text is on screen. Rows that are all blank are shown as one line, e.g. `5-27: all "."`.
- `vdp1_sprites` lists the sprites. `x`, `y`, `width` and `height` keep only the drawing commands that touch that area of the screen, e.g. a text box. With `image` true, each listed sprite's pattern is drawn on a sheet, and its line ends with `[sheet x,y]`, where it is on the sheet.

**The font and its format.** `view_tiles` takes:

- `space` and `address`. The address can be an offset in the space, or its CPU address on the Saturn (`0x05E10000` for `vdp2vram` offset `0x10000`).
- `format`: `1bpp`, `2bpp`, `4bpp`, `8bpp`, `11bpp` (2048 colours in 16 bits), `rgb15` or `rgb24`. Pixels are big-endian, with the leftmost pixel in the high bits, as the VDP1 and VDP2 store them.
- `layout`: `cell` (default for VDP2 VRAM) uses the VDP2's 8x8 cells, and `char_size` 2 puts 2x2 cells together as 16x16 characters (upper left, upper right, lower left, lower right). `linear` (default elsewhere) stores each tile row by row: `tile_width`, `tile_height`, and optionally `row_bytes` and `stride` (bytes from one tile to the next).
- `layer`: takes the format, character size, colour RAM offset and palette from a layer. The palette is the one used most on screen.
- `palette` (in units of 16 colours, as pattern name data gives it) and `color_offset` (a colour RAM index). `colors` `gray` draws grey levels instead, for when the palette is unknown; it is the default for 1bpp and 2bpp.

The text says where each tile starts in memory and, in VDP2 VRAM, its character number (address / 0x20), which is the number the layer maps use. For a font in work RAM, try `layout` `linear` with each format and a few tile sizes until glyphs appear.

**Saving images to files.** `screenshot`, `view_tiles`, `vdp2_layers` and `vdp1_sprites` take `path`, an absolute path such as `C:/work/font.png`. The image is saved there as a PNG, overwriting any file, and is left out of the reply, which then says where it was saved. Add `return_image: true` to get it in the reply as well. The folder must already exist. With `path`, `vdp1_sprites` draws its sheet without `image` being set. If a call makes no image (`vdp2_layers` with no layer, or with `image` false), nothing is saved and the reply says so.

Colours are worked out as the VDP2 would show them: colour RAM in its current mode, a layer's colour RAM offset, and for sprites the sprite type, sprite colour mode and colour RAM offset (`SPCTL`, `CRAOFB`). Pixels the hardware treats as transparent are drawn in dark blue-grey (`#283850`) so they can be told from black; `mark_transparent` false turns this off.

Limits:

- Images are at most 4 megapixels. `scale` draws each pixel 2x2 up to 8x8; the default is 2 for tiles up to 32 pixels wide.
- The layer image shows the layer alone as it is on screen, worked out per pixel as Mednafen's VDP2 renderer does: scroll (with its fraction), zoom, the line scroll table (X, Y and line zoom, every 1 to 8 lines, both fields in interlace) and vertical cell scroll. It does not apply windows (so letterbox borders are not drawn), mosaic, colour calculation (blended or faded layers show their full colours) or colour offset. When `x`, `y`, `columns` or `rows` pick a window of the map, the image is that window instead, whole characters as stored. A bitmap layer's `x`, `y`, `width` and `height` show the bitmap itself.
- Vertical cell scroll follows the VRAM access slots in the cycle pattern registers, but not the renderer's one-column delays, so in rare set-ups a column's Y may be one column off.
- RBG0, the rotation layer, is described but its map is not decoded.
- The sprite sheet shows each pattern as stored, not flipped, scaled or distorted. Gouraud shading and colour calculation are named in the list but not drawn.
- The VDP1 table in VRAM is the one the VDP1 reads for its next frame, and games often rebuild it every frame, so pause first. The walk follows jumps, calls and returns as the VDP1 does, and reports a table that loops forever.
- The VDP2 settings are the register values last written, which some games change during a frame.

## Saturn notes

- **Memory spaces.** The default space, `physical` (also `cpu`), is the SH-2 bus: BIOS at 0x00000000, backup RAM at 0x00180000, low work RAM at 0x00200000, sound RAM at 0x05A00000, VDP1 VRAM at 0x05C00000, VDP2 VRAM at 0x05E00000, VDP2 color RAM at 0x05F00000, high work RAM at 0x06000000, and cartridge memory. The top bits are ignored, so 0x26004000 reads the same as 0x06004000. Registers and unmapped areas read as 0; reading never has side effects. The other spaces (`workramh`, `vdp2vram`, and so on) start at offset 0; search results give CPU addresses as well.
- **Writes** to VDP1 and VDP2 VRAM and sound RAM go through the same paths as the debugger's memory editor, so the VDP2 renderer sees them. Writes to work RAM keep the CPU caches up to date. VDP2 color RAM is read-only here.
- **Text** is read and written as CP932, Microsoft's superset of Shift-JIS, which most Japanese games use. In `read_memory` with `format: "text"`, bytes that do not decode are shown as `{XX}`.
- **Cache mirror.** Games use both 0x06xxxxxx (cached) and 0x26xxxxxx (cache-through) for high work RAM. Breakpoints and `run_to` cover both unless `mirror` is false.
- **Two CPUs.** Breakpoints are checked, and stepping happens, only on the SH-2 the debugger follows (the master unless changed). Most game logic, including text handling, runs on the master.
- **DMA is not seen** by read and write breakpoints or the access log: only accesses by CPU instructions are. Data that arrives from the CD block by DMA does not trigger them; the CD and DMA event log shows it.
- **VDP2 registers** can be read as the space `vdp2regs` (0x200 bytes, CPU address 0x05F80000), for example with `read_memory`. They are the values last written: the read-only registers (TVSTAT, the H and V counters) give what was written to them, not their live values. The `physical` space still reads registers as 0.
- **Breakpoints in the overlay.** When a breakpoint set by the assistant or by you is hit, the debugger overlay opens, as it does upstream. A `run_to` or `step_over` target does not open it.

## How it works

- The server's own threads read requests, one HTTP request per connection, and answer `initialize`, `tools/list` and `ping` themselves. Each `tools/call` is queued for the game thread.
- The game thread runs queued calls in `MDFND_Update()`: once per frame while the game runs, and every 10 ms or so while the CPU is stopped in the debugger.
- Pausing and stepping use the debugger's stepping mode. Calls that wait for the CPU (`pause`, `step`, `run_to`, `run_frames`, `wait_for_break`) are completed when the debugger stops (`MCP_GT_OnStop()`) or a frame ends.
- The debugger is called once per CPU step, and on some steps a stalled CPU executes nothing. `step` counts only steps where the pipeline moved.
- On the Saturn, the PC the debugger reports is only kept up to date while the CPU runs its debug loop, which starts at a frame boundary. So `pause` runs two more instructions before it reports, and the PC it shows is current. The overlay's own pause (Alt+D, then S) does not do this, and can show an old PC on its first stop.
- Leaving a stop (`resume`, `run_to`, `run_frames`) first steps until the CPU has moved off the stopped instruction, so a breakpoint there does not stop it again at once.

Source: `src/drivers/mcp.cpp` (server and tools), `src/drivers/mcp_json.cpp` (JSON), hooks in `src/drivers/main.cpp` (game loading through `MCP_MT_TakeGameRequest()` in `main()`'s game loop, fast-forward in `GameLoop()` and `UpdateSoundSync()`) and `src/drivers/debugger.cpp`, the speed multiplier in `src/drivers/input.cpp` (`Input_MCP_SetSpeed()`), injected buttons in `src/drivers/input.cpp` (`Input_MCP_*`), the event and access log interface in `src/debug.h` (`SetEventLog`, `SetAccessLog`), the Saturn bus view, access log and SH-2 DMA log in `src/ss/debug.inc`, CD events in `src/ss/cdb.cpp`, SCU DMA events in `src/ss/scu.inc`, and `VDP2::PeekCRAM()` and `VDP2::PeekReg()` (the `vdp2regs` space) in `src/ss/vdp2.cpp`. The graphics tools are in `mcp.cpp` too; they read VRAM, colour RAM and the VDP2 registers through the debugger's memory spaces and decode them as Mednafen's VDP1 and VDP2 code does.

## Testing

Tested on 2026-12-16 on Windows 11 (MSYS2 MINGW64, GCC 16.2.0) with Zen Nihon Pro Wres featuring Virtua (Japan) (Rev A), by calling the server with curl:

- The MCP handshake (`initialize`, `notifications/initialized`, `tools/list`) works.
- Every tool was called. `pause` from a fresh start reports a valid PC. `step`, `step_over`, `run_to` and `run_frames` stop where expected.
- A PC breakpoint, a read breakpoint (`mov.b @(19,gbr),r0` with GBR 0x060FFC00, breakpoint at 0x060FFC13) and a write breakpoint (a `mov.l r9,@-r15` push) all stopped on the right instruction. With breakpoints at two points of a loop, repeated `resume` stopped at each in turn.
- Shift-JIS text written with `write_memory` reads back the same and is found by `search_memory`. A slot save, register change and slot load restored the register.
- Screenshots match the game: 704x480 with the software renderer, 1408x960 with `ss.vdp1.renderer opengl` at scale 2.
- Requests with a foreign `Host` or `Origin` get 403, GET gets 405, and malformed JSON gets a JSON-RPC parse error.
- Closing the window while a `wait_for_break` was waiting: the request got "The game was closed." and Mednafen exited normally in under a second.
- Controller input, headless and windowed: Start on the title screen opened the mode menu; a sequence of down, wait, down, wait moved the menu two places; `hold_buttons` and `release_buttons` updated the held list as asked (how a game reacts to a held button was not checked); `press_buttons` while running left the game running; a breakpoint hit during a 600-frame press stopped it and released the button; an unknown button name gets an error listing the pad's buttons.
- CD event log, from power-on to the title screen: the BIOS loading the boot sectors and `/A.BIN`, then the game reading its 50-sector root directory and loading `TIT.BIN`, `SDDRVS.TSK`, `SND_SYS.BIN`, `ASC1_SCR.BIN`, `TIT_SCR1.BIN`, `TIT_SCR3.BIN` and `TIT_TEX.BIN`, each as one Play line and one merged transfer line with the byte count and the reading CPU's fetch PC. This game reads the CD with an SH-2 copy loop, so the attribution to an SCU or SH-2 DMA reader was not exercised.
- DMA event log: SCU DMA uploads to VDP1 VRAM each frame, and an SH-2 master DMA channel 1 upload to the VDP2 registers.
- Access log: on the title screen's V-blank flag (0x060FFC13), the busy-wait loop's 2.1 million reads collapsed into one summary line, with the two instructions that write the flag and their values. On the CD data register during loading, it found the copy instructions: `mov.l @r6,r1` at 0x06010102 (the CD log's fetch PC was 0x06010106) and the BIOS's at 0x00002F04. Two 480-frame runs with the access log on finished within the tools' time limits.
- `dump_memory` of `workramh` matched `read_memory` byte for byte; `load_memory` into work RAM read back, and into BIOS ROM reported that 16 bytes didn't take; a relative path and a CPU-bus dump without a length were refused.

Graphics tools, tested on 2026-12-16 with the same game (headless, title screen and mode menu):

- `vdp2_layers` decoded the title screen's settings: NBG0 4bpp with 1-word pattern names and supplement bits, NBG1 RGB 32768 colours with 2-word pattern names, both with 16x16 characters, 704x448 interlaced. NBG1's image matched the screenshot except for "PRESS START BUTTON". NBG0's map had three rows of non-blank characters but its image was empty; a VRAM dump showed those characters are all zero.
- `vdp1_sprites` found "PRESS START BUTTON" as one scaled sprite, 320x32 in 8bpp, after the clip and local-coordinate commands. Its sheet matched the screenshot's colours (sprite type 13, colour RAM offset 0x500). On the mode menu, its three items were three such sprites. The region filter kept only the sprite in the area given.
- `view_tiles` with `layer` nbg1 at the copyright line's characters (found in the map grid, given as a CPU address) drew "© SEGA EN". The game's 24x24 font (ZI.FNT, 72 bytes a glyph, loaded into low work RAM with `load_memory`) drew as hiragana with `layout` linear, `format` 1bpp and `tile_width` 24.
- Errors: an image over 4 megapixels, an unknown format, `char_size` with linear layout, an address past the space, and `layer` with another space are refused with a message.

More games, tested the same day (headless):

- Farland Story - Habou no Mai (Japan). The title screen's 8bpp cell layers (one scrolled 16 lines) and its five sprites, one a 4bpp colour-bank sprite, matched the screenshot. The main menu's kanji text was in neither the sprites (only a 16x16 cursor pattern, stretched) nor a cell layer: `vdp2_layers` showed it drawn into NBG0, an 8bpp 512x256 bitmap, so the game draws text with the CPU. Its font was then found in low work RAM: a scan of a `dump_memory` file for blocks that look like 16x16 1bpp glyphs gave candidates, and `view_tiles` (`format` 1bpp, `layout` linear, then 16-pixel-wide strips with `tile_height` 320 to see the period) showed a 16x16 1bpp font at 0x002968B0, 32 bytes a glyph, ASCII and symbols, then kanji in the order the script uses them (国近隣諸併呑帝…), not JIS order.
- Sonic R (USA, Brazil). The title screen's VDP1 table had 339 commands linked by jumps (a depth-sorted list), almost all distorted sprites with 4bpp lookup tables and gouraud shading, and a polygon; the walk followed all of them to the end marker. The sheet's lookup-table colours matched the 3D logo. NBG0 (RGB 32768 colours, 16x16 characters) and NBG3 (4bpp, 8x8 characters) matched the screenshot; NBG3's map showed "PRESS START BUTTON" as a 14x4 block of characters 0x201-0x238, and `view_tiles` with `layer` nbg3 rebuilt the picture from them (palette 14 x 16 + colour RAM offset 0x100 = colour 0x1E0).
- Sega Touring Car Championship (USA). On the memory prompt (704x448, double-density interlace) the text was a picture in NBG1, 8bpp, scrolled 16 lines, which matched. On the clock check, the date digits were tiles in NBG1 (4bpp, 2-word pattern names, a palette per character: YES yellow, NO brown); the map showed each digit as 3x5 characters (0 = 0x003-0x011, 2 = 0x01D-0x02B), and `view_tiles` with 3 columns rebuilt a 2. All of NBG1's opaque pixels matched the screenshot.
- Burning Rangers (USA). The intro video is NBG0, a 512x256 bitmap in RGB 16M colours (32 bits a pixel), shown through a line scroll table (X and Y every line) and vertical cell scroll (the table adds 4/256 of a line per 8-pixel column). Before the screen view existed, the image was scrambled stripes; with it, the picture area matched the emulator's screenshot pixel for pixel (mean difference 0.00 over 304x180 pixels). Without vertical cell scroll, 45 rows were one line off; this is how its effect was found.
- After the screen view was added, layer images of the same Sonic R and Farland screens were identical to the earlier ones (which drew whole characters; these screens have no fine scroll).

Not tried: VDP1 RGB sprites (none of the five games used them), polylines and lines, 2048-colour layers, RGB888 colour RAM, RBG0, and comparing a whole screen when a layer uses colour calculation (Sonic R's "PRESS START BUTTON" is blended with the background, so only its shape matched the screenshot).

On Linux, the changed and new files compile with GCC 15.2 (WSL2, Ubuntu); the Linux build has not been linked or run with the server.

Not yet tried with Claude Code itself, only with curl.

Loading games and fast-forward, tested on 2026-12-17 with the same game, windowed, using a Python MCP client:

- Started as `mednafen -mcp.enable 1` with no game: `get_status` said no game was loaded, `run_frames` and `screenshot` returned an error, and `close_game` said no game was loaded.
- `load_game` with a missing file returned "Error opening CD: ... No such file or directory" with no popup, and Mednafen kept waiting. `load_game` with the `.cue` started the game (frame 1, normal speed) in under 0.1 s.
- 300 frames with `run_frames` took 5.04 s at normal speed, 2.56 s at `speed` 2, and 0.80 s at `"max"` (about 6x real time). A `screenshot` after 1200 frames at `"max"` showed the current intro frame. `speed` 99 was refused.
- `load_game` while paused at `"max"` restarted the game at frame 1 with normal speed. `close_game` then `load_game` with `system` `ss` started it again, and `run_frames` and `screenshot` worked.
- After `close_game`, closing the window (which still showed the game) exited Mednafen with exit code 0.
- Regressions: with the server off and no game, Mednafen still exits with "No game filename specified!"; with it on, a missing game on the command line still makes it exit.

## Possible next steps

- The rotation layer's map, and windows and colour calculation in the layer image.
- A view of the VDP1 framebuffer.
- Hardware reference notes served as MCP resources.
- A breakpoint on the slave SH-2 without switching the followed CPU.
