# GPU-accelerated VDP1 renderer for Mednafen Saturn: investigation

Tree analysed: Mednafen 1.32.1 (`configure.ac`), Saturn module in `src/ss/`.
No source was modified, and no builds or tests were run for this analysis.

Markers used throughout:

- **[V]** behaviour verified by reading the source in this tree.
- **[A]** assumption or design proposal that still needs proof.

## Summary

- **Recommendation:** a hybrid design (alternative B in section 6). The existing software VDP1 stays authoritative and untouched. A GPU "shadow" renderer replays the same command stream at Nx and only replaces the pixels VDP2 displays.
- **The software renderer remains fully available.** The hardware renderer is a selectable option alongside it, off by default. Section 2 states this as a hard requirement and explains how the design guarantees it.
- **API:** OpenGL 3.3 core in a separate offscreen context, optional at configure time and at run time.
- **First milestone:** capture VDP1 commands, draw flat and Gouraud polygons on the GPU at 1x offscreen, and diff against the software framebuffer. Emulator output is not changed.

## 1. Architecture overview

- **VDP1 is a cycle-timed coroutine [V].** `Update()` (`src/ss/vdp1.cpp:840`) feeds `CycleCounter`, and `DoDrawing()` (`vdp1.cpp:717`) suspends and resumes mid-primitive via `VDP1_EAT_CLOCKS`. Commands return cycle costs, which drive `EDSR`, `COPR`, `LOPR` and the SCU VDP1 interrupt.
- **VDP1 memory is plain arrays [V].** `VRAM[0x40000]` and `FB[2][0x20000]` (`vdp1.cpp:119-120`) are read and written by the CPU through `Read16_DB`/`Write8_DB`/`Write16_DB` (`vdp1.cpp:1241-1316`). Both are saved in savestates (`vdp1.cpp:1411-1412`).
- **VDP2 is split across two threads [V].** Timing runs on the emulation thread (`src/ss/vdp2.cpp`). Pixel work runs on a render thread fed by a queue (`WWQ`, `RThreadEntry`, `src/ss/vdp2_render.cpp:3217-3304`).
- **The only VDP1 to VDP2 pixel path is `VDP1::GetLine()` [V].** It is called once per active line (`vdp2.cpp:551`) and copies 352 raw `uint16` values into `LIB[line].vdp1_line`.
- **Output is a CPU surface [V].** VDP2 `DrawLine()` (`vdp2_render.cpp:2697`) writes into `espec->surface`, fixed at 704x480 (576 for PAL) by `VDP2REND_SetGetVideoParams` (`vdp2_render.cpp:3354-3364`).
- **The GL context belongs to the main thread [V].** Emulation runs on `GameThread` (`src/drivers/main.cpp:1279`). `OpenGL_Blitter` only presents the finished surface, from a compatibility-profile context (`src/drivers/video.cpp:945`). `src/mednafen-driver.h` has no core-to-GPU hook, and there is no Vulkan code in the tree.

## 2. Renderer selection: the software renderer stays

This is a hard requirement of the project: the hardware renderer is an additional, selectable option. The software renderer is never removed, replaced or degraded.

### What the user sees

Two new settings in the Saturn settings table (`src/ss/ss.cpp`, near line 2487, next to `ss.h_blend` and `ss.correct_aspect`) **[A, names are proposals]**:

| Setting | Values | Default | Meaning |
|---|---|---|---|
| `ss.vdp1.renderer` | `software`, `opengl` | `software` | Which renderer produces the VDP1 pixels that are displayed. |
| `ss.vdp1.scale` | `1` to `4` | `1` | Internal resolution multiplier. Only used when the renderer is `opengl`. |

### Guarantees

