# Saturn GPU renderer: milestone log

A running record of what was changed and what was found at each milestone of the GPU-accelerated VDP1 renderer project. One entry per milestone, newest last. Each entry is updated when the milestone's status changes (for example, when it is first compiled or first run).

Design and roadmap: `Documentation/ss-gpu-renderer-analysis.md`. Port to the libretro core (L-entries): handoff notes, build and test commands, and next steps in `Documentation/ss-gpu-renderer-libretro-port.md`.

Standing requirements:

- The software renderer stays. The hardware renderer is an additional option, selected with `ss.vdp1.renderer`, default `software`.
- The software VDP1 remains authoritative for everything the emulated system can observe.
- No hardware accuracy is traded for performance.

## Status at a glance

| Milestone | Scope | Status |
|---|---|---|
| M0 | Investigation and design | Done |
| M1 | Proof of concept: GPU polygons at 1x, compared against software | Done on Windows (MSYS2 MINGW64): identity checks pass, mismatches classified. Linux: compiles (2026-12-15, WSL2), not run. |
| M2 | Full 16bpp primitive set at 1x | Done on Windows (MSYS2 MINGW64, one GPU): exact match in five games. Linux: compiles (2026-12-15), not run; other GPUs not tried; speed not measured. Scaled-coordinate experiment for M4 tried at 4x (see the M2 follow-up). |
| M3 | Framebuffer lifecycle (swap, erase, CPU writes, aborts) | First version on Windows: enlarged framebuffers are kept across passes and re-seeded from the software one whenever it has changed. CPU writes during a pass and aborted passes still lose the pass. |
| M4 | Nx output through VDP2 | Working on Windows (`ss.vdp1.scale`), including interlaced and 704-wide modes; full speed at 4x in Sonic R and Burning Rangers on an Intel UHD laptop, not in a 704 x 480 interlaced game (2x is). Opaque sprites and polygons can be drawn as triangles (`ss.vdp1.triangles`; default on at first, off and labelled experimental since 2026-12-04 for known faults), the rest line by line. Polygon edges can be kept from wobbling (`ss.vdp1.subpixel`, off by default, 2026-12-22), and the edges in sprites smoothed (`ss.vdp1.sprite_filter`, off by default, 2026-12-22). Sprites the game does not zoom are enlarged to exact blocks (2026-12-22). The enlarged picture can be drawn by several threads, 1.2 to 5 times as fast where the VDP2 renderer was the limit (`ss.vdp2.threads`, default 1, 2026-12-22; last entry). Savestates identical to the software renderer's. Rotated and 8bpp framebuffers and the gradation mode fall back to the software framebuffer. |
| M5 | Selection and fallback hardening | Not started |
| M6 | Optional: 8bpp modes, double-interlace, GPU-side VDP2 mixing | Not started |
| L1 | libretro port, first step: the renderer in `beetle-saturn-libretro` at 1x | Done on Windows (MinGW, AMD RX 9070 XT), as a separate core "Beetle Saturn HW" (`mednafen_saturn_hw`): exact match against the software VDP1 in four games and the BIOS, also with all write modes forced; savestates and frames identical to the unmodified core. Not yet built on Linux; no enlarged output yet. |
| L2 | libretro port: Linux build (WSL2), EGL path, MinGW cross-build | Partly done on Windows (2026-12-04): the tree's `check_lockfree.py` passes under MSYS2, the strict C89 check of the new files is clean, the shader header is current. Not started on Linux: no WSL2 distribution is installed (`wsl -l -v`, checked again on 2026-12-04 after the user said Ubuntu was installed). |
| L3 | libretro port: enlarged output through VDP2 (scale, gap filling, triangles, mesh blend options), interlaced modes per sub-row | Done on Windows: savestates identical to software at 2x and 4x; the optimised enlarged mix gives the same frames as mixing every pixel at 2x, 3x and 4x (BIOS, Sonic R, Zen Nihon Pro Wres, including interlaced 704-wide); every deinterlacer setting exact against software where nothing GPU-drawn shows; stock build unchanged. Not yet run in RetroArch by hand. |
| L4 | libretro port: adaptive deinterlacer, FastMAD at scale above 1, no deinterlacer allocation during play | Done on Windows: unit test of both methods (no game needed), exact against software at 2x and 4x on a fade, option change during play, stock build identical to before, both deinterlacer code paths (SSE2 and plain C) identical. Not yet looked at by a person on a moving interlaced picture. Continued (committed `54e09a5`): VDP1 rows spread over double-density line pairs at scale above 1 (hairlines at moving edges gone), Adaptive deinterlacing a line's rows together. |
| L5 | libretro port: Batocera v44 install (curl one-liner writing a userdata core and links into `/usr`; fallback: custom image) | Installer working on the user's Batocera 44 box (2026-12-05, confirmed 2026-12-10). Updater and Ports entry written 2026-12-10; first GitHub release not yet published. See `ss-gpu-renderer-batocera.md`. |
| L7 | libretro port: sub-pixel corners, sprite filter, even enlargement, rotation layers at output resolution, VDP2 threads | Done on Windows and Linux (2026-12-23), uncommitted: savestates identical to software with everything on, frames identical for 1 to 8 threads, stock build unchanged in output and speed. Not tried by hand in RetroArch |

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

`HWR_DumpRequest` (set from a debugger) makes the next pass write the scaled framebuffer words, the software framebuffer, the line instances, the line number of each pixel, and the command words of each primitive to the dump directory. The images below were made from those, coloured outside the emulator with a copy of VDP2 colour RAM (sprite layer only, no VDP2 layers, priorities or colour calculation).

### What it looks like at 4x

- Burning Rangers and Sonic R: polygon and distorted-sprite edges are smooth, textures are sampled more finely (nearest neighbour, so texels show as blocks of varying shape), Gouraud shading has more steps. Half-transparent panels in Burning Rangers come out the same as at 1x. Nothing was seen that is plainly wrong in the three frames looked at per game.
- Leynos 2 (2D): sprites look the same as the software output enlarged, with no gaps.
- Lines and polylines are one framebuffer pixel thick, so a quarter as thick as at 1x. Leynos 2's radar frame shows this. They would need to be drawn N lines thick.
- Sonic R has single-pixel holes between some neighbouring polygons: 2 to 22 per frame in eight frames sampled, sometimes as a dotted seam. See "The Sonic R holes" below. Burning Rangers showed none.

### The Sonic R holes

The dump was extended with the command words of every primitive, and each never-drawn pixel that has drawn pixels on all four sides was traced to the primitives around it (eight frames, 76 holes):

- None was inside a single primitive. The scaled sweep does not leave holes in what it draws.
- Six had two primitives that share an edge among their neighbours. In the two of those that were looked at, a third primitive that shares no edge with either was also next to the hole.
- The other 70 were between primitives that share one vertex or none.

The dotted seam is a T-junction in the game's own geometry. Two ground quads share the vertex (313,148). One has an edge from there to (375,179); the other has an edge from there to (352,167). The second end point lies on the first edge only after rounding (the edge passes x = 352 at y = 167.5). At 1x the two edges are never more than half a pixel apart and the lines of both quads cover the same pixels. At 4x the same half pixel is two framebuffer pixels, and a pixel is left over every other row.

So these are a property of drawing this game's vertices at a higher resolution, not an error in the scaled setup, and a geometric renderer given the same vertices would have the same gaps. If they are to be hidden, it has to be by something added on purpose, such as filling never-drawn pixels that are enclosed by drawn ones; that would not be the VDP1's behaviour, and has not been tried.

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

### Next

1. Decide whether this is the basis of M4. For: it reuses the verified rules, looked right in three games, and leaves no holes of its own. Against: thin lines and the cost.
2. If yes: thick lines, then M3 (keeping a scaled framebuffer across passes instead of reloading it from the software one) and the path to the display.

---

## M3 and M4, first version: enlarged framebuffers kept across passes and shown through VDP2

Follows from the scaled-coordinate experiment above, which is now the basis of the enlarged output. The environment variables `MDFN_SS_VDP1_HWR_SCALE` and `MDFN_SS_VDP1_HWR_FILL` are gone; two settings replace them.

### What the user sees

