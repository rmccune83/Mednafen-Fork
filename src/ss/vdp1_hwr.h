/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_hwr.h - VDP1 hardware(GPU) shadow renderer
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

#ifndef __MDFN_SS_VDP1_HWR_H
#define __MDFN_SS_VDP1_HWR_H

//
// The software VDP1 renderer is always authoritative; nothing in here may alter emulated state.
//
// When HWR_Active is false(the default, "ss.vdp1.renderer software"), none of the other functions are called
// except for HWR_Init() and HWR_Kill().
//
namespace MDFN_IEN_SS
{

namespace VDP1
{

enum
{
 RENDERER_SOFTWARE = 0,
 RENDERER_OPENGL
};

MDFN_HIDE extern bool HWR_Active;

// Performance measurement(MDFN_SS_PERF): microseconds the emulation thread spent in the GPU renderer's hooks, and of
// that, waiting for room in the render thread's queue.  Read and reset by the VDP2 renderer's report.
MDFN_HIDE extern int64 HWR_EmuHookUS;
MDFN_HIDE extern int64 HWR_EmuWaitUS;

// Call from the thread that loads the game, after VDP1::Init().  If the hardware renderer can't be brought up,
// a warning is issued and HWR_Active stays false.
//
// scale: 1 to only compare against the software renderer.  More than 1 to draw that many times larger in each
// direction and make the result available for display(see HWR_DisplaySeq()); no comparison is made then.
// fill_gaps: see the output pass in vdp1_hwr.cpp; only has an effect when scale is more than 1.
// triangles: draw opaque sprites and polygons as triangles(see TriVertexShaderSrc in vdp1_hwr.cpp) instead of line by
// line; only has an effect when scale is more than 1.
// mesh_blend: draw mesh sprites and polygons half-transparent instead of as a checkerboard where possible; only has an
// effect when scale is more than 1.
// sprite_filter: smooth the stair-stepped edges in sprites(see SpriteFilterSrc in vdp1_hwr.cpp); only has an effect when
// scale is more than 1.
//
void HWR_Init(const unsigned renderer, const unsigned scale, const bool fill_gaps, const bool triangles, const bool mesh_blend, const bool subpixel, const bool sprite_filter) MDFN_COLD;
void HWR_Kill(void) MDFN_COLD;

// Discards any capture in progress(reset, save state load).
void HWR_Invalidate(void);

// Drawing(a pass through the command table) is starting; the draw framebuffer is FBDrawWhichPtr.
void HWR_PassBegin(void);

// Called once for each drawing command, after the software renderer's setup for the command has run, and before
// any of its pixels are drawn.  cmd_addr: where the command was fetched from, as an index into VRAM[].
void HWR_CmdBegin(const uint16* cmd_data, const uint32 cmd_addr);

// Called once for each drawing command, after the software renderer has drawn all of its pixels.
void HWR_CmdEnd(const uint16* cmd_data);

// Drawing has ended.  'aborted' is true if it was cut short(possibly in the middle of a primitive).
void HWR_PassEnd(const bool aborted);

// The CPU has written to the draw framebuffer.
void HWR_FBWrite(void);

// The CPU has written to the FBCR register.
void HWR_FBCRWrite(void);

// The CPU has written to VRAM; word_addr is the index into VRAM[].
void HWR_VRAMWrite(const uint32 word_addr);

// Vertical blanking has ended, and the framebuffers have been swapped if they were going to be.
void HWR_FrameStart(void);

//
// For the emulation thread, any time during the frame that HWR_FrameStart() began: non-zero if an enlarged copy of the
// displayed framebuffer is going to be available for this frame.  Zero whenever the enlarged framebuffer can't be vouched
// for(nothing drawn by the GPU, CPU writes, rotated or 8bpp framebuffer, ...), in which case the software renderer's
// framebuffer is what there is to show.
//
uint32 HWR_DisplaySeq(void);

//
// For the threads that draw the display: waits for the copy that HWR_DisplaySeq() promised, and returns a pointer to the
// rows that correspond to line 'line' of the original framebuffer: *scale rows of 352 * *scale words each, *pitch
// words apart.  Returns a null pointer if the copy couldn't be made.  The pointer stays good until the frame after the
// next one has begun.
//
// *mask_offs: 0, or("ss.vdp1.mesh_blend") where in each row a bitmap follows the 352 * *scale words, one bit per word
// (lowest bit first), of the words that are part of a mesh to be shown half-transparent: such a word and the word
// *scale words to its left or right(whichever is marked too; the other half of the mesh) are each mixed with the other
// layers, and the two results averaged.
//
const uint16* HWR_DisplayRows(const uint32 seq, const unsigned line, unsigned* scale, size_t* pitch, size_t* mask_offs);

}

}

#endif