1. **Default is software.** A user who never touches the settings gets today's emulator.
2. **Software mode runs no new code on the hot path.** With `ss.vdp1.renderer software`, no GL context is created, no render thread is started, no commands are captured, and `fb_width`/`fb_height` keep their current values. The only cost is one predictable branch at the capture hook.
3. **The software rasteriser is never bypassed.** Under the hybrid design the code in `vdp1.cpp`, `vdp1_common.h`, `vdp1_poly.cpp`, `vdp1_sprite.cpp` and `vdp1_line.cpp` keeps running in both modes, because it owns timing, registers and the CPU-visible framebuffer. Selecting `opengl` adds a second consumer of the command stream; it does not switch the first one off.
4. **Emulated state is identical in both modes.** Savestates, rewind and netplay carry only the software `FB[]` and `VRAM[]` (`vdp1.cpp:1411-1412`). A savestate made in one mode loads in the other. This is checked by test (section 8).
5. **Automatic fallback.** If the GL context cannot be created, or the driver lacks GL 3.3, the module logs a notice and continues in software mode. This also covers the `softfb` video driver and platforms without OpenGL.
6. **Build-time option.** The GL backend is compiled only when enabled at configure time, so the Win9x and DOS build paths (`mswin/`, `README.DOS`) are unaffected.
7. **Per-content fallback inside hardware mode.** Anything the GPU path does not handle (section 5) is shown from the software framebuffer at native resolution, so hardware mode never shows less than software mode would.

### Where the switch lives

- Read once at load in `InitCommon`/`Load` in `ss.cpp`, alongside the existing `MDFN_GetSettingB("ss.h_blend")` calls (`ss.cpp:1539-1541`), and passed to `VDP1::Init` and `VDP2::SetGetVideoParams`.
- `VDP1::GetLine` (`vdp1.cpp:1029`) is the single point where displayed pixels leave VDP1. In software mode it behaves exactly as today. In hardware mode it additionally supplies the Nx rows.
- `VDP2REND_SetGetVideoParams` (`vdp2_render.cpp:3344`) sizes the output surface. It uses the scaled size only in hardware mode.

Changing the renderer takes effect at game load, like the other video-geometry settings in this module **[A]**.

## 3. Rendering pipeline analysis

### Command processing [V]

`DoDrawing` copies 16 words from VRAM and dispatches through `command_table`/`resume_table` (`vdp1.cpp:751-770`). Jump, call and return are handled at `vdp1.cpp:803-826`. Clip and local-coordinate commands set globals (`vdp1.cpp:324-349`).

### Polygon rasterisation [V]

Nothing is a triangle.

- A quad is `dmax+1` lines swept between two `EdgeStepper`s (p0 to p3 and p1 to p2), set up in `CMD_PolygonG_T` (`vdp1_poly.cpp:143`) and `SpriteBase` (`vdp1_sprite.cpp:147`).
- Each line is a Bresenham walk in `DrawLine<>` (`vdp1_common.h:480`) that plots an extra anti-alias pixel at each step corner.
- Pixels are therefore overdrawn inside a single primitive, which changes results in the read-modify-write modes.
- `SetupDrawLine` (`vdp1.cpp:482`) pre-clips by collapsing a line to a point, and coordinates wrap at 13 bits.

### Texture mapping [V]

- Each line uses one texture row (`big_t`), with `VileTex` stepping along it.
- `TexFetch<>` (`vdp1.cpp:352`) reads VRAM lazily, at draw time, texel by texel.
- It handles 8 colour modes, end codes (`ec_count`; a line stops at the second one), transparent-pixel disable, and high-speed shrink with `FBCR_EOS`.
- The 16-colour lookup table and the Gouraud table are latched at command setup (`vdp1_sprite.cpp:258-287`).

### Gouraud shading [V]

`GourauderTheTerrible` (`vdp1_common.h:72`) is a per-channel 5-bit integer DDA along the edges and then along each line. It is applied through `gouraud_lut`, which subtracts 16 and clamps to 0..31.

### Transparency and write modes [V]

`PlotPixel<>` (`vdp1_common.h:211`) covers:

- replace, shadow, half-luminance and half-transparency, the last gated on the destination MSB;
- the odd Gouraud+shadow case, which writes 0;
- MSB-on, mesh, double-interlace line skip, and three framebuffer layouts (16bpp, 8bpp, 8bpp rotated).

### The framebuffer does not hold colours [V]

Each 16-bit value is either RGB555 plus MSB, or palette index plus priority and colour-calculation bits. `T_DrawSpriteData` (`vdp2_render.cpp:2139`) decodes it at scanout according to one of 16 sprite types and looks up `ColorCache`.

### Framebuffer management and switching [V]

All of it is in `SetHBVB` (`vdp1.cpp:895`):

- swap at vblank-out, per `FBCR` and `FBManualPending`;
- abort of in-progress drawing on swap;
- auto-start of drawing via `PTMR`;
- cycle-budgeted vblank erase.

Normal erase happens inside `GetLine`, one line per displayed line, on the displayed buffer (`vdp1.cpp:1091-1112`). That is why the call site says "Always call, has side effects".