- `ss.vdp1.scale` (1 to 8, default 1). Only has an effect with `ss.vdp1.renderer opengl`. At 1 nothing is displayed differently and the GPU output is compared against the software renderer, as before. At 2 and above the picture is that many times larger in each direction, with the VDP1 layer drawn by the GPU wherever that can be vouched for, and no comparison is made.
- `ss.vdp1.fill_gaps` (default off). See "Gap filling".
- With `ss.vdp1.renderer software`, both are ignored and the output is the size it always was.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp1_hwr.cpp`, `.h` | Settings instead of environment variables; one enlarged framebuffer per VDP1 framebuffer; "keep or upload" decision per pass; output pass with optional gap filling; output copies for display (`HWR_FrameStart`, `HWR_DisplaySeq`, `HWR_DisplayRows`); thick lines; uploads enlarged by the GPU; narrower line quads; timing statistics. |
| `src/ss/vdp1.cpp` | One more guarded hook: `HWR_FrameStart()` at the end of vertical blanking, after the swap. |
| `src/ss/vdp2.cpp`, `.h` | Records `HWR_DisplaySeq()` with each line's data for the render thread (guarded by `HWR_Active`); passes the output scale on. |
| `src/ss/vdp2_render.cpp`, `.h` | Output scale: larger surface, each line enlarged into N rows; lines with enlarged sprite data are mixed once per output row. Line buffers are larger (352 x 8 entries). Everything else is behind `OutScale > 1`. |
| `src/ss/ss.cpp` | The two settings; passes them to `HWR_Init()` and the output scale to `VDP2::SetGetVideoParams()`. |

### How it works

**Keeping the enlarged framebuffer (M3).** The emulation thread keeps a copy of each software framebuffer as it was when the last pass into it ended and was handed to the render thread. When the next pass into that framebuffer begins, the software framebuffer is compared with the copy. If they are equal, the GPU's enlarged framebuffer is still current and the pass draws on top of it. If not (erase, CPU writes, save state load, a pass that was aborted or not handed over), the software framebuffer is uploaded and enlarged, as every pass did before. The comparison is 256 KB per pass and replaces a hook for each way the framebuffer can change. It is also used at scale 1, so the comparison against the software renderer now covers passes that build on earlier ones.

**Deciding what can be displayed.** At the end of vertical blanking (`HWR_FrameStart`), the displayed software framebuffer is compared with the same copy. If equal, and the framebuffer is not rotated or 8bpp, the render thread is asked for an output copy and the frame gets a sequence number; otherwise the frame is shown from the software framebuffer, enlarged. Erase happens on the displayed framebuffer line by line after each line has been read, so a frame that is being erased while displayed still qualifies, and the erased framebuffer no longer does afterwards.

**Output copy.** The render thread runs the output pass (copy, plus gap filling if enabled) into a single-channel texture and reads back 352N by 256N words into one of two buffers. The VDP2 render thread waits for the sequence number it was given with the line.

**VDP2 (M4).** A line is first drawn exactly as before, into a temporary row. If enlarged sprite rows exist for it, the line buffers of the other layers are widened N times, and for each of the N output rows the sprite line buffer is rebuilt from the enlarged row by the existing `T_DrawSpriteData`, the window is applied (`ApplyWinWide`), and the existing `MixIt` runs at N times the width. So priority, colour calculation, colour offset, shadow and windows are the VDP2 renderer's own code, per output pixel. Otherwise the temporary row is enlarged as it is.

**Blocking.** At scale above 1 the emulation thread waits for room in the render thread's queue instead of dropping the pass (for at most 2 seconds). At scale 1 passes are still dropped.

### Thick lines

Lines and polylines are drawn as N lines side by side, extended at both ends, so a line covers the blocks its original pixels became. A horizontal or vertical line covers exactly what the software line covers, enlarged.

### Gap filling

Optional (`ss.vdp1.fill_gaps`), in the output pass only:

- A pixel qualifies if nothing drew it since its framebuffer last became the draw framebuffer, and pixels that were drawn since then lie on both sides of it, horizontally or vertically, with fewer than N pixels between them. It takes the value of the left (or upper) of the two.
- "Since it last became the draw framebuffer" is tracked with an epoch number stored with each pixel. Without it, games that do not erase leave old pixels in the gaps and nothing would count as undrawn; that was seen in Sonic R.
- The enlarged framebuffer itself is not changed, so later half-transparent or shadow primitives do not see filled pixels.
- It does nothing at scale 1, and cannot affect the emulated system.
- What it can get wrong: a gap narrower than one original pixel is filled even where the software renderer leaves a gap of a whole pixel there. That can only happen where the enlarged edges of two primitives come closer than their original ones, which the scaled rule allows by up to a pixel. Not seen; not searched for.

In three Sonic R frames at 4x: 582 to 1,048 pixels filled per frame, isolated holes 22, 7 and 6 before and 0 after, and no pixel changed that had been drawn.

### Would a separate geometric renderer be faster?

Yes for the GPU's share, but that share is not what limits the frame rate here. Measured on the Intel UHD at 4x, per frame or pass:

| | Sonic R | Burning Rangers | Leynos 2 |
|---|---|---|---|
| VDP1 render thread, building lines | 0.7 ms | 3.2 ms | 1.2 ms |
| VDP1 render thread, waiting for the GPU | 5.5 ms | 13.6 ms | 6.5 ms |
| VDP2 thread, whole frame | 17.1 ms | 15.4 ms | 11.7 ms |
| of which mixing | 8.3 ms | 8.8 ms | 2.5 ms |
| of which waiting for the output copy | 3.3 ms | 1.6 ms | 4.6 ms |

A geometric renderer would cut the two VDP1 rows, by a factor I estimate at 3 to 10 on the GPU row (one or two triangles per primitive instead of hundreds of thin quads, no discarded fragments). The VDP2 rows would be unchanged, and they are as large. What was done to the line method instead: the per-pass upload of the enlarged framebuffer (13 ms at 4x) was replaced by a GPU blit (0.5 ms), and the line quads were narrowed from about 6 to about 4 pixels, which was re-verified at 1x on all five games.

Wall-clock under the gdb harness (not a frame rate measurement): Sonic R, 6,100 frames, 164 s at 4x; Zen Nihon Pro Wres, 4,000 frames, 87 s at 1x and 294 s at 4x before the fixes to the wait loops and the row shortcut (not re-timed after).

### Results

1x comparison on the final code (narrower quads, kept framebuffers, epochs), all with zero mismatched pixels: Zen Nihon Pro Wres 11,397 passes, Leynos 2 13,189, Choro Q Park 7,199, Sonic R 3,599, Burning Rangers 4,199. The same five runs after the narrower quads alone also had zero.

Identity checks on the build with M3 and M4 (Zen Nihon Pro Wres, states and frames at frames 3,000, 6,500 and 9,000; this also ran the 1x comparison with "keep" for 9,000 frames):

| Check | Result |
|---|---|
| Savestates, unmodified tree against modified tree with `software` | Identical at all three frames |
| Savestates, `software` against `opengl` at scale 1 | Identical at all three frames |
| Savestates, `software` against `opengl` at scale 4 with gap filling | Identical at all three frames |
| Displayed frames, unmodified against `software`, and `software` against `opengl` at scale 1 | Identical at all three frames |
| Cross-mode savestate loads, `software` and `opengl` at scale 1, both directions | State and frame identical to the straight-through run |
| Cross-mode savestate loads, `software` and `opengl` at scale 4, both directions | States identical. Frame of `software` after loading a scale-4 state identical to the straight-through `software` run. |
| Displayed frame at scale 4 after loading a `software` state, against straight-through scale 4 | Different at the one frame compared. That build still had the wait-loop fault below, which makes some lines fall back to the software framebuffer at random; not repeated after the fix. |

Displayed frames at 4x were looked at in Sonic R (race, paused), Burning Rangers (training room) and Leynos 2 (first mission): VDP2 layers, half-transparent panels, mesh shadows, 2D sprites and lines are as in the software picture, with smooth polygon edges. A split view (`MDFN_SS_VDP2_SPLIT`, left half of each line from the software renderer) was used to tell real content from faults.

### Findings

- Extended colour calculation is on in Sonic R, and none of VDP2's special mixing modes other than gradation depends on neighbouring pixels, so only gradation is excluded from the enlarged mix (those lines are shown from the software framebuffer).
- The two wait loops (queue room, output copy) first counted wakeups instead of time. The semaphores accumulate posts, so the loops could give up at once. That showed as a few "dropped" passes at scale 4 and can make lines fall back at random. Fixed to use deadlines; dropped passes went to 0.
- Without `-ss.smpc.autortc 0` the test runs are not repeatable (the same frame number shows different game time), which is why the identity harness sets it.

### Known limitations

- A pass during which the CPU writes to the framebuffer, or that is aborted, is not handed to the GPU; that framebuffer is shown from the software renderer until a pass into it completes. The roadmap's finer handling (CPU writes as uploads) is not done.
- A partial erase makes the whole framebuffer upload again, losing the enlarged contents of the part that was not erased.
- Rotated and 8bpp framebuffers, VDP2's 704-wide modes and the gradation mode are shown from the software framebuffer, enlarged.
- The sprite window's effect on the other layers, and the choice of rotation parameters by sprite window, stay at the original resolution.
- Horizontal blend (`ss.h_blend`) is not applied at scale above 1.
- Anything else that draws into the output surface using original coordinates (light gun crosshairs) has not been adapted.
- The full VRAM snapshot is still sent with every pass.
- The VDP2 mix at scale N costs about N squared times the original. A row is only skipped when its sprite data equals the row above.

### Not yet verified

- Any GPU or driver other than the one Intel UHD; any platform other than Windows.
- Frame rate outside the debugger.
- Scales other than 4.
- Interlaced display modes, PAL, and games that change VDP2 resolution mid-game, at scale above 1.
- Whether the frontend's filters, shaders and recorders cope with the larger surface.
- Shadow in a real game (see the M2 follow-up).

### Testing aids

- `MDFN_SS_VDP2_SPLIT=1`: left half of each line from the software renderer.
- Statistics printed every 600 passes or frames: render thread time per pass, output copies made, VDP2 thread time per frame at scale above 1.
- `HWR_DumpRequest` and `MDFN_SS_VDP1_HWR_DUMP` as before; the dump now also has the output-pass result when gap filling is on.

### Next

1. Measure real frame rate, and decide from that whether the VDP2 mix needs work (skipping blocks that are uniform, or mixing on the GPU, which was M6).
2. CPU framebuffer writes and aborted passes as uploads instead of losing the pass.
3. A second GPU and a second platform.
4. Light gun crosshairs and horizontal blend at scale above 1.

---

## Fixes after first use at 4x: interlaced and hi-res output, cracks, speed

Reported after running Zen Nihon Pro Wres and Sonic R with `-ss.vdp1.renderer opengl -ss.vdp1.scale 4 -ss.vdp1.fill_gaps 1`:

1. Zen Nihon Pro Wres looked like it had scanlines instead of being an enlarged version of the software picture.
2. Sonic R still showed gaps between ground polygons now and then, especially while turning on the spot.
3. Speed was poor.

### Interlaced output (the scanlines)

The game runs VDP2 in an interlaced mode (480 lines). Mednafen's deinterlacers work on alternate rows of the surface: the current field is in rows 2y + field, and the other field's rows are filled in from the previous field (weave), from the current one (bob), or blended. At scale N each field line occupies N consecutive rows, so the deinterlacers overwrote parts of each line with the other field's old rows.

Fix: a new `EmulateSpecStruct` field, `InterlaceLineRows` (default 1), which the Saturn module sets to the output scale when interlaced. When it's above 1, `src/mednafen.cpp` deinterlaces each sub-row r on its own, through a view of the surface that starts at row r and has N times the pitch: within that view the layout is exactly the ordinary 1x interlaced one, so every deinterlacer setting works unchanged. Each sub-row has its own deinterlacer instance (they keep the previous field). The frontend creates the struct afresh every frame, so other modules always get 1.

Not changed: the frontend's scanline effect and some shaders offset by `InterlaceField` rows, which at scale N is a quarter of a line; not looked at.

### 704-wide (hi-res) modes

The same game draws its matches in VDP2's 704-wide mode, which the enlarged mix excluded, so the wrestlers came from the software framebuffer, enlarged. In that mode VDP2 shows each VDP1 pixel twice horizontally; the enlarged mix now does the same with the enlarged rows (the hi-res variant of the sprite decoder, applied to the enlarged row). The line buffers were enlarged to 704 x 8 entries. Only the 31 kHz "exclusive monitor" modes are still excluded.

### Cracks (the Sonic R gaps)

The earlier gap filling only considered pixels nothing had drawn. In Sonic R the gaps that show while turning are different: the ground is drawn from far to near, so a crack between two near polygons shows a farther polygon drawn earlier, not an undrawn pixel. A dump analysis found 885 to 1,894 such pixels per frame between two different primitives (a long diagonal seam across the ground among them), against a few hundred undrawn ones.

New rule, still applied to the output copy only:

- Each pixel now stores the number of the primitive that drew it (counted from the start of the framebuffer's epoch, in drawing order), instead of the line number. This is the third channel of the GPU framebuffer, which was only a debugging aid; instances gained a seventh attribute to carry it.
- A run of fewer than N pixels, horizontally or vertically, is filled when the pixels on both sides were drawn by two different primitives, both later than everything in the run (or the run was never drawn). Of the runs a pixel belongs to, the one bounded by the latest-drawn pair wins; the pixel takes the value of its left (or upper) neighbour.
- Runs with the same primitive on both sides are left alone: one primitive leaves no gaps of its own, so those are transparent texels or mesh. This also applies to undrawn pixels now, which the old rule did fill.

In five Sonic R frames while turning: 850 to 1,624 pixels changed per frame, every one of them inside a crack found by an independent Python check of the same rule, about 95% of the cracks changed (the rest, presumably, already had the value they would get), and no pixel of a same-primitive run changed. The diagonal ground seam is gone.

What it can get wrong: content that really is narrower than one original pixel and drawn before two different primitives on either side of it (a thin line seen through a narrow slit between two polygons, for example) is covered. The analysis also marked a few pixels at the edges of some rings in Sonic R as filled; whether those were real content was not determined.

### Speed

Measured outside the debugger for the first time, with a new environment variable `MDFN_SS_PERF` (frame rate and the emulation thread's waiting times every 600 frames, plus more detail in the existing reports). Method: a save state taken in the Sonic R race with the gdb harness, loaded through `-autosave 1`, then 30 to 45 seconds with `-sound 0 -nothrottle 1` (as fast as possible), on the Intel UHD / Core i3-1125G4 laptop.

Unthrottled frame rate (as fast as it will go), Sonic R race:

| Setting | Before | After |
|---|---|---|
| `software` | about 80 fps | about 80 fps |
| `opengl`, scale 4, gap filling | under 30 fps (the VDP2 thread needed 33 ms per frame) | 52 to 59 fps |
| `opengl`, scale 4, no gap filling | not measured | 54 to 58 fps |

Normal (throttled) running, frame rate over 600 frames:

| Game, scene | Scale 2 | Scale 3 | Scale 4 |
|---|---|---|---|
| Sonic R, race (gap filling on) | 59.8 | 59.8 | 59.8 (59.6 to 59.8 without gap filling) |
| Burning Rangers, training room (gap filling on) | not measured | not measured | 59.8 |
| Zen Nihon Pro Wres, match (704 x 480 interlaced; gap filling on) | 59.9 | 51.0 | 41.1 |

59.8 is full speed (the NTSC Saturn's 59.83 Hz). Unthrottled, Burning Rangers runs at about 107 fps with `software` and 68 fps at scale 4. Zen Nihon Pro Wres has little headroom even with `software` (about 64 fps unthrottled), and at scale 4 its output is 2816 x 1920.

Where the time went at the start, and what was done:

| Cost at 4x, before | Change | After |
|---|---|---|
| VDP2 mixing every output pixel: 16.4 ms per frame | A pixel whose enlarged sprite word equals the 1x line's word at that position comes out exactly as the 1x pixel (mixing only looks at a pixel's own entries, and the window only at the sprite word and x), so it's copied. The rest are gathered into the start of the line buffers, mixed in one go, and put back. A word already mixed for the same 1x pixel in an earlier row reuses that result, and so does a repeat within the row. | 7.8% of output pixels mixed; mixing 1.6 ms, comparing 3.1 ms |
| Comparing words one at a time | Specialised per scale; four words at once at 4x | (included above) |
| Output pass with gap filling: 6.0 ms; 1.4 ms without | Scale and filling built into the shader as constants (loops unrolled to the exact bounds, plain copy when not filling); only the 352N displayed columns; two pixels per fragment | 3.8 ms; 1.0 ms without |
| Reading back the output copy: about 3 ms | Packed two words per RGBA8 texel, read as BGRA bytes through pixel buffer objects | about 2.2 ms |
| VDP2 waiting for the output copy: 5.3 ms per frame | Output pass and read-back in 8 bands of 32 lines, each published as soon as it's copied; VDP2 waits only for the band its line is in. Passes are also handed to the render thread in pieces of 32 primitives at scale above 1 (with a `glFlush()` after each), so the GPU starts before the emulated VDP1 finishes. | 2.1 to 2.4 ms |

What's left at 4x with gap filling in that scene: the GPU draws for about 10 to 12 ms per pass with the line method, plus about 6 ms for the output copy, which makes the GPU the limit; the VDP2 thread needs about 13 ms per frame, of which about 4 ms is the 1x line it always drew.

### Changes

| File | Change |
|---|---|
| `src/git.h` | `EmulateSpecStruct::InterlaceLineRows`. |
| `src/mednafen.cpp` | Deinterlacing per sub-row when `InterlaceLineRows` > 1. |
| `src/ss/vdp2_render.cpp` | Sets `InterlaceLineRows`; enlarged mix for 704-wide modes; copy-or-mix per output pixel with result reuse (replaces widening the line buffers and mixing everything); `MDFN_SS_PERF` report. |
| `src/ss/vdp1_hwr.cpp`, `.h` | Primitive numbers per pixel and the new crack rule; specialised output-pass shaders; packed, banded read-back; passes handed over in pieces at scale above 1; timing of hooks and output copies. |

### Verification

- 1x comparison on the final code, all with zero mismatched pixels: Sonic R 3,599 passes, Burning Rangers 3,599, Zen Nihon Pro Wres 19,199, Leynos 2 20,999, Choro Q Park 10,199.
- Savestates at frame 3,000 of Zen Nihon Pro Wres, `software` against `opengl` at scale 4 with gap filling: identical.
- Interlaced output: the title screen and a match at scale 4 have no scanlines. A match frame at scale 4 was compared with the `software` frame from the same save state: same picture, smoother polygon edges at scale 4; both show the same combing on moving wrestlers, which is the weave deinterlacer combining two fields drawn at different moments (the `bob` deinterlacer avoids it).
- Cracks: the dump analysis above (five Sonic R frames). The looks were checked on stills only, not while playing.
- The speed changes to the VDP2 mix are exact by construction (identical inputs to the same mixing code); the displayed pictures were looked at, not compared pixel by pixel against the earlier version.

### Not yet verified

- Other GPUs and platforms, as before.
- Scales other than 2, 3 and 4 for speed; other than 4 for looks.
- Whether the frontend's scanline effect and shaders look right with interlaced output at scale above 1.
- Hi-res modes in other games.

---

## Measurement: drawing opaque primitives as triangles instead of lines

Question: is a geometric path (each sprite or polygon drawn as two triangles) worth building for scales above 1? The earlier estimate of 3 to 10 times cheaper GPU drawing had never been measured. The threshold set beforehand: go ahead if it's at least about 3 times cheaper, for opaque sprites and polygons only (primitives that read the framebuffer stay on the line method).

### Method

A measurement aid in `src/ss/vdp1_hwr.cpp`, on only when the environment variable `MDFN_SS_GEOTEST` is set (at scale above 1). For each pass, the render thread keeps the line instances it drew. It also records each opaque sprite and polygon (types 0 to 4, not reading the framebuffer) as two triangles, from the same enlarged vertices the line method uses. Once the GPU has finished the pass, it draws those primitives again into a scratch target, twice each, interleaved: as their line instances (one draw call) and as triangles (one draw call). Each draw is bracketed by GPU timestamps (`glQueryCounter`), and the faster of the two runs counts. The pass's full set of line instances is also drawn once, as a check against the real pass's GPU time. Nothing drawn this way is displayed. `MDFN_SS_GEOTEST_DUMP` names a directory for images of both versions every 300 passes. (The aid was removed again once the triangle path below was built; it was never committed.)

The triangle shader does what a real one would have to do per pixel: clipping, mesh, a texel fetch for the color mode (lookup tables read from VRAM), transparent pixels, Gouraud and half-luminance. It simplifies the mapping: textures are mapped affinely per triangle, not the VDP1's way; end codes are treated as transparent pixels; Gouraud is interpolated linearly.

Same save states and settings as the speed measurements (scale 4, gap filling on), Intel UHD laptop, 600 to 1,800 passes each:

| Game, scene | Opaque primitives per pass (their share of the pass's lines) | As lines | As triangles | Ratio | All of the pass's lines (check) | Real pass: render thread waiting for the GPU |
|---|---|---|---|---|---|---|
| Sonic R, race | 461 (100%) | 7.75 ms | 0.42 ms | 18.4 | 8.45 ms | 8.6 ms |
| Burning Rangers, training room (paused) | 510 (99.2%) | 7.03 to 7.06 ms | 0.53 ms | 13.2 | 8.0 to 8.1 ms | 4.6 to 4.7 ms |
| Zen Nihon Pro Wres, match | 366 to 407 (100%) | 4.03 to 5.02 ms | 0.28 to 0.33 ms | 14.4 to 15.1 | 5.2 to 7.3 ms | 4.3 to 5.2 ms |

Checks:

- Same pixels: in the dumps, the triangles cover 99.6% of what the lines cover in Sonic R, 99.998% in Burning Rangers and about 96% in Zen Nihon Pro Wres (the rest being edge pixels). The triangle images show the right textures and shading. The line images have wrong colors where lookup tables are used: replayed after the pass, their lookup-table rows have been reused. That doesn't change what they cost (the same lookups into a 16 x 1,024 texture).
- The replayed line drawing (8.45 ms for Sonic R) agrees with how long the render thread waits for the GPU in the real pass (8.6 ms). Burning Rangers waits less than its replay takes, but its render thread also spends 3.3 ms building lines while the GPU works, and the two add up to the replay time.
- Writes per pass: the lines write about 1.5 to 1.9 times as many fragments as the triangles (the extra pixel the VDP1 adds at each step, and neighbouring lines overlapping), and they also run the shader for the discarded pixels of each line's quad, about 4 pixels wide.

### Findings

- Opaque primitives are 13 to 18 times cheaper to draw as triangles, well past the threshold. The simplified mapping keeps the triangle figures a little low: the VDP1's quadrilateral mapping costs some arithmetic per pixel, but even 3 times the measured cost would leave a factor of 4 to 6. The comparison also favours the lines: they were replayed as one draw call, against hundreds in a real pass.
- In these three scenes almost every line belongs to an opaque primitive, so most of the pass's GPU time would go: at 4x, Sonic R from about 8.5 ms to about 1 ms per pass. The output copy (about 6.7 ms per displayed frame with gap filling) would then be the larger GPU cost. The render thread would also build about 460 primitives instead of about 14,500 lines (2.5 to 3.3 ms of CPU per pass now).
- Zen Nihon Pro Wres at 4x is mostly limited by its VDP2 thread (about 21 ms per frame), so a geometric path alone won't bring it to full speed.

Normal running without the variable is unchanged: Sonic R at scale 4 with gap filling, 59.7 to 59.8 fps.

### What a geometric path would have to handle

Noted for the decision (what was built is in the next section, which differs on coverage):

- The VDP1's texture mapping on distorted quadrilaterals: rows run between the two edges, so the texture coordinates are bilinear in the quad's two parameters, which a fragment shader can recover per pixel (inverse bilinear). Gouraud the same way.
- End codes when end code detection is on (a row stops at the second end code): find, on the CPU, the textures that have end codes in their rows (the line method already scans for them) and leave those on the line method, unless that turns out to be common.
- Primitives that read the framebuffer, self-intersecting quads, degenerate ones (lines and points): line method, in drawing order with the triangles.
- Coverage at the edges: triangles that share vertices meet without gaps, which may make most of the crack filling unnecessary for those primitives. At edges, the VDP1 draws both neighbours' edge pixels (the later one wins); triangles give each pixel to one of them. The difference is at most one enlarged pixel along edges, but it is a difference from the line method's output, so it needs a comparison of whole frames.
- 1x stays on the line method, which matches the software renderer exactly.

---

## Triangle path for opaque sprites and polygons (scale above 1)

New setting `ss.vdp1.triangles` (default on at first; off and labelled experimental since 2026-12-04, at the user's request, for known faults; only has an effect with `opengl` at scale 2 and above). Each opaque sprite or polygon is one GPU instance of two triangles. The fragment shader works out exactly which enlarged pixels belong to it, and what the VDP1 would put in each. Everything else stays on the line method, drawn in the same order. 1x is untouched.

### How a pixel is worked out

Everything is computed at the original size, from the original vertices (at the centers of their pixels), for the center of each enlarged pixel:

- Coverage: the quadrilateral expanded by half an original pixel horizontally and vertically (the Minkowski sum with a 1 x 1 square: inside the bounding box grown by half a pixel, and no more than (|n.x| + |n.y|) / 2 outside any edge with unit normal n). That's what the VDP1's lines cover at 1x, with the pixels they pass through and the extra pixel at each step. A rectangle covers exactly the blocks of its original pixels, so the special case for rectangles in `ScaleVerts()` isn't needed here.
- Texture and Gouraud: the VDP1 draws a quadrilateral as lines from edge A-D to edge B-C, so texture coordinates are bilinear in the quad's two parameters (s along the lines, t along the edges). The shader inverts the bilinear map, then applies `VileTex`'s stepping rules at that fractional position: texture rows over the dmax + 1 lines, texels along a line as long as the line through that point. The enlarging and shrinking cases each have their own rounding, plus high-speed shrink with the even/odd select. Gouraud follows `GourauderTheTerrible` the same way: stepped along each edge, then along the line between the two values reached. At original pixel centers this gives the VDP1's own texels and shades; an unscaled sprite comes out exactly as its enlarged original.
- Overdraw: where a quad's lines are packed closer than a pixel, the VDP1 draws a pixel several times and the last line wins. The shader moves t forward by half a pixel less half the line spacing, measured across the lines.
- Lookup tables (color mode 1) are read from the GPU's copy of VRAM. That copy is exactly what the VDP1 used, because a primitive with VRAM written during it is never drawn this way.

Drawn line by line instead: primitives that read the framebuffer (half-transparency, shadow, MSB on); quads that aren't convex or have no area; textures with two or more end codes in a row while end codes are on (at the second, the VDP1 stops the line); VRAM written while the primitive was drawn; color modes 6 and 7. Switching between the two kinds flushes the waiting batch, to keep the drawing order. Share drawn as triangles: Sonic R race 87% (7% no area, 6% not convex), Burning Rangers 95%, Zen Nihon Pro Wres 95%.

Tried and dropped:

- Coverage through the enlarged vertices, exact on the outline. Shared edges meet, but Sonic R's ground polygons don't share vertices; they only meet at 1x through the VDP1's half-pixel of extra coverage. That version had more cracks than the lines.
- Linear Gouraud interpolation, rounded once. Whole areas came out one step off the VDP1's twice-rounded value.
- Keeping a line batch and a triangle batch open together (overlapping bounding boxes forcing a flush), and streamed buffer uploads. Neither changed the frame rate. The time inside the flushes was the driver making the render thread wait for the GPU, not CPU overhead.

### Results

Same frame from the same save state (120 frames after it), `software` vs `opengl` at scale 4 with gap filling; "centre" is the share of original pixels whose enlarged block has at least one of its 4 central pixels equal to the software pixel, "block" the share whose whole block is equal (on the displayed picture, VDP2 layers included):

| Game | Lines: centre | Triangles: centre | Lines: block | Triangles: block |
|---|---|---|---|---|
| Sonic R, race | 90.3% | 93.8% | 73.2% | 73.9% |
| Burning Rangers, training room | 86.6% | 93.4% | 43.6% | 51.0% |
| Zen Nihon Pro Wres, match (704 x 480) | 93.4% | 94.9% | 82.7% | 85.5% |

HUD sprites in Sonic R match the enlarged software picture exactly. The differences are on 3D surfaces, which are sampled more finely at scale 4, as with the lines.

Cracks: four frames of Sonic R turning on the spot (the spin run used before), with crack pixels counted before the output pass: 997 to 1,171 per frame with lines, 694 to 883 with triangles. What's left is scattered single pixels on model edges and distant ground, which gap filling covers. The long ground seams are gone.

Speed at scale 4 with gap filling, normal (throttled) running, 600-frame intervals, Intel UHD laptop:

| Game, scene | Frame rate, lines | Frame rate, triangles | Render thread waiting for the GPU per pass, lines | ...triangles |
|---|---|---|---|---|
| Sonic R, race | 59.7 to 59.8 | 59.8 | 14.0 ms | 5.0 ms |
| Burning Rangers, training room | 59.8 | 59.6 to 59.8 | 8.5 to 9.3 ms | 4.3 to 4.4 ms |
| Zen Nihon Pro Wres, match | 41.4 | 41.9 | 6.9 to 7.7 ms | 3.6 to 3.7 ms |

The frame rate doesn't change on this machine. Sonic R and Burning Rangers were already at full speed. Unthrottled, Sonic R runs at about 58 to 59 fps either way, limited by the emulation itself (the software renderer always runs too) and the VDP2 thread. The wrestling game is limited by its VDP2 thread. What the triangles buy here is GPU headroom, better fidelity and fewer cracks. The output copy took about 0.5 ms longer per frame with triangles (6.7 to 7.3 ms); not investigated. At scale 8, Sonic R ran below 15 fps both ways.

### Verification

- 1x comparison, all with zero mismatched pixels: Sonic R 3,595 passes, Burning Rangers 3,594, Zen Nihon Pro Wres 19,199, Leynos 2 20,988, Choro Q Park 10,186. This run dropped 4 to 13 passes per game (the render thread fell behind; those passes aren't compared), against none before; the only 1x code change is a check for waiting triangles before each line. Cause not determined.
- Pictures: the three frames above, looked at side by side and compared pixel by pixel; stills only, not played.

### Not yet verified

- Games with many half-transparent primitives, distorted sprites with end codes, high-speed shrink on shrinking lines, mid-primitive VRAM writes (all fall back, but the mix of the two paths hasn't been looked at in such scenes).
- Other GPUs.
- Whether gap filling is still worth having on with triangles.

### Fix: black band on wrestlers' faces (triangles with two vertices in one place)

Reported in Zen Nihon Pro Wres, Training Mode: a black band across the player's eyes, and a brownish forehead, with `ss.vdp1.triangles 1` only. The heads are built from small lookup-table polygons, many of them triangles stored with C = D. The shader finds t by solving a quadratic. When an edge has no length, the line at that end of the quadrilateral is a single point, so that value of t (1 for C = D, 0 for A = B) is always a root. When both roots were within 0...1, the shader took the first one, often that false root. It then sampled the texture's last rows, which in these textures are very dark (black after Gouraud shading).

Found by sending ranges of primitives (by lookup-table address, stable from pass to pass) back to the line method until the band went away, then reproducing the shader's root choice in Python on the logged primitives.

Now: the root nearer to 0...1 as before, except when both are within 0.25 of it; then the root whose point in the quadrilateral is nearer to the pixel. The roots are computed in the form without cancellation. Choosing by distance everywhere was tried first and was worse: on Sonic R's thin road slivers (half a pixel wide or less), neither root is close for the pixels beside them, and the old choice (the line whose extension passes through the pixel) is what matches the VDP1's extra pixels.

Same frames as the table above, centre measure: Zen Nihon Pro Wres 94.85% -> 95.06%, Sonic R 93.54% -> 93.54%, Burning Rangers 93.37% -> 93.42%. The face matches the line method again. Shader only; 1x is unaffected.

---

## Fix: lines in mesh shadows with gap filling

Reported in Sonic R at scale 4 with gap filling (`ss.vdp1.triangles 0`): dark lines and specks in the mesh shadow under Sonic, not in the software picture.

Cause: the gap filling in the output pass. Mesh holes are whole original pixels, but the enlarged edges of later primitives (here Sonic's shoes) cut through them. What's left of a hole between a shadow pixel and a shoe edge is narrower than one original pixel and bounded by two different primitives drawn later than the ground showing through, so it was taken for a crack and filled with the shadow's black. With gap filling off, the shadow was clean.

Now the output pass reads the mesh bit of each pixel's category (`CAT_MESH`, already stored for the comparison statistics). In a mesh hole (odd original pixel), runs bounded by a mesh primitive's pixel aren't filled: the mesh primitive never draws there, so it isn't a gap. Fill shader only; 1x and the drawing itself are unchanged.

### Verification

- Sonic R race save state, frame 120, `opengl` scale 4, gap filling on, triangles off: the shadow under Sonic is identical, block for block, to the same frame with gap filling off (no black in hole pixels), and the dark smears along the shoes are gone. Gap filling still changes 918 pixels in that frame (1,201 before); the 283 no longer changed were all in mesh holes.
- Stills only, one game; not looked at with triangles on, nor in other games' mesh shadows.

---

## Enhancement: mesh drawn half-transparent (`ss.vdp1.mesh_blend`)

New setting `ss.vdp1.mesh_blend` (default off; only with `opengl` at scale 2 and above, where the GPU picture is displayed). Games use the VDP1's mesh mode (bit 8 of the command's mode word: only every other pixel is drawn, in a checkerboard) for shadows and see-through effects; on a CRT over composite the checkerboard blurs into a half-transparent look, at 4x on a sharp display it doesn't. The mesh bit makes these primitives exact to find; nothing has to be guessed from the picture.

With the setting on, a mesh primitive (without MSB on) is drawn at every pixel, as the average of the two values the mesh would leave there: the pixel as the VDP1 would draw it (Gouraud and the color calculation mode applied), and what was under it. That's only possible where both are RGB words (MSB set). Where the pixel is a palette code, or what's under it isn't RGB (nothing drawn there by the VDP1, so a VDP2 layer shows through, or a palette pixel), the checkerboard is kept for that pixel (later mixed by the VDP2 renderer instead; see the next section).

How it's drawn:

- The framebuffer under the primitive's bounding box is copied once before it, and every line of the primitive reads that copy. The VDP1 draws some pixels more than once within a primitive (the extra pixel at each step, lines packed closer than a pixel), and at 4x the overlaps differ from 1x; reading one copy makes each pixel's result the same however often it's drawn, so there are no darker lines where lines overlap.
- Mesh primitives go to the line method (the triangle path turns them down, counted with the ones that read the framebuffer). The share of mesh primitives is small in the games tried.
- Mixed pixels are stored without the mesh bit in their category, so gap filling treats them like any other pixel (see the mesh-shadow fix above).
- 1x and the setting off are unchanged.

### Results

Same save states, frame 120, scale 4, gap filling on:

- Sonic R race: the shadow under Sonic is an even darkening of the track, with triangles on and off. It's the only mesh primitive in the frame (8,428 enlarged pixels changed, all under Sonic). The shadow's outline has steps one texel wide, as in the software picture: it's a textured sprite.
- Burning Rangers training room: the shadows under the characters are mixed (8,546 pixels changed).
- Zen Nihon Pro Wres match: the wrestlers' shadows keep the checkerboard. The ring mat under them appears to be a VDP2 layer, so there's no VDP1 pixel to mix with (2,816 pixels changed, where the shadows overlap VDP1 pixels).
- Off, the Sonic R frame is identical to the build before the change.
- 1x comparison, zero mismatched pixels: Sonic R 3,592 passes, Burning Rangers 3,599.

### Not done

- Mesh over VDP2 layers: done in the next section.
- Stills only; not played. Not tried in other games.

---

## Enhancement: mesh mixed by the VDP2 renderer where the VDP1 can't (`ss.vdp1.mesh_blend`, continued)

Zen Nihon Pro Wres' shadows kept the checkerboard. The VDP1 framebuffer under one of them, from the software renderer at the same frame: the shadow is palette words (`0x2401` to `0x240E`), and its holes are either 0 (nothing drawn; the ring mat is a VDP2 layer) or other palette words (`0x15xx`). Palette codes can't be averaged in the VDP1 framebuffer; their colors are only known once the VDP2 looks them up. So these meshes are now mixed by the VDP2 renderer, as part of the same setting.

What the VDP2 renderer needs for such a pixel is two sprite words: the mesh's and what's under it. Only one is in the framebuffer, but a mesh supplies the other one original pixel away: next to a pixel of the mesh is a hole, and next to a hole a pixel of the mesh. So:

- GPU, line shader: where a mesh primitive can't be mixed in the framebuffer, it's drawn as a mesh as before, but its pixels are marked (`CAT_MESHAREA`, bit 8 of the category channel, above the 8 bits of category), and so are its holes: they're written back unchanged from the copy of the framebuffer made before the primitive, with only the mark added (primitive number and epoch kept, so gap filling sees them as before).
- GPU, output copy: with the setting on, each row of the packed output copy is followed by a bitmap of the marked pixels, one bit per pixel (352 x scale / 16 words; 6.25% more to read back). `HWR_DisplayRows()` gives its position.
- VDP2 renderer, enlarged mix: after a row is mixed as before, each marked pixel whose sprite word differs from the word one original pixel (scale words) to its right (or else to its left), that one also marked, is mixed again: both words, each with this pixel's own entries in the other layers' line buffers, in pairs; the output is the average of the two results (per 8-bit component). Results are kept per 1x pixel and pair of words for the following rows, like the existing cache. The shortcut for rows equal to the row above also compares the bitmap.
- Gap filling: never copies from a marked pixel (the copy wouldn't be marked, and would show the mesh's color as is).

The bitmap is made from the marks of the pixels as drawn, not as gap filling leaves them. Working that out (whether a filled pixel was filled from a marked one) made the output pass about 4 ms slower in the wrestling game, as much as the rest of it; with the rule above, gaps are next to never filled inside a mesh.

### Results

Same save states, frame 120, scale 4, gap filling and triangles on:

- Zen Nihon Pro Wres match: the shadows under the wrestlers are an even darkening of the ring mat. A few short dashes remain along the bottom edge of a shadow, where a partly covered original pixel has no marked neighbour beside it; the unmixed picture has the same dashes as part of the checkerboard.
- Sonic R and Burning Rangers: identical to the previous section's frames (their meshes are mixed in the framebuffer, RGB over RGB).
- Setting off: all three frames identical to the build before.
- 1x comparison, zero mismatched pixels: Sonic R 3,592 passes, Burning Rangers 3,599.

Speed, scale 4, gap filling and triangles on, 600-frame intervals, Intel UHD laptop:

| Game | Setting | Output copy | Frame rate |
|---|---|---|---|
| Zen Nihon Pro Wres, match | off | 7.2 to 7.3 ms | 40.7, 41.5 |
| Zen Nihon Pro Wres, match | on | 7.5 to 7.6 ms | 39.1, 39.8 |
| Sonic R, race (triangles off) | off | 6.7 ms | 59.8 |
| Sonic R, race (triangles off) | on | 6.7 ms | 59.8 |

The wrestling game is limited by its VDP2 thread, which now waits about 1 ms longer per frame (the output copy is ready later, and the mixing of mesh pixels).

### Not done

- Marked pixels with no marked neighbour beside them, left or right (partly covered pixels at a mesh's edges) keep the mesh's look. The rows above and below could be used too, but the next line's rows may not have been read back yet.
- Overlapping meshes mixed in the framebuffer (RGB over RGB) darken twice, where the VDP1 would draw the second over the first at the same pixels.
- Stills only; not played. No other games.

---

## L1: libretro port, first step: the renderer in beetle-saturn-libretro at 1x

**Date:** 2026-12-03
**Status:** done on Windows (MSYS2 MINGW64, GCC 16.2.0, AMD Radeon RX 9070 XT, driver 25.10.36.251110), in `C:\Code\beetle-saturn-libretro`. The GPU framebuffer matches the software one exactly in every compared pass, and savestates and displayed frames are identical to the unmodified core. Enlarged output (VDP2), the deinterlacer changes and the Linux build are later steps.

Goal of the port: the fork's renderer in the libretro core, to run in Batocera v44 on x86_64 PCs. Decisions (user): upstream quality, so that tree's `AGENTS.md` applies (C89 for new files, no locks or sleeps, nothing allocated during play, a test with every change, Linux and MinGW builds); Linux builds in WSL2; Windows RetroArch first.

### What the libretro tree is

Not the stock beetle-saturn: the Saturn core has been converted to C (`vdp1.c`, `vdp2_render.c`, `ss.c`), with SH-2/SCU/SCSP JITs and lock-free threading (`retro_atomic`, eventcounts). `vdp1.c` is a close translation of the fork's base `vdp1.cpp` (same `DoDrawing` coroutine on `__COUNTER__` labels), so the hooks go where they went. `vdp2_render.c` is about 60% larger than the fork's base and restructured, so the VDP2 part of M4 is a merge by hand. It also has features of its own that touch this work: a software "improved mesh transparency" (mesh pixels to a side buffer, `MeshFB`), an alternate framebuffer for the other double-interlace field (`AltFB`), its own deinterlacers, and a zero-copy frame lend path.

### Changes (all in beetle-saturn-libretro)

| File | Change |
|---|---|
| `mednafen/ss/vdp1_hwr.c`, `.h` (new) | The renderer, translated to C89 from `vdp1_hwr.cpp`. Exported as `VDP1_HWR_*`. |
| `mednafen/ss/vdp1_glctx.c`, `.h` (new) | Offscreen OpenGL 3.3 core context of the core's own: WGL on a hidden window on Windows; EGL on the surfaceless platform, else the device platform, else the default display, on Linux. Libraries loaded at run time (nothing linked). Replaces `MDFND_OSGL_*`. |
| `mednafen/ss/shaders/*.glsl` (new), `mednafen/ss/vdp1_hwr_shaders.h` (generated), `tools/gen_vdp1_hwr_shaders.py` (new) | The six shaders, unchanged, as files; the header holds them as arrays of one string literal per line (C89's literal length limit; whole lines can be replaced for the output pass's constants). |
| `mednafen/ss/vdp1.c` | The same hooks as the fork's `vdp1.cpp`, each `if(MDFN_UNLIKELY(VDP1_HWR_Active))`. The C port has no "drawing interrupted" block in `StartDrawing()`, so the abort check is added there. |
| `mednafen/ss/ss.c` | `VDP1_HWR_Init()` after `VDP1_Init()`, `VDP1_HWR_Kill()` before `VDP1_Kill()`; improved mesh forced off while the renderer is active. |
| `libretro.c`, `libretro_core_options.h`, `libretro_settings.c`, `.h` | Core option `beetle_saturn_vdp1_renderer` (`software`/`opengl`), read at load. Scale, gap filling, triangles and mesh blend exist as settings (default 1/off/on/off) but have no options until the VDP2 part is ported. |
| `Makefile`, `Makefile.common`, `mednafen_saturn_hw_libretro.info` (new) | `make HAVE_VDP1_HWR=1` (off by default) builds the renderer in, as a core of its own: `mednafen_saturn_hw_libretro`, library name "Beetle Saturn HW" (user's choice, so it installs beside the plain core; the Makefile already named `HAVE_OPENGL` builds `mednafen_saturn_hw`). The default build is the stock core, without the renderer's code. `-ldl` on Linux. The `.info` file is the stock one with the new names, for RetroArch's `info` folder. |
| `tools/headless_runner.c` | Windows: pins the core's `time()` imports (an import table patch) to the clock `faketime.c` gives, so runs are reproducible there too; `RUNNER_REALTIME=1` turns it off. |
| `tools/vdp1_hwr_test.sh` (new) | The test; see Results. |

### How the translation differs from the fork

- **Hand-over.** The fork's mutex-protected queue of growable `std::vector` buffers became a ring of 32 slots of 1 MiB, allocated at load, with an acquire/release cursor each way and an eventcount to park on. A pass that outgrows a slot continues in the next one (the render thread already carried passes over pieces). A GPU primitive still being drawn moves along to the new slot with the VRAM and FBCR writes made during it, which must follow its record. The output copy request goes into the slot ahead of such a primitive.
- **Waits.** No timeouts: the emulation thread waits for a free slot (scale above 1 only; at 1 the pass is dropped) and the VDP2 side waits for an output band, each on an eventcount, prepare / recheck / commit. The fork's 2 s and 1 s deadlines are gone; the render thread always answers.
- **Statistics.** Printed by the render thread every 600 passes (it owns them); the emulation thread's counters (skipped, dropped, software copies by reason) travel in the end-of-pass record. Final statistics are printed after the thread is joined.
- **Smaller.** At scale above 1 the end-of-pass record no longer carries the software framebuffer (only the comparison needs it). Output read-back buffers are allocated at start, not at first use.
- **Left out:** the debugging dumps (`MDFN_SS_VDP1_HWR_DUMP`, `HWR_DumpRequest`) and the `MDFN_SS_PERF` timings of the emulation thread's hooks. `MDFN_SS_VDP1_HWR_FORCEMODES` is kept.

### Findings

- **The C port's VDP1 is the fork's VDP1** as far as the shaders can tell: zero mismatches with no shader change. With improved mesh off, its `PlotPixel` is the original's; `AltFB` is only written in double-interlace, which the GPU path leaves to the software framebuffer.
- **Improved mesh would break the comparison** (mesh pixels go to `MeshFB` instead of the framebuffer), and at scale above 1 it overlaps `mesh_blend`. It is forced off while the renderer is active.
- **Every VDP1 write in the C port goes through `VDP1_Write8_DB`/`VDP1_Write16_DB`** (checked: no direct DMA path into VRAM), so the VRAM mirror stays exact.
- **First run on an AMD GPU.** No driver issue was seen; in particular not the Intel two-render-target ordering fault (the renderer still uses one target).
- **Runs on Windows weren't reproducible**: the SMPC auto-RTC reads `time()`, and the tree's `faketime.so` is an `LD_PRELOAD` shim. With the import pinned, two runs of the unmodified core agree on every savestate and frame hash.
- **The test script boots a generated audio CD**, so it needs no game: the BIOS intro (polygons, Gouraud polygons and distorted sprites, scaled sprites) and the CD player (half-transparent normal and scaled sprites, the clock). The games are in `C:\roms\saturn` on this machine; RetroArch is in `C:\RetroArch-Win64`, whose `system` folder lacked `mpr-17933.bin` (copied from "Sega Saturn BIOS (EUR).bin", same MD5).

### Results

`sh tools/vdp1_hwr_test.sh 3000` (MSYS2 MINGW64), all passing:

| Check | Result |
|---|---|
| Savestate and frame hashes, `software` against `opengl` (every 500 frames and every frame) | Identical, 3,005 hashes |
| `opengl` at 1x | 1,581 passes compared, 311,323 primitives (3.2 million lines), 0 mismatched pixels, 0 dropped |
| `opengl` at 1x with `MDFN_SS_VDP1_HWR_FORCEMODES=1` | 0 mismatched pixels (1,154 passes in 3,000 frames; 2,325 passes and 489,099 primitives in a 6,000-frame run, every category including Gouraud polygons that read the framebuffer) |

Games, `opengl` at 1x, 10,000 frames each from power-on with no input (BIOS, title, attract mode), headless runner:

| Game | Passes compared | GPU primitives (lines) | Software copies | Mismatched pixels |
|---|---|---|---|---|
| Sonic R (USA) | 4,665 | 1,660,505 (14.9 million) | 0 | 0 |
| Burning Rangers (USA) | 1,696 | 331,756 (3.4 million) | 980 (coordinates out of range) | 0 |
| Choro Q Park (Japan) | 9,656 | 108,661 (1.0 million) | 0 | 0 |
| Zen Nihon Pro Wres featuring Virtua (Japan) | 9,656 | 638,249 (5.3 million) | 904 (framebuffer mode) | 0 |

Sonic R's attract mode has half-transparent normal and scaled sprites (2,910), Gouraud polygons that read the framebuffer (83) and mesh sprites (4,197); Burning Rangers and Zen Nihon Pro Wres have mesh distorted sprites. Sonic R, 6,000 frames: savestate and frame hashes identical with `software` and `opengl` (6,012 hashes).

Also checked once by hand: savestate and frame hashes of the unmodified core (built from the tree's `HEAD` in a separate worktree) against the modified core with `software`: identical. The hooked files compile with `HAVE_VDP1_HWR` off. The new files compile without warnings with `-Wall -Wextra`, and with `-std=c89 -pedantic` apart from `long long`, which the tree uses throughout.

The test fails when it should: with each line made one pixel longer (`IN_X1`), check 2 reported 200,732 mismatched pixels and check 3 380,353, and check 1 still passed (the GPU never touches emulated state).

Unthrottled, the 3,000 frames take about 8 s with either renderer (370 to 380 fps); the render thread waits about 1.3 ms per pass for this GPU.

### Not yet verified

- Linux: not built; the EGL path has never run. MinGW cross-build from Linux not done.
- RetroArch itself (installed in `C:\RetroArch-Win64`, not yet run with the core; only the headless runner so far), and Batocera.
- Games beyond their attract modes (no input yet). Whether mid-sprite VRAM writes and high-speed shrink occurred is not known (the statistics don't count them).
- Fallback when OpenGL can't be had (no machine without it to hand); the path logs a warning and leaves the software renderer.

### Next

1. Linux build in WSL2 (and the MinGW cross-build there), the test on the EGL path.
2. Run in RetroArch on Windows with games.
3. VDP2 enlarged output (M4's VDP2 half) merged into `vdp2_render.c`; output geometry up to 704N x 576N; the frame lend path; then the scale, gap filling, triangles and mesh blend options.
4. Deinterlacing per sub-row and the adaptive deinterlacer, in the libretro core's own deinterlacer.

---

## L3: libretro port: enlarged output through VDP2

**Date:** 2026-12-04
**Status:** done on Windows (MSYS2 MINGW64, AMD Radeon RX 9070 XT), in `C:\Code\beetle-saturn-libretro`, uncommitted. With `beetle_saturn_vdp1_renderer=opengl` and `beetle_saturn_vdp1_scale` above 1x, the picture is that many times larger and the VDP1 layer comes from the GPU. Interlaced modes work with every deinterlacer setting (the per-sub-row part of the fork's deinterlacing, planned for L4, was needed here). L2 (Linux) was skipped for now: WSL2 still had no distribution installed.

### What the user sees

- New core options, read when a game is loaded: `beetle_saturn_vdp1_scale` (1x to 8x, default 1x), `beetle_saturn_vdp1_fill_gaps` (default off), `beetle_saturn_vdp1_triangles` (default off and labelled experimental, at the user's request: it has known faults; the fork's `ss.vdp1.triangles` was changed to match the same day), `beetle_saturn_vdp1_mesh_blend` (default off). They only matter with the OpenGL renderer; at 1x it still only compares.
- The output is N times larger than the original in each direction (base and maximum geometry reported that way); aspect ratio unchanged.
- Unlike the fork, the size follows whether the renderer came up: if OpenGL fails, the core runs at 1x with the software renderer, rather than showing the software picture enlarged.
- Horizontal blend is not applied above 1x (as in the fork).

### Changes (all in beetle-saturn-libretro)

| File | Change |
|---|---|
| `mednafen/ss/vdp2_render.c` | Line buffers `LB` and `MixIt_NullRow` sized 704 x 8 when built with `HAVE_VDP1_HWR` (704 otherwise). `OutScale`, set in `VDP2REND_SetGetVideoParams()` from `VDP1_HWR_OutScale()`. At scale above 1, `DrawLine()` draws the line at 1x into `ScaleTmp` as before; then `DrawLineWide()` mixes the enlarged sprite rows (the fork's M4 mix: copy where the enlarged word equals the 1x word, per-1x-pixel result reuse across rows, repeats within a row, row reuse when equal to the row above, mesh pairs for `mesh_blend`; `WideGather` specialised per scale and for 704-wide modes as an X-macro, since this file is C); `EnlargeLine()` enlarges the rest; `MirrorLineScaled()` is the "off" deinterlacer's line mirror; `EndFrame()` blanks undrawn lines' rows. Skipped (enlarged 1x line instead) for gradation, the 31 kHz modes, 8bpp framebuffers and the other field's line of the "progressive" deinterlacer. All of it under `#ifdef HAVE_VDP1_HWR` and `OutScale > 1`. Test aid `MDFN_SS_VDP2_WIDE_BRUTE`. Statistics line at `VDP2REND_Kill()`. |
| `mednafen/ss/vdp2_render.h`, `vdp2.c` | `VDP2Rend_LIB::vdp1_wide_seq`, filled after `VDP1_GetLine()` from `VDP1_HWR_DisplaySeq()` when the renderer is active. |
| `mednafen/ss/vdp1_hwr.c`, `.h` | `VDP1_HWR_OutScale()`: the scale when the renderer is active, else 1 (macro `1u` in builds without it). |
| `libretro.c` | `out_scale` taken at `alloc_surface()`; surface 704N x 576N; geometry, pitch, overscan mask and the first scanline scaled when pushing; `input_set_geometry()` keeps original units. Interlaced frames aren't lent at scale above 1 (a bob-folded loan can't hold row blocks). Deinterlacing per sub-row (`deint_process()`): each sub-row r through a view starting at row r with N times the pitch, so the 1x layout and every existing deinterlacer apply unchanged; seven more `Deinterlacer` instances keep each sub-row's previous field. The four options. |
| `libretro_core_options.h` | The four options (under `HAVE_VDP1_HWR`); the renderer option's text says what scale above 1x does. |
| `mednafen/ss/smpc_iodevice.c` | Light gun crosshair: each of its pixels drawn as an N x N block. |
| `tools/headless_runner.c` | `RUNNER_DUMP` writes only the last frame (it wrote every frame, three bytes per `fwrite`, which made timed runs at 4x look slow). |
| `tools/vdp1_hwr_test.sh` | Checks 4 to 7 (below). All runs now keep the runner's stdout (hash lines) and stderr (the core's log) apart: merged, the log could cut a hash line, which made check 1 count 3,005 hashes instead of 3,006 and, once, failed the new size check. |

### How it differs from the fork

- **Units.** `DisplayRect` and `LineWidths` stay in original units; only the surface is enlarged, and `libretro.c` multiplies what it reports and pushes. (The fork scaled `DisplayRect` and wrote `LineWidths` per output row.) So the deinterlacer, the input mapping and the crosshair maths are untouched.
- **Deinterlacing.** The fork did it in the frontend (`MDFNI_Emulate`, `InterlaceLineRows`); here in `libretro.c`, same method. The tree's `Deinterlacer.c` has an upscale shift of its own (from beetle-psx, fixed at 0) but it only handles powers of two and its FastMAD only keeps the first row of each block, so it isn't used.
- **No timing.** The fork's `WideT[]` microsecond timings and `MDFN_SS_PERF` report are left out; the runner's frame rate is the measure.
- **Dropped:** the call to `ReorderRGB()` after each mix (this tree's `MixIt()` writes the surface format itself), and the fork's padding to an even count for it.

### Results

`sh tools/vdp1_hwr_test.sh 3000`, all passing, about 2.5 minutes:

| Check | Result |
|---|---|
| 1. `software` against `opengl` at 1x, savestates and frames | Identical, 3,006 hashes |
| 2. `opengl` at 1x | 1,581 passes, 0 mismatched pixels |
| 3. 1x, all write modes forced | 1,148 passes, 0 mismatched pixels |
| 4. 2x with gap filling and mesh blend: savestates against `software` | Identical |
| 5. 2x: every frame twice the software size; second run | 3,000 frames, identical; 647,877 lines with enlarged sprite rows |
| 6. Every output pixel mixed (`MDFN_SS_VDP2_WIDE_BRUTE=1`) against the normal mix, at 2x, 3x (mesh blend) and 4x (triangles) | Identical frames at each scale |
| 7. 2x with the frontend's buffer lent every frame | 2,999 frames zero-copy, no write outside the loan, frames identical |

Check 6 is the one that tests the mix: the brute-force run mixes every pixel, including the 96 to 99% whose sprite word equals the 1x line's, so it checks the enlarged mix against the 1x `MixIt()` result as well as the copying and reuse. It fails when it should: with the background entries shifted by one pixel in `WideMixEntries()`, 1,144 of 1,500 frames differed.

By hand, with the headless runner:

| Check | Result |
|---|---|
| Brute-force against normal mix, Zen Nihon Pro Wres, 9,500 frames at 3x and at 4x, mesh blend on (5,555 frames interlaced 704 x 480, i.e. 2816 x 1920 at 4x) | Identical, 2,374 distinct frames each |
| The same, Sonic R, 6,000 frames at 2x, mesh blend and gap filling on | Identical, 2,629 distinct frames |
| Savestates, `software` against 4x with gap filling and mesh blend, audio CD, 3,000 frames | Identical |
| Each deinterlacer setting (weave, bob, bob offset, FastMAD, off, progressive) at 2x against `software` on a Zen Nihon frame with no GPU-drawn detail (fade of the SEGA logo, interlaced 704 x 480, frame 14,500) | Every 2 x 2 block equals the software pixel, all six; weave shows the same field combing as software |
| Stock build (no `HAVE_VDP1_HWR`) with these changes, against the unmodified upstream core `7126d65`: audio CD 3,000 frames, Sonic R 6,000 | Identical savestates and frames |
| Beetle Saturn HW with `software` against upstream, Sonic R 6,000 frames | Identical |
| `tools/check_lockfree.py` (stock build, in a separate worktree; `--zstd-library` from MSYS2) | All passed, including the VDP2 renderer thread test |

How close the enlarged picture is to the software one, sampling the top-left pixel of each block: CD player at 2x, 0.10% of pixels differ and 0.29% of blocks have detail inside; Sonic R race at 4x, 36% differ and 51% have detail (textures and edges drawn at 4x). Pixels mixed again rather than copied: 0.9% (CD player, 2x), 2.6% (Zen Nihon, 2x), 4.0% (Sonic R, 4x).

Speed, unthrottled, from power-on (so including the BIOS): Sonic R 6,000 frames, `software` 261 fps, 1x 258, 2x 255, 4x with gap filling 240; Zen Nihon Pro Wres 9,000 frames, `software` 275 fps, 2x 256, 2x bob 250. This machine is far faster than the fork's laptop; real-time speed is not a concern here.

Looked at: the CD player at 2x, Sonic R's race demo at 4x (smooth polygon edges, sharp textures, VDP2 background enlarged; mesh shadows as a checkerboard, and half-transparent with mesh blend), Zen Nihon's interlaced 704-wide title at 2x (no scanlines) and with bob (1408 x 480).

### Findings

- The tree's `MixIt()` writes the surface format directly and has no pair requirement, so the enlarged mix calls it as it is.
- An interlaced frame can't go into a lent buffer at scale above 1: bob folds the loan to half height, and scanout line L's rows (L x N + r) don't fold. Declined; those frames render into the core's surface.
- FastMAD's history is capped at one million pixels per deinterlacer; per sub-row, a 704-wide interlaced picture exceeds it from 3x, and FastMAD then falls back to weave without saying so. Its buffers are also allocated during play, as at 1x (existing behaviour).

### Not yet verified

- RetroArch itself (installed: `C:\RetroArch-Win64\cores\mednafen_saturn_hw_libretro.dll` updated 2026-12-04; not run by hand).
- Light gun crosshair (no gun game here).
- Games past their attract modes; Burning Rangers and Choro Q Park at scale above 1; PAL; games that change resolution mid-frame.
- Linux (L2), and the MinGW cross-build.
- Scales 5 to 8 (built and specialised, not run).

### Next

1. Try it in RetroArch with games, at 2x to 4x.
2. L2: Linux build in WSL2 once a distribution is installed (EGL path), MinGW cross-build, tests.
3. L4: the adaptive deinterlacer (`ef356d1`) as a new `Deinterlacer` type; FastMAD's cap at scale above 1.
4. L5: Batocera.

---

## L4: libretro port: the adaptive deinterlacer, FastMAD at scale above 1

**Date:** 2026-12-04
**Status:** done on Windows (MSYS2 MINGW64, AMD Radeon RX 9070 XT), in `C:\Code\beetle-saturn-libretro`, uncommitted. The fork's adaptive deinterlacer is a new value of `beetle_saturn_deinterlacer`, "Adaptive"; FastMAD now works at every output scale; neither allocates during play. L2 (Linux) still waits for a WSL2 distribution.

### What the user sees

- Core option **Deinterlace Method**: new value **Adaptive** (`adaptive`), with the fork's description. The default stays Weave, as upstream (the fork's default is adaptive). It works at 1x and at every enlarged scale, in both cores (stock and HW).
- FastMAD at enlarged scales: it used to give up (show weave, without saying so) once one sub-row's picture passed one million pixels. Each sub-row's deinterlacer sees rows the surface's full width (704 x N), so that was 3x for 576-line pictures and 4x for 480-line ones, whatever the game's own width. (L3 said "from 3x" for 704 x 480; 2112 x 480 is 1,013,760 pixels, just under the cap of 1,048,576.)
- Memory, allocated when a game is loaded or the option is changed, only for the method chosen: Adaptive about 2 MB x N² (8 MB at 2x, 32 MB at 4x, 130 MB at 8x); FastMAD about 3.2 MB x N² (52 MB at 4x, 208 MB at 8x). Freed when the game is unloaded. If the allocation fails, the core logs a warning and shows interlaced pictures as by Weave (FastMAD) or Bob (Offset) (Adaptive).

### Changes (all in beetle-saturn-libretro)

| File | Change |
|---|---|
| `mednafen/video/Deinterlacer.c`, `.h` | `DEINT_ADAPTIVE`: `deint_adaptive()`, C89 translation of the fork's `Deinterlacer_Adaptive` (`src/video/Deinterlacer_Adaptive.cpp`), 32-bit pixels only (the only format this core has), SSE2 and plain C. State in the `Deinterlacer` struct (`Ad*`), two field banks swapped by index. New `Deinterlacer_Reserve(d, max_w, max_h)`: sizes the current type's history and frees the other's; `Process` allocates nothing and falls back when the picture is larger than reserved. FastMAD: buffers from `Reserve` (`mad_reserve()`), a geometry change only restarts its warmup (the banks are overwritten before they are read, so no clearing), `MAD_MAX_PIXELS` gone. `Deinterlacer_Init()` zeroes the struct. `MAD_HAVE_SSE2` defined as 0 without SSE2 (it was left undefined). |
| `libretro.c` | `deint_reserve()`: reserves `MEDNAFEN_CORE_GEOMETRY_MAX_W x out_scale` by `MAX_H` for `deint` and the `deint_sub[]` in use (the rest freed); called after `alloc_surface()` at load (once `out_scale` is known), after `check_variables(false)` when options change, and with release at unload. Option value `adaptive`; `DEINT_ADAPTIVE` gives a full-height picture (`PrevInterlaced`). Not lent (like Weave and FastMAD, it shows the previous field). |
| `libretro_core_options.h` | The value and its description. |
| `tools/deinterlacer_test.c`, `.sh` | New test, no game or BIOS needed (below). |
| `tools/headless_runner.c` | `RUNNER_DUMP` writes a row per `fwrite` (one pixel per call took over ten minutes for a 4x frame here). `RUNNER_PRESS` takes a list of presses (`N:B[:L],...`). |

### How it differs from the fork

- **All four bytes clamped**, alpha included, in the plain C path as in SSE2. The fork's plain C path clamped only R, G and B, so its two paths could differ in the unused byte; here they give the same frames (the test checks it).
- **Line widths** are read but not written: this tree's frontend reads only `LineWidths[0]`, and the other methods don't write them either.
- **History reset** as in the fork (position, height, surface width or a repeated field parity), plus `Deinterlacer_ClearState()`. Nothing is cleared on a reset: the code never reads history it hasn't written since.
- **Memory** reserved for the largest picture up front, instead of `std::vector::assign()` at each reset.
- **Motion widening** is one pixel of the picture it works on, so at scale N one enlarged pixel, not one original pixel. At the edges of moving things the enlarged picture can differ from an enlargement of the 1x one (by design; not visible in the frames compared).

### Results

`sh tools/deinterlacer_test.sh` (new), all passing, a few seconds:

| Check | Result |
|---|---|
| Adaptive, still picture with detail in every line, 352 x 480 and 5632 x 480 (one sub-row at 8x) | First field: lines in between from the line above (below for the top line of the second field); from the fourth field on, every line exactly the picture's (weave) |
| Adaptive, white bar moving 12 pixels a field over a still background, 352 x 480 and 2112 x 480 | No line of the previous field's bar outside the current bar (no combing), no background inside it, every line of the background unchanged away from the bar |
| Adaptive, a dot appearing on a still picture | The pixels beside it treated as moving, the pixels two away not |
| Adaptive and FastMAD: 72 fields over six geometries (320, 352, 336 at x = 8, 704 x 448 at y = 16, 704 x 576), lines of other widths, a repeated field, a cleared state | No allocation in `Deinterlacer_Process` (`malloc`/`calloc` counted; `realloc` not compiled in) |
| A picture larger than reserved | Adaptive: Bob (Offset); FastMAD: left as it is; no allocation |
| FastMAD on one sub-row at 3x and 8x (2112 x 576, 5632 x 576) | Moving lines reconstructed |
| SSE2 build against plain C build (`-U__SSE2__`) | Same hash over every frame of every check |

The test fails on the broken code: with the old one-million-pixel cap put back, both FastMAD scale checks fail; with the clamp removed (weave), the combing, hole and widening checks fail; with an allocation in `Process`, both allocation checks fail; with every pixel treated as moving, the still-picture, background and "two away" checks fail; without the widening, the widening check fails.

With games (headless runner, Zen Nihon Pro Wres featuring Virtua, interlaced 704 x 480):

| Check | Result |
|---|---|
| Adaptive at 2x and at 4x against Adaptive in `software` at 1x, frame 14,500 (fade of the SEGA logo: everything changes, nothing GPU-drawn) | Every 2 x 2 and every 4 x 4 block equals the software pixel |
| 4x, FastMAD switched to Adaptive at frame 8,800 (option change during play: FastMAD's history freed, Adaptive's allocated) | Frame 9,000 (2816 x 1920) identical to a run with Adaptive from the start; 247,840 pixels differ from FastMAD's |
| Adaptive against Weave at 4x, frame 9,000 (still interlaced title) | Identical, as designed: nothing moves, so Adaptive weaves |
| Stock build with these changes against the stock build of `f1ba5b4`: FastMAD, Weave and Bob (Offset), 15,000 frames each (8,597 interlaced) | Identical frames and savestates |
| `tools/vdp1_hwr_test.sh 3000` (HW core) | All seven checks pass (1,581 and 1,161 passes, 0 mismatched pixels) |
| `tools/check_lockfree.py` (stock build, separate worktree, `--zstd-library` from MSYS2) | All passed (17 checks, 0 failures) |

Speed at 4x, unthrottled, 9,000 frames from power-on (5,555 of them interlaced 704 x 480, so 2816 x 1920): Weave 257 fps, Adaptive 244, FastMAD 203. `retro_run` p99: 9, 10 and 12 ms (millisecond resolution).

### In a match (added the same day)

The runner's `RUNNER_PRESS` now takes a list of presses, which gets Zen Nihon Pro Wres into a match with no person: `RUNNER_PRESS=3600:3,3900:3,4300:3,4800:3,6000:0,9100:3,9400:3,9700:0` (Start through the intro, title and 1P MODE, Saturn A on the first wrestler, Start and A through the entrances); frame 10,500 is mid-match, interlaced 704 x 480, both wrestlers moving. Frames compared there, close-ups of the moving wrestler:

| | 1x (`software`) | 4x (`opengl`) |
|---|---|---|
| Weave | Heavy combing on everything moving | The same |
| Adaptive | No combing, sharp edges | No combing, but thin horizontal hairlines (one row tall) at moving edges |
| FastMAD | No combing, a little softer (it averages lines where it finds motion) | No combing, softer, the same kind of hairlines |
| Bob (Offset) / Bob | No combing, half the vertical detail (blockier edges) | Clean and sharp: at 4x one field is already 960 rows of GPU-drawn detail |

The hairlines at 4x come from the deinterlacing, not the renderer (Bob at 4x has none): each of a line's N rows is deinterlaced on its own, so at a moving edge the rows disagree about what moves and single rows keep the previous field's pixels; the motion is also widened by one enlarged pixel rather than one original pixel. The fork deinterlaces per sub-row the same way, so it should show the same. A fix would share the motion decision across a line's N rows and widen by N pixels, and in moving areas could use the current field's own rows instead of the previous field's (at scale N the field itself has N rows of detail per line).

### Not yet verified

- Seen by a person in RetroArch: in particular whether Bob's line jitter on still VDP2 parts (score display, text) is noticeable at 4x, which is what Adaptive avoids.
- Linux, the MinGW cross-build and Wine (`MINGW=1 sh tools/deinterlacer_test.sh`).
- Speed on a weaker machine; Adaptive at 8x (130 MB).

### Next

1. Try L3 and L4 in RetroArch with games, at 2x to 4x, with Adaptive in an interlaced game.
2. L2: Linux build in WSL2 once a distribution is installed (EGL path), MinGW cross-build, tests.
3. L5: Batocera.

---

## L4, continued: enlarged interlaced output spread over line pairs, Adaptive at scale above 1

**Date:** 2026-12-04
**Status:** done on Windows (MSYS2 MINGW64, AMD Radeon RX 9070 XT), in `C:\Code\beetle-saturn-libretro` on top of `45aafcf` (L4, committed by the user), uncommitted. Fixes the hairlines at moving edges found in a Zen Nihon Pro Wres match at 4x (previous section's "In a match").

### Cause

Progressive at 4x showed the same hairlines as Adaptive and FastMAD, and it mixes no fields, so they weren't the deinterlacers' doing. In double-density interlace with a single-density VDP1 framebuffer (the only kind the GPU renderer draws: double-interlace framebuffers fall back to the software one), the VDP2 shows framebuffer line y in both lines of a pair: `VDP1_GetLine()` is called with the 240-line counter for both fields. `DrawLineWide()` put all N enlarged rows of framebuffer line y into the N rows of output line 2y + f, in both fields: each framebuffer line's detail squeezed into half its height and shown twice, so slanted edges got a sawtooth. Bob looked right by accident: it shows a field's line at twice its height, which is the pair.

### What the user sees

- At 2x and above in double-density interlaced games, polygons and sprites drawn by the GPU have smooth slanted edges with every deinterlacer except Weave on moving things (combing, as at 1x). Progressive and Off are as clean as Bob, with full detail in the VDP2 layers.
- Adaptive at 2x and above: no combing and no steps; where things move the lines in between are interpolated (a little soft); still parts woven (full detail, nothing jumping between fields). 1x unchanged.
- No new option.

### Changes (all in beetle-saturn-libretro)

| File | Change |
|---|---|
| `mednafen/ss/vdp2_deinterlace.h`, `vdp2.c`, `vdp2_render.c` | New mode value `VDP2_DEINT_BOB`: as `VDP2_DEINT_NORMAL`, but the frontend shows each field line at twice its height. `DrawLineWide()`: in a double-density interlaced frame, output line L's row r takes the framebuffer line's enlarged row ((L & 1) x N + r) / 2 (top half in the even line, bottom half in the odd one), except under `VDP2_DEINT_BOB`, which keeps rows 0 to N-1 in the field's line. With deinterlacing off (which shows the line in both lines of the pair) it draws the other line too, from its half, and `MirrorLineScaled()` skips that span. Row reuse compares a row's source with the previous row's (two output rows can now share one). |
| `libretro.c` | `bob` and `bob_offset` set `VDP2_DEINT_BOB`. Adaptive at scale above 1 goes through `Deinterlacer_ProcessRows()` in `deint` alone (history of `out_scale` rows per line; the `deint_sub[]` freed for it); the other deinterlacers keep the per-sub-row views. |
| `mednafen/video/Deinterlacer.c`, `.h` | `deint_adaptive(..., rows)`: a line's rows together. The change map is one per line (any row changed); motion is widened by N pixels (one original pixel, `ad_widen()`). At rows above 1, a change in either neighbouring line of the current field counts (at 1x both, as in the fork), and moving pixels are interpolated row by row between the last row of the line above and the first row of the line below, (r + 1) / (N + 1) of the way, in 256ths (`ad_lerp()`; SSE2 in 16-bit lanes, the same result). `Deinterlacer_ProcessRows()`; `Deinterlacer_Reserve()` takes the rows per line. At 1x the output is unchanged (a 1x frame of the match identical to `45aafcf`'s). |
| `tools/deinterlacer_test.c` | `test_rows()` at 2, 3 and 4 rows per line (below). |
| `tools/vdp1_hwr_test.sh` | Check 8, optional, with an interlaced game: `VDP1_HWR_INTERLACED_GAME` (and `_FRAME`, `_PRESS`; defaults for Zen Nihon Pro Wres mid-match). |

Why Adaptive interpolates rather than taking the current field's line: with the rows spread, a line of the current field holds only its half of the framebuffer line's rows, so repeating it steps once per framebuffer line (tried: steps every 8 rows at 4x). Clamping the previous field, as at 1x, kept the old edge position wherever a neighbour pair straddled the edge (steps a line tall). The rows that would fill the gap exactly exist only if VDP2 draws the other line as well, which is what Progressive does.

### Results

`sh tools/deinterlacer_test.sh`: all passing, the SSE2 and plain C builds identical. New checks at 2, 3 and 4 rows per line: a still picture comes out whole; a moving bar leaves no trace of the previous field's bar and no hole, a line's rows agree on what moves, the background keeps every row; a bar in only the first row of each line moving still moves the whole line; the motion is widened by one original pixel and no more; a change in one neighbouring line moves the line between; no allocation in `ProcessRows`. Each fails on the broken code: a decision per row (plain C and SSE2), clamping at rows above 1, widening by one enlarged pixel, both-neighbours rule at rows above 1, interpolating from the wrong rows; the L4 mutations (no clamp, everything moving, no widening, an allocation, the FastMAD cap) still fail it.

`sh tools/vdp1_hwr_test.sh 3000` with `VDP1_HWR_INTERLACED_GAME` (Zen Nihon Pro Wres): checks 1 to 7 pass as before; check 8: at 4x Progressive every line's rows come in identical pairs (297 lines with detail between the pairs), at 2x a line's two rows are the same, at 4x Bob 151 lines keep all their rows; every pixel mixed gives identical frames at 4x with deinterlacing off and with Progressive (10,500 frames each). Against the HW core of `45aafcf` check 8 fails: 301 lines at 4x and 294 at 2x with rows not in pairs.

With the runner, Zen Nihon Pro Wres through a match (11,000 frames, `RUNNER_PRESS` as in the previous section):

| Check | Result |
|---|---|
| Every pixel mixed against the normal mix: Weave, Progressive and Off at 2x; Weave and Off at 3x; Off, Progressive, Adaptive and Bob at 4x | Identical frames, all (8,927 interlaced frames at 2x and 3x, 10,324 at 4x) |
| Savestates: `software` against 4x Adaptive and 4x Off | Identical (22 hashes) |
| Stock build against the stock build of `45aafcf`: Weave, Bob, Bob (Offset), FastMAD, Adaptive | Identical frames and savestates |
| `tools/check_lockfree.py` (stock build, separate worktree) | 17 checks, 0 failures |

All four games against the HW core of `45aafcf` (10,000 frames of attract mode each; Zen Nihon 11,000 through the match), at 4x with Weave and at 3x with Adaptive, mesh blend and gap filling:

| Game | Interlaced frames | Non-interlaced frames changed | Interlaced frames changed | Every pixel mixed (3x) | Savestates against `software` |
|---|---|---|---|---|---|
| Sonic R | 0 | 0 | - | Identical | Identical |
| Choro Q Park | 0 | 0 | - | Identical | Identical |
| Burning Rangers | 3,520 (title screen and attract) | 0 | 1,849 (4x Weave), 2,040 (3x Adaptive) | Identical | Identical |
| Zen Nihon Pro Wres | 8,927 | 0 | 4,425, 4,764 | Identical | Identical |

Burning Rangers is a second double-density interlaced game: its title screen (frames 6,891 to 9,641 of attract) has the rotating 3D logo drawn by the GPU. At 4x the old core showed the same hairlines on the letters' edges; with the change they are clean, with Weave and with Progressive. Its earlier interlaced stretch (frames 983 to 1,751) has no GPU-drawn detail and is unchanged.

Close-ups of the moving wrestler at 4x, frame 10,500: Progressive and Off as clean as Bob; Adaptive no combing, no steps, moving edges a little soft; FastMAD (still one deinterlacer per sub-row) better than before but with small steps and ghosting; Weave combs. The score display is identical with Adaptive and Progressive (woven: nothing moves there).

Speed at 4x, unthrottled, 11,000 frames through the match: Weave 254 fps, Bob 235, Adaptive 205, Progressive 185 (VDP2 draws each line twice). (L4's 244 fps for Adaptive was 9,000 frames of attract mode with little motion.)

L4's check "Adaptive at 2x and 4x equals software at 1x on the fade" no longer holds, by design: moving parts are interpolated above 1x and clamped at 1x.

### Which deinterlacer, from what was seen

- At 2x and above, for games like Zen Nihon Pro Wres (single-density VDP1 framebuffer): Progressive gives the cleanest picture (both lines drawn at the current time) at the most cost; Adaptive next (comb-free, still parts at full detail, moving edges soft); Bob is sharp and cheap but still VDP2 parts (text, score display) jump a line every frame.
- At 1x: Adaptive.
- Progressive's limits (upstream's design): with a double-interlace VDP1 framebuffer the other line's sprites come from the previous field's framebuffer, so moving sprites comb; the other field's VDP2 line is drawn from saved line state.

### Not yet verified

- Double-density interlaced games other than Zen Nihon Pro Wres and Burning Rangers' title screen; a double-interlace VDP1 game; PAL.
- RetroArch by hand.
- FastMAD could take the same per-line treatment (one deinterlacer for a line's rows); not done.

## L2: libretro port: Linux build in WSL2, MinGW cross-build, EGL path

### Status

Done on 2026-12-05 in WSL2 Ubuntu 26.04.1 (kernel 6.18, gcc 15.2, mingw-w64 gcc 13, Mesa 26.2.4, Wine 10.0). The Linux core builds clean, the EGL path runs, every test of the tree passes on Linux, and the MinGW cross-build works on this PC's Radeon. Running it on Mesa's d3d12 driver turned up one fault, a crash on exit, which is fixed (uncommitted, in the libretro tree; see below).

### Setup

- `wsl -l -v` lists `Ubuntu` (WSL 2). Packages installed as root through `wsl -d Ubuntu -u root` (no sudo password needed): `build-essential gcc-mingw-w64-x86-64 g++-mingw-w64-x86-64 libegl1 libgl1 libgl1-mesa-dri mesa-utils libzstd1 wine gdb`. The MinGW link step needs `g++-mingw-w64-x86-64` (the core links with `$(CXX)`).
- Builds run in clones in the Linux file system (`~/bsl` for the Linux core, `~/bsl-win` for the cross-build, `~/bsl-t` for `check_lockfree.py`, which does `make clean`), cloned from `/mnt/c/Code/beetle-saturn-libretro`, so no Linux object lands in the Windows tree. A clone builds in 27 s with `-j16`.
- OpenGL in WSL2: by default Mesa gives **llvmpipe** (software, OpenGL 4.6 core) on every EGL platform, surfaceless included. **`GALLIUM_DRIVER=d3d12`** gives the GPU: "D3D12 (AMD Radeon RX 9070 XT)", OpenGL 4.6 core, through `/dev/dxg`. Both work with the core.

### Results (libretro tree at `c787447`)

- `make HAVE_VDP1_HWR=1`: `mednafen_saturn_hw_libretro.so`, one warning (upstream's `sh7095_jit_x86.c:2250`). `NEEDED`: `libc.so.6` only (no libstdc++, no libGL/libEGL: loaded at run time). Newest glibc symbol: `GLIBC_2.38`, only from `__isoc23_strtol`/`strtoul`/`strtoull`, which Ubuntu 26.04's headers bring in; the rest is at most 2.34 (`dlopen`, `pthread_create`). Batocera 44 ships glibc 2.43 (found later, 2026-12-05: Batocera's Buildroot fork at tag `batocera-44` pins `2.43-27-g4070d808`), so this `.so` loads there without a rebuild. The stack is not executable (`GNU_STACK` is `RW`), which glibc 2.41 and newer require of a library loaded with `dlopen`.
- `tools/vdp1_hwr_test.sh 3000` on llvmpipe: checks 1 to 7 pass (1: 3006 identical hashes; 2: 435 passes, 0 mismatched pixels; 3: 82 passes with every write mode forced, 0 mismatched; 4 to 7 as on Windows). 19 minutes (llvmpipe). First run of the EGL code: the surfaceless platform came up first time.
- With check 8 (Zen Nihon Pro Wres, interlaced, frame 10,500), a second full run on llvmpipe, on the core before the crash fix: checks 1 to 8 all pass (8: at 4x progressive 2816 x 1920, every line's rows in identical pairs, 297 lines with detail; 2x rows of a line the same; 4x bob 151 lines with all their rows; every pixel mixed identical at 4x off and progressive, 10,500 frames each). 58 minutes, part of it with d3d12 runs alongside.
- Fallback: with libglvnd given no EGL vendor (`__EGL_VENDOR_LIBRARY_FILENAMES=/nonexistent.json`) the core logs "VDP1 hardware renderer unavailable, using the software renderer: no EGL display"; with `libEGL.so.1` hidden (bind mount of `/dev/null` in a mount namespace), "... could not load libEGL". Asked for 2x, both run at 1x (330 x 240 in Sonic R), and their savestate at frame 600 equals the software renderer's and the working OpenGL run's (time pinned with `faketime.so`).
- Tree's own tests on Linux: `check_lockfree.py --zstd-library /usr/lib/x86_64-linux-gnu/libzstd.so.1` ("All thread/codec checks passed", 12 CHD fixtures), `mapped_readahead_test.sh` and `save_writer_test.sh` (ASan, UBSan, TSan, `setarch -R`), `deinterlacer_test.sh` (ASan/UBSan, SSE2 and plain C): all pass, also with `MINGW=1` (mingw-w64 builds run under Wine).
- MinGW cross-build from Linux (`make platform=win CC=x86_64-w64-mingw32-gcc CXX=x86_64-w64-mingw32-g++ HAVE_VDP1_HWR=1`): links; imports `KERNEL32`, `msvcrt`, `USER32` only. That DLL, run natively on Windows (Sonic R, 6,000 frames, renderer at 1x on the RX 9070 XT): 2,937 passes compared, 0 mismatched pixels.
- Linux core on the GPU (`GALLIUM_DRIVER=d3d12`), Sonic R 6,000 frames at 1x: 0 mismatched pixels, 92.8 fps, but **a segfault on exit**.

### The crash on exit with Mesa d3d12

gdb: the render thread, as it exits, in glibc's `__nptl_deallocate_tsd`, jumps to an address that is no longer mapped; the emulation thread is in `VDP1_HWR_Kill` → `sthread_join`. So a thread-specific-data destructor registered on the render thread belonged to a library unloaded before the thread ended. Experiments: without the core's two `dlclose` calls it still crashed (3 of 3 runs); without `eglTerminate` as well, it didn't (3 of 3). Mesa's d3d12 driver unloads WSL's `libd3d12`/`libdxcore` in `eglTerminate`, and those had registered a destructor for the calling thread. llvmpipe registers none, which is why the tests on llvmpipe never saw it.

Fix (`mednafen/ss/vdp1_glctx.c`, EGL part only): libEGL and libGL are loaded once and kept (static handles, set by the render thread; the next render thread starts after the previous one was joined), and the display is never terminated. Destroying a context releases it, destroys the context and the pbuffer (GPU memory given back), and calls `eglReleaseThread`. A second reason not to terminate: a display is shared by the whole process, and on the last-resort path `eglGetDisplay(NULL)` returns the frontend's own default display, which `eglTerminate` would have pulled from under it. The WGL part is unchanged (it ran clean on Windows throughout).

Tests (`tools/vdp1_hwr_test.sh`, `tools/headless_runner.c`):

- Runner option `RUNNER_RELOAD=N`: after the run, unload the game, deinit, init, load it again and run N frames in the same process (a frontend opening a second game).
- Check 9: the game loaded twice in one process; OpenGL comes up both times and the second load compares with zero mismatched pixels (covers the kept display and libraries).
- Check 10, last: every run of the script exited 0 (until now only check 7 looked at the exit status; check 8's runs now record it too).
- On d3d12 (Sonic R, 600 frames at 1x): the committed core exits with SIGSEGV in 3 of 3 runs, and with `RUNNER_RELOAD` dies at the first unload; the fixed core exits 0 in 3 of 3 (342 passes compared, 0 mismatched pixels), and with `RUNNER_RELOAD=1500` gets OpenGL twice, compares clean (389 passes, 0 mismatched) and exits 0. So check 10 fails on the committed core and passes on the fix there; check 9 guards the new path (display and libraries kept, reused by the second load).
- The whole script on d3d12 can't be used as that proof: on the generated audio CD, d3d12 deadlocks (next section) with both cores. On llvmpipe with the fix: checks 1 to 7, 9 and 10 pass (`vdp1_hwr_test.sh 1000`, 3.5 minutes; 9: 380 passes compared on the second load, 0 mismatched; 10: 12 runs, all exit 0). Then the full script with the fix and check 8 (`vdp1_hwr_test.sh 3000` with `VDP1_HWR_INTERLACED_GAME`, Zen Nihon Pro Wres, llvmpipe, 37 minutes): checks 1 to 10 all pass, no FAIL or SKIP (1: 3006 identical hashes; 2: 444 passes, 0 mismatched; 3: 87 passes with every write mode forced, 0 mismatched; 5: 647,877 lines with enlarged sprite rows; 8: 297 lines with detail at 4x progressive, 151 bob lines, every pixel mixed identical at 4x off and progressive over 10,500 frames each; 9: 380 passes, 0 mismatched; 10: 19 runs, all exit 0). This is the run to cite for the fixed core.
- Windows (MSYS2 build of the libretro tree with the fix): `RUNNER_RELOAD=1500` on Sonic R, OpenGL up twice (WGL), 0 mismatched pixels, exit 0.
- Strict C89 (`gcc` and `x86_64-w64-mingw32-gcc`, `-std=c89 -pedantic -Wall`): no diagnostic in `vdp1_glctx.c`.

### Mesa d3d12 can also deadlock (driver bug, not the core's)

On the test script's generated audio CD (BIOS intro and CD player), the renderer at 1x on d3d12 hangs every time, old core and fixed alike (4 of 4 runs; the emulation thread runs its 1,000 frames in under 3 s, dropping passes as at 1x it may, then waits in `VDP1_HWR_Kill` forever). gdb: the render thread in `RT_ApplyVRAM` → `glTexSubImage2D` (client memory into the R16UI VRAM texture), about 15 frames deep in `libgallium`, waiting on a `pthread_mutex` whose `__owner` is the render thread itself: the driver relocks a non-recursive lock it holds. Once also in `RT_Flush` (a draw). Ubuntu's debuginfod gave no symbols for `libgallium`, so the Mesa function is unnamed; no matching Mesa or WSL report found. Sonic R never hung on d3d12 (about 15 runs). Batocera never uses d3d12 (native Mesa or NVIDIA), so it is left alone: d3d12 is good for speed and for catching teardown faults, llvmpipe is the reference. Worth a look if the same hang ever shows on a native driver: an upload into a texture that queued draws of the same pass still sample may be what sends d3d12 down that path.

### Not done

- Real Linux on real hardware (WSL2 gives llvmpipe or d3d12, not a native Mesa or NVIDIA driver; the EGL device platform for NVIDIA is still unrun).
- RetroArch by hand: done by the user on 2026-12-05 (Windows DLL); reported as looking good.
- Batocera (step 3): started later the same day, see L5. glibc is no obstacle: Batocera 44 has 2.43 and the core needs 2.38.

## L5: libretro port: Batocera installer, first install on a box

### Status

Started 2026-12-05. The installer is in the libretro tree under `tools/batocera/` (uncommitted): `install.sh`, `uninstall.sh`, `saturn-hw-ctl`, `es_overlay.py`, the boot service `mednafen_saturn_hw.service`, `make_payload.sh` (builds `batocera-payload/saturn-hw/`, not committed) and `install_test.sh` (a fake Batocera 44 root in WSL2: all checks pass with a stub core and with the real one). Design, findings and the test list: [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md).

### On the box

- The user copied the payload to the box, ran `bash /userdata/saturn-hw/install.sh` from xterm, and played several games on Beetle Saturn HW, upscaled; they looked good.
- Not recorded: the Batocera version string, which tests from the list were run (reboot persistence of the links and overlay, uninstall, save states, the fallback without EGL), and the GPU and driver.
- One visual limit found while playing; it is not specific to Batocera (next entry).

### Not done

- The remaining tests in [ss-gpu-renderer-batocera.md](ss-gpu-renderer-batocera.md).
- Commits (libretro tree: `tools/batocera/`, `.gitattributes`, `.gitignore`, and the L2 fix; fork docs).
- The release for the curl install (Plan A step 4), which needs the user's approval.

### Updater and release files (2026-12-10)

- The user confirmed on 2026-12-10 that the core works well in Batocera v44.
- Added to `tools/batocera/` (libretro tree, uncommitted):
  - `saturn-hw-update`, which both installs and updates. It reads `saturn-hw.version` from the repo's *latest* GitHub release (line 1 is the version, line 2 the SHA-256 of `saturn-hw.tar.gz`) and compares it with the installed `VERSION`. If they differ, it downloads the archive, checks the SHA-256, the layout (everything under `saturn-hw/`) and the archive's `VERSION`, then runs the archive's `install.sh`. Options: `--check` (exit 10 when an update is available) and `--force`. For a first install, pipe it to bash: `curl -fsSL https://github.com/rmccune83/beetle-saturn-libretro/releases/latest/download/saturn-hw-update | bash`.
  - `saturn-hw-update-port.sh`. `install.sh` installs it as `/userdata/roms/ports/saturn-hw-update.sh` with the icon `images/saturn-hw-update.png`, and `ports_entry.py` adds the entry "Beetle Saturn HW Update" to the Ports `gamelist.xml`. It runs the updater in a full-screen xterm that closes itself after 20 s, so it can be started with a controller. Without xterm or a display, it runs the updater with no window. The log goes to `/userdata/system/logs/saturn-hw-update.log`. `uninstall.sh` removes all of this.
  - `make_payload.sh [CORE_SO] [OUTDIR] [VERSION]` now also writes `VERSION` into the payload, and puts the three release files next to it: `saturn-hw.tar.gz`, `saturn-hw.version` and `saturn-hw-update`.
  - `build_release.sh [COMMIT] [OUTDIR]` runs in WSL2. It makes a fresh clone at the commit, builds `HAVE_VDP1_HWR=1`, runs `install_test.sh` on that core, and calls `make_payload.sh` with version `<date>-<short hash>`.
  - `.gitattributes` marks `tools/batocera/*.png` as binary.
- Tests: `install_test.sh` now has 61 checks, all passing with the stub core and with the real one. New checks cover:
  - curl | bash on a fresh box, "up to date", `--check`, an update to a new release, and `--force`;
  - refusals that leave the installed version in place: wrong SHA-256, mismatched `VERSION`, a malformed version file, an archive outside `saturn-hw/`, no release reachable;
  - the Ports launcher with and without xterm;
  - the Ports gamelist keeping other games, and uninstalling after updates.
  - Disabling the SHA-256 check makes 5 checks fail. In a scratch commit, `build_release.sh` built a core with the same SHA-256 as the one on the box (`6949c663...`).
- Not yet done:
  - commit and push;
  - the first GitHub release (outward-facing, so it is the user's step);
  - the Ports entry and the xterm window on the box itself (the xterm flags were not tried on Batocera 44).

## L6: libretro port: Windows and Linux release files

### Status

2026-12-14. The release `saturn-hw-2026.12.10` (commit `a413bbc`, version `2026.12.10-a413bbc`) carried the three Batocera files only. Built the Windows and Linux cores from the same commit, checked them, and staged the release files for the same release.

### What was built

- Windows: a clean clone of `a413bbc` (`C:\Code\saturn-hw-release-win`, deleted after the build), `make platform=win HAVE_VDP1_HWR=1` in MSYS2 MINGW64. The DLL imports only KERNEL32, msvcrt and USER32 (`-static-libgcc -static-libstdc++`), so no MinGW runtime DLLs go in the zip.
- Linux: a clean clone of `a413bbc` in WSL2 (`~/saturn-hw-release`), `make HAVE_VDP1_HWR=1`. The `.so` needs `libc.so.6` at link time and GLIBC 2.38 or newer; EGL and GL are loaded at run time. Stripped with `strip --strip-unneeded`, as `make_payload.sh` does. `install_test.sh` passed on it (all checks).

### Checks

- Windows: headless runner, Sonic R (USA, Brazil), 1500 frames, `beetle_saturn_vdp1_renderer=opengl`, `beetle_saturn_vdp1_scale=2x`: exit 0, 389 passes, renderer active, 2.0% of enlarged output pixels mixed again.
- Linux: the same run, exit 0, with identical statistics (389 passes, 69661 GPU primitives, 994097 lines). The MESA-EGL warnings show that no GPU device was opened, so this ran on Mesa's software rasteriser and its speed means nothing.
- Each zip was read back: the core, `.info`, `COPYING` and `README.txt` only. No BIOS, no game data.

### Release files (staged, not attached)

- `beetle-saturn-hw-windows-x86_64.zip`, 2,067,431 bytes, SHA-256 `b20af0ff98da90b79c336d52ff9bdc50dabbe41fca27f1fa0b54b3425b1ab6e8`.
- `beetle-saturn-hw-linux-x86_64.zip`, 2,093,212 bytes, SHA-256 `dc821bc1c9f14093f19b8b9ba78319a0304fe1ee1dfca4c8b4118f144f47badf`.
- `SHA256SUMS` for both. All three are in `C:\Code\saturn-hw-release-assets\`.
- Each zip has the core, its `.info`, `COPYING` and a README (RetroArch install steps, BIOS names, options, the glibc requirement for Linux). Only the GPU renderer core is packaged; the upstream core is not, because it adds nothing new.

### Not done

- Attaching the files to the release: `gh` is not installed on this machine, and the session has no GitHub token. Either attach them on the release page, or install GitHub CLI and log in once.
- The release notes are still empty.
- The Linux zip has not been tried in a desktop Linux RetroArch; the Batocera build of this core has run on real hardware.

## Note: polygon corners on whole pixels at scale above 1

### Status

Fixed in the fork on 2026-12-22 by the option `ss.vdp1.subpixel`; see the entry "Sub-pixel polygon corners" at the end. The libretro core still has the problem. The rest of this note is as written on 2026-12-05, when it was investigated after the user saw it on Batocera at 4x and left as a documented limit.

### What is seen

Sega Touring Car Championship (USA), Saturn Side, Time Attack, Country Circuit, scale 4x: while moving, the edge where the grass or dirt meets the wall wobbles and steps. The user saw the same in YabaSanshiro upscaled.

### Cause

The Saturn gives the VDP1 each polygon corner as a whole number in screen pixels (no fraction bits); the game rounds its own more precise positions before writing the command table. At 1x the rounding is lost in the pixel staircase of every edge. Enlarged, the renderer draws smooth edges between corners still on the 1x grid (the VDP1's line rule on coordinates times N), so each corner jumps N output pixels at a time, the two ends of an edge jump on different frames, and the edge tilts in jerks; where one long edge is made of several polygons, each joint is rounded separately and shows as a kink. The texture swimming on large close polygons is a separate, also native effect (no perspective correction).

### Evidence

Headless runner (Windows, `RUNNER_PRESS` through the first-boot screens to the race; the game updates every 2 to 3 frames). The grass/wall boundary traced column by column over about 800 output columns at 4x:

| Frame | Near end (row, 4x) | Far end (row, 4x) | |
|---|---|---|---|
| 6002 | 589 | 514 | |
| 6003 | 594 | 518 | both ends one 1x pixel down |
| 6006 | 597 | 518 | near end 3 down, far end still: the edge tilts |

The software renderer at 1x makes the same jumps on the same frames (boundary rows times 4 within the 1x staircase), so the enlarged renderer adds no movement of its own. The 4x boundary between the jumps is a straight line (one output row per about 11 columns). Analysis of the 4x frame: the sky is all flat 4x4 blocks (a VDP2 layer), the grass, wall and distant road have detail finer than a 1x pixel, so both sides of the edge are enlarged VDP1 polygons. A one-pixel teal line along parts of the boundary was seen and not explained.

### Options (none taken at the time)

Correction, 2026-12-22: option 1's "not possible" was wrong. The calculations can be followed on the SH-2s in general, without knowing the engine; option 2's shadow values are what was built, for all games instead of one.

1. A general fix is not possible from the VDP1 side: the fraction is discarded in the game's own code. PS1 emulators recover it with PGXP because all PS1 geometry goes through the GTE; Saturn games do theirs in SH-2 code (some with the SCU DSP), different in every engine. No Saturn emulator with such a fix was found (searched 2026-12-05).
2. A per-game fix for this one game may be possible: find where it turns positions into screen coordinates, keep the fraction (shadow values through the SH-2), and give it to the GPU renderer as an enhancement option. First step, with no change to the core: trace which instructions write the command table's corner coordinates and where the values come from. A division result used almost directly would make it plausible; much arithmetic in between would not. Costs speed and covers one engine.
3. Lower scale: 2x halves the size of the jumps on screen; 1x hides them.

---

## Build: standalone Windows and Linux builds of the fork

**Date:** 2026-12-15
**Status:** Windows x86_64 built from HEAD `cf15bfa`, packaged, and started with `-help`. Linux x86_64 built and linked, `-help` run; no game run on either platform.

### Changes

- `mswin/package-msys2.sh` (new, not committed): packages `build-msys2.sh`'s binary as `mednafen-<version>-win64.zip` with `SHA256SUMS`. The old `package-mednafen.sh` expects the 32-bit cross build (`~/mednafen-cross`, `build32`/`build64`) and `7za`, neither of which is on this machine.
- No source changes. The Linux build was made in a copy in WSL with the line-ending and timestamp fixes below; the repo was not touched.

### Findings

- Run `build-msys2.sh` and `package-msys2.sh` from a login shell (`MSYSTEM=MINGW64 /c/msys64/usr/bin/bash.exe -lc '...'`). From the Bash tool's shell, `make` is not on the PATH and the build stops at once.
- The Windows checkout has CRLF line endings and no execute bits on the autotools scripts. The Windows build is not affected. A Linux build from the checkout needs LF line endings and `chmod +x` on `configure`, `config.*` and the helper scripts. Rewriting files also changes their timestamps, and then make tries to run `aclocal`, which is not installed; the copy's files need one shared timestamp.
- `mednafen.exe` loads SDL2, libFLAC, libogg, zlib, libiconv, libgcc_s_seh, libwinpthread and libz; the packager copies them from `/mingw64/bin` by reading the import tables.
- `-help` exits nonzero (127 on Windows, 255 on Linux). The help text is complete, so this is not treated as a failure. Not traced in the source.

### Results

| Build | Toolchain | Errors | Warnings | Warnings in renderer, driver or VDP files | Artifact |
|---|---|---|---|---|---|
| Windows x86_64 | GCC 16.2.0 (MINGW64), SDL 2.32.10 | 0 | 582 | 0 | `mednafen-1.32.1-win64.zip`, 47 entries, 8,801,365 bytes, SHA-256 `9936c0c0...` |
| Linux x86_64 | GCC 15.2.0 (Ubuntu 26.04 in WSL2), system SDL 2.32.10, FLAC 1.5.0 | 0 | 50 | 0 | `mednafen-1.32.1-linux-x86_64.tar.gz`, 40 entries, 6,517,272 bytes, SHA-256 `6b8d4f92...` |

The Windows zip was extracted and `mednafen.exe -help` printed the full help. On Linux, `ldd` found no missing libraries and `-help` printed the full help. Both artifacts are in `C:\code\mednafen-build-msys2\dist\`.

### Not verified

- Any game, either platform, including the OpenGL renderer. The renderer has never run on Linux.
- The Linux build's `-help` ran with a fresh home folder, not with the user's settings.
- Translations are not in the Windows zip: its build disables NLS (see M1).
- No BIOS or firmware is in either package.

---

## Release 1.32.1.2: MCP server, README

**Date:** 2026-12-17
**Status:** Windows x86_64 package built from the code at `255677d` (unchanged since the build), tagged `1.32.1.2` on the README commit. Linux not rebuilt for this release: the Linux tarball from 2026-12-15 predates the MCP server.

### Changes

- `README.md`: the MCP section now lists `load_game`, `close_game`, fast-forward and reset; says the game can be left off the command line; points to the headless setup; and states that the server has no password. The Linux section says the MCP files compile but the build with them has not been linked or run. Known limitations say the MCP server was tested on Windows only and that its breakpoints and access log do not see DMA.
- `mswin/package-msys2.sh` was run with the version on the command line (`1.32.1.2`). With no argument it takes the version from `Documentation/modules.def`, which says `1.32.1`, so the zip would have carried the same name as the 2026-12-15 build.

### Results

| Check | Result |
|---|---|
| Rebuild with `mswin/build-msys2.sh` | Exit 0, no errors; make had nothing to rebuild, so the binary matches the current source |
| Package | `mednafen-1.32.1.2-win64.zip`, 47 entries, 8,952,887 bytes, SHA-256 `66a72c7d49385861b7f6b12917473b50940fc64b6ce951f69d9365872acd15f2` |
| Packaged binary, extracted to an empty folder, headless, MCP on port 8798 | `initialize` returns version 1.32.1, `tools/list` 42 tools, `get_status` says no game is loaded |
| Build-tree binary, headless, MCP on port 8799 | `load_game` (Zen Nihon Pro Wres, Rev A), `fast_forward` `"max"`, `run_frames` 1500, `screenshot` shows the title screen at 704x480 |

### Not verified

- Claude Code connecting to the server; the tests used curl and a Python MCP client, as before.
- Any game on Linux, and the MCP server on Linux.
- Mednafen's own config (`%USERPROFILE%\.mednafen\mednafen.cfg`) was not touched: the test instances used a scratch `MEDNAFEN_HOME`.

---

## Sub-pixel polygon corners (`ss.vdp1.subpixel`)

**Date:** 2026-12-22
**Status:** done on Windows (MSYS2 MINGW64, AMD RX 9070 XT), not committed. Emulated state identical to the previous binary in seven games. Off by default. Not built on Linux and not ported to the libretro core. No person has watched it in motion yet.

Removes the stepping and wobbling of enlarged polygon edges described in "Note: polygon corners on whole pixels at scale above 1", for any game that calculates its corners on the SH-2s.

### How it works

- **An observer on the SH-2s.** Before each instruction on either CPU, a tracker works out the effect of that instruction on a "correction": the part of a value that rounding has lost. Corrections are kept beside every register, every halfword of work RAM and every halfword of VDP1 VRAM, and copied by the SH-2 and SCU DMA units. Nothing the emulated system can see is read back from them.
- **Self-checking.** Each correction is stored with the integer it belongs to and is ignored if the integer there now is different, so an instruction that is not followed normally loses the correction instead of leaving a wrong one on a changed value (the exception is a new value that happens to equal the old one; the error is then limited to `SUBPIX_MAX`, 7 pixels, and none was seen).
- **At the VDP1,** the renderer takes the corrections of a command's corner coordinates and adds them before multiplying by N. The software VDP1 never sees them.

### Changes

| File | Change |
|---|---|
| `src/ss/subpix.h`, `src/ss/subpix.inc` (new) | The tracker. `subpix.inc` is included by `ss.cpp`, so no makefile change. |
| `src/ss/ss.cpp` | The setting; a `FollowSubPix` template parameter on `RunLoop`, so the loop used when the option is off has no added code; reset, init and kill. |
| `src/ss/sh7095s_rsu.inc` | Follows the slave CPU in the full cache emulation loop. |
| `src/ss/sh7095.inc`, `src/ss/scu.inc` | DMA copies corrections along with the data. |
| `src/ss/vdp1.cpp`, `src/ss/vdp1_hwr.h` | The command's VRAM address is passed to `HWR_CmdBegin()`; `HWR_Init()` has a `subpixel` parameter. |
| `src/ss/vdp1_hwr.cpp` | Corners with fractions in both drawing modes, the undrawn-only gap fill, and a line in the statistics with the share of coordinates known. |

### Findings

- **Software division has to be followed as a whole.** Sonic R divides with `DIV0S`/`DIV1`/`ROTCL` sequences. Followed one instruction at a time, `ROTCL` doubled the correction on every step, and only 8.5% of the race's coordinates were known. The tracker now recognises the sequence and works out the lost fraction from the dividend and divisor.
- **Values updated every frame drift.** With `position += step`, the corrections kept adding up until they were rejected: coverage fell to about 50% within a minute in Sonic R and Touring Car. Each correction now carries the frame it came from, and corrections from different frames are never added together; the current frame's wins.
- **Where a frame begins matters.** Taking the VDP1's drawing start as the boundary cut through the next frame's calculations in Sonic R and opened gaps in Sonic's head. When the corners reach VRAM in one short burst (under a quarter of the interval between draws), the boundary is now the first corner written. Which case applies is learned from the previous frame, so a few dots can appear just after a state is loaded.
- **Real corrections can exceed one pixel.** Sonic R's coarse world units give up to 4.4 pixels near the camera, so the limit is 7 (`SUBPIX_MAX`). A limit of 2 rejected real ones.
- **Games leave out polygons of zero height.** With exact corners those leave holes. `ss.vdp1.fill_gaps` closes them but also fills over thin polygons drawn earlier, which cut notches in edges. With `subpixel` on and `fill_gaps` off, the output pass fills only pixels that nothing drew, less than one original pixel wide, between two different primitives.
- **Triangles mode** widened every polygon by half an original pixel. For exact corners it is half an enlarged pixel, otherwise the joints showed as steps.
- **Normal and scaled sprites are left out on purpose,** because moving the tiles of a 2D picture separately could open seams between them.

### Results

At 4x unless stated. "Before" is the binary built before this work.

| Check | Result |
|---|---|
| Emulated state after 600 frames: before, off, on, and on with `triangles` and `mesh_blend` | Identical in all seven games, apart from `SOUND run_until_time`, which also varies between runs of the binary from before |
| Emulated state after 3,600 frames, Sonic R and Touring Car | Identical |
| Setting off against before, pixels (Touring Car line by line, Sonic R triangles) | Every picture matches one the binary from before produces. Single-stepping gives either of two pictures from run to run, in both binaries |
| Waku Waku 7 (2D), off against on, 60 frames | 0 pixels different |
| Full cache emulation, forced on for the test | Touring Car 99.58% and Sonic R 96.79% of coordinates known, state identical |
| Straightness of the wall/grass edge in Touring Car, 14 frames, off to on | Largest bend, average: 0.20 to 0.09 original pixels; worst frame: 1.0 to 0.3. RMS distance from a straight line: 0.131 to 0.091, of which the 4x pixel grid alone gives about 0.07 |
| 2x and 8x, Touring Car, 40 frames each | Pictures looked at, intact |

| Game | Coordinates known |
|---|---|
| Sega Touring Car Championship | 99.63% |
| Sonic R | 99.17% |
| Burning Rangers | 98.98% |
| Zen Nihon Pro Wres featuring Virtua | 98.50% |
| Choro Q Park | 99.34% |
| Tactics Formula | 99.83% |
| Waku Waku 7 (2D, normal and scaled sprites) | 0%, as expected |

| Speed, best of 3 (fps) | Before | Off | On | Cost of on, against off |
|---|---|---|---|---|
| Touring Car | 178.7 | 181.8 | 163.2 | 10% |
| Sonic R | 238.1 | 239.8 | 209.8 | 13% |

### Known limits

- Not followed: the SCU DSP, and byte moves, `SWAP.B`, `ROTL` and `ROTR`. Coordinates that go through them are drawn as before.
- A game that writes commands straight to VRAM while the VDP1 starts drawing by itself every field can get a frame boundary in the middle of its calculations. Tiny mismatches between neighbouring polygons are then possible. Not seen in the games tried.
- In triangles mode Touring Car shows a dark line across the road beside the car, where two road polygons meet (cause not traced). It is there with the option off as a solid line; with it on, dashes remain. Not present in the line-by-line mode.
- Texture swimming on large close polygons is a separate effect and has not changed.

### Not verified

- The Linux build, and any GPU other than the RX 9070 XT. In particular the Intel laptop, where the emulation has less speed to spare.
- Games that need full cache emulation in normal use, and games that calculate corners with the SCU DSP.
- Scales 3, 5, 6 and 7.

---

## Smooth sprites (`ss.vdp1.sprite_filter`)

**Date:** 2026-12-22
**Status:** done on Windows (MSYS2 MINGW64, AMD RX 9070 XT), not committed. Off by default. Emulated state identical to the software renderer's in five games. Not built on Linux and not ported to the libretro core. The user has seen the offline mock-up, not yet the option in the emulator.

Smooths the stairs that slanted and curved edges in a sprite's artwork become when enlarged. VDP1 sprites only; background layers are not touched.

### How it works

- **Edge rules of xBR (level 2), without its blending.** Each enlarged pixel gets the framebuffer word of the original pixel it is in, or of one beside it. Words are never mixed: they hold a palette index, priority and colour calculation bits, and only the VDP2 turns them into colours. So the VDP2 renderer needed no changes.
- **Colours are only used to find the edges.** The emulation thread sends colour RAM and the sprite registers along with each pass and each output copy; the render thread turns them into a table with the colour of all 65,536 words, rebuilt only when something changed.
- **Sprites that are not zoomed** are filtered in the output pass, on the framebuffer. Characters are put together from small tiles (16 x 16 in Waku Waku 7), and edges have to continue across them. The pixels of these sprites are marked (`CAT_BLOCKS`), and only edges with a marked pixel on at least one side are touched, so polygons are left alone.
- **All other sprites** (zoomed, rotated, distorted) are filtered on their pattern as they are drawn, both line by line and as triangles. In the framebuffer the shape of their texels is already lost.
- **Meshes** are left out: the rules would turn the checkerboard into diagonal strokes.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp1_hwr.cpp` | `SpriteFilterSrc`, made part of three fragment shaders when the option is on; `RT_SetupFilter()` decides per sprite; `BlockSteps()`; `RT_SetColors()` and `OP_COLORS` for the colour table; a displayed framebuffer is also copied again when only the colours changed. |
| `src/ss/vdp2.cpp`, `src/ss/vdp2.h` | `GetSpriteColorState()`: colour RAM and the sprite registers, read only. |
| `src/ss/vdp1_hwr.h`, `src/ss/ss.cpp` | The setting, and a parameter of `HWR_Init()`. |

### Findings

- **Line by line, unzoomed sprites were not enlarged evenly.** The VDP1's stepping rule, applied at Nx, gives the first and last texel of a line half the room of the others. A 16-pixel tile at 4x came out with texels 3, 4 and 5 pixels wide. Any direction in which a sprite is not zoomed now gets exact steps (`BlockSteps()`). At first that was only with the option on; since later the same day it no longer depends on it (next entry).
- **Each direction has to be handled separately.** Waku Waku 7's floor shadows are 16 x 16 tiles squashed to 16 x 4. With exact steps only for sprites unzoomed in both directions, their columns stuck out one pixel from behind a character's shoe.
- **Many "scaled sprite" commands are not zoomed at all:** nearly all of Waku Waku 7's are 16 x 16 drawn at 16 x 16.
- **The filter costs the VDP2 thread more than the GPU.** When the rows of an enlarged pixel are the same, the enlarged mix copies the row above; at smoothed edges they differ. In Astra Superstars at 8x the output pass went from 0.64 to 0.76 ms, but waiting for the VDP2 thread from 3.6 to 4.6 ms per frame.

### Results

At 4x unless stated. "Before" is the binary built before this work. Scenes: three from Waku Waku 7, three from Astra Superstars, two each from GunBlaze-S, Burning Rangers and Sonic R; 8 to 300 frames after loading a state.

| Check | Result |
|---|---|
| Emulated state: software renderer, before, off, on | Identical in all 12 scenes |
| Emulated state, on against off, with `triangles`, `fill_gaps`, `mesh_blend`, `subpixel`, and all four | Identical (four scenes) |
| Setting off against before, pixels, two frames per scene | Identical |
| The same with the four other options on | Identical, except one frame of Sonic R's menu. Both binaries give two different pictures there: the rarer one 5 times in 180 (before) and 8 in 180 (now) |
| Against the offline mock-up, Waku Waku 7 portrait | 0.007% of pixels differ, where the unfiltered pictures agree |
| Line by line against triangles, filter on | 0 to 0.04% of pixels differ (three scenes) |
| Motion: pixels that change with the filter on where nothing within three original pixels changes with it off, per frame, 60 frames (3D games: 30) | Waku Waku 7: 0.2; Astra Superstars: 0.9 and 1.7 (of 5 million); GunBlaze-S, Burning Rangers, Sonic R: 0 |
| 2x, 3x and 8x; all other options on; `MDFN_SS_VDP1_HWR_FORCEMODES` | Pictures looked at, intact |

| Speed, 1,200 frames, median of 3 (fps) | 4x off | 4x on | 8x off | 8x on |
|---|---|---|---|---|
| Waku Waku 7 | 278 | 279 | 261 | 246 |
| Astra Superstars (640 x 448 interlaced) | 225 | 218 | 67 | 58 |
| GunBlaze-S | 341 | 350 | 249 | 241 |
| Burning Rangers | 137 | 140 | 101 | 99 |
| Sonic R | 176 | 176 | 106 | 110 |

A second run of Astra Superstars at 8x gave 68 and 64. Differences of up to 4% are within the variation between runs.

### Known limits

- Zoomed sprites are smoothed one by one, so steps can remain where the tiles of a zoomed character meet.
- Zoomed sprites with a pattern row that has two or more end codes are not filtered: what follows the second one is not part of the sprite.
- Dithering in textures and sprites can turn into small waves (seen on Sonic R's track).
- Pixels taken from the software renderer (unsupported commands, a framebuffer the CPU wrote to) are not filtered.
- In games that draw characters with VDP1 and put text or large artwork on VDP2 layers, the two look different side by side.

### Not verified

- The Linux build, and any GPU or driver other than the RX 9070 XT's. The shaders have not been through a separate GLSL validator. Speed on the Intel laptop is unknown.
- Games with pre-rendered sprites, and games that use sprite windows or 24-bit colour RAM with the filter on.
- Scales 5, 6 and 7.

---

## Even enlargement of unzoomed sprites

**Date:** 2026-12-22
**Status:** done on Windows (MSYS2 MINGW64, AMD RX 9070 XT), not committed. No setting: applies at every scale above 1. Not built on Linux and not ported to the libretro core.

Found while building the sprite filter. Drawn line by line, a sprite that the game does not zoom was enlarged with texels of different sizes: at 4x, 3, 4 or 5 pixels wide or high. Now each of its texels is a block of exactly N x N pixels.

### Cause

The VDP1 steps through a pattern with an error counter that gives the first and last texel half the room of the others. At 1x, with one texel per pixel, that makes no difference. At Nx the same rule ran over N times as many pixels, and the difference showed.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp1_hwr.cpp` | `RT_SetupExact()`, split off from `RT_SetupFilter()`: finds the directions in which a sprite has one texel per original pixel, whether or not the filter is on. Those use `BlockSteps()`. Marking sprites for the filter (`CAT_BLOCKS`) still depends on the option. |

Sprites that the game zooms, rotates or distorts are stepped as before. Scale 1 is not affected.

### Results

At 4x with all options off, unless stated. Same 12 scenes as in the previous entry. "Before" is the build with the sprite filter, without this change.

| Check | Result |
|---|---|
| Against the software renderer's picture with each pixel enlarged N x N: scenes with only unzoomed sprites (Waku Waku 7 portrait, Astra Superstars versus screen, both GunBlaze-S scenes) | **Identical**; before, 0.10 to 2.53% of pixels differed |
| The same at 2x, 3x, 5x and 8x (three of those scenes) | Identical |
| The same, Waku Waku 7 fights (zoomed shadows) | 0.05 and 0.08% differ; before, 1.8 and 1.6% |
| Line by line against triangles, Waku Waku 7 fights | 0.01 and 0.03% differ; before, 1.7 and 1.5% |
| Emulated state against the software renderer: all options off, sprite filter on, the four other options on | Identical in all 12 scenes |
| Pixels with the sprite filter on, against before | Identical, except one frame of Astra Superstars (see below) |
| Scale 1, Waku Waku 7, 600 frames | 0 mismatched pixels in 589 passes |
| Speed at 4x, Waku Waku 7 and Astra Superstars | No difference: about 235 fps in both builds |

### Findings

- **Triangles mode had it too, in part.** It still draws some sprites line by line: half-transparent, shadow and mesh ones (Burning Rangers' controller panel), and any sprite during whose drawing the game writes to VRAM. In Waku Waku 7 that second case is 31,390 of 45,152 primitives in 301 passes, so nearly every character and logo had uneven pixels there as well. With this change, 1.4% of the pixels of its fights changed in triangles mode, and what differs from the enlarged software picture went from 1.4% to 0.05%.
- **One frame of Astra Superstars' versus screen comes out in two ways**, in every build including the one from before the sprite filter, and once in 120 tries with the software renderer. In the rarer picture, one field's rows of the interlaced "PRESS START" text are missing. So it is in how two fields are put together for a screenshot, not in the VDP1 renderer. Cause not looked for.

### Not verified

- Unzoomed sprites turned by 90 degrees. The code handles them, but none of the scenes was checked for one.
- The Linux build, and other GPUs.

---

## Rotation layers at the output resolution (`ss.vdp2.rotation_hires`)

**Date:** 2026-12-22
**Status:** done on Windows (MSYS2 MINGW64, AMD RX 9070 XT), not committed. Off by default. Not built on Linux and not ported to the libretro core.

The VDP2's rotation layers, RBG0 and RBG1, are the Saturn's "infinite plane": ground, water and sky up to the horizon, and backgrounds that turn and zoom. Until now an enlarged picture showed them as enlarged 1x pixels. With this option their maps are sampled once for every output pixel. Nothing is smoothed or invented: the extra detail is in the maps, and 1x sampling skips it.

It needs `ss.vdp1.renderer opengl` and `ss.vdp1.scale` 2 or above, like the other enhancements, although the work is done on the CPU.

### How it works

- **Sample positions.** Output pixel (s, r) of an original pixel at scale N is sampled s/N of a pixel to the right and r/N of a line down. The first output pixel of each block is exactly the 1x pixel.
- **In between lines.** The start of the next line is predicted from this line's parameters (`DXst`, `DYst`, `DKAst`). If the game changes the parameters line after line, the last change is continued if it is an even one, and dropped if not. A change on a single line, such as a split screen, starts afresh.
- **Perspective.** The coefficient (the scale of a line or dot) is interpolated through its reciprocal, which changes evenly over the screen in perspective.
- **Without a coefficient table,** mirrored layers and those turned by right angles are sampled from the other end of the block, so that they come out as whole blocks.
- **Interlace.** The rows of a field cover half of the distance between its lines, starting at the field's own position.
- **Mixing.** The enlarged mix from the sprite work is used. An output pixel is copied from the 1x line if its sprite word and its rotation layer entries are the same as there, or if the layers are hidden; the rest are mixed again. The layers are not drawn where something opaque covers them.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp2_render.cpp` | `WideRot...` functions, `DrawWideRBG` and `WideRotGather()`; the enlarged mix in `DrawLine()` also runs for lines without enlarged sprite data if a rotation layer is active, and mesh blending uses the enlarged layers. |
| `src/ss/vdp2_render.h`, `src/ss/vdp2.cpp` | Per line, how much the start position and the table position change to the next line. |
| `src/ss/ss.cpp`, `src/ss/vdp2.h` | The setting. |

### Findings

- **Sonic R:** paving, kerbs, manholes and water are RBG0. The raised track, walls and characters are VDP1 polygons, the skyline is NBG0. A sprite window trims the horizon; the GPU renderer already draws that at Nx, so the sloped edge is sharp.
- **Street Racer** uses three set-ups: RBG0 and RBG1 blended for one player (the track, and shadows and light on it), one plane changed halfway down the screen for two, and parameter sets A and B side by side, chosen by a window, for four. The first version left RBG1 at 1x, so only the shadows' edges became sharp; that is why RBG1 is covered.
- **Most of the time went into drawing what could not be seen.** Leaving out pixels hidden by polygons, and replacing branches with counters where neighbouring pixels differ irregularly, took Sonic R at 4x from 81 to about 110 fps.

### Results

| Check | Result |
|---|---|
| Setting off, against the 1x picture enlarged (Sonic R, Street Racer, Zen Nihon Pro Wres, Code R; headless) | Identical |
| Setting on, first pixel of every block against 1x: Sonic R (six scenes, 4x and 3x), Street Racer with one, two and four players (4x) | Identical; 7 to 35% of all pixels changed |
| The same, Zen Nihon Pro Wres (704 x 480 interlaced) | 12,000 to 26,000 of 337,920 differ, as expected: positions half a line and fractions of a table entry in between are now used |
| Emulated state, setting off against on, with and without `mesh_blend` (Sonic R, Street Racer) | Identical |
| 3,000 random register set-ups (below) | Every compared pixel identical |
| Speed, Sonic R, unthrottled (this game needs 60) | 4x: 175 fps off, about 108 on. 8x: 109 off, about 50 on |
| Speed, Street Racer, unthrottled (European version, needs 50) | 4x: 66 to 77 fps on. 8x: 24 to 32, too slow |

**The random test.** A separate program links the emulator's VDP2 renderer and feeds it random registers, maps, coefficient tables, windows and sprite data. The expected value of each output pixel comes from the 1x renderer, run with the layers' start shifted by that fraction of a pixel. Coefficients were constant in most set-ups; where they varied, only the first pixel of each block was compared. It covered RBG0, RBG1 and both, all four parameter modes, coefficients per line and per dot, bitmaps, all three colour RAM modes, 320 to 704 wide, interlace, mosaic, split screens, mesh blending, and scales 2, 3, 4 and 8. It found one fault, since fixed: with coefficients per dot, or both parameter sets on a line, some pixels next to enlarged sprites used another pixel's coefficient. Four-player Street Racer had shown it. The program is not in the repository.

### Known limits

- Close to the viewer, where one map pixel covers many screen pixels, there is little to gain.
- Far away the layer still skips map pixels, so the distance can shimmer in motion. Several samples per output pixel would calm it, at a price in speed.
- The boundary between parameter sets A and B, the edges of rectangular and line windows, and transparency from coefficients stay at 1x.
- Lines with mosaic on the layer, with the gradation function, and the exclusive (31 kHz) monitor modes stay at 1x.
- Where a game's own coefficient table has small steps, they show as small kinks in long lines (Sonic R, about every 50 lines).
- The normal scroll layers (NBG0 to NBG3) are not changed. They have no detail to add unless a game shrinks them.

### Not verified

- The picture in motion. Only stills were looked at.
- The Linux build, other processors, and speed on the Intel laptop, where the VDP2 thread was already the limit in Zen Nihon Pro Wres.
- Values in between coefficients that vary, other than by eye in the games above.

---

## VDP2 speed: several rendering threads, unchanged pixels reused (`ss.vdp2.threads`)

**Date:** 2026-12-22
**Status:** done on Windows (MSYS2 MINGW64, Ryzen 7 9850X3D), not committed. On Linux it builds, and the renderer passes the random test there, but no game was run. Not ported to the libretro core.

With an enlarged picture, the VDP2 renderer on the CPU is what limits the speed, not the GPU. This makes it faster without changing any pixel. It was chosen over a Vulkan backend, which would have left this limit where it is.

### How it works

- **Several threads.** Each rendering thread has its own complete copy of the VDP2's state and goes through the whole command queue. Whichever thread reaches a line first draws it. The others only work out what carries over to later lines (`SkipLine()`: scroll, window and mosaic counters).
- **Setting.** `ss.vdp2.threads` is 0 to 8. The default is 1, as before the change: more threads have to be asked for (changed from 0 on 2026-12-23, at the user's request). 0 takes one for every two logical processors, at most 4. More than 4 gained nothing on this machine. At scale 1 and with the software VDP1, one thread is used, as before.
- **Unchanged pixels are left alone.** An output pixel depends only on its place in the line, its sprite word and the layers' entries there. Pixels for which none of that differs from the output row above keep their value. Rows are compared 16 words at a time (SSE2, with a plain C++ version for other processors).
- **Rotation layers** (`rotation_hires`): layers are only drawn where the map coordinates moved from one row to the next, and coordinates are worked out with constant divisions.

### Changes

| File | Change |
|---|---|
| `src/ss/vdp2_render.cpp` | The renderer's state is now a `LineRenderer`, one for each thread; queue with one read position per thread; `TakeLine()`, `SkipLine()`, `SetThreadCount()`; `WideGather()` and `WideRotGather()` compare with the row above. |
| `src/ss/vdp1_hwr.cpp`, `.h` | Several threads can wait for the enlarged sprite rows. |
| `src/MThreading.h`, `src/mthreading/*` | `CPU_Count()`. |
| `src/ss/ss.cpp`, `src/ss/vdp2.cpp`, `.h`, `src/ss/vdp2_render.h` | The setting. |

### Results: same picture, same emulation

"Old" is the build from before this change (b79ca94).

| Check | Result |
|---|---|
| Random test, 2,400 set-ups, NTSC and PAL, with 1, 2, 4, 8 and changing numbers of threads (6,323 results each) | Identical, apart from the lines described under "Known limits" |
| The same with 300 set-ups, allowed only 2 logical processors | Identical |
| The same on Linux (GCC 15.2, WSL2), 400 set-ups | Identical |
| ThreadSanitizer on Linux, 360 set-ups, 3, 4, 8 and changing numbers of threads | No races (one found and fixed before, see below) |
| The older random test of the rotation layers against 1x, set-ups 3000 to 5999, 4 threads | No wrong pixels |
| Games, final build: 9 scenes from 6 games (Sonic R, Street Racer, Zen Nihon Pro Wres, Burning Rangers, Waku Waku 7, Tactics Formula), 32 combinations of scene and settings, each with the same button presses and three states loaded during play | All 480 screenshots and 480 states identical |
| Games, final build with the default of one thread (2026-12-23): 8 scenes from 5 games (the above without Tactics Formula), each at 4x, 4x with `rotation_hires` and 8x with `rotation_hires` | All 360 screenshots and 360 states identical |
| Games, build before the last speed fix: 75 combinations, 10 scenes of the same games, scales 1 to 8, software and OpenGL, `rotation_hires`, `mesh_blend`, `sprite_filter`, `subpixel`, `h_blend`, rewind's state saving | All identical. One run had differed because a key was pressed during it; repeated 8 times, identical |

The random test is a separate program that feeds the same random registers, memory, maps and sprite rows to the old and the new renderer, and compares hashes of all output pixels and of the saved state. It is not in the repository.

### Results: speed

Frames per second, unthrottled, `fill_gaps` on, old and new in turns. "Automatic" is `ss.vdp2.threads 0`, which used 4 threads here; "1 thread" is the default.

| Scene | Old | New, automatic | New, 1 thread |
|---|---|---|---|
| Sonic R, 4x, `rotation_hires` | 76 | 163 | 79 |
| Sonic R, 8x, `rotation_hires` | 33 | 124 | 40 |
| Street Racer, 1 player, 4x, `rotation_hires` | 51 | 147 | 51 |
| Street Racer, 1 player, 8x, `rotation_hires` | 20 | 76 | 21 |
| Street Racer, 4 players, 8x, `rotation_hires` | 17 | 87 | 26 |
| Sonic R, 8x | 69 | 160 | 100 |
| Zen Nihon Pro Wres (704 x 480 interlaced), 8x | 33 | 60 | 38 |
| Sonic R, 4x * | 164 | 214 | 173 |
| Zen Nihon Pro Wres, 4x * | 92 | 110 | 95 |
| Burning Rangers, 8x * | 86 | 141 | 113 |
| Street Racer, 4 players, 8x * | 98 | 174 | 128 |
| Waku Waku 7, 8x * | 191 | 188 | 193 |
| Sonic R, 1x * | 219 | 221 | 219 |
| Sonic R, software VDP1 * | 216 | 215 | 221 |

\* Measured with the build before the last speed fix, which only concerns `rotation_hires`.

The machine's own speed varied by up to a third during the day, so only numbers in the same row can be compared. Restricted to 8 of its 16 logical processors, one-player Street Racer at 4x with `rotation_hires` ran at 51, 107, 126 and 149 fps with 1, 2, 3 and 4 threads (old build: 51), and Zen Nihon Pro Wres at 4x at 91, 104, 109 and 108 (old: 88).

### Findings

- **ThreadSanitizer found a mistake that no comparison had shown.** `SetThreadCount()` lowered the number of threads while the first thread could still have lines to draw, which it might then have drawn a second time. The number is only set when a game is loaded, with nothing in the queue, so it could not happen in play. The queue is now emptied first.
- **Comparing costs time where everything moves.** In one-player Street Racer at 4x with `rotation_hires`, the new code on one thread was at first slower than the old (40 against 51 fps). Building the comparison masks with fewer instructions fixed it.
- **Comparing two runs of a game needs care.** States have to be loaded at the same frame of the emulated session. Otherwise, with `ss.vdp1.subpixel` on, some polygons differed between two runs of the old build, up to about 290 frames after loading; probably data that the option keeps from before the load (not looked into). A key pressed while the emulator's window has the focus also changes the run.

### Known limits

- **One case where the number of threads can matter.** In the high resolution modes (640 or 704 wide), vertical cell scroll of NBG1 uses values that Mednafen's renderer does not fetch in those modes: it reads what the line before left in its buffer, at 1x as well. Lines like that are all drawn by the first thread, but with several threads, the first one after other lines can come out differently. In the random test this was 5 to 11 of 250 such places. No game doing this is known. `ss.vdp2.threads 1`, the default, avoids it.
- These same lines, when enlarged, now use the leftovers of the 1x line. In the old build they depended on which pixels had been mixed again.
- More threads mean more processor load in total, since each one keeps up the whole state.

### Not verified

- Games on Linux, and other processors. The Intel laptop was only imitated, by allowing 8 of the 16 logical processors here.
- Rewinding by hand. State loading during play and the per-frame state saving of the rewind function were covered.

---

## Full CPU cache emulation as a setting (`ss.cpu_cache`)

**Date:** 2026-12-23
**Status:** done on Windows (MSYS2 MINGW64, Ryzen 7 9850X3D), not committed. Not built on Linux. Not part of the GPU renderer; recorded here because this is the fork's log.

The Saturn core is not cycle-accurate. `src/ss/sh7095.inc` itself says that "overall timing is extremely approximate". One large simplification can be switched off with code that already exists: for most games, instruction fetches skip the SH-2's cache and take no memory time. Upstream emulates the cache completely only for the games in its database (`db.cpp`), because of the processor load.

### Changes

| File | Change |
|---|---|
| `src/ss/ss.cpp` | `ss.cpu_cache`: `auto` (default, as before) or `full` (every game). Applied in `InitCommon()`. The debug override `ss.dbg_cem`, which is not saved, still wins over it. |
| `README.md` | Description, and how to set it for one game. |

### Results

| Check | Result |
|---|---|
| `auto` against the build from before, 4 games, same button presses | All 36 pictures and 36 states identical |
| `full` against the old build with `-ss.dbg_cem full`, same play | All 36 pictures and 36 states identical |
| OpenGL at 4x, with and without `ss.vdp1.subpixel`, against software, in both modes | All 144 states identical, leaving out the preview picture that a state file contains |
| States saved in one mode and loaded in the other, both ways, 4 games | The games play on |
| Saved in `mednafen.cfg`; overridden by a per-game file; invalid value refused | Works |
| 21 games from power-on, 7,300 frames each, in both modes | No crash or hang; the same screens in both, with small shifts in time |

Frames per second, unthrottled, software renderer, median of 3:

| Game | `auto` | `full` |
|---|---|---|
| Sonic R | 180 | 156 |
| Street Racer | 170 | 144 |
| Zen Nihon Pro Wres | 140 | 120 |
| Burning Rangers | 160 | 135 |

### Findings

- **Tighter synchronization is affordable here, but does nothing alone.** A test build updated the SCU, VDP1 and sound at least every 2 cycles instead of every 64 to 1,019, on top of `full`. It ran at 72 to 89 fps in three of these games, 1.6 to 1.7 times slower than `full`. How each part spends its time would have to be modelled as well.
- State files contain a preview picture. Comparisons between renderers have to skip it.

### Not verified

- Linux, the Intel laptop, netplay, and play beyond the first two minutes of each game.
- "Digital Monster Version S", which hangs with full emulation according to a comment in `db.cpp`. ST-V games.

---

## L7: libretro port: sub-pixel corners, sprite filter, rotation layers at output resolution, VDP2 threads

### Status

2026-12-23. Done and tested on Windows and Linux in `C:\Code\beetle-saturn-libretro`, branch `fork-updates` (base `e0a1d64`), uncommitted. Source: this fork's branch `full-cpu-cache` at `cda7b97`.

| Fork commit | In the libretro core |
|---|---|
| `64458a2` sub-pixel corners | `beetle_saturn_vdp1_subpixel` |
| `d95e608` sprite filter, even enlargement of unzoomed sprites | `beetle_saturn_vdp1_sprite_filter`; the even enlargement is always on above 1x |
| `b79ca94` rotation layers at output resolution | `beetle_saturn_vdp2_rotation_hires` |
| `8d2b614` VDP2 threads, unchanged pixels reused | `beetle_saturn_vdp2_threads` (`1` by default); the reuse is always on above 1x |
| `cda7b97` full CPU cache | Nothing to port: the core has `beetle_saturn_cpucache_emumode` |
| MCP server, debugger and driver changes | Left out: standalone only |

### Differences from the fork

- Threads hand lines over without locks or timed waits: each has its own read position in the command queue and claims lines with a compare-and-swap; idle threads park on an eventcount. The state of each is in `struct LineRenderer`, allocated at load.
- Rotation values of the line before are only used where that line had rotation layers (`rv_valid`), because this core computes them only on such lines.
- The SH-2 JIT is off while sub-pixel corners are active, since the tracker follows the interpreter.
- All of it is under `HAVE_VDP1_HWR`.

### Checks

| Check | Result |
|---|---|
| `vdp1_hwr_test.sh 3000`, Windows, new checks 11 to 14 included | All pass; check 8 skipped |
| `vdp2_rot_test.py` (new) | 360 random setups pass on an earlier build of this work, the final code passes 40 on Windows and 12 on Linux (llvmpipe) |
| Three faults put into the VDP2 code on purpose | All found by `vdp2_rot_test.py` (one only after blended sprites were made common in its setups) |
| Burning Rangers, Street Racer, Sonic R with rotation layers enlarged | States as software's; frames identical with 1, 4 and 8 threads and with every pixel mixed |
| Unevenly enlarged blocks at 4x, one frame | 26,665 of 79,200 before, 608 now |
| Stock build against the one before, 3 games, 3,000 frames | States and frames identical |
| `check_lockfree.py`, and on Linux the VDP2 slot, deinterlacer, SH-2 multiplier, scheduler and JIT tests | Pass (run before the last small edits to the VDP2 files) |
| ThreadSanitizer on `renderer_thread_test.c`, 1 to 8 threads | No warnings |
| Windows, Linux, and MinGW-w64 cross builds | Clean |

### Speed

Frames per second, unthrottled, Street Racer, 3,000 frames, best of 2:

| Build | 4x | 8x |
|---|---|---|
| Before | 359.5 | 290.8 |
| 1 thread | 352.2 | 296.9 |
| 2 threads | 347.7 | 356.8 |
| 4 threads | 342.3 | 348.8 |
| Rotation layers enlarged, 1 thread | 222.1 | 118.6 |
| Rotation layers enlarged, 4 threads | 338.5 | 296.9 |

On this machine VDP2 rendering is not the limit at 4x, so more threads only help there with enlarged rotation layers. Stock build: 326.1 fps before, 327.4 after (Street Racer, best of 9).

### Not verified

- Check 8 of the renderer test: no interlaced game on this machine now. Interlaced modes are covered by `vdp2_rot_test.py` only.
- By hand in RetroArch, on Batocera, or on a weaker machine.
- "Digital Monster Version S" with full cache emulation.
