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
| M2 | Full 16bpp primitive set at 1x | Done on Windows (MSYS2 MINGW64, one GPU): exact match in five games. Other platforms and GPUs not tried; speed not measured. Scaled-coordinate experiment for M4 tried at 4x (see the M2 follow-up). |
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

---

## M2: full 16bpp primitive set at 1x

**Date:** 2026-11-13
**Status:** done on Windows (MSYS2 MINGW64, Intel UHD Graphics, OpenGL 3.3). The GPU output matches the software framebuffer exactly in every compared pass of three games, including runs with all write modes forced. Savestates and displayed frames are still identical to the unmodified tree. Not built on any other platform and not run on any other GPU or driver. Speed has not been measured.

### Approach

M1 drew polygons as two triangles plus an outline, and M1's conclusion was that this cannot match the VDP1. M2 draws the way the VDP1 does.

- **One GPU instance per VDP1 line.** A sprite or polygon is a sweep of lines between two edges. The render thread steps the two edges with the software renderer's own `EdgeStepper` and `VileTex` code and sends each line as one instance.
- **The fragment shader decides coverage with integer arithmetic.** Each line is drawn as a thin quad around it. For each pixel in the quad the shader works out whether the VDP1 would plot it for this line, as a main pixel or as the extra anti-alias pixel, using closed forms of the Bresenham error accumulators.
- **Texel and Gouraud values are closed forms too.** The shader computes how many texture steps and Gouraud steps the VDP1 has taken by that pixel, so the values are the VDP1's and not an interpolation.
- **No texture cache.** All of VDP1 VRAM is mirrored in a 512x512 integer texture. The shader reads texels from it with the VDP1's own addressing and decodes all eight colour modes. This replaces the texture cache planned for M2 in the roadmap.
- **Everything else is in the shader:** system clip, user clip (inside and outside), mesh, transparent-pixel and end-code handling, half-luminance, half-transparency, shadow, MSB-on, and the Gouraud-plus-shadow case.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp1_hwr.cpp` | Rewritten for M2: command capture, VRAM mirror, line generation, instanced drawing, the two shaders, per-category statistics, debug dumps, and the forced-modes test switch. |
| `src/ss/vdp1_hwr.h` | New hooks `HWR_VRAMWrite` and `HWR_FBCRWrite`. |
| `src/ss/vdp1.cpp` | Three new hook calls, each behind `if(MDFN_UNLIKELY(HWR_Active))`: after the two VRAM write paths (`Write8_DB`, `Write16_DB`) and after the `FBCR` register write. No existing statement altered. |
| `src/ss/ss.cpp` | Description text of the `opengl` choice of `ss.vdp1.renderer`. |

### How it works

- **Emulation thread.** At the start of each pass it sends the whole draw framebuffer and the whole of VRAM. For each drawing command it records the 16 command words, clip and local-coordinate state, the Gouraud table, the latched colour lookup table, and a copy of the software renderer's own setup state (`PrimData`: both edge steppers, the texture row stepper, the line count and the texture base).
- **VRAM writes during a pass** are sent as ranges. A write made while a sprite is being drawn is tagged with how many lines the software renderer had left (`PrimData.iter`), and the render thread applies it between the same two lines.
- **Render thread.** It expands each command into line instances (24 signed 16-bit values each) and draws them in order with one instanced draw call per batch. For each line it also scans the texture row for end codes, because the VDP1 stops a line at the second one.
- **Primitives that read the framebuffer** get a copy of it to read from. Horizontal lines on different rows share one copy. Any other line gets its own copy and its own draw call, because the VDP1 can draw a pixel more than once within a primitive and each write reads the one before.
- **One render target.** Each pixel is an RGBA16UI texel: the framebuffer word, the category of the primitive that drew it, and the number of the line that drew it.
- **Fallback.** A command is copied from the software framebuffer when the framebuffer is 8bpp or double-interlace, when the system clip is larger than 512x256, when a vertex is outside -1024..1023, or when the primitive is wider or taller than 1365 pixels.

### Findings

- **The VDP1 line rule has an exact closed form.** The number of minor-axis steps taken by pixel `k` of a line is `max(0, floor((offset + (k-1) * 2 * minor) / (2 * major)) + 1)`, with an offset that depends on direction and on whether the line has anti-alias pixels. The texture and Gouraud steppers have the same shape. A direct port of the line loop and the closed forms agreed on every line of the passes checked.
- **The anti-alias pixel fills one of two corners of each step.** Which one depends on the signs of the line's two increments. It takes the texel and Gouraud value of the step it belongs to.
- **Two render targets were ordered inconsistently by the Intel driver.** With the framebuffer word in one target and the category in another, a pixel drawn by two consecutive lines ended up with the first line's word and the second line's category. About 1,900 pixels per 40 s were wrong in the BIOS intro. Padding the quads, guarding divisions and adding varyings made no difference. Packing everything into a single target fixed it. A third target also made it go away, which is not a fix.
- **Setup state must be copied, not recomputed.** The VDP1 latches the Gouraud table and the colour lookup table when a command is set up, and the CPU can run between that moment and the first line. One game fades its palette exactly there. Reading the tables again gave six pixels wrong by one colour step in 582,251 primitives. Copying `PrimData` and `LineData.CLUT` removed them.
- **Games write VRAM while the VDP1 is drawing from it.** One game streams a full-screen picture into VRAM while the sprite that shows it is being drawn. Sampling VRAM only at command start gave 563 wrong pixels in one pass. Placing the writes between lines removed them.
- **The VDP1's pre-clipping changes nothing visible in the supported coordinate range.** It only collapses lines that are entirely beyond one clip edge. Its other effect, drawing a horizontal line from the other end, does matter for texel selection and is reproduced.
- **Overdraw within a primitive matters only in the framebuffer-reading modes.** With one framebuffer copy per primitive, forced half-transparency and shadow gave 170,927 mismatched pixels in 11,389 passes, all in rotated sprites and polygons. Axis-aligned sprites were exact. With a copy per non-horizontal line everything was exact.
- **The Saturn BIOS intro is the same in every game** and accounts for 46,253 polygons, 24,580 Gouraud-shaded distorted sprites and 1,232 normal sprites in each run. The polygon numbers in M1's first results were the BIOS, not the game.
- **Unattended runs do not get far.** Two of the three games stop at a "which RAM do you want to save to" screen. Removing the backup cartridge (`-ss.cart none`) does not skip it.
- **Button presses can be injected from gdb,** but only by rewriting the pad buffer at every `SMPC_UpdateInput` call during the press. A single write at the start of `MDFNI_Emulate` is overwritten before the game reads it.
- **Environment variables set in Git Bash did not reach Mednafen through `bash -l` of MSYS2.** The test scripts source a file instead.

### Known limitations

- **Speed.** One draw call and one framebuffer copy per non-horizontal line of a framebuffer-reading primitive is slow. With modes forced on about half of all commands, the render thread dropped 4,818 of 12,597 passes in one game. In the normal runs no framebuffer-reading primitives occurred at all, and at most 6 passes were dropped.
- **VRAM writes during a sprite take effect between lines.** The VDP1 reads texels as it draws, so a write can take effect in the middle of a line. No mismatch from this was seen.
- **A line that leaves the clip area is cut short by the VDP1.** An anti-alias pixel outside the clip area while the line itself runs along the inside edge would end the line early in the software renderer and not on the GPU. No mismatch from this was seen.
- **Lines and polylines read the Gouraud table when the command begins;** the software renderer reads it again for each of the four lines.
- **Not covered by the GPU path:** 8bpp and double-interlace framebuffers, coordinates that wrap, system clip larger than the framebuffer. These are copied from the software framebuffer (about 5,000 commands per run in two games, 1,048 in the third).
- Passes aborted mid-primitive or with CPU framebuffer writes are still skipped, not compared.

### Not yet verified

- Any GPU or driver other than Intel UHD Graphics with driver 31.0.101.4502, and any platform other than MSYS2 MINGW64.
- Frame rate with the GPU renderer on, and how it scales.
- Single-line commands (command 6). None of the three games issued one. Polylines were exercised.
- Which user-clip mode the games used. The statistics count "user clip" without separating inside from outside.
- Colour modes 2 to 7 by name. The statistics do not record the colour mode, so I cannot say which ones the games used.
- Half-transparency, shadow and MSB-on as a game uses them. They were exercised only with the forced-modes switch, on geometry from the three games.

### Results

All runs: `-ss.vdp1.renderer opengl -video.frameskip 0 -sound.volume 0`, final code, button presses injected from gdb.

| Run | Passes compared | Dropped | GPU primitives | Lines | Software copies | Mismatched pixels |
|---|---|---|---|---|---|---|
| Zen Nihon Pro Wres, into a match, 20,000 frames | 19,199 | 0 | 5,741,390 | 42,566,831 | 1,048 | 0 |
| Assault Suit Leynos 2, into the first mission, 22,000 frames | 20,999 | 0 | 2,154,459 | 55,840,746 | 5,205 | 0 |
| Choro Q Park, title and race demo, 20,000 frames | 10,199 | 0 | 582,251 | 7,816,841 | 4,896 | 0 |
| Leynos 2 with modes forced, 16,000 frames | 7,779 | 4,818 | 1,482,402 | 7,851,169 | 3,889 | 0 |
| Choro Q Park with modes forced, 14,000 frames | 7,167 | 31 | 237,400 | 3,496,362 | 2,448 | 0 |
| Zen Nihon Pro Wres with modes forced, 12,000 frames | 8,934 | 2,463 | 1,322,863 | 10,365,366 | 1,048 | 0 |

Categories seen with zero mismatches: normal, scaled and distorted sprites, polygons and polylines, each plain and with Gouraud, mesh, user clip, and (forced) framebuffer-reading modes, in most combinations. High-speed shrink occurred in Choro Q Park.

Other runs: Leynos 2 for 30,000 frames (29,399 passes, 2,534,925 primitives, 86,435,742 lines, 0 mismatches) and Choro Q Park into its name-entry screen for 30,000 frames (26,399 passes, 973,557 primitives, 0 mismatches), both on an earlier build, before the forced-modes switch and the per-line framebuffer copies were added.

Identity checks, repeated on the final code with the M1 procedure (states and frames at frames 3,000, 6,500 and 9,000 of Zen Nihon Pro Wres):

| Check | Result |
|---|---|
| Savestates, unmodified tree against modified tree with `software` | Identical at all three frames |
| Savestates, `software` against `opengl` | Identical at all three frames |
| Displayed frames, unmodified against modified, and `software` against `opengl` | Identical at all three frames |
| Cross-mode savestate loads, both directions | State and frame identical to the straight-through run at frames 6,500 and 9,000 |

### Testing aids added

- `MDFN_SS_VDP1_HWR_DUMP=<directory>`: for passes with mismatches, writes the comparison image, the line instances, the line number that drew each pixel, the raw framebuffer words of both renderers, and the VRAM mirror.
- `MDFN_SS_VDP1_HWR_FORCEMODES=1`: overwrites the colour-calculation and MSB-on bits of every drawing command in VRAM at the start of each pass, cycling through eight modes. This is the one place where the GPU renderer code alters emulated state. The game looks wrong and its savestates must not be kept. Unset, nothing is altered, and the identity checks above were run with it unset.
- Statistics by category of primitive, and counts of software copies by reason.

### Next

1. Decide how M3 and M4 use this. The line-sweep method is exact at 1x. For Nx output the natural extension is to run the same rule on coordinates multiplied by N, which gives N times as many lines per primitive and N squared times as many fragments. That has not been tried.
2. Measure speed, and reduce the cost of framebuffer-reading primitives (group lines that cannot overlap).
3. Run on a second GPU and build on a second platform.
4. Get a game that uses half-transparency or shadow in normal play.

---

## M2 follow-up: more games at 1x, and the scaled-coordinate experiment

Not a milestone of its own; it answers items 1 and 4 of the M2 "Next" list.

### More games at 1x

Sonic R (USA) and Burning Rangers (USA) were added because they use half-transparency in normal play. Both were driven into 3D gameplay with injected input and compared at 1x on the build that contains the experiment below.

| Run | Passes compared | GPU primitives | Software copies | Mismatched pixels |
|---|---|---|---|---|
| Sonic R, title into a race, 14,000 frames | 4,199 | 1,956,150 | 0 | 0 |
| Burning Rangers, into the training room, 16,000 frames | 8,399 | 3,541,273 | 433 | 0 |

Primitives that read the framebuffer, without any forcing: 345 normal sprites in Sonic R; 2,858 scaled sprites and 2,795 Gouraud polygons in Burning Rangers. Mesh was used by both. The statistics do not say which of these were half-transparency, shadow or MSB-on, so shadow is still not known to be covered by a real game.

These two games need the North America/Europe BIOS. In `firmware/`, the file Mednafen accepts as `mpr-17933.bin` is "Sega Saturn BIOS (EUR).bin"; "Sega Saturn BIOS v1.00 (US).bin" has the hash of the Japanese v1.00 image.

### The experiment

`MDFN_SS_VDP1_HWR_SCALE=N` (2 to 8) makes the GPU framebuffer N times larger each way and draws every primitive by applying the VDP1 rules to vertex coordinates multiplied by N. Unset, the scale is 1 and the code paths of M2 are the ones taken. With it set there is no comparison; the display is still the software renderer's.

What changes at scale N:

- Sprites and polygons: vertices are scaled, the edge steppers and the vertical texture stepper are set up again from the scaled vertices (`WideEdgeSetup`, without the 13-bit arithmetic), and the sweep then produces about N times as many lines, each about N times as long. The line instances and the shaders are the same as at 1x.
- Vertex placement (`ScaleVerts`): a primitive that is a rectangle with horizontal and vertical sides covers N*x0 through N*x1 + N-1, so 2D tiles still meet. Anything else has its vertices moved to N*v + N/2, so primitives that share vertices keep sharing them. A rectangle always covers at least as much as the other rule would give, so mixing the two cannot open a gap.
- Clip rectangles are scaled the same way as rectangles. Mesh is applied per original pixel, not per framebuffer pixel.
- Gouraud: the latched table is not recorded, so the end points of each edge are taken from the software renderer's edge steppers (value at the first and at the last line).
- Uploads from the software framebuffer (pass start, software copies) are enlarged with nearest neighbour.
- VRAM writes and FBCR changes made during a sprite are applied at the scaled line that corresponds to the software renderer's line number.

`HWR_DumpRequest` (set from a debugger) makes the next pass write the scaled framebuffer words, the software framebuffer, the line instances and the line number of each pixel to the dump directory. The images below were made from those, coloured outside the emulator with a copy of VDP2 colour RAM (sprite layer only, no VDP2 layers, priorities or colour calculation).

### What it looks like at 4x

- Burning Rangers and Sonic R: polygon and distorted-sprite edges are smooth, textures are sampled more finely (nearest neighbour, so texels show as blocks of varying shape), Gouraud shading has more steps. Half-transparent panels in Burning Rangers come out the same as at 1x. Nothing was seen that is plainly wrong in the three frames looked at per game.
- Leynos 2 (2D): sprites look the same as the software output enlarged, with no gaps.
- Lines and polylines are one framebuffer pixel thick, so a quarter as thick as at 1x. Leynos 2's radar frame shows this. They would need to be drawn N lines thick.
- Sonic R has rows of single-pixel holes between some neighbouring ground polygons: about 7 isolated holes in one frame, a dotted seam of about 40 in another. In the one case examined, the lines on the two sides belonged to different primitives whose edges were not the same segment. Whether these are edges that only overlapped by luck at 1x, or an error in the scaled setup, has not been established. Burning Rangers showed none.

### Cost at 4x

Under gdb on the same Intel UHD (the 1x and 4x runs do not cover the same frames, so the line counts are only roughly comparable):

| Run | Lines per pass (1x) | Lines per pass (4x) | Passes dropped at 4x |
|---|---|---|---|
| Sonic R | about 3,600 | about 11,700 | 188 of 3,599 |
| Burning Rangers | about 5,600 | about 16,500 | 492 of 3,597 |
| Leynos 2 | not measured on this build | about 7,300 | 1,961 of 11,998 |

A dropped pass means the render thread had not finished the two before it. So this GPU does not quite keep up at 4x, and that is with each thin quad being 7 pixels wide and the framebuffer never being read back. Nothing has been done to make it faster. Frame rate was not measured.

### Not verified

- Correctness at N > 1 has only been judged by eye on a few frames. Only N = 4 was run.
- High-speed shrink, end codes, user clip and framebuffer-reading distorted primitives at N > 1 were not looked at specifically.
- The cause of the Sonic R holes.

### Next

1. Find the cause of the Sonic R holes.
2. Decide whether this is the basis of M4. For: it reuses the verified rules and looked right in three games. Against: thin lines, the cost, and the holes if they turn out to be inherent.
3. If yes: thick lines, then M3 (keeping a scaled framebuffer across passes instead of reloading it from the software one) and the path to the display.