### VDP2 composition [V]

Per line, `DrawLine` builds `LB.spr`, `LB.nbg[]` and `LB.rbg0` (704-wide `uint64` buffers, `vdp2_render.cpp:463`). It then applies windows and runs `T_MixIt` (`vdp2_render.cpp:2381`) for priority, colour calculation, shadow and colour offset. A rotated sprite framebuffer is resampled in `GetLine` using VDP2 `RotParams[0]`.

### Interactions with other hardware [V]

- **SCU bus:** all CPU and DMA access to VDP1 goes through the dispatch at `src/ss/scu.inc:840-905`, which also applies access-time penalties and calls `Write_CheckDrawSlowdown`/`Read_CheckDrawSlowdown`.
- **SCU DMA:** `SCU_CheckVDP1HaltKludge` (`scu.inc:1423`) stalls VDP1 drawing while a DMA into VDP1 is active.
- **VDP2 timing:** `VDP2::Update` calls `VDP1::SetHBVB` (`vdp2.cpp:587`) on every update.
- **SMPC:** resets VDP1 (`src/ss/smpc.cpp:1191`).
- **Per-game hacks:** `HORRIBLEHACK_VDP1VRAM5000FIX`, `HORRIBLEHACK_VDP1RWDRAWSLOWDOWN` and `HORRIBLEHACK_VDP1INSTANT`, assigned in `src/ss/db.cpp:442-483`.
- **Debugger:** `PeekFB`/`PokeFB`/`PeekVRAM`/`PokeVRAM` (`src/ss/debug.inc:170-277`).

## 4. Source inventory

| Area | File | Key symbols |
|---|---|---|
| VDP1 core | `src/ss/vdp1.cpp` | `DoDrawing`, `Update`, `StartDrawing`, `SetHBVB`, `GetLine`, `WriteReg`, `ReadReg`, `TexFetch`, `SetupDrawLine`, `EdgeStepper::Setup`, `StateAction` |
| VDP1 shared | `src/ss/vdp1_common.h` | `PlotPixel`, `DrawLine`, `GourauderTheTerrible`, `VileTex`, `line_data`, `prim_data`, `AdjustDrawTiming` |
| VDP1 primitives | `src/ss/vdp1_poly.cpp`, `vdp1_sprite.cpp`, `vdp1_line.cpp` | `CMD_*`, `RESUME_*`, `LineFuncTab` |
| VDP2 timing | `src/ss/vdp2.cpp` | `AddHCounter`, `IncVCounter`, `Update`, `FetchRotParams` |
| VDP2 render | `src/ss/vdp2_render.cpp` | `DrawLine`, `T_DrawSpriteData`, `T_MixIt`, `ApplyWin`, `VDP2REND_DrawLine`, `VDP2REND_SetGetVideoParams`, `LIB[]` |
| Bus glue | `src/ss/scu.inc:840-905`, `scu.inc:1423` | VDP1 bus dispatch, `SCU_CheckVDP1HaltKludge` |
| Module | `src/ss/ss.cpp`, `src/ss/db.cpp:442-483` | events, settings table (near line 2487), `HORRIBLEHACK_VDP1*` game list |
| Debugger | `src/ss/debug.inc:170-277` | `PeekFB`, `PokeFB`, `PeekVRAM`, `PokeVRAM` |
| Driver | `src/drivers/main.cpp`, `video.cpp`, `opengl.cpp` | `GameLoop`, `SoftFB`, `BlitScreen`, `OpenGL_Blitter` |
| Build | `src/ss/Makefile.am:20-21`, `configure.ac:874` | VDP source list, SDL2 2.0.5 minimum |

## 5. GPU feasibility

### Must stay exact software [V-derived]

- draw timing, and `EDSR`/`COPR`/`LOPR`/interrupt behaviour;
- CPU-visible framebuffer and VRAM contents;
- draw aborts (swap, `ENDR`);
- the kludges in `Write_CheckDrawSlowdown`, `HORRIBLEHACK_VDP1INSTANT` and `SCU_CheckVDP1HaltKludge`;
- savestate, rewind and netplay content.

Games in `db.cpp` already break on small timing errors, so a GPU cannot own any of this.

### Safe to accelerate as enhanced output only [A]

