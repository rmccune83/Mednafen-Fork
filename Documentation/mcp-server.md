# MCP debug server

Mednafen can run a [Model Context Protocol](https://modelcontextprotocol.io/) server so an AI assistant, such as Claude Code, can use the debugger while a game runs. It was written for translating and reverse engineering Saturn games: finding text in memory, catching the code that reads it, and checking the result on screen.

The server works through Mednafen's own debugger, so it needs a build with the debugger (the default; `--enable-debugger`). The tools are generic and use each system's debugger interface. Only the Saturn has been tested.

## Setup

1. Start Mednafen with the server on:

   ```
   mednafen -mcp.enable 1 "game.cue"
   ```

   The console (`stdout.txt` on Windows) shows `MCP server listening on http://127.0.0.1:8765/mcp`. Settings given on the command line are saved, so `-mcp.enable 1` is needed only once; set it back to 0 to turn the server off.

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
| `get_status` | System, game, frame number, running or stopped (when stopped: PC, the next instructions, CPU registers), and the breakpoints. |
| `pause` | Stops the CPU and enters the debugger's stepping mode. Picture and sound stop while paused. |
| `resume` | Lets the game run. |
| `step` | Executes 1 to 1,000,000 instructions on the followed CPU. Stops early at a breakpoint. |
| `step_over` | As `step`, but runs a `bsr`, `bsrf` or `jsr` call to completion (stops after the delay slot). |
| `run_to` | Runs until an address is reached (a one-shot breakpoint), then stops. |
| `wait_for_break` | Waits until the CPU stops at a breakpoint or a `run_to` target. |
| `run_frames` | Runs a number of frames, then pauses. |
| `set_active_cpu` | Saturn: chooses the master or slave SH-2. Stepping, breakpoints, pause, registers and disassembly all use that CPU. |
| `reset` | Reset, or power cycle with `hard`. |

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
| `screenshot` | The emulated picture as a PNG, without the overlay. `downscale` shrinks it by averaging. |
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

## Saturn notes

- **Memory spaces.** The default space, `physical` (also `cpu`), is the SH-2 bus: BIOS at 0x00000000, backup RAM at 0x00180000, low work RAM at 0x00200000, sound RAM at 0x05A00000, VDP1 VRAM at 0x05C00000, VDP2 VRAM at 0x05E00000, VDP2 color RAM at 0x05F00000, high work RAM at 0x06000000, and cartridge memory. The top bits are ignored, so 0x26004000 reads the same as 0x06004000. Registers and unmapped areas read as 0; reading never has side effects. The other spaces (`workramh`, `vdp2vram`, and so on) start at offset 0; search results give CPU addresses as well.
- **Writes** to VDP1 and VDP2 VRAM and sound RAM go through the same paths as the debugger's memory editor, so the VDP2 renderer sees them. Writes to work RAM keep the CPU caches up to date. VDP2 color RAM is read-only here.
- **Text** is read and written as CP932, Microsoft's superset of Shift-JIS, which most Japanese games use. In `read_memory` with `format: "text"`, bytes that do not decode are shown as `{XX}`.
- **Cache mirror.** Games use both 0x06xxxxxx (cached) and 0x26xxxxxx (cache-through) for high work RAM. Breakpoints and `run_to` cover both unless `mirror` is false.
- **Two CPUs.** Breakpoints are checked, and stepping happens, only on the SH-2 the debugger follows (the master unless changed). Most game logic, including text handling, runs on the master.
- **DMA is not seen** by read and write breakpoints: only accesses by the followed CPU's instructions are. Data that arrives from the CD block or by SCU DMA does not trigger them.
- **Breakpoints in the overlay.** When a breakpoint set by the assistant or by you is hit, the debugger overlay opens, as it does upstream. A `run_to` or `step_over` target does not open it.

## How it works

- The server's own threads read requests, one HTTP request per connection, and answer `initialize`, `tools/list` and `ping` themselves. Each `tools/call` is queued for the game thread.
- The game thread runs queued calls in `MDFND_Update()`: once per frame while the game runs, and every 10 ms or so while the CPU is stopped in the debugger.
- Pausing and stepping use the debugger's stepping mode. Calls that wait for the CPU (`pause`, `step`, `run_to`, `run_frames`, `wait_for_break`) are completed when the debugger stops (`MCP_GT_OnStop()`) or a frame ends.
- The debugger is called once per CPU step, and on some steps a stalled CPU executes nothing. `step` counts only steps where the pipeline moved.
- On the Saturn, the PC the debugger reports is only kept up to date while the CPU runs its debug loop, which starts at a frame boundary. So `pause` runs two more instructions before it reports, and the PC it shows is current. The overlay's own pause (Alt+D, then S) does not do this, and can show an old PC on its first stop.
- Leaving a stop (`resume`, `run_to`, `run_frames`) first steps until the CPU has moved off the stopped instruction, so a breakpoint there does not stop it again at once.

Source: `src/drivers/mcp.cpp` (server and tools), `src/drivers/mcp_json.cpp` (JSON), hooks in `src/drivers/main.cpp` and `src/drivers/debugger.cpp`, injected buttons in `src/drivers/input.cpp` (`Input_MCP_*`), the Saturn bus view in `src/ss/debug.inc`, and `VDP2::PeekCRAM()` in `src/ss/vdp2.cpp`.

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

On Linux, the changed and new files compile with GCC 15.2 (WSL2, Ubuntu); the Linux build has not been linked or run with the server.

Not yet tried with Claude Code itself, only with curl.

## Possible next steps

- Translation tools: a log of CD sector reads (which file and sector went to which address), VDP2 tile and VDP1 sprite dumps as images (for fonts), breakpoints that log instead of stopping.
- Hardware reference notes served as MCP resources.
- A breakpoint on the slave SH-2 without switching the followed CPU.
