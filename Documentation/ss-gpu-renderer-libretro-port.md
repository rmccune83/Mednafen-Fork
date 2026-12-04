# Saturn GPU renderer: libretro port handoff

Status and working notes for porting the GPU VDP1 renderer, enlarged output and deinterlacing from this fork to the libretro core in `C:\Code\beetle-saturn-libretro`, for use in Batocera. Read this first when picking the work up in a new session; it says where things are, how to build and test, and what comes next.

Related documents (all in `Documentation/` of this fork):

- `ss-gpu-renderer-analysis.md`: design of the renderer (M0 to M4).
- `ss-gpu-renderer-log.md`: milestone log. Entry **L1** has the details and results of the first port step; M3/M4 and the later sections describe the VDP2 and deinterlacer work that still has to be ported.

Keep this file current: update "Current state" and "Next steps" whenever a step is done, and add an L-entry to the milestone log for each step (user's standing request: log findings after every milestone).

## Goal and decisions

- Port the fork's features (GPU VDP1 renderer, upscaling through VDP2, gap filling, triangles, mesh blend, per-sub-row and adaptive deinterlacing) to `beetle-saturn-libretro`, to run in **Batocera v44 on x86_64 PCs** (desktop OpenGL 3.3; no GLES/ARM work).
- **Upstream quality**: follow that tree's `AGENTS.md` strictly. In short: new files are C89 that MSVC compiles (`/* */` comments, declarations at the top of blocks); no mutexes, no sleeps, no wall-clock polling (threads hand over through `retro_atomic`, SPSC rings and eventcounts); nothing allocated during play; every change ships with a test; built on Linux and cross-compiled with MinGW-w64; files in `libretro-common/` are never edited.
- **Separate core**: the GPU build is "Beetle Saturn HW", `mednafen_saturn_hw_libretro`, built with `make HAVE_VDP1_HWR=1`. It installs beside the stock "Beetle Saturn". The default build (no flag) is the stock core without any renderer code.
- **GL context**: the core makes its own offscreen OpenGL 3.3 core context (WGL on a hidden window on Windows, EGL surfaceless/device/default on Linux), loaded at run time. Not libretro's HW render interface: the GPU only draws offscreen, the result is read back and mixed by the CPU VDP2 renderer, and the frame goes to the frontend as a normal software frame.
- **Dev loop**: Windows (MSYS2 MinGW64 build, RetroArch at `C:\RetroArch-Win64`) first; Linux builds in WSL2 Ubuntu (user was installing it on 2026-12-03; check `wsl -l -v`).

## Where things are

| What | Where |
|---|---|
| This fork (standalone Mednafen with the renderer) | `C:\Code\Mednafen-Fork`, branch `main`. Unmodified base: commit `5496284`. Renderer: `src/ss/vdp1_hwr.cpp`. |
| libretro core | `C:\Code\beetle-saturn-libretro`, branch `master`. Base: `7126d65` (upstream). First port step committed by the user as `6cd3e9d` ("Saturn vdp1 renderer ported"). |
| Uncommitted in the libretro tree (as of 2026-12-03) | The "Beetle Saturn HW" rename: `Makefile`, `libretro.c`, `tools/vdp1_hwr_test.sh`, new `mednafen_saturn_hw_libretro.info`. Commit them with the user's approval. |
| Games | `C:\roms\saturn`: Sonic R (USA), Burning Rangers (USA), Choro Q Park (Japan), Zen Nihon Pro Wres featuring Virtua (Japan). |
| BIOS | `C:\RetroArch-Win64\system` (`sega_101.bin`, `mpr-17933.bin`), also `firmware/` in this fork. |
| RetroArch | `C:\RetroArch-Win64`. Beetle Saturn HW installed: `cores\mednafen_saturn_hw_libretro.dll`, `info\mednafen_saturn_hw_libretro.info`. |
| GPU of this machine | AMD Radeon RX 9070 XT (the fork's earlier work was on an Intel UHD laptop). |

### Files of the port in the libretro tree

| File | Role |
|---|---|
| `mednafen/ss/vdp1_hwr.c`, `.h` | The renderer, C89 translation of the fork's `vdp1_hwr.cpp`. API `VDP1_HWR_*`; stubs as macros when `HAVE_VDP1_HWR` is off. |
| `mednafen/ss/vdp1_glctx.c`, `.h` | Offscreen GL context (WGL / EGL), libraries loaded with `LoadLibrary`/`dlopen`. |
| `mednafen/ss/shaders/*.glsl` | The six shaders, unchanged from the fork. |
| `mednafen/ss/vdp1_hwr_shaders.h` | Generated from the `.glsl` files by `python tools/gen_vdp1_hwr_shaders.py` (one string literal per line); committed. Regenerate after editing a shader. |
| `mednafen/ss/vdp1.c` | The hooks, as in the fork's `vdp1.cpp`. |
| `mednafen/ss/ss.c` | `VDP1_HWR_Init`/`Kill`; improved mesh forced off while the renderer is active. |
| `libretro.c`, `libretro_core_options.h`, `libretro_settings.c/.h` | Option `beetle_saturn_vdp1_renderer` (`software`/`opengl`), read at load. Settings `setting_vdp1_scale` (fixed at 1 for now), `_fill_gaps`, `_triangles`, `_mesh_blend` exist without options. |
| `Makefile`, `Makefile.common` | `HAVE_VDP1_HWR` (default 0): adds the sources and `-DHAVE_VDP1_HWR`, renames the target to `mednafen_saturn_hw`, `-ldl` on Linux. |
| `tools/vdp1_hwr_test.sh` | The test (see below). |
| `tools/headless_runner.c` | The tree's minimal frontend. Added for the port: on Windows it pins the core's `time()` imports, so runs are reproducible (the SMPC RTC reads the host clock). |

### How the translation differs from the fork (summary; details in log entry L1)

- Pass buffers: a ring of 32 slots of 1 MiB allocated at load, acquire/release cursors, eventcounts. A pass that outgrows a slot continues in the next; a GPU primitive still being drawn moves with its trailing `OP_VRAM_AT`/`OP_EOS_AT` records (`HandOver()`). At scale 1 a pass the render thread has no room for is dropped; above 1 the emulation thread waits.
- No timed waits anywhere (the fork had 2 s and 1 s deadlines).
- The render thread prints the statistics; emulation-side counters travel in the `OP_END` record.
- Left out: debug dumps (`MDFN_SS_VDP1_HWR_DUMP`, `HWR_DumpRequest`) and the emulation-side `MDFN_SS_PERF` hook timing. Kept: `MDFN_SS_VDP1_HWR_FORCEMODES`.
- `VDP1_HWR_DisplaySeq()` / `VDP1_HWR_DisplayRows()` (the enlarged output for VDP2) are implemented but nothing calls them yet.

## Current state (2026-12-03)

**L1 done**: the renderer runs at 1x (comparison only) in Beetle Saturn HW on Windows. Zero mismatched pixels against the software VDP1 in all four games (10,000 frames of attract mode each) and in the BIOS, also with all write modes forced. Savestates and frames identical to the unmodified core, and between `software` and `opengl`. Nothing visible changes yet.

Not done: Linux build (EGL path never run), RetroArch run by hand (only the headless runner), enlarged output, deinterlacing, Batocera.

## Building

The Bash tool in Claude Code is Git Bash, which has no compiler, `strings` or `nm`. Build through MSYS2 MinGW64:

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && make platform=win HAVE_VDP1_HWR=1 -j16"
```

- Output: `mednafen_saturn_hw_libretro.dll` in the repository root. Without the flag: `mednafen_saturn_libretro.dll`, the stock core.
- **Run `make platform=win clean` when switching between the two builds**: objects are built in the source tree and make doesn't notice the flag changed.
- A clean build takes about 2 to 3 minutes. The one warning (`sh7095_jit_x86.c:2250`, `-Wparentheses`) is upstream's.
- Strict check for new C files: `gcc -std=c89 -pedantic -fsyntax-only -DHAVE_VDP1_HWR -DWANT_THREADING -DHAVE_THREADS -I. -I./mednafen -I./mednafen/include -I./libretro-common/include -D__LIBRETRO__ file.c` (only `long long` warnings are acceptable; the tree uses it throughout).
- Install for RetroArch: copy the DLL to `C:\RetroArch-Win64\cores\` and `mednafen_saturn_hw_libretro.info` to `C:\RetroArch-Win64\info\`. RetroArch must not be running (the DLL is locked).

Linux (WSL2, not done yet): `make HAVE_VDP1_HWR=1 -j$(nproc)` gives `mednafen_saturn_hw_libretro.so`; `AGENTS.md` also wants the MinGW-w64 cross-build (`make platform=win CC=x86_64-w64-mingw32-gcc ...`) and the tree's own tests (`python3 tools/check_lockfree.py`, `sh tools/mapped_readahead_test.sh`, `sh tools/save_writer_test.sh`). For Batocera, build against an old enough glibc (Ubuntu 22.04 or older is a safe start) or in Batocera's own buildroot; not researched yet.

## Testing

### The test script (needs no game)

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && VDP1_HWR_SYSDIR=/c/RetroArch-Win64/system CC=gcc sh tools/vdp1_hwr_test.sh 3000"
```

It generates an audio CD (the BIOS intro and CD player), and checks: (1) savestate and frame hashes identical with `software` and `opengl`; (2) zero mismatched pixels at 1x; (3) the same with every write mode forced. Exit 0 = pass, 77 = no OpenGL. Takes about 30 s. When the enlarged output exists, extend it (for example: frame hashes at scale 2+ stable between runs, and identical to software where nothing is drawn by the GPU).

### Games with the headless runner

```sh
# Build the runner (rebuild it in a new session; it is not kept in the repository):
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro/tools && gcc -O2 -I../libretro-common/include headless_runner.c -o /c/Users/Ryan/AppData/Local/Temp/runner.exe"
# Run a game with the renderer, 10,000 frames, statistics in the log:
RUNNER_SYSDIR="C:/RetroArch-Win64/system" RUNNER_VERBOSE=1 /c/Users/Ryan/AppData/Local/Temp/runner.exe \
  "C:/Code/beetle-saturn-libretro/mednafen_saturn_hw_libretro.dll" \
  "C:/roms/saturn/Sonic R/Sonic R (USA, Brazil).cue" 10000 beetle_saturn_vdp1_renderer=opengl
```

- Pass the core as an absolute Windows path (`LoadLibrary` failed on `./...`).
- Read `[VDP1-HWR] passes compared=... mismatched pixels=...` (last such line = whole run) and the per-category lines after it.
- Identity: `RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1`, no `RUNNER_VERBOSE` (the core's log lines interleave with hash lines). Keep only lines matching `^frame +[0-9]+ (state [0-9a-f]+|[0-9]+x[0-9]+ ([0-9a-f]{16}|dupe))$` and diff two runs.
- No input is pressed, so only BIOS, title and attract mode run. `RUNNER_PRESS=N:B` holds one button for 10 frames; for real play, use RetroArch.
- The other options of the runner are documented at the top of `tools/headless_runner.c`.

### Against the unmodified core

Build upstream `7126d65` in a separate worktree (don't disturb the user's tree), then compare hashes with the HW core in `software` mode:

```sh
cd /c/Code/beetle-saturn-libretro && git worktree add --detach C:/Code/orig-core 7126d65
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/orig-core && make platform=win -j16"
# ... copy C:/Code/orig-core/mednafen_saturn_libretro.dll somewhere, then:
git worktree remove --force C:/Code/orig-core
```

### In RetroArch

Load a game with Beetle Saturn HW, Quick Menu > Core Options > Video > VDP1 Renderer: OpenGL, close and reload the game. With Settings > Logging > Logging Verbosity on, `[VDP1-HWR]` lines appear every 600 passes. Core options are stored under `C:\RetroArch-Win64\config\Beetle Saturn HW\`.

## Environment notes

- Shell: PowerShell is the primary shell; the Bash tool is Git Bash. Python is `python` (3.12); there is no `python3`. `strings`, `nm`, `objdump`, `gcc` only inside MSYS2 (`/c/msys64/mingw64/bin/...`).
- Editing: shell heredocs with Python that contain backslashes (`\n`, Makefile line continuations) went wrong twice; the Edit tool is reliable.
- Session scratch files don't survive; keep anything needed (runner, reference DLLs) under `C:\Code` or regenerate them as above.
- The fork's `Documentation/ss-gpu-renderer-log.md` uses CRLF line endings; keep them.
- The fork repo has the Saturn BIOS images committed under `firmware/` (flagged to the user; matters if it is ever pushed publicly).

## Next steps

In order. Each one gets an L-entry in the milestone log.

### 1. Linux build in WSL2 (L2)

- Build with `HAVE_VDP1_HWR=1`; run `tools/vdp1_hwr_test.sh` (it uses `faketime.so` on Linux). First run of the EGL code in `vdp1_glctx.c`: surfaceless platform on Mesa, device platform on NVIDIA. WSL2's GPU passthrough (Mesa d3d12) should offer GL 3.3; if not, test on real Linux.
- MinGW cross-build from Linux, and the tree's own tests, per `AGENTS.md`.
- Fallback check: with no libEGL (or `HAVE_VDP1_HWR=1` and a broken driver), the core must log "unavailable" and run in software.

### 2. Enlarged output through VDP2 (L3): the big one

What the fork changed (diff against `5496284`; described in the log under "M3 and M4, first version" and "Fixes after first use at 4x"):

- `src/ss/vdp2_render.cpp` (+589 lines): `OutScale`; the output surface enlarged in `VDP2REND_SetGetVideoParams`; in `DrawLine`, a line is drawn as before into a temporary row, and where `VDP1_HWR_DisplayRows()` has enlarged sprite rows, each of the N output rows rebuilds the sprite line buffer from them (`T_DrawSpriteData`, hi-res variant for 704-wide modes), applies the window (`ApplyWinWide`) and mixes; a pixel whose enlarged word equals the 1x word is copied from the 1x result, the rest are gathered, mixed in one go and put back, with result reuse across rows; mesh-marked pixels (bitmap after each row) are mixed twice and averaged (`mesh_blend`). Gradation and the 31 kHz exclusive-monitor modes stay at 1x. Also sets `InterlaceLineRows`, and the `MDFN_SS_PERF` / `MDFN_SS_VDP2_SPLIT` aids.
- `src/ss/vdp2.cpp`, `.h`, `vdp2_render.h`: records `VDP1::HWR_DisplaySeq()` with each line's data (`VDP2Rend_LIB`) for the render thread; passes the output scale on.
- `src/ss/ss.cpp`: output scale = `ss.vdp1.scale` when the renderer is `opengl`, else 1.

What is different in the libretro tree (check before designing):

- `mednafen/ss/vdp2_render.c` is a restructured C version, about 5,800 lines against the fork base's 3,600. It has the MPEG card layer (`EXBG`), a progressive deinterlace mode using `AltFB`, the improved-mesh overlay (`ApplyMeshOverlay`, reads `MeshFB`), and its own command queue (`WWQ`/`ConsumeCommand`, SPSC with eventcounts). Map each fork hunk onto it by hand.
- `VDP1_GetLine()` takes extra buffers here (`mesh_buf`, `alt_buf`, `alt_mesh_buf`, `alt_valid`).
- Output geometry: `libretro.c` defines `MEDNAFEN_CORE_GEOMETRY_MAX_W/H` as 704 x 576 and `FB_WIDTH` from it; at scale N the maximum is 704N x 576N (2816 x 2304 at 4x), reported at `retro_get_system_av_info` and with `SET_GEOMETRY`. The surface must be allocated at load for the chosen scale, not per frame.
- Frame lend path: `libretro.c` lends the frontend's buffer (`GET_CURRENT_SOFTWARE_FRAMEBUFFER`) to the renderer when it can; it must stay correct with the larger surface (the runner's `RUNNER_LEND=1` checks it).
- Light gun crosshair and anything else drawing in original coordinates into the surface need scaling (open item in the fork too).
- Add the options then: `beetle_saturn_vdp1_scale` (1 to 8, restart required), `_fill_gaps`, `_triangles` (default on), `_mesh_blend`. Settings variables already exist.
- The improved-mesh option is forced off with the renderer active; with scale above 1, `mesh_blend` is its replacement.

### 3. Deinterlacing (L4)

- Fork: `EmulateSpecStruct::InterlaceLineRows` (`src/git.h`) and per-sub-row deinterlacing in `MDFNI_Emulate` (`src/mednafen.cpp`): at scale N each field line is N rows, so each sub-row r is deinterlaced through a view starting at row r with N times the pitch, with one deinterlacer instance per sub-row. Plus a new adaptive deinterlacer (`src/video/Deinterlacer_Adaptive.cpp/.h`, commit `ef356d1`).
- libretro: deinterlacing is in `libretro.c` with the C `Deinterlacer_*` API (`mednafen/video/Deinterlacer.c`), option `beetle_saturn_deinterlacer` (weave, bob, bob_offset, fastmad, off, progressive). Add the sub-row handling there, and port the adaptive deinterlacer to C as a new type.

### 4. Batocera (L5)

- Not researched yet: how Batocera v44 lets a user add a libretro core and its `.info` (it ships the stock `mednafen_saturn`), whether its RetroArch is built with the needed EGL (it runs on Wayland/KMS; the surfaceless platform needs only a render node), and the glibc it ships. Find out before building for it.

## Open questions

- Performance at 4x in the libretro core is unknown; in the fork, Zen Nihon Pro Wres (704 x 480 interlaced) was limited by the VDP2 thread at scale 3 and 4.
- Whether to keep `MDFN_SS_VDP1_HWR_FORCEMODES` (getenv in a libretro core) for upstream, or move it to a test-only build flag.