- quads, sprites and lines in the 16bpp framebuffer mode;
- system clip and user clip inside (scissor); user clip outside (stencil or discard);
- mesh, Gouraud, and the write modes.

### Shown from the software framebuffer at first [A]

- 8bpp framebuffer modes (`TVMR_8BPP`) and double-interlace (`FBCR_DIE`);
- CPU writes into the framebuffer (FMV, software-rendered games);
- framebuffer coordinate wrap;
- Gouraud+shadow;
- primitives aborted mid-draw.

### Constraints on the GPU design

- **Storage must be the raw 16-bit word.** RGB cannot be resolved at VDP1 time without breaking VDP2 priority, colour calculation and mid-frame CRAM changes.
- **Texture filtering is out of scope for a faithful pipeline.** Palettised data cannot be interpolated.
- **Texture cache does not depend on VDP2 CRAM.** VDP1 writes palette indices, not colours, so cache keys need only the VRAM range, colour mode, colour-bank or lookup-table words, and the end-code and transparency bits.
- **Draw order is strict.** There is no Z, and three modes read the destination.
- **Blend proposal [A].** Store the word as 5/5/5 in RGB8 (value shifted left 3) with the MSB as alpha 0.5. Then:
  - half-transparency is fixed-function blending with `ONE_MINUS_DST_ALPHA` / `DST_ALPHA`;
  - shadow is `ZERO` / `ONE_MINUS_DST_ALPHA`;
  - MSB-on is an alpha-only write.

  This avoids framebuffer fetch and fits GL 3.3 and GLES 3.0. It is derived from the `PlotPixel` arithmetic and has not been tested.
- **Divergence by design.** The GPU draws each pixel once. Hardware overdraw artifacts in half-transparent distorted sprites will not be reproduced at Nx.
- **VRAM races.** Texels are read lazily over emulated time, so a snapshot at command start is an approximation. The existing `SS_DBG_VDP1_RACE` instrumentation exists because games do race here.

### GPU and CPU synchronisation

- Every framebuffer mutation becomes an entry in one ordered stream per framebuffer: draw command, erase, CPU write, vblank erase.
- The finished draw buffer is read back once per swap (PBO plus fence). The VDP2 render thread waits on the fence, not the emulation thread.
- The per-line erase in `GetLine` is mirrored on the read-back copy and sent to the GPU as fill commands for the next draw phase.
- After a savestate load the enhanced buffers are invalid and are reseeded from the software `FB[]`, upscaled without filtering.

### API choice

OpenGL 3.3 core in a separate offscreen context on its own thread.

- The workload is small and needs no compute.
- The tree already carries SDL2 and a GL loader pattern (`LFG` macros in `opengl.cpp:769`).
- Vulkan adds a dependency and a macOS translation layer for no functional gain here.
- The backend interface should be renderer-agnostic so another backend can plug in later, such as a multithreaded software Nx rasteriser. I estimate that is viable at 2x; I have not measured it.

### Output path

`fb_width`/`fb_height` must grow to roughly 352N x 240N (minimum 704x480) in hardware mode. `SoftFB` allocates from them (`main.cpp:2073`), so the driver needs no structural change. **[A]** Filters, the QuickTime recorder and `TBlur_Init` (`src/mednafen.cpp:1010`) have not been audited for large surfaces.

## 6. Architecture alternatives

| | A. Full GPU | B. Hybrid (recommended) | C. GPU + selective fallback |
|---|---|---|---|
| Authority | GPU framebuffer | Software framebuffer; GPU is display-only | GPU, software for flagged operations |
| Software renderer still selectable | Only as a separate code path to maintain | Yes, by construction; it always runs | Yes, but two diverging paths |
| CPU framebuffer reads/writes | Readback on every access, stalls | Unaffected | Readback and upload at each transition |
| Timing and kludges | Must be re-derived without rasterising | Unchanged | Unchanged only if the timing model stays |
| Savestates, netplay | Break or need GPU readback | Unchanged; enhanced buffers reseeded | Fragile |
| Verification | No reference | Diff GPU at 1x against `FB[]` every frame | Partial |
| Cost | Lower CPU use | Software VDP1 still runs, plus GPU work | Highest complexity |
| Risk | High: `PlotPixel`/`DrawLine` are not reproducible bit-exactly on a GPU | Low: worst case is a native-resolution region | Medium to high: state ping-pong bugs |

B also covers C's use case. A single "upload this native rectangle from `FB[]`" command is the universal fallback inside the GPU stream.

