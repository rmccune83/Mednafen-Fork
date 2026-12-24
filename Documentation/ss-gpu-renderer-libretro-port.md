# Saturn GPU renderer: libretro port handoff

Status and working notes for porting the GPU VDP1 renderer, enlarged output and deinterlacing from this fork to the libretro core in `C:\Code\beetle-saturn-libretro`, for use in Batocera. Read this first when picking the work up in a new session; it says where things are, how to build and test, and what comes next.

Related documents (all in `Documentation/` of this fork):

- `ss-gpu-renderer-analysis.md`: design of the renderer (M0 to M4).
- `ss-gpu-renderer-log.md`: milestone log. Entries **L1** (renderer at 1x) and **L3** (enlarged output through VDP2) have the details and results of the port so far; M3/M4 and the later sections describe the fork's own work.
- `ss-gpu-renderer-batocera.md`: plan for the Batocera install (step 3 below): findings, the proposed curl install, tests and open decisions. Research only so far.

Keep this file current: update "Current state" and "Next steps" whenever a step is done, and add an L-entry to the milestone log for each step (user's standing request: log findings after every milestone).

## Goal and decisions

- Port the fork's features (GPU VDP1 renderer, upscaling through VDP2, gap filling, triangles, mesh blend, per-sub-row and adaptive deinterlacing) to `beetle-saturn-libretro`, to run in **Batocera v44 on x86_64 PCs** (desktop OpenGL 3.3; no GLES/ARM work).
- **Upstream quality**: follow that tree's `AGENTS.md` strictly. In short: new files are C89 that MSVC compiles (`/* */` comments, declarations at the top of blocks); no mutexes, no sleeps, no wall-clock polling (threads hand over through `retro_atomic`, SPSC rings and eventcounts); nothing allocated during play; every change ships with a test; built on Linux and cross-compiled with MinGW-w64; files in `libretro-common/` are never edited.
- **Separate core**: the GPU build is "Beetle Saturn HW", `mednafen_saturn_hw_libretro`, built with `make HAVE_VDP1_HWR=1`. It installs beside the stock "Beetle Saturn". The default build (no flag) is the stock core without any renderer code.
- **GL context**: the core makes its own offscreen OpenGL 3.3 core context (WGL on a hidden window on Windows, EGL surfaceless/device/default on Linux), loaded at run time. Not libretro's HW render interface: the GPU only draws offscreen, the result is read back and mixed by the CPU VDP2 renderer, and the frame goes to the frontend as a normal software frame.
- **Dev loop**: Windows (MSYS2 MinGW64 build, RetroArch at `C:\RetroArch-Win64`) first; Linux builds in WSL2 Ubuntu 26.04 (installed 2026-12-05; see "Linux (WSL2)" under Building).

## Where things are

| What | Where |
|---|---|
| This fork (standalone Mednafen with the renderer) | `C:\Code\Mednafen-Fork`, branch `main`. Unmodified base: commit `5496284`. Renderer: `src/ss/vdp1_hwr.cpp`. |
| libretro core | `C:\Code\beetle-saturn-libretro`, branch `master`. Base: `7126d65` (upstream). Committed by the user: `6cd3e9d` (L1, "Saturn vdp1 renderer ported"), `26887d5` (the "Beetle Saturn HW" rename), `f1ba5b4` (L3, "Port vdp2, set triangles to off by default"), `45aafcf` (L4, "Port adaptive deinterlacer"). |
| Libretro tree (as of 2026-12-05: HEAD `c787447`, in sync with `origin/master`; uncommitted: the L2 fix in `mednafen/ss/vdp1_glctx.c`, `tools/headless_runner.c`, `tools/vdp1_hwr_test.sh`; the Batocera installer `tools/batocera/`, `.gitattributes`, `.gitignore`) | L4 continued: `libretro.c`, `mednafen/ss/vdp2.c`, `mednafen/ss/vdp2_deinterlace.h`, `mednafen/ss/vdp2_render.c`, `mednafen/video/Deinterlacer.c`, `mednafen/video/Deinterlacer.h`, `tools/deinterlacer_test.c`, `tools/headless_runner.c` (`RUNNER_PRESS` list), `tools/vdp1_hwr_test.sh` (check 8). Nothing outstanding. |
| Games | `C:\roms\saturn`: Sonic R (USA), Burning Rangers (USA), Choro Q Park (Japan), Zen Nihon Pro Wres featuring Virtua (Japan). |
| BIOS | `C:\RetroArch-Win64\system` (`sega_101.bin`, `mpr-17933.bin`), also `firmware/` in this fork. |
| RetroArch | `C:\RetroArch-Win64`. Beetle Saturn HW installed: `cores\mednafen_saturn_hw_libretro.dll`, `info\mednafen_saturn_hw_libretro.info`. |
| GPU of this machine | AMD Radeon RX 9070 XT (the fork's earlier work was on an Intel UHD laptop). |

### Files of the port in the libretro tree

| File | Role |
|---|---|
| `mednafen/ss/vdp1_hwr.c`, `.h` | The renderer, C89 translation of the fork's `vdp1_hwr.cpp`. API `VDP1_HWR_*`; stubs as macros when `HAVE_VDP1_HWR` is off. |
| `mednafen/ss/vdp1_glctx.c`, `.h` | Offscreen GL context (WGL / EGL), libraries loaded with `LoadLibrary`/`dlopen`. EGL: libEGL/libGL stay loaded and the display initialized for the life of the process (no `eglTerminate`, no `dlclose`; L2). |
| `mednafen/ss/shaders/*.glsl` | The six shaders, unchanged from the fork. |
| `mednafen/ss/vdp1_hwr_shaders.h` | Generated from the `.glsl` files by `python tools/gen_vdp1_hwr_shaders.py` (one string literal per line); committed. Regenerate after editing a shader. |
| `mednafen/ss/vdp1.c` | The hooks, as in the fork's `vdp1.cpp`. |
| `mednafen/ss/ss.c` | `VDP1_HWR_Init`/`Kill`; improved mesh forced off while the renderer is active. |
| `mednafen/ss/vdp2_render.c` | Enlarged output (L3): `OutScale`, line buffers 704 x 8 wide under `HAVE_VDP1_HWR`, `DrawLineWide()` (the enlarged mix), `EnlargeLine()`, `MirrorLineScaled()`, row blanking in `EndFrame()`. In double-density interlace, a VDP1 framebuffer line's enlarged rows are spread over the two lines of its pair (row ((L & 1) x N + r) / 2), except under `VDP2_DEINT_BOB` (bob, bob offset); deinterlacing off draws both lines of the pair (L4 continued). All under `#ifdef HAVE_VDP1_HWR` and `OutScale > 1`. |
| `mednafen/ss/vdp2_render.h`, `vdp2.c` | `VDP2Rend_LIB::vdp1_wide_seq`, set per line from `VDP1_HWR_DisplaySeq()`. |
| `mednafen/ss/smpc_iodevice.c` | Light gun crosshair drawn as N x N blocks at scale N. |
| `libretro.c`, `libretro_core_options.h`, `libretro_settings.c/.h` | Options `beetle_saturn_vdp1_renderer` (`software`/`opengl`), `_vdp1_scale` (`1x`..`8x`), `_vdp1_fill_gaps`, `_vdp1_triangles` (off by default, labelled experimental: known faults, user's decision 2026-12-04), `_vdp1_mesh_blend`, all read at load. `out_scale` (from `VDP1_HWR_OutScale()`, so 1 if OpenGL failed): surface, geometry and pushed frame N times larger; `LineWidths`/`DisplayRect` stay in original units. Per-sub-row deinterlacing (`deint_process()`, `deint_sub[7]`); `deint_reserve()` sizes their history (L4); deinterlacer value `adaptive`. No lending of interlaced frames above 1x. |
| `Makefile`, `Makefile.common` | `HAVE_VDP1_HWR` (default 0): adds the sources and `-DHAVE_VDP1_HWR`, renames the target to `mednafen_saturn_hw`, `-ldl` on Linux. |
| `mednafen/video/Deinterlacer.c`, `.h` | L4: `DEINT_ADAPTIVE` (`deint_adaptive()`, C89 translation of the fork's `Deinterlacer_Adaptive`), `Deinterlacer_Reserve()` (history allocated at load / option change only; `Process` allocates nothing), FastMAD on reserved buffers without the one-million-pixel cap. `Deinterlacer_ProcessRows()`: Adaptive at scale N takes a line's N rows together (one motion decision per line, widened by one original pixel, moving pixels interpolated between the neighbouring lines; 1x unchanged). |
| `mednafen/ss/subpix.inc`, `subpix.h` | L7: follows the SH-2s' calculations for sub-pixel corners. Hooks in `sh7095.inc`, `sh7095s_rsu.inc`, `scu.inc` and `ss.c`. The SH-2 JIT is off while it is active. |
| `mednafen/ss/shaders/vdp1_hwr_filter.glsl` | L7: the sprite filter, included in the other shaders by the generator. |
| `mednafen/ss/vdp2_rot_hires.inc` | L7: rotation layers at output resolution, included by `vdp2_render.c`. |
| `tools/vdp1_hwr_test.sh` | The renderer test (see below). |
| `tools/vdp2_rot_test.py` | L7: enlarged rotation layers and VDP2 threads, with random VDP2 setups; needs no BIOS or game. |
| `tools/deinterlacer_test.c`, `.sh` | The deinterlacer test (Adaptive and FastMAD; see below). |
| `tools/batocera/` | The Batocera installer (step 3): `install.sh`, `uninstall.sh`, `saturn-hw-ctl`, `es_overlay.py`, `mednafen_saturn_hw.service`; `make_payload.sh` builds the folder to copy to the box, `install_test.sh` tests it all against a fake Batocera root. See [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md). |
| `tools/headless_runner.c` | The tree's minimal frontend. Added for the port: on Windows it pins the core's `time()` imports, so runs are reproducible (the SMPC RTC reads the host clock); `RUNNER_DUMP` writes only the last frame; `RUNNER_RELOAD=N` loads the game a second time in the same process (L2). |

### How the translation differs from the fork (summary; details in log entry L1)

- Pass buffers: a ring of 32 slots of 1 MiB allocated at load, acquire/release cursors, eventcounts. A pass that outgrows a slot continues in the next; a GPU primitive still being drawn moves with its trailing `OP_VRAM_AT`/`OP_EOS_AT` records (`HandOver()`). At scale 1 a pass the render thread has no room for is dropped; above 1 the emulation thread waits.
- No timed waits anywhere (the fork had 2 s and 1 s deadlines).
- The render thread prints the statistics; emulation-side counters travel in the `OP_END` record.
- Left out: debug dumps (`MDFN_SS_VDP1_HWR_DUMP`, `HWR_DumpRequest`) and the emulation-side `MDFN_SS_PERF` hook timing. Kept: `MDFN_SS_VDP1_HWR_FORCEMODES`.
- VDP2 side (L3): output size follows whether the renderer came up (the fork followed the settings); `DisplayRect`/`LineWidths` stay in original units (the fork scaled them); deinterlacing per sub-row is in `libretro.c` (the fork's was in `MDFNI_Emulate`); no microsecond timing reports.

## Current state (2026-12-23)

**L7 done, not committed (2026-12-23)**: the fork's work of 2026-12-22 is in the libretro tree, on branch `fork-updates` (base `e0a1d64`), taken from the fork's branch `full-cpu-cache` (`cda7b97`): sub-pixel corners, the sprite filter, even enlargement of unzoomed sprites, rotation layers at output resolution, VDP2 rendering threads and the reuse of unchanged pixels. Four new options, see the table below. The full CPU cache setting needed no port: the core has it as `beetle_saturn_cpucache_emumode`. Not tried in RetroArch by hand yet, and check 8 of the renderer test has not been run with it (no interlaced game on this machine now). Details in log entry L7.

| Option | Fork setting | Values |
|---|---|---|
| `beetle_saturn_vdp1_subpixel` | `ss.vdp1.subpixel` | `disabled` (default), `enabled` |
| `beetle_saturn_vdp1_sprite_filter` | `ss.vdp1.sprite_filter` | `disabled` (default), `enabled` |
| `beetle_saturn_vdp2_rotation_hires` | `ss.vdp2.rotation_hires` | `disabled` (default), `enabled` |
| `beetle_saturn_vdp2_threads` | `ss.vdp2.threads` | `1` (default), `auto`, `2` to `8` |

**L1 done**: the renderer runs at 1x (comparison only) in Beetle Saturn HW on Windows. Zero mismatched pixels against the software VDP1 in all four games (10,000 frames of attract mode each) and in the BIOS, also with all write modes forced. Savestates and frames identical to the unmodified core, and between `software` and `opengl`.

**L3 done** (committed, `f1ba5b4`): enlarged output at 2x to 8x through VDP2, with the gap filling, triangles and mesh blend options, interlaced and 704-wide modes, every deinterlacer setting, the lend path. Savestates identical to software; the optimised enlarged mix equals mixing every pixel; stock build identical to upstream. Installed in `C:\RetroArch-Win64` but not yet tried there by hand. Details in log entry L3.

**L4 done** (committed, `45aafcf`): the adaptive deinterlacer as `beetle_saturn_deinterlacer=adaptive` (default still Weave), FastMAD working at every scale, no deinterlacer allocation during play. Unit test `tools/deinterlacer_test.sh`; exact against software at 2x and 4x on a fade; stock build identical to before. Details in log entry L4.

**L4 continued**: VDP1 rows spread over double-density line pairs at scale above 1 (the hairlines at moving edges in interlaced games are gone; Progressive and Off now clean at 4x), Adaptive deinterlacing a line's rows together. Tests: `deinterlacer_test.sh` (rows checks), `vdp1_hwr_test.sh` check 8 with an interlaced game. Details in the log entry "L4, continued".

**L2 done (Linux, 2026-12-05)**: in WSL2 Ubuntu 26.04 the core builds clean, the EGL path runs (llvmpipe and, with `GALLIUM_DRIVER=d3d12`, the Radeon), `vdp1_hwr_test.sh` and every test of the tree pass on Linux (also their `MINGW=1` cases under Wine), the fallback without EGL works, and the MinGW cross-build runs clean on Windows. One fault found and fixed: a crash on exit with Mesa d3d12, caused by `eglTerminate` (fix in `vdp1_glctx.c`, tests: runner option `RUNNER_RELOAD`, checks 9 and 10 of `vdp1_hwr_test.sh`). **The fix is not committed yet** (libretro tree: `mednafen/ss/vdp1_glctx.c`, `tools/headless_runner.c`, `tools/vdp1_hwr_test.sh`). Details in log entry L2.

Tried by the user in RetroArch on 2026-12-05: looked good (no details recorded).

**L5 started (Batocera, 2026-12-05)**: the installer (`tools/batocera/`, uncommitted) run on the user's Batocera box; the user played several games on the HW core and they looked good. Which of the planned tests were run (reboot, uninstall, save states) was not recorded. See log entry L5 and [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md).

**L6 (2026-12-14)**: Windows and Linux builds of the release commit `a413bbc` checked (headless runner, Sonic R at 2x) and zipped with a README, `COPYING` and `SHA256SUMS` in `C:\Code\saturn-hw-release-assets\`. Not yet attached to the release `saturn-hw-2026.12.10` (needs GitHub access). See log entry L6.

Not done: Linux on real hardware other than the Batocera box, the rest of the Batocera tests.

## Building

The Bash tool in Claude Code is Git Bash, which has no compiler, `strings` or `nm`. Build through MSYS2 MinGW64:

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && make platform=win HAVE_VDP1_HWR=1 -j16"
```

- Output: `mednafen_saturn_hw_libretro.dll` in the repository root. Without the flag: `mednafen_saturn_libretro.dll`, the stock core.
- **Run `make platform=win clean` when switching between the two builds**: objects are built in the source tree and make doesn't notice the flag changed.
- A clean build takes about 2 to 3 minutes. The one warning (`sh7095_jit_x86.c:2250`, `-Wparentheses`) is upstream's.
- Strict check for new C files: `gcc -std=c89 -pedantic -fsyntax-only -DHAVE_VDP1_HWR -DWANT_THREADING -DHAVE_THREADS -I. -I./mednafen -I./mednafen/include -I./libretro-common/include -D__LIBRETRO__ file.c` (checked 2026-12-04: no diagnostic points into the new files; the errors come from upstream's shared headers, `//` comments in `mednafen-types.h`, `math_ops.h`, `ss/ss.h`, `state.h` and `video/surface.h`, unchanged since `7126d65`. Read only the diagnostics for the new files).
- Install for RetroArch: copy the DLL to `C:\RetroArch-Win64\cores\` and `mednafen_saturn_hw_libretro.info` to `C:\RetroArch-Win64\info\`. RetroArch must not be running (the DLL is locked).

### Linux (WSL2)

- Distribution `Ubuntu` (26.04.1, WSL 2; user `ryan`). Commands go through `wsl -d Ubuntu -- bash -c "..."` from PowerShell; for anything with quotes, `$` or awk, write a script to the scratch folder and run `wsl -d Ubuntu -- bash /mnt/c/.../script.sh` (inline quoting through PowerShell broke several times). Root without a password: `wsl -d Ubuntu -u root -- ...` (for `apt-get`).
- Installed: `build-essential gcc-mingw-w64-x86-64 g++-mingw-w64-x86-64 libegl1 libgl1 libgl1-mesa-dri mesa-utils libzstd1 wine gdb`.
- Build in a clone in the Linux file system, not in `/mnt/c` (objects are built in the source tree): `git clone /mnt/c/Code/beetle-saturn-libretro ~/bsl && cd ~/bsl && make HAVE_VDP1_HWR=1 -j16` (27 s) gives `mednafen_saturn_hw_libretro.so`. Uncommitted changes don't travel with the clone; copy the files over (strip CR: `tr -d '\r'`).
- Cross-build (another clone): `make platform=win CC=x86_64-w64-mingw32-gcc CXX=x86_64-w64-mingw32-g++ HAVE_VDP1_HWR=1 -j8`.
- The tree's tests: `python3 tools/check_lockfree.py --zstd-library /usr/lib/x86_64-linux-gnu/libzstd.so.1` (in its own clone: it runs `make clean`), `sh tools/mapped_readahead_test.sh`, `sh tools/save_writer_test.sh`, `CC=gcc sh tools/deinterlacer_test.sh`; each also with `MINGW=1`.
- OpenGL: Mesa uses llvmpipe by default (slow: `vdp1_hwr_test.sh 3000` takes 19 minutes); `GALLIUM_DRIVER=d3d12` puts it on the Radeon. Run `vdp1_hwr_test.sh` both ways: d3d12 is the driver that found the crash on exit. But Mesa 26.2.4's d3d12 driver deadlocks on itself inside `glTexSubImage2D` on the test script's generated disc, every time (see L2), so the whole script can't run on d3d12; use games (Sonic R never hung) and `RUNNER_RELOAD` there. A d3d12 run that stops using CPU is that, not the core.
- BIOS and games straight from Windows: `VDP1_HWR_SYSDIR=/mnt/c/RetroArch-Win64/system`, `/mnt/c/roms/saturn/...`. The runner on Linux: `gcc -O2 -I libretro-common/include tools/headless_runner.c -o ~/runner -ldl`; pin the clock with `LD_PRELOAD` of `tools/faketime.c` built with `gcc -O2 -shared -fPIC`.
- The `.so` needs `GLIBC_2.38` when built on 26.04 (only `__isoc23_strto*`); Batocera 44 ships glibc 2.43 (tag `batocera-44`, Batocera's Buildroot fork at `5054e58`: `GLIBC_VERSION = 2.43-27-g4070d808`, the same as Buildroot 2026.05; Batocera does not override it), so a build from Ubuntu 26.04 (glibc 2.43) loads there as it is. The stack is not executable (`GNU_STACK` is `RW`), which glibc 2.41 and newer require of a library loaded with `dlopen`. See [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md).

## Testing

### The test script (needs no game)

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && VDP1_HWR_SYSDIR=/c/RetroArch-Win64/system CC=gcc sh tools/vdp1_hwr_test.sh 3000"
```

It generates an audio CD (the BIOS intro and CD player), and checks: (1) savestate and frame hashes identical with `software` and `opengl`; (2) zero mismatched pixels at 1x; (3) the same with every write mode forced; (4) savestates at 2x identical to software; (5) frames at 2x exactly twice the software size and identical in a second run; (6) `MDFN_SS_VDP2_WIDE_BRUTE=1` (mix every output pixel) gives identical frames at 2x, 3x, 4x; (7) with the frontend lending its buffer every frame, loans kept and frames the same; (9) the game unloaded and loaded again in one process (`RUNNER_RELOAD`), OpenGL up twice and zero mismatched pixels; (10, last) every run exited 0. Exit 0 = pass, 77 = no OpenGL. Takes about 2.5 minutes. Runs keep stdout (hash lines) and stderr (core log) apart; merged, the log cuts hash lines.

### Check 8 of the renderer test (needs an interlaced game)

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && VDP1_HWR_SYSDIR=/c/RetroArch-Win64/system VDP1_HWR_INTERLACED_GAME='C:/roms/saturn/Zen Nihon Pro Wrestling Feat Virtua (Japan)/Zen Nihon Pro Wres featuring Virtua (Japan) (Rev A).cue' CC=gcc sh tools/vdp1_hwr_test.sh 3000"
```

Adds about 5 minutes. Without the variable, check 8 is skipped.

### The rotation layer and thread test (needs no BIOS or game)

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && CC=gcc python tools/vdp2_rot_test.py"
```

40 random VDP2 setups by default (`[SETUPS [FIRST]]`). What it checks is at the top of the file. Checks 11 to 14 of `vdp1_hwr_test.sh` cover the other parts of L7: even enlargement, the sprite filter, sub-pixel corners, threads.

### The deinterlacer test (needs no game)

```sh
MSYSTEM=MINGW64 /c/msys64/usr/bin/bash -lc "cd /c/Code/beetle-saturn-libretro && CC=gcc sh tools/deinterlacer_test.sh"
```

A few seconds. Compiles `tools/deinterlacer_test.c`, which `#include`s `Deinterlacer.c` with counting `malloc`/`calloc`, under ASan/UBSan where the compiler has them (not MinGW), then again with `-U__SSE2__`, and checks both builds print the same frame hash. `MINGW=1` adds a mingw-w64 build under Wine (Linux). Exit 0 = pass.

### Looking at frames

`RUNNER_DUMP=file.ppm` writes the last frame. No image library is installed (no PIL); a 20-line Python PNG writer (zlib + struct) was used to view dumps, and comparing an Nx frame with the software frame by sampling the top-left pixel of each N x N block shows how much differs. Recreate them as needed (they lived in the session's scratch folder).

### Enlarged output with games

Same runner, add `beetle_saturn_vdp1_scale=4x` (and `beetle_saturn_vdp1_fill_gaps=enabled`, `beetle_saturn_vdp1_mesh_blend=enabled`, `beetle_saturn_deinterlacer=bob` ...). With `RUNNER_VERBOSE=1` the core prints `[VDP2] output scale N: ... lines with enlarged sprite rows, x% ... mixed again` at the end. Useful frames: Sonic R at 6,000 (race demo, mesh shadows); Zen Nihon Pro Wres at 9,000 (interlaced 704-wide title with VDP1 sprites) and 14,500 (fade with no GPU detail: an exact comparison with software for every deinterlacer).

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
- No input is pressed unless `RUNNER_PRESS` says so: a list `N:B[:L],...` holds RetroPad button B (`RETRO_DEVICE_ID_JOYPAD_*`: 0 = B = Saturn A, 3 = Start, 8 = A = Saturn B, 11 = R = Saturn C) from frame N for L frames (10 by default). Into a Zen Nihon Pro Wres match: `RUNNER_PRESS=3600:3,3900:3,4300:3,4800:3,6000:0,9100:3,9400:3,9700:0`, mid-match at frame 10,500 (interlaced 704 x 480). Navigate by dumping frames (`RUNNER_DUMP`) and looking at them.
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

Load a game with Beetle Saturn HW, Quick Menu > Core Options > Video > VDP1 Renderer: OpenGL, and VDP1 Resolution: 2x to 4x; close and reload the game (all five options are read at load). With Settings > Logging > Logging Verbosity on, `[VDP1-HWR]` lines appear every 600 passes. Core options are stored under `C:\RetroArch-Win64\config\Beetle Saturn HW\`.

## Environment notes

- Shell: PowerShell is the primary shell; the Bash tool is Git Bash. Python is `python` (3.12); there is no `python3`. `strings`, `nm`, `objdump`, `gcc` only inside MSYS2 (`/c/msys64/mingw64/bin/...`).
- Editing: shell heredocs with Python that contain backslashes (`\n`, Makefile line continuations) went wrong twice; the Edit tool is reliable.
- Session scratch files don't survive; keep anything needed (runner, reference DLLs) under `C:\Code` or regenerate them as above.
- The fork's `Documentation/ss-gpu-renderer-log.md` uses CRLF line endings; keep them.
- The fork repo has the Saturn BIOS images committed under `firmware/` (flagged to the user; matters if it is ever pushed publicly).

## Next steps

In order. Each one gets an L-entry in the milestone log.

### 1. Try L3 and L4 in RetroArch (with the user): done 2026-12-05

The user tried the core by hand and reported that it looked good. What follows is the checklist, kept for later builds.

The core in `C:\RetroArch-Win64\cores` is the build with the L4 continuation (installed 2026-12-04). Things only a person can check: picture and smoothness at 2x to 4x in real play (menus, gameplay, interlaced games), frontend shaders and filters with the larger frame, the light gun crosshair if a gun game is at hand; in an interlaced game in play (Zen Nihon Pro Wres matches) at 2x to 4x, Deinterlace Method Progressive, Adaptive and Bob: smooth slanted edges, no combing; Progressive the cleanest, Adaptive soft on motion, Bob's still text jumping a line. The L4 continuation is already committed (`54e09a5`).

### 2. Linux build in WSL2 (L2): done 2026-12-05

Done (log entry L2). Left for the user: commit the crash-on-exit fix in the libretro tree (`mednafen/ss/vdp1_glctx.c`, `tools/headless_runner.c`, `tools/vdp1_hwr_test.sh`). Not covered by WSL2: a native Linux driver (Mesa on real hardware, NVIDIA's EGL device platform); Batocera will be the first.

### 3. Batocera (L5)

- 2026-12-05, later: the user ran `install.sh` on their Batocera box and played games on the HW core; they looked good. Still to do: the remaining tests in [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md) (reboot persistence, uninstall, save states), then the release (Plan A step 4, needs the user's approval).
- 2026-12-05: installer written and tested against a fake Batocera root (`sh tools/batocera/install_test.sh [CORE_SO]` on Linux), payload built in `batocera-payload/saturn-hw/` (not committed); next is the first install on the box and the tests, both in [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md). Rebuild the payload in WSL2 after any core change: `sh tools/batocera/make_payload.sh ~/bsl-x/mednafen_saturn_hw_libretro.so batocera-payload` (from the Windows tree under `/mnt/c`).
- Researched 2026-12-04; then nothing built or installed. The findings and the proposed plan (a curl install writing to `/userdata` and to links in `/usr`, with a custom image as the fallback) are in [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md). Step 2 is done; next are the box checks listed there (Batocera 44's glibc is 2.43, newer than the 2.38 the WSL2 build needs, so the WSL2 `.so` can be used).
- Correction: Batocera's Saturn core is `beetle-saturn` (`/usr/lib/libretro/beetle-saturn_libretro.so`), not `mednafen_saturn`.

### 4. Try L7 in RetroArch (with the user), then commit

- By hand: Sega Touring Car Championship with sub-pixel corners, Sonic R and Street Racer with rotation layers at output resolution and 1, 2 and 4 threads, a 2D game with sprite edge smoothing.
- Run check 8 of the renderer test when an interlaced game is at hand.
- Speeds on a Batocera box with 1, 2 and 4 threads, to decide whether `auto` should be the default there.

## Open questions

- Polygon corners on whole pixels show when enlarged: the VDP1 gets a polygon's corners as whole 1x pixels, so at scale above 1 long edges tilt in jumps and get kinks where polygons join. `beetle_saturn_vdp1_subpixel` fixes it (ported in L7), at a cost in speed. See the log entry "Sub-pixel polygon corners (`ss.vdp1.subpixel`)".
- Speed on weaker machines: on this one (RX 9070 XT) 4x costs about 8% unthrottled in Sonic R (261 to 240 fps); the fork's laptop was limited by the VDP2 thread at 3x and 4x in Zen Nihon Pro Wres (704 x 480 interlaced). Batocera boxes may be closer to the laptop.
- Whether to keep `MDFN_SS_VDP1_HWR_FORCEMODES` and `MDFN_SS_VDP2_WIDE_BRUTE` (getenv in a libretro core) for upstream, or move them to a test-only build flag.
- Memory at 8x: the surface is 5632 x 4608 x 4 bytes (104 MB), plus about 25 MB of output copies; allocated at load, not checked for failure in `alloc_surface()` (as before).
- FastMAD at scale N still runs one deinterlacer per sub-row (small steps and ghosting at moving edges at 4x); it could take Adaptive's per-line treatment. FastMAD (and Adaptive through its line width) work on rows the surface's full width (704 x N) whatever the game's width; narrowing to `DisplayRect.w x N` would cut work and memory.
- Deinterlacer memory at 8x: Adaptive about 130 MB, FastMAD about 208 MB (only the chosen one, at load). Whether to cap the scale for those methods, or share one history across sub-rows.
