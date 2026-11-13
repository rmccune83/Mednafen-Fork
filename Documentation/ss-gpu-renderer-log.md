# Saturn GPU renderer: milestone log

A running record of what was changed and what was found at each milestone of the GPU-accelerated VDP1 renderer project. One entry per milestone, newest last. Each entry is updated when the milestone's status changes (for example, when it is first compiled or first run).

Design and roadmap: `Documentation/ss-gpu-renderer-analysis.md`.

Standing requirements:

- The software renderer stays. The hardware renderer is an additional option, selected with `ss.vdp1.renderer`, default `software`.
- The software VDP1 remains authoritative for everything the emulated system can observe.
- No hardware accuracy is traded for performance.

## Status at a glance

| Milestone | Scope | Status |
|---|---|---|
| M0 | Investigation and design | Done |
| M1 | Proof of concept: GPU polygons at 1x, compared against software | Done on Windows (MSYS2 MINGW64): identity checks pass, mismatches classified. Other platforms not built. |
| M2 | Full 16bpp primitive set at 1x | Not started |
| M3 | Framebuffer lifecycle (swap, erase, CPU writes, aborts) | Not started |
| M4 | Nx output through VDP2 | Not started |
| M5 | Selection and fallback hardening | Not started |
| M6 | Optional: 8bpp modes, double-interlace, GPU-side VDP2 mixing | Not started |

---

## M0: investigation and design

**Date:** 2026-11-12
**Status:** done. Source reading only; nothing built or run.

### Changes

- Added `Documentation/ss-gpu-renderer-analysis.md`.

### Findings

- **VDP1 is a cycle-timed coroutine.** `DoDrawing()` (`src/ss/vdp1.cpp`) suspends and resumes mid-primitive. Draw timing drives `EDSR`, `COPR`, `LOPR` and the SCU interrupt, and several games in `src/ss/db.cpp` already depend on timing hacks. A GPU cannot own this.
- **Nothing is a triangle.** A quad is `dmax+1` Bresenham lines swept between two edge steppers, with an extra anti-alias pixel at each step. Pixels are overdrawn within one primitive.
- **Texels are read lazily.** `TexFetch<>` reads VRAM during drawing, over emulated time, so a snapshot at command start is an approximation.
- **The framebuffer holds raw 16-bit words, not colours.** VDP2 decodes them at scanout (`T_DrawSpriteData` in `src/ss/vdp2_render.cpp`) by sprite type, with priority and colour-calculation bits. GPU storage must be the raw word, and texture filtering of palettised data is not possible in a faithful pipeline.
- **One pixel path from VDP1 to VDP2:** `VDP1::GetLine()`, called once per line from `src/ss/vdp2.cpp`. It also performs the per-line erase of the displayed buffer.
- **Output is a fixed 704x480 (576 PAL) CPU surface** written by the VDP2 render thread. Higher resolution means growing `fb_width`/`fb_height`.
- **The GL context belongs to the driver's main thread**, emulation runs on another thread, and the core had no way to ask the driver for a GPU context.
- **No Vulkan anywhere in the tree.**

### Decisions

- Hybrid architecture (alternative B): software VDP1 unchanged and authoritative, GPU renderer as a shadow that replays the command stream.
- OpenGL 3.3 core in its own offscreen context and thread.
- Renderer chosen by a setting, default software, with automatic fallback.

### Open questions carried forward

- Whether the proposed RGBA8 blend encoding (5/5/5 plus MSB as alpha 0.5) reproduces half-transparency and shadow exactly. Untested.
- How much seam and edge error the triangle approach produces against the line-sweep rasteriser.
- VDP2 thread cost of mixing at 4x.
- Whether filters, the QuickTime recorder and `TBlur_Init` cope with large surfaces.

---

## M1: proof of concept