## 7. Implementation roadmap

1. **M1, proof of concept (section 9).** Capture and replay flat and Gouraud polygons at 1x, offscreen, with a diff. Introduces `ss.vdp1.renderer` with `software` as default.
2. **M2, full 16bpp primitive set at 1x.** Done, by a different method from the one listed here; see section 12.
   - Sprites, with textures decoded at capture into raw words plus transparent and end-code masks.
   - Texture cache keyed on a VRAM-range hash and the mode bits.
   - Lines, clipping, mesh, and the write modes.
   - Exit criterion: per-mode diff thresholds against `FB[]`.
3. **M3, framebuffer lifecycle.** Mirror `SetHBVB` swap and erase, the `GetLine` per-line erase, CPU framebuffer writes (as native-upload commands) and aborts. Reseed after `StateAction` load.
4. **M4, Nx output.**
   - Read back the finished draw buffer at swap.
   - Extend `GetLine`/`LIB` to carry N sub-rows.
   - Generalise the `TA_HiRes` indexing in `T_DrawSpriteData`.
   - Widen the `LB` buffers, run `MixIt` N times per VDP2 line, and scale `fb_width`/`fb_height` and `LineWidths`.
   - Step `rot_xinc/N` for rotated framebuffers.
   - Introduces `ss.vdp1.scale`.
5. **M5, selection and fallback hardening.** Automatic fallback to software when context creation fails; configure-time switch; documentation of both settings.
6. **M6, optional.** 8bpp modes, double-interlace, and GPU-side VDP2 mixing if CPU mixing at 4x proves too slow.

Every milestone must pass the software-mode regression check in section 8 before merge.

## 8. Compatibility risks and testing

### Risks

- VRAM races on texture snapshots.
- Seams between adjacent quads. Hardware edges are inclusive, so GPU quads need roughly half a pixel of expansion. **[A]** from general emulator knowledge, not from this tree.
- Games that read the framebuffer back for effects. These are safe under B but will show native-resolution regions.
- Sprite-window and shadow pixels at sub-pixel edges.
- VDP2 thread cost at 4x.
- Interlaced and hi-res modes, where the effective scale should be capped.
- Platforms without GL 3.3 (handled by automatic fallback to software).

### Testing

- **Software mode is unchanged.** With `ss.vdp1.renderer software`, output frames and savestates must be byte-identical to the unmodified tree (commit `5496284`).
- **Emulation is untouched in hardware mode.** Savestates taken with the renderer set to `opengl` must be identical to those taken with `software` at the same frame.
- **Cross-mode savestates.** Save in one mode, load in the other, in both directions.
- **GPU correctness.** Automated 1x GPU-against-`FB[]` diff per frame, with per-command attribution from the capture log.
- **Fallback.** Force context creation to fail and confirm the module continues in software mode.
- **Regression set.** Titles from the `db.cpp` hack list (Virtua Fighter, Burning Rangers, Grandia, Thunderhawk II), plus titles using rotated framebuffers, mesh and half-transparency.
- **Offline replay.** Captured command traces replayed in CI.

## 9. Recommended first proof of concept

- **Setting.** Add `ss.vdp1.renderer` with default `software`. Everything below is active only when it is `opengl`.
- **Capture.** Add a hook in `DoDrawing` after the dispatch at `vdp1.cpp:772`. Record `CommandData`, the clip and local-coordinate globals, `TVMR`/`FBCR`, and the four Gouraud words. Also record frame boundaries from `SetHBVB`.
- **Hand-off.** Push records to a lock-free queue, the same pattern as `WWQ`.
- **Context.** Add one driver entry point that creates a hidden-window GL 3.3 context for a new render thread.
- **Render.** Draw only `CMD_Polygon` in replace mode at 1x into an FBO.
- **Verify.** Read back at swap, then log a diff against `FB[]` and optionally dump images.
- **No write-back.** The PoC writes nothing back into the emulator, so displayed output is identical in both modes at this stage.

## 10. Division of work between research and implementation models

**Research model (highest capability):**

- Write the VDP1 semantic spec from `PlotPixel`/`DrawLine`/`TexFetch`.
- Prove or refute the blend-encoding proposal.
- Define diff thresholds and the test matrix.
- Analyse diff failures and review every change that touches `vdp1.cpp` or `vdp2_render.cpp`.

**Implementation model:**

- Build well-specified units with acceptance tests: capture structs and hooks, GL loader and context plumbing, FBO and shader code, texture cache, settings, VDP2 scaling changes, the trace replayer.

**Gates:** each milestone merges only after the research model signs off on the diff results, the software-mode byte-identity check and the savestate-identity check.

## 11. M1 implementation status

M1 (the proof of concept in section 9) is implemented. It builds and links on Windows (MSYS2 MINGW64, GCC 16.2.0, SDL 2.32.10). It has been tested with one game. Savestates and displayed frames are identical to the unmodified tree (commit `5496284`) and between `software` and `opengl`, and savestates load across the two settings. In a 420 s run the GPU drew 206,624 polygons with 361,623 mismatched pixels (about 1.75 per polygon, 55% of them within one colour step). The differences are missing anti-alias pixels along diagonal edges and one-step Gouraud rounding, so M2 needs a coverage rule that reproduces the line sweep and a Gouraud calculation that reproduces the integer steppers. The statistics, the check table and the build details are in `Documentation/ss-gpu-renderer-log.md`.

### What was added

- `src/ss/vdp1_hwr.h`, `src/ss/vdp1_hwr.cpp`: command capture, render thread, OpenGL 3.3 rendering and the comparison.
- `src/ss/vdp1.cpp`: capture hooks, each behind `if(MDFN_UNLIKELY(HWR_Active))`. No existing statement was changed.
- `src/ss/ss.cpp`: the `ss.vdp1.renderer` setting (`software` default, `opengl`), and the `HWR_Init`/`HWR_Kill` calls.
- `src/mednafen-driver.h`, `src/drivers/video.cpp`: `MDFND_OSGL_*`, an optional offscreen OpenGL context service for emulation modules.
- `src/ss/Makefile.am` and `src/ss/Makefile.in`: the new source file.

### How it differs from the section 9 sketch

- Hooks sit at command boundaries: `HWR_CmdBegin` after a command's setup, `HWR_CmdEnd` after its last pixel. Polygons are sent to the GPU at command end, so order is preserved.
- Every command the GPU path does not draw is copied from the software framebuffer (bounding box) at command end. The GPU framebuffer therefore tracks the software one, and the end-of-pass diff measures only GPU polygon error.
- Each pass starts with a full copy of the software draw framebuffer, so erases and savestate loads need no tracking yet.
- The framebuffer is an `R16UI` texture holding raw VDP1 words. The blend-encoding proposal in section 5 is not used yet, because M1 has no blending modes.
- Passes aborted mid-primitive, or with CPU framebuffer writes, are skipped and counted.

### GPU-drawn subset

Command 0x4 (polygon), replace mode with or without Gouraud, 16bpp framebuffer, no mesh, no MSB-on, no user-clip-outside, system clip within 512x256, vertices within -1024..1023. Everything else takes the software-copy path.

### How to use it

Run with `-ss.vdp1.renderer opengl`. The console prints the GL renderer string at load, then a `[VDP1-HWR]` statistics line every 600 drawing passes and at close: passes compared, GPU polygons, software copies, and mismatched pixels (total, how many are within one step per colour channel, how many the GPU missed or drew in excess, and how many are interior). Set the environment variable `MDFN_SS_VDP1_HWR_DUMP` to a directory to get PPM images of passes with mismatches: software framebuffer, GPU framebuffer, and the differences marked.

### Not yet verified

- That it compiles on platforms other than MSYS2 MINGW64 (GCC 16.2.0, SDL 2.32.10, msvcrt).
- Games other than the one tested, and scenes that need controller input.
- Driver behaviour with a second SDL window and context, particularly on macOS.
- The fallback when context creation fails.

## 12. M2 implementation status

M2 is implemented and tested on Windows with three games. The GPU framebuffer matched the software framebuffer exactly in every compared pass (zero mismatched pixels in 50,397 passes and 8.5 million primitives across the three normal runs), and savestates and displayed frames are still identical to the unmodified tree. Details and numbers are in `Documentation/ss-gpu-renderer-log.md`.

### How it differs from the plan in section 7