**Date:** 2026-11-12
**Status:** done on Windows (MSYS2 MINGW64, GCC 16.2.0, SDL 2.32.10), tested with one game. Savestates and displayed frames are identical to the unmodified tree and between the two renderer settings, cross-mode savestate loads work, and the GPU differences are classified (all under Results). Not built on any other platform, and not tested with a second game. The first findings below were written from reading the code; the build findings came from the first build.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp1_hwr.h` (new) | Interface of the shadow renderer: `HWR_Active`, `HWR_Init`, `HWR_Kill`, and the capture hooks. |
| `src/ss/vdp1_hwr.cpp` (new) | Command capture, pass queue, render thread, GL function loading, shaders, readback and comparison, statistics. |
| `src/ss/vdp1.cpp` | Capture hooks only, each behind `if(MDFN_UNLIKELY(HWR_Active))`. No existing statement altered. |
| `src/ss/ss.cpp` | `ss.vdp1.renderer` setting (`software` default, `opengl`); `HWR_Init` after `VDP1::Init`, `HWR_Kill` before `VDP1::Kill`. |
| `src/mednafen-driver.h` | New optional driver service `MDFND_OSGL_Create/MakeCurrent/GetProcAddress/Destroy`. |
| `src/drivers/video.cpp` | SDL implementation of `MDFND_OSGL_*`: hidden window plus GL 3.3 core context, restoring the previously current context and resetting GL attributes afterwards. |
| `src/ss/Makefile.am`, `src/ss/Makefile.in` | Added `vdp1_hwr.cpp`. `Makefile.in` was edited by hand because automake could not be run. |
| `src/drivers/main.cpp` | `mingw_app_type` defined as a weak variable. Only the patched mingw-w64 CRT (`mswin/mingw-w64-v5.0.3-win9x.patch`) provides it, and the stock MSYS2 CRT does not. |
| `src/ss/vdp1_hwr.cpp` (second change) | Mismatch classification in the statistics line (GPU missing, GPU extra, interior), and an image dump of passes with mismatches when the environment variable `MDFN_SS_VDP1_HWR_DUMP` names a directory. |
| `mswin/build-msys2.sh` (new) | Native MSYS2 MINGW64 build: configure and make in an out-of-tree directory (`C:\code\mednafen-build-msys2`). Run from an MINGW64 shell with `bash mswin/build-msys2.sh`. |
| `Documentation/ss-gpu-renderer-analysis.md` | Section 11, M1 status. |

Hook points in `vdp1.cpp`:

- `StartDrawing()`: pass begin (and pass end, aborted, if drawing was already active).
- `DoDrawing()`: command begin after the command's setup clocks, command end after its resume loop, pass end on the end command and on command codes 0xC and above.
- `SetHBVB()` swap abort and the `ENDR` register write: pass end, aborted.
- `Write8_DB`/`Write16_DB` framebuffer branches: mark the pass as CPU-written.
- `Reset()` and `StateAction()` load: discard the capture in progress.

### How it works

- Each drawing pass becomes one buffer of 16-bit words, handed to the render thread when the pass ends. If the render thread is two passes behind, the new pass is dropped and counted, so emulation never blocks.
- A pass starts with a full copy of the software draw framebuffer.
- Supported polygons are sent to the GPU at command end. Every other command is replaced by a copy of its bounding box from the software framebuffer at command end.
- At pass end the GPU framebuffer is read back and compared word for word with the software framebuffer.
- GPU framebuffer: one `R16UI` texture, 512x256, holding raw VDP1 words.
- Polygons: two triangles plus the four edges as lines, vertices at pixel centres, scissor for system clip and user clip (inside mode).
- Gouraud: the fragment shader recovers quad-space coordinates by inverse bilinear mapping and interpolates the four table entries, then applies the minus-16 offset and 0..31 clamp per channel.

GPU-drawn subset: command 0x4, replace mode with or without Gouraud, 16bpp framebuffer, no double-interlace, no mesh, no MSB-on, no user-clip-outside, system clip within 512x256, all vertices within -1024..1023.

### Findings

- **Hooks cannot hold local variables.** `DoDrawing()` is a `switch`-based coroutine built on `__COUNTER__` case labels, so a declaration with an initialiser before a `VDP1_EAT_CLOCKS` is a compile error. Hooks are plain function calls placed after the macro. No `__COUNTER__` use was added, so `CommandPhase` numbering and savestate compatibility are unchanged.
- **Command begin must run after the setup clocks.** Placed there, it runs exactly once per command even when the coroutine suspends, and it also runs after a savestate load that resumes at that point.
- **Whether a non-textured polygon draws at all depends on a dummy texel fetch.** `RESUME_Polygon` calls `TexFetchTab[...](0xFFFFFFFF)`, whose result depends on the ECD/SPD bits, VRAM contents and stale `LineData` from the previous sprite. The capture replicates the call. That call decrements `LineData.ec_count`, which is in the savestate, so the capture saves and restores it. This is the only emulated variable the capture touches.
- **A meaningful diff needs the fallback copy.** Without copying unsupported commands from the software framebuffer, the end-of-pass comparison would be dominated by sprites the GPU never drew.
- **Bounding boxes must respect coordinate wrap.** Pixel coordinates wrap at 11 bits and the framebuffer wraps at 512x256. Commands with vertices outside -1024..1023 use the whole clip rectangle, and a system clip larger than the framebuffer forces a full copy.
- **The driver context must be created on the loading thread.** `LoadGame` asserts it runs on the main thread, and `Video_Init` runs before it, so the context is created there and made current on the render thread. `Video_Sync` already calls `SDL_GL_ResetAttributes()` before creating its own context, so the new context's attributes cannot leak into it.
- **`include/mednafen` is committed as an empty file**, not the symlink to `src` that upstream uses, so every `<mednafen/...>` include fails. The build script works around it with a directory junction in the build directory, which needs no admin rights. The committed file is unchanged.
- **The bundled gettext crashes under MINGW64 pthreads.** `intl/` segfaults in gnulib's rwlock code at startup (`set_binding_values`). The build therefore uses `--disable-nls`, so the `de`/`ru` translations are not built. The external MINGW64 `libintl.h` also redirects `printf` to a `__printf__` symbol that its DLL does not provide, so it does not link either.
- **Configure picks up the MSYS2 runtime's `/usr/lib` libraries.** `libintl.dll.a` and `libiconv.dll.a` there are the MSYS2 copies, not the MINGW64 ones. The build puts `/mingw64/lib` first in `LIBS`.
- **`-DFLAC__NO_DLL` breaks the MINGW64 build.** Upstream links FLAC statically, but with MINGW64's `libFLAC.dll` the define makes the executable fail at startup with "32 bit pseudo relocation ... out of range". The build does not define it.
- **Windows builds write their output to `stdout.txt` and `stderr.txt` beside the executable.** Startup messages and `-help` output appear there, not on the console.
- **The GPU output is visibly correct.** In the dumped images the GPU framebuffer and the software framebuffer look the same at normal size, in the intro (flat polygons) and in a match scene (wrestlers, ring, text box).
- **Two kinds of difference, both expected from the design.** (1) Edge coverage: along diagonal edges the VDP1 draws an extra anti-alias pixel at each line step, and the GPU outline does not, so the GPU edge is one stair-step thinner. Where nothing else was drawn underneath this counts as "GPU missing"; where another polygon lies underneath it counts as "both drew, differently". (2) Gouraud rounding: whole areas inside shaded polygons are off by one step in a colour channel, because the shader interpolates in floating point and the VDP1 uses integer steppers.
- **The GPU rarely draws too much.** "GPU extra" pixels are under 0.3% of the mismatches.
- **A fresh settings folder with `ss.smpc.autortc 0` stops at the BIOS clock setup screen.** A test run needs a saved `.smpc` clock file, or the game never starts. The symptom is one GPU polygon per pass and no mismatches.
- **Mednafen has no built-in way to save a state at a fixed frame.** The checks drive it from gdb: a breakpoint on `MDFNI_Emulate` with an ignore count, then calls to `MDFNI_SaveState` and `MDFNI_LoadState`. No source change is needed, so the same method works on the unmodified tree.
- **Savestate files carry their save time** in bytes 8 to 15 of the header and are gzip-compressed, so they are compared after decompression with those bytes skipped.
- **A transport quirk, not a code issue:** a hand edit of `Makefile.in` first failed to apply and was redone; all five insertions are now present.

### Known limitations

- Edge pixels and non-convex quads will differ from the line-sweep rasteriser.
- A quad whose four vertices coincide draws nothing on the GPU; the VDP1 draws one pixel.
- Passes aborted mid-primitive or with CPU framebuffer writes are skipped, not compared.
- A polygon whose dummy-fetch result changes between resumes is treated as it was at command begin.
- Only the SDL driver implements `MDFND_OSGL_*`. The `drivers_libxxx` stub does not, so a build using it would fail to link.

### Not yet verified

- That the code compiles on platforms other than MSYS2 MINGW64 (GCC 16.2.0, SDL 2.32.10, msvcrt).
- Behaviour of a second SDL window and context, particularly on macOS.
- Any game other than `Zen Nihon Pro Wres featuring Virtua`, and any scene reached only with controller input (all runs were unattended, so they show the intro and the demo/tutorial match scenes).
- The automatic fallback when OpenGL context creation fails (planned for M5).

### Results

First build (2026-11-12, MSYS2 MINGW64, GCC 16.2.0, SDL 2.32.10):

- Build: `mednafen.exe` builds and links with no errors after a clean rebuild.
- Compiler warnings: none come from the M1 files (`vdp1_hwr.cpp`, `vdp1.cpp`, `ss.cpp`, `video.cpp`, `mednafen-driver.h`). The full build has 581 warnings, none of them from those files.
- Compile fixes in M1 code: none needed.
- Startup: the binary starts, loads its settings, lists the `ss` module, and `-help` prints the usage text.

First run with a game (same day): `Zen Nihon Pro Wres featuring Virtua (Japan) (Rev A).cue`, `-ss.vdp1.renderer opengl`, 150 s, ended by timeout. Region 0x1 (Japan), `sega_101.bin` BIOS. The software-renderer default also booted for 90 s with no errors.

- GL renderer: `Intel(R) UHD Graphics, OpenGL 3.3.0 - Build 31.0.101.4502`. No shader errors were reported.
- Passes compared: 8,399. Skipped: 0. Dropped: 0.
- At pass 8,399: GPU polygons 126,202; software copies 512,798; mismatched pixels 181,451 (93,955 of them within ±1 per channel); worst pass 522.
- The mismatch count held at 17,113 for passes 599 to 5,399, while GPU polygons stayed at 46,253. It then rose with the polygon count: 39,348 at pass 5,999 (58,208 polygons), 107,520 at 6,599 (92,545), and 181,451 at 7,199 (126,202). It did not change after 7,199, when the polygon count stopped changing. The worst pass moved from 329 to 522 at 7,199.
- No close-time statistics line was printed, because the run was ended by the timeout and not by closing the emulator.

Longer run with image dumps (same day): same game, `-ss.vdp1.renderer opengl`, 420 s, ended by timeout, clock fixed by a `.smpc` file with `ss.smpc.autortc 0`. The unmodified tree was compiling at the same time, which is the likely cause of the dropped passes.

- Passes compared: 19,361. Skipped: 0. Dropped: 438.
- GPU polygons 206,624; software copies 1,058,422; mismatched pixels 361,623 (0.01425% of all compared pixels, about 1.75 per GPU polygon); worst pass 522.
- Of the mismatched pixels: 199,193 (55%) are within ±1 per channel; 8,479 are "GPU missing" (the GPU pixel still has its value from the start of the pass); 989 are "GPU extra" (the software pixel still has its start-of-pass value); 34,495 are "interior" (all four neighbours also mismatched). The categories overlap. The remaining roughly 153,000 are pixels both renderers drew with values more than one step apart.
- Intro (first 2,348 passes, flat polygons only): 12,201 mismatches for 36,281 polygons, 232 of them within ±1 and none interior. These are edge pixels.
- Match scenes: mismatches rise with the polygon count and stop when it stops, as in the first run.
- 35 images were dumped. Viewed: pass 125 (intro) and pass 6,774 (match scene, the worst pass), at full size and enlarged.

Identity checks (same day). Each run starts from a copy of one settings folder (BIOS, backup RAM, fixed clock file) with `-sound.volume 0 -video.frameskip 0 -ss.smpc.autortc 0`. States are saved, and the video surface dumped, when frames 3,000, 6,500 and 9,000 complete. The unmodified tree is commit `5496284` plus the `mingw_app_type` link fix in `src/drivers/main.cpp`, built in `C:\code\mednafen-unmod-build`.

| Check | Result |
|---|---|
| Savestates, unmodified tree against modified tree with `software` | Identical at all three frames (5,272,393 bytes each after decompression) |
| Savestates, `software` against `opengl` | Identical at all three frames |
| Displayed frames, `software` against `opengl` | Identical at all three frames |
| Displayed frames, unmodified tree against modified tree with `software` | Identical at frames 6,500 and 9,000. At frame 3,000 the surfaces differ in 5,632 pixels, all in rows 432 to 462; the display rectangle at that frame is rows 0 to 239, so the picture is identical and the difference is stale buffer content outside it |
| Cross-mode load: state saved in `software` at frame 3,000, loaded in `opengl` at frame 500, run on | State and frame identical to the straight-through run at frames 6,500 and 9,000 |
| Cross-mode load: state saved in `opengl`, loaded in `software`, same procedure | Identical at frames 6,500 and 9,000 |

Decision for M2 (item 4 below): triangles plus outline are not enough for an exact match at 1x. M2 needs a coverage rule that reproduces the VDP1 line sweep, including the anti-alias pixel at each step, and a Gouraud calculation that reproduces the integer steppers. The current method is good enough as a proof of concept: the picture is right and the errors are confined to edges and single colour steps.

### Next

1. ~~Build and fix compile errors.~~ Done: builds clean, no M1 compile fixes needed.
2. ~~Longer run and a look at the output.~~ Done: 420 s run through the demo match scenes, images viewed.
3. ~~Software-mode and cross-mode savestate identity checks.~~ Done: all pass.
4. ~~Decide whether M2 keeps triangles plus outline.~~ Done: it needs a closer coverage rule and exact Gouraud (see Results).
5. Carried to M2: a second game, scenes that need controller input, and a build on another platform.