- **No triangles.** Each VDP1 line is one GPU instance, and the fragment shader reproduces the VDP1's line stepping, anti-alias pixel, texel selection and Gouraud steppers with integer closed forms. The triangle approach of M1 could not match.
- **No texture cache.** VRAM is mirrored in a GPU texture and the shader decodes texels itself. Cache keys, invalidation and VRAM-range hashing are not needed.
- **No blend encoding.** The proposal in section 5 (5/5/5 in RGB8 with the MSB as alpha) is not used. The framebuffer stays a raw 16-bit word, and the modes that read the destination read a copy of the framebuffer in the shader. This is exact, including pixels the VDP1 draws more than once within a primitive, which section 5 listed as a divergence by design.
- **Exit criterion.** Section 7 asked for per-mode diff thresholds. The result is zero in every mode exercised, so no thresholds were set.

### What this means for later milestones

- **M4 (Nx output).** The same rule can be run on coordinates multiplied by N. Whether that looks right and how fast it is have not been tried. The alternative is a separate, geometric Nx renderer verified against this one at 1x.
- **Cost.** A primitive costs one instance per line, and a non-horizontal line of a framebuffer-reading primitive costs a framebuffer copy and a draw call. Speed has not been measured.
- **Driver risk.** One Intel driver ordered writes to two render targets inconsistently. The renderer uses a single target for that reason. Other drivers have not been tried.

### Hooks in the VDP1 core

Three calls were added to `src/ss/vdp1.cpp` in M2, each behind `if(MDFN_UNLIKELY(HWR_Active))`: after the two VRAM write paths and after the `FBCR` register write.

### Testing aids

`MDFN_SS_VDP1_HWR_DUMP` (debug dumps of mismatching passes) and `MDFN_SS_VDP1_HWR_FORCEMODES` (forces write modes onto a game's commands; alters emulated state, for testing only).

## 13. M3 and M4 implementation status

A first version of both exists; the milestone log has the details and the measurements.

### How it differs from the plan in sections 5 and 7

- **Nx drawing is the VDP1's own line rule on coordinates multiplied by N**, not a geometric rasteriser. It reuses the code verified at 1x. Rectangles with horizontal and vertical sides are stretched to cover whole blocks; lines are drawn N thick.
- **The framebuffer lifecycle is not mirrored event by event.** Instead, the software framebuffer is compared with a copy taken when the last GPU pass into it ended. Equal means the GPU's enlarged framebuffer is current; anything else re-seeds it from the software framebuffer. One hook was added (`HWR_FrameStart`), none for erase.
- **VDP2 mixing was not rewritten.** Each line is drawn as before; where enlarged sprite rows exist, the other layers' line buffers are widened and the existing sprite decode and `MixIt` run once per output row.
- **Settings:** `ss.vdp1.scale` and `ss.vdp1.fill_gaps`.
- **Corner positions:** whole original pixels, as the game gives them, unless `ss.vdp1.subpixel` is on (2026-12-22). That option recovers the fractions from the games' SH-2 calculations; see the milestone log.
- **Sprite artwork:** enlarged as it is, unless `ss.vdp1.sprite_filter` is on (2026-12-22). That option smooths the edges in it by choosing between neighbouring framebuffer words, so the VDP2 renderer needs no changes; see the milestone log.
- **Rotation layers (RBG0, RBG1):** one sample per original pixel, unless `ss.vdp2.rotation_hires` is on (2026-12-22). That option samples their maps for every output pixel, in the VDP2 renderer's enlarged mix, on the CPU; see the milestone log.

### Gaps at higher resolution

Primitives whose edges only meet after rounding to whole pixels (T-junctions) leave single-pixel gaps at Nx with any method that uses the game's vertices. An optional output pass fills never-drawn pixels enclosed within less than one original pixel. It runs on the output copy only.

### Cost

On the one GPU tried, at 4x, the VDP2 thread's software mix costs about as much per frame as the GPU drawing. A geometric VDP1 renderer would not change that half.


### Update: cracks and speed

- Gaps at higher resolution are mostly not undrawn pixels but cracks through which an earlier-drawn primitive shows (scenes drawn back to front). The gap filling now works on primitive numbers stored per pixel: a run narrower than one original pixel is filled when two different, later primitives bound it.
- The VDP2 mix at scale N no longer costs N squared times the original: an output pixel whose enlarged sprite word equals the 1x word at that position gets the 1x result, and only the rest are mixed (4 to 10% of output pixels in the games measured). With that, on the Intel UHD the GPU's drawing with the line method (about 10 to 12 ms per pass at 4x) plus the output copy (about 6 ms) is what limits the frame rate at 4x; a geometric renderer would address the first part.
