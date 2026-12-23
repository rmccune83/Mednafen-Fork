/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp1_hwr.cpp - VDP1 hardware(GPU) shadow renderer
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

//
// Milestone 2: the full 16bpp primitive set at 1x.
//
// The software renderer in vdp1*.cpp keeps running unmodified and remains the only thing the emulated system,
// VDP2, save states, and the display ever see.  This file taps the command stream at command boundaries, and
// replays it on a separate thread into a 512x256 16-bit integer OpenGL framebuffer.
//
// The VDP1 doesn't draw triangles: a quad is a series of lines swept between two edges, each line a Bresenham
// walk with an extra "anti-aliasing" pixel at every step along the minor axis, and each line of a sprite reads one
// row of the texture.  The GPU path does the same:
//
//	* The emulation thread records each drawing command along with the state it depends on(clipping, local
//	  coordinates, Gouraud table), and keeps the render thread's copy of VRAM up to date.
//
//	* The render thread runs the edge steppers(the same code the software renderer uses) to get the end points
//	  of every line of the primitive, and sends each line to the GPU as one instance.
//
//	* The GPU draws a thin quad around each line, and the fragment shader decides with integer arithmetic if a
//	  pixel is one the VDP1 would plot for that line, which texel and Gouraud value it gets, and how it is written
//	  (clipping, mesh, end codes, transparency, and the color calculation modes).  Texels are read from a texture
//	  holding all of VRAM, so there is no texture cache.
//
// Commands the GPU path doesn't handle(8bpp and double-interlace framebuffer modes, coordinates that wrap, system
// clipping larger than the framebuffer) are "drawn" by copying the bounding box of the command out of the software
// framebuffer after the software renderer has finished with it.
//
// At the end of each drawing pass the GPU framebuffer is read back and compared against the software
// framebuffer, and statistics are printed periodically.  Nothing is ever written back into the emulator.
//
// Known limitations:
//
//	* Passes that are aborted mid-primitive, or during which the CPU wrote to the framebuffer, aren't compared.
//
//	* VRAM writes made while a sprite is being drawn take effect between lines; the VDP1 reads texels as it draws,
//	  so a write can take effect in the middle of a line.
//

#include "ss.h"
#include <mednafen/mednafen.h>
#include <mednafen/MThreading.h>
#include <mednafen/FileStream.h>
#include <mednafen/Time.h>
#include "vdp1.h"
#include "vdp1_common.h"
#include "vdp1_hwr.h"
#include "vdp2.h"
#include "subpix.h"

#include <atomic>
#include <vector>
#include <string>
#include <new>

namespace MDFN_IEN_SS
{

namespace VDP1
{

bool HWR_Active = false;

enum : int { FBW = 512 };
enum : int { FBH = 256 };
enum : size_t { FBWords = FBW * FBH };
enum : size_t { VRAMWords = 0x40000 };

// Give up on capturing a pass if it gets absurdly large(runaway command table, etc.).
enum : size_t { PassWordsLimit = 48 * 1024 * 1024 };

// Limits on what the GPU path takes; anything else is copied from the software framebuffer.
enum : int32 { CoordMin = -1024 };
enum : int32 { CoordMax = 1023 };
enum : int32 { ExtentMax = 1365 };	// Longer lines overflow the VDP1's 13-bit error accumulators.

enum : uint16
{
 // x, y, w, h, followed by w * h framebuffer words.
 OP_UPLOAD = 1,

 // address(low 16 bits, high bits), count(low 16 bits, high bits), followed by count VRAM words.
 OP_VRAM,

 // PR__COUNT words; see the PR_* enum below.
 OP_PRIM,

 // Like OP_VRAM, but preceded by one more word: the line of the preceding sprite(counting down, as PrimData.iter does)
 // that was next to be drawn when VRAM was written.  Only directly follows OP_PRIM or another OP_VRAM_AT.
 OP_VRAM_AT,

 // Line of the preceding sprite that was next to be drawn(as with OP_VRAM_AT), new state of FBCR's even/odd coordinate
 // select bit.  Only directly follows OP_PRIM, OP_VRAM_AT, or another OP_EOS_AT.
 OP_EOS_AT,

 // GPU primitive count, fallback count, followed by FBWords framebuffer words to compare against.
 OP_TARGET,	// Start of a pass: framebuffer number, whether the GPU's copy of it is still current(no upload follows), whether a new epoch begins.
 OP_PRESENT,	// Make the output copy of a framebuffer: framebuffer number, sequence number(low 16 bits, high bits).
 OP_COLORS,	// What the VDP2 currently makes of framebuffer words("ss.vdp1.sprite_filter"): a VDP2::SpriteColorState, ColorStateWords words.
 OP_DUMPREQ,	// Scale experiment: write the framebuffer to a file at the end of this pass.
 OP_END
};

//
// What the software renderer worked out when it set the command up, copied as is.  The vertices and the Gouraud table
// could be read again, but the game may have changed the table in the meantime; and there's no point in redoing
// the calculations anyway.
//
struct PrimSetup
{
 EdgeStepper e0, e1;
 VileTex big_t;
 int32 iter;
 uint32 tex_base;
};

enum : size_t { PrimSetupWords = (sizeof(PrimSetup) + 1) / 2 };
enum : size_t { ColorStateWords = sizeof(VDP2::SpriteColorState) / sizeof(uint16) };

enum
{
 PR_CMD = 0,		// The 16 words of the command.
 PR_G0 = 16,		// Gouraud table, 4 words.
 PR_LX = 20, PR_LY,	// Local coordinates.
 PR_SCX, PR_SCY,	// System clip, as stored(13 bits).
 PR_UX0, PR_UY0, PR_UX1, PR_UY1,	// User clip, as stored(13 bits).
 PR_FLAGS,
 PR_CLUT,		// Color lookup table as latched by the VDP1, 16 words(sprites in color mode 1 only).
 PR_FRAC = PR_CLUT + 16,	// What the game rounded away from the 8 coordinates("ss.vdp1.subpixel"); see SUBPIX_GetVRAM().
 PR_SETUP = PR_FRAC + 8,	// PrimSetup(sprites and polygons only).
 //
 PR__COUNT = PR_SETUP + PrimSetupWords
};

enum : uint16
{
 PRF_EOS = 0x1		// FBCR even/odd coordinate select, for high-speed shrink.
};

typedef std::vector<uint16> PassBuf;

//
// Emulation thread state.
//
static PassBuf* CurPass = nullptr;
static bool PassValid = false;
static bool PassDirty = false;
static uint32 PassPrims, PassFallbacks;
static uint32 VRAMDirtyMin, VRAMDirtyMax;	// Word addresses; min > max when nothing is dirty.
static int32 VRAMDirtyIter;			// Drawing progress of the sprite being drawn when the dirty range was started.
static uint32 FallbackReasons[4];		// Framebuffer mode, system clip, coordinates, extent.

static struct
{
 bool valid;
 bool gpu;
 bool textured;	// A sprite the GPU path took; VRAM writes while it's being drawn need to be placed.
 bool eos;	// State of FBCR's even/odd coordinate select bit as the render thread knows it for this sprite.
} Pending;

static struct
{
 uint64 total;		// Vertex coordinates of polygons, distorted sprites, and lines.
 uint64 known;		// ...with a known fraction
 uint64 nonzero;	// ...other than 0.
} FracStats;

static uint32 PassesSkipped;
static uint32 PassesSinceReport;

//
// Shared state, protected by QMutex.
//
static MThreading::Mutex* QMutex = nullptr;
static MThreading::Sem* QSem = nullptr;
static MThreading::Sem* InitSem = nullptr;
static MThreading::Thread* RThread = nullptr;
static MDFND_OSGLContext* GLCtx = nullptr;

static PassBuf* QSlot[16];	// At scale above 1, a pass is handed over in several pieces as it's built.
static unsigned QCount;
static PassBuf* FreeList[16];
static unsigned FreeCount;
static bool RTExit;

//
// Every pixel the GPU draws is tagged with the category of the primitive that drew it, so mismatches can be
// attributed.  0 means the pixel was last written by a copy from the software framebuffer.
//
enum : unsigned
{
 CAT_TYPE_MASK = 0x07,	// Command type, 0...7
 CAT_GOURAUD   = 0x08,
 CAT_RMW       = 0x10,	// Reads the framebuffer: half-transparency, shadow, MSB on
 CAT_MESH      = 0x20,
 CAT_UCLIP     = 0x40,
 CAT_GPU       = 0x80,	// Always set for GPU-drawn pixels.
 CAT_SWCOPY    = 0x01,	// Without CAT_GPU: copied from the software framebuffer in the middle of a pass.
 CAT_FILLED    = 0x02,	// Without CAT_GPU: filled in by the output pass.

 // Not a category: set on the GPU's pixels(above the 8 bits of category) where a mesh, or its hole, is to be mixed by
 // the VDP2 renderer("ss.vdp1.mesh_blend"); passed on to it in the output copies.
 CAT_MESHAREA  = 0x100,

 // Likewise("ss.vdp1.sprite_filter"): set on the pixels of sprites that aren't zoomed, whose original pixels are exact blocks
 // of Scale x Scale pixels.
 CAT_BLOCKS    = 0x200
};

static struct
{
 uint64 passes;		// Passes compared.
 uint64 dropped;	// Passes dropped because the render thread was behind.
 uint64 prims;		// Primitives drawn by the GPU.
 uint64 lines;		// Lines(instances) sent to the GPU.
 uint64 tri_prims;	// Primitives drawn as triangles(scale above 1).
 uint64 tri_rejects[6];	// Sprites and polygons drawn line by line instead: reads the framebuffer, VRAM written during, texture mode, end codes, no area, not convex.
 uint64 fallbacks;	// Commands copied from the software framebuffer.
 uint64 pix_mismatch;	// Pixels that differ at all.
 uint64 pix_near;	// ...of which each color component is within +-1.
 uint64 pix_missing;	// ...of which the GPU pixel still has the value from the start of the pass(GPU drew nothing there).
 uint64 pix_extra;	// ...of which the software pixel still has the value from the start of the pass(GPU drew too much).
 uint64 pix_interior;	// ...of which all four neighbors are mismatched too(not a one-pixel-wide edge difference).
 uint32 worst_pass;	// Largest number of mismatched pixels in a single pass.
 uint64 cat_prims[0x100];	// Primitives, by category.
 uint64 cat_mismatch[0x100];	// Mismatched pixels, by category of the primitive that last drew the pixel on the GPU.
 uint64 t_upload, t_draw, t_finish;	// Render thread time in microseconds: uploads from the software framebuffer, everything else up to the end of the pass, waiting for the GPU to finish.
} Stats;

//
// Debugging aid: if the environment variable MDFN_SS_VDP1_HWR_DUMP names a directory, images of passes with mismatches
// are written there(only the render thread touches these after initialization).
//
static std::string DumpDir;
static unsigned DumpCount;
static uint8 CatDumps[0x100];	// Number of dumps made because of mismatches in each category.
enum : unsigned { DumpLimit = 48 };

//
// Testing aid, and the one exception to this file never altering emulated state: if the environment variable
// MDFN_SS_VDP1_HWR_FORCEMODES is set to a non-zero number, the color calculation bits(and MSB on) of the drawing commands
// in VRAM are overwritten at the start of each drawing pass, so that all the ways of writing a pixel get exercised
// with whatever a game happens to draw.  The game will look wrong, and its save states are not to be trusted.
//
static unsigned ForceModes;
static uint32 ForceModesCounter;

static void ApplyForceModes(void)
{
 static const uint16 modes[8] = { 0x0001, 0x0003, 0x8000, 0x0002, 0x0005, 0x0007, 0x0000, 0x0004 };
 uint32 addr = 0;
 int32 ret_addr = -1;

 ForceModesCounter++;

 for(unsigned n = 0; n < 4096; n++)
 {
  uint16* const c = &VRAM[addr];

  if(c[0] & 0x8000)
   break;

  if(!(c[0] & 0x4000))
  {
   if((c[0] & 0xF) >= 0xC)
    break;

   if(!(c[0] & 0x8))
   {
    // ForceModes == 1: a different mode for each command, changing every pass.  Otherwise: mode number ForceModes - 2.
    const uint16 m = modes[(ForceModes == 1) ? ((n + ForceModesCounter) & 0x7) : ((ForceModes - 2) & 0x7)];

    c[2] = (c[2] & ~0x8007) | m;
   }
  }

  addr = (addr + 0x10) & 0x3FFFF;
  switch((c[0] >> 12) & 0x3)
  {
   case 0:
	break;

   case 1:
	addr = (c[1] << 2) &~ 0xF;
	break;

   case 2:
	if(ret_addr < 0)
	 ret_addr = addr;

	addr = (c[1] << 2) &~ 0xF;
	break;

   case 3:
	if(ret_addr >= 0)
	{
	 addr = ret_addr;
	 ret_addr = -1;
	}
	break;
  }
 }
}

//
// Experiment: if the environment variable MDFN_SS_VDP1_HWR_SCALE is set to a number from 2 through 8, the GPU framebuffer
// is that many times larger in each direction, and primitives are drawn by applying the VDP1's own rules to vertex
// coordinates multiplied by the same number.  There's nothing to compare the result against, so no comparison is made;
// the framebuffer can be written to a file instead, by setting HWR_DumpRequest to non-zero(from a debugger).
//
static unsigned Scale = 1;
// Which gaps the output pass fills; see OutPix() and FillUndrawn().
enum
{
 FILL_NONE = 0,
 FILL_ALL = 1,		// "ss.vdp1.fill_gaps"
 FILL_UNDRAWN = 2	// Only pixels that nothing drew("ss.vdp1.subpixel" by itself).
};
static unsigned FillGaps = FILL_NONE;

// At scale above 1, opaque sprites and polygons are drawn as triangles instead of line by line; see TriVertexShaderSrc.
static bool Triangles = false;

// At scale above 1, mesh primitives are shown half-transparent instead of as a checkerboard: mixed in the framebuffer
// where the pixel and what's under it are both RGB, otherwise marked for the VDP2 renderer to mix; see the line
// fragment shader, and HWR_DisplayRows().
static bool MeshBlend = false;

// At scale above 1, the edges in sprites are smoothed; see SpriteFilterSrc.
static bool SpriteFilter = false;

// Words per row of the output copies: 352 * Scale pixels, and with MeshBlend the bitmap of pixels the VDP2 renderer is
// to mix as a mesh(one bit each).
static unsigned PresentRowWords = 352;
volatile int HWR_DumpRequest = 0;

//
// What each software framebuffer held when the last pass that drew into it ended, provided that the pass got to the
// render thread.  If the framebuffer still holds exactly that, then the GPU's copy of it is current: the next pass can
// draw on top of it, and it can be displayed.  Comparing is cheap, and catches everything that could have changed the
// framebuffer in the meantime(erase, CPU writes, save state loads, the debugger) without a hook for each.
//
static uint16 LastEnd[2][FBWords];
static bool LastEndValid[2];
static uint32 LastEndGen[2];
static unsigned PassWhich;
//
// The output pass needs to know which pixels were drawn since a framebuffer last became the one being drawn into, as
// opposed to left over from before(games don't have to erase).  The first pass after the swap starts a new "epoch".
//
static bool NewEpoch[2];
static const uint16* LastDrawPtr;

static uint32 DispSeq;			// Of the frame being displayed; 0 if there's no enlarged copy to show.
static uint32 PresentSeqCounter;
static struct
{
 bool valid;
 unsigned which;
 uint32 gen;
 uint32 seq;
 VDP2::SpriteColorState colors;	// Only with SpriteFilter.
} LastPresent;

static MThreading::Sem* QSpaceSem = nullptr;
static MThreading::Sem* PresentSem = nullptr;
static std::atomic<int> PresentWaiting;	// Number of threads waiting for PresentSem, more or less.
static std::atomic<uint64> PresentProgress;	// Sequence number of the output copy the render thread is on(upper 32 bits), and how many lines of it are ready.
enum : unsigned { PresentBands = 8, PresentBandLines = 256 / PresentBands };
static std::vector<uint16> PresentBuf[2];	// 352 * Scale by 256 * Scale words; sequence number & 1 selects.
static uint32 PresentBufSeq[2];
static std::atomic<uint32> PresentCount;
static std::atomic<uint64> PresentUS;
static std::atomic<uint64> PresentWaitUS;
static std::atomic<uint64> PresentPassUS;	// ...and running the output pass.	// ...of which waiting for GPU work queued before it.
static bool PresentSplitTiming;	// MDFN_SS_PERF: wait for earlier GPU work first, to time it separately.
static uint32 GLPackPBO[PresentBands];	// Output copies are read back through these, a band of lines each(much faster than into client memory with some drivers).
static size_t GLPackPBOSize;	// Render thread time making output copies(output pass and reading it back).

static std::atomic<int> RTInitStatus;
static char RTInfo[256];

//
// Vertices of a drawing command, with local coordinates applied; shared by both threads.
// Returns the number of vertices that are used.
//
static unsigned ComputeVerts(const uint16* cmd, const int32 lx, const int32 ly, int32 (*v)[2])
{
 unsigned n = 4;

 switch(cmd[0] & 0x7)
 {
  case 0x0:	// Normal sprite
	{
	 const uint32 w = ((cmd[0x5] >> 8) & 0x3F) << 3;
	 const uint32 h = cmd[0x5] & 0xFF;

	 v[0][0] = sign_x_to_s32(13, cmd[0x6]) + lx;
	 v[0][1] = sign_x_to_s32(13, cmd[0x7]) + ly;

	 v[1][0] = v[0][0] + (std::max<uint32>(w, 1) - 1);
	 v[1][1] = v[0][1];

	 v[2][0] = v[1][0];
	 v[2][1] = v[0][1] + (std::max<uint32>(h, 1) - 1);

	 v[3][0] = v[0][0];
	 v[3][1] = v[2][1];
	}
	break;

  case 0x1:	// Scaled sprite
	{
	 const unsigned zp = (cmd[0] >> 8) & 0xF;
	 const int32 zp_x = sign_x_to_s32(13, cmd[0x6]);
	 const int32 zp_y = sign_x_to_s32(13, cmd[0x7]);
	 const int32 disp_w = sign_x_to_s32(13, cmd[0x8]);
	 const int32 disp_h = sign_x_to_s32(13, cmd[0x9]);
	 const int32 alt_x = sign_x_to_s32(13, cmd[0xA]);
	 const int32 alt_y = sign_x_to_s32(13, cmd[0xB]);

	 for(unsigned i = 0; i < 4; i++)
	 {
	  v[i][0] = zp_x;
	  v[i][1] = zp_y;
	 }

	 switch(zp >> 2)
	 {
	  case 0x0:
		v[2][1] = alt_y;
		v[3][1] = alt_y;
		break;

	  case 0x1:
		v[2][1] += disp_h;
		v[3][1] += disp_h;
		break;

	  case 0x2:
		v[0][1] -= disp_h >> 1;
		v[1][1] -= disp_h >> 1;
		v[2][1] += (disp_h + 1) >> 1;
		v[3][1] += (disp_h + 1) >> 1;
		break;

	  case 0x3:
		v[0][1] -= disp_h;
		v[1][1] -= disp_h;
		break;
	 }

	 switch(zp & 0x3)
	 {
	  case 0x0:
		v[1][0] = alt_x;
		v[2][0] = alt_x;
		break;

	  case 0x1:
		v[1][0] += disp_w;
		v[2][0] += disp_w;
		break;

	  case 0x2:
		v[0][0] -= disp_w >> 1;
		v[1][0] += (disp_w + 1) >> 1;
		v[2][0] += (disp_w + 1) >> 1;
		v[3][0] -= disp_w >> 1;
		break;

	  case 0x3:
		v[0][0] -= disp_w;
		v[3][0] -= disp_w;
		break;
	 }

	 for(unsigned i = 0; i < 4; i++)
	 {
	  v[i][0] += lx;
	  v[i][1] += ly;
	 }
	}
	break;

  case 0x6:	// Line
	n = 2;
	// Fall through
  default:	// Distorted sprite, polygon, polyline
	for(unsigned i = 0; i < 4; i++)
	{
	 v[i][0] = sign_x_to_s32(13, cmd[0x6 + (i << 1)]) + lx;
	 v[i][1] = sign_x_to_s32(13, cmd[0x7 + (i << 1)]) + ly;
	}
	break;
 }

 return n;
}

//
//
// Emulation thread side
//
//
static PassBuf* GetBuf(void)
{
 PassBuf* ret = nullptr;

 MThreading::Mutex_Lock(QMutex);
 if(FreeCount)
  ret = FreeList[--FreeCount];
 MThreading::Mutex_Unlock(QMutex);

 if(!ret)
  ret = new(std::nothrow) PassBuf();

 return ret;
}

static void RecycleBuf(PassBuf* buf)
{
 MThreading::Mutex_Lock(QMutex);
 if(FreeCount < (sizeof(FreeList) / sizeof(FreeList[0])))
 {
  FreeList[FreeCount++] = buf;
  buf = nullptr;
 }
 MThreading::Mutex_Unlock(QMutex);

 delete buf;
}

// Grows the current pass by n words, returning the offset of the new words, or (size_t)-1 on failure.
static size_t AppendWords(const size_t n)
{
 PassBuf& b = *CurPass;
 const size_t o = b.size();

 if((o + n) > PassWordsLimit)
 {
  PassValid = false;
  return (size_t)-1;
 }

 try
 {
  b.resize(o + n);
 }
 catch(...)
 {
  PassValid = false;
  return (size_t)-1;
 }

 return o;
}

static bool AppendUpload(const int32 x, const int32 y, const int32 w, const int32 h)
{
 const size_t o = AppendWords(5 + (size_t)w * h);

 if(o == (size_t)-1)
  return false;

 PassBuf& b = *CurPass;

 b[o + 0] = OP_UPLOAD;
 b[o + 1] = x;
 b[o + 2] = y;
 b[o + 3] = w;
 b[o + 4] = h;

 for(int32 yy = 0; yy < h; yy++)
  memcpy(&b[o + 5 + (size_t)yy * w], &FBDrawWhichPtr[((y + yy) << 9) + x], w * sizeof(uint16));

 return true;
}

static bool AppendVRAM(const uint32 addr, const uint32 count, const bool at = false, const int32 iter = 0)
{
 size_t o = AppendWords(5 + at + (size_t)count);

 if(o == (size_t)-1)
  return false;

 PassBuf& b = *CurPass;

 if(at)
 {
  b[o + 0] = OP_VRAM_AT;
  b[o + 1] = (uint16)(int16)iter;
  o++;
 }
 else
  b[o + 0] = OP_VRAM;
 b[o + 1] = addr & 0xFFFF;
 b[o + 2] = addr >> 16;
 b[o + 3] = count & 0xFFFF;
 b[o + 4] = count >> 16;
 memcpy(&b[o + 5], &VRAM[addr], count * sizeof(uint16));

 return true;
}

static bool AppendColors(void)
{
 const size_t o = AppendWords(1 + ColorStateWords);
 VDP2::SpriteColorState s;

 if(o == (size_t)-1)
  return false;

 VDP2::GetSpriteColorState(&s);

 (*CurPass)[o + 0] = OP_COLORS;
 memcpy(&(*CurPass)[o + 1], &s, sizeof(s));

 return true;
}

static INLINE void FlushVRAMDirty(const bool at = false)
{
 if(MDFN_UNLIKELY(VRAMDirtyMin <= VRAMDirtyMax))
 {
  AppendVRAM(VRAMDirtyMin, VRAMDirtyMax + 1 - VRAMDirtyMin, at, VRAMDirtyIter);
  VRAMDirtyMin = ~0U;
  VRAMDirtyMax = 0;
 }
}

static INLINE bool FBModeSupported(void)
{
 return !(TVMR & TVMR_8BPP) && !(FBCR & FBCR_DIE);
}

//
// Computes a conservative bounding box, in framebuffer coordinates, of the pixels a drawing command may touch(before clipping).
// Returns false if no trustworthy box could be calculated.
//
static bool GetCmdBBox(const uint16* cmd, int32* const bx0, int32* const by0, int32* const bx1, int32* const by1)
{
 int32 v[4][2];
 const unsigned n = ComputeVerts(cmd, LocalX, LocalY, v);
 int32 x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;

 for(unsigned i = 0; i < n; i++)
 {
  // The software renderer's coordinates wrap; don't try to reason about it, just let the caller use something bigger.
  if(v[i][0] < CoordMin || v[i][0] > CoordMax || v[i][1] < CoordMin || v[i][1] > CoordMax)
   return false;

  x0 = std::min<int32>(x0, v[i][0]);
  y0 = std::min<int32>(y0, v[i][1]);
  x1 = std::max<int32>(x1, v[i][0]);
  y1 = std::max<int32>(y1, v[i][1]);
 }

 // + 1 for anti-aliasing pixels.
 *bx0 = x0 - 1;
 *by0 = y0 - 1;
 *bx1 = x1 + 1;
 *by1 = y1 + 1;

 return true;
}

static void AppendFallback(const uint16* cmd)
{
 const int32 cx1 = SysClipX & 0x3FF;
 const int32 cy1 = SysClipY & 0x3FF;

 // Drawing can wrap around in the framebuffer when the system clip is larger than it, or the layout is something
 // other than 512x256 16bpp; copy everything.
 if(cx1 >= FBW || cy1 >= FBH || !FBModeSupported())
 {
  AppendUpload(0, 0, FBW, FBH);
  return;
 }

 int32 x0, y0, x1, y1;

 if(GetCmdBBox(cmd, &x0, &y0, &x1, &y1))
 {
  x0 = std::max<int32>(x0, 0);
  y0 = std::max<int32>(y0, 0);
  x1 = std::min<int32>(x1, cx1);
  y1 = std::min<int32>(y1, cy1);
 }
 else
 {
  x0 = 0;
  y0 = 0;
  x1 = cx1;
  y1 = cy1;
 }

 if(x0 <= x1 && y0 <= y1)
  AppendUpload(x0, y0, x1 + 1 - x0, y1 + 1 - y0);
}

//
// "ss.vdp1.subpixel": fractions of the vertices' coordinates, SUBPIX_UNKNOWN where there aren't any.
//
static void GetFractions(const uint16* cmd, const uint32 cmd_addr, int16* const f)
{
 const unsigned type = cmd[0] & 0x7;

 for(unsigned i = 0; i < 8; i++)
  f[i] = SUBPIX_UNKNOWN;

 if(!SUBPIX_Active || type < 0x2)
  return;

 const unsigned count = (type == 0x6) ? 4 : 8;

 SUBPIX_GetVRAM(cmd_addr + 0x6, &cmd[0x6], count, f);

 for(unsigned i = 0; i < count; i++)
 {
  FracStats.total++;
  FracStats.known += (f[i] != SUBPIX_UNKNOWN);
  FracStats.nonzero += (f[i] != SUBPIX_UNKNOWN && f[i] != 0);
 }
}

//
// Decides if a drawing command is something the GPU path handles, and if so, records it.
// Returns true if the command is taken care of(which includes it not drawing anything at all).
//
static bool SetupPrim(const uint16* cmd, const uint32 cmd_addr)
{
 const uint16 mode = cmd[0x2];

 if(!FBModeSupported())
 {
  FallbackReasons[0]++;
  return false;
 }

 if((SysClipX & 0x3FF) >= FBW || (SysClipY & 0x3FF) >= FBH)
 {
  FallbackReasons[1]++;
  return false;
 }
 //
 //
 {
  int32 v[4][2];
  const unsigned n = ComputeVerts(cmd, LocalX, LocalY, v);
  int32 x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;

  for(unsigned i = 0; i < n; i++)
  {
   if(v[i][0] < CoordMin || v[i][0] > CoordMax || v[i][1] < CoordMin || v[i][1] > CoordMax)
   {
    FallbackReasons[2]++;
    return false;
   }

   x0 = std::min<int32>(x0, v[i][0]);
   y0 = std::min<int32>(y0, v[i][1]);
   x1 = std::max<int32>(x1, v[i][0]);
   y1 = std::max<int32>(y1, v[i][1]);
  }

  if((x1 - x0) > ExtentMax || (y1 - y0) > ExtentMax)
  {
   FallbackReasons[3]++;
   return false;
  }
 }
 //
 // Whether a non-textured primitive is drawn at all depends on a dummy texel fetch; replicate what RESUME_Polygon()
 // and RESUME_Line() do, taking care to not disturb the end code counter(which is save-stated).
 //
 if((cmd[0] & 0x4) && ((mode >> 3) & 0x7) < 0x6)
 {
  const int32 ec_save = LineData.ec_count;
  const bool opaque = ((int32)TexFetchTab[(mode >> 3) & 0x1F](0xFFFFFFFF) >= 0);
  LineData.ec_count = ec_save;

  if(!opaque)
   return true;
 }
 //
 //
 FlushVRAMDirty();

 const size_t o = AppendWords(1 + PR__COUNT);

 if(o == (size_t)-1)
  return true;

 uint16* const r = &(*CurPass)[o + 1];

 r[-1] = OP_PRIM;
 memcpy(&r[PR_CMD], cmd, 16 * sizeof(uint16));
 {
  const uint16* gtb = &VRAM[cmd[0xE] << 2];

  for(unsigned i = 0; i < 4; i++)
   r[PR_G0 + i] = gtb[i];
 }
 r[PR_LX] = (uint16)(int16)LocalX;
 r[PR_LY] = (uint16)(int16)LocalY;
 r[PR_SCX] = SysClipX;
 r[PR_SCY] = SysClipY;
 r[PR_UX0] = UserClipX0;
 r[PR_UY0] = UserClipY0;
 r[PR_UX1] = UserClipX1;
 r[PR_UY1] = UserClipY1;
 r[PR_FLAGS] = (FBCR & FBCR_EOS) ? PRF_EOS : 0;

 if(!(cmd[0] & 0x4) && ((mode >> 3) & 0x7) == 1)
  memcpy(&r[PR_CLUT], LineData.CLUT, 16 * sizeof(uint16));
 else
  memset(&r[PR_CLUT], 0, 16 * sizeof(uint16));

 GetFractions(cmd, cmd_addr, (int16*)&r[PR_FRAC]);

 if((cmd[0] & 0x7) <= 0x4)
 {
  PrimSetup ps;

  ps.e0 = PrimData.e[0];
  ps.e1 = PrimData.e[1];
  ps.big_t = PrimData.big_t;
  ps.iter = PrimData.iter;
  ps.tex_base = PrimData.tex_base;

  r[PR_SETUP + PrimSetupWords - 1] = 0;
  memcpy(&r[PR_SETUP], &ps, sizeof(ps));
 }
 else
  memset(&r[PR_SETUP], 0, PrimSetupWords * sizeof(uint16));

 return true;
}

static const char* const CatTypeNames[8] =
{
 "normal sprite", "scaled sprite", "distorted sprite", "distorted sprite", "polygon", "polyline", "line", "polyline"
};

static void PrintStats(void)
{
 static decltype(Stats) s;	// Too big for the stack to be comfortable; only the emulation thread calls this.

 MThreading::Mutex_Lock(QMutex);
 s = Stats;
 MThreading::Mutex_Unlock(QMutex);

 const double total_pix = (double)s.passes * FBWords;

 MDFN_printf("[VDP1-HWR] passes compared=%llu skipped=%u dropped=%llu, GPU primitives=%llu (%llu lines), software copies=%llu, mismatched pixels=%llu (%.5f%%; %llu within +-1; %llu GPU missing, %llu GPU extra, %llu interior; worst pass=%u)\n",
	(unsigned long long)s.passes, (unsigned)PassesSkipped, (unsigned long long)s.dropped,
	(unsigned long long)s.prims, (unsigned long long)s.lines, (unsigned long long)s.fallbacks,
	(unsigned long long)s.pix_mismatch, (total_pix > 0) ? (100.0 * s.pix_mismatch / total_pix) : 0.0,
	(unsigned long long)s.pix_near, (unsigned long long)s.pix_missing, (unsigned long long)s.pix_extra,
	(unsigned long long)s.pix_interior, (unsigned)s.worst_pass);

 if(Scale > 1)
  MDFN_printf("[VDP1-HWR]  output copies made for display: %u, average %.2f ms each(of which waiting for earlier GPU work %.2f ms, output pass %.2f ms; timed only with MDFN_SS_PERF)\n", (unsigned)PresentCount.load(std::memory_order_relaxed), PresentUS.load(std::memory_order_relaxed) / 1000.0 / std::max<uint32>(1, PresentCount.load(std::memory_order_relaxed)), PresentWaitUS.load(std::memory_order_relaxed) / 1000.0 / std::max<uint32>(1, PresentCount.load(std::memory_order_relaxed)), PresentPassUS.load(std::memory_order_relaxed) / 1000.0 / std::max<uint32>(1, PresentCount.load(std::memory_order_relaxed)));

 if(s.passes)
  MDFN_printf("[VDP1-HWR]  render thread, average per pass: uploads %.2f ms, drawing %.2f ms, waiting for the GPU %.2f ms\n", s.t_upload / 1000.0 / s.passes, s.t_draw / 1000.0 / s.passes, s.t_finish / 1000.0 / s.passes);

 if(Scale > 1)
  MDFN_printf("[VDP1-HWR]  primitives drawn as triangles: %llu of %llu; sprites and polygons drawn line by line because they read the framebuffer=%llu, VRAM was written while drawing=%llu, texture mode=%llu, end codes=%llu, no area=%llu, not convex=%llu\n", (unsigned long long)s.tri_prims, (unsigned long long)s.prims,
	(unsigned long long)s.tri_rejects[0], (unsigned long long)s.tri_rejects[1], (unsigned long long)s.tri_rejects[2], (unsigned long long)s.tri_rejects[3], (unsigned long long)s.tri_rejects[4], (unsigned long long)s.tri_rejects[5]);

 if(FracStats.total)
  MDFN_printf("[VDP1-HWR]  vertex coordinates of polygons, distorted sprites, and lines=%llu, of which with a known fraction=%llu(%.2f%%), other than 0=%llu(%.2f%%)\n", (unsigned long long)FracStats.total, (unsigned long long)FracStats.known, 100.0 * FracStats.known / FracStats.total, (unsigned long long)FracStats.nonzero, 100.0 * FracStats.nonzero / FracStats.total);

 if(FallbackReasons[0] | FallbackReasons[1] | FallbackReasons[2] | FallbackReasons[3])
  MDFN_printf("[VDP1-HWR]  software copies by reason(all passes): framebuffer mode=%u, system clip=%u, coordinates out of range=%u, too large=%u\n", FallbackReasons[0], FallbackReasons[1], FallbackReasons[2], FallbackReasons[3]);

 for(unsigned i = 0; i < 0x100; i++)
 {
  if(!s.cat_prims[i] && !s.cat_mismatch[i])
   continue;

  if(!(i & CAT_GPU))
   MDFN_printf("[VDP1-HWR]  not drawn by the GPU: mismatched pixels=%llu\n", (unsigned long long)s.cat_mismatch[i]);
  else
   MDFN_printf("[VDP1-HWR]  %s%s%s%s%s: primitives=%llu, mismatched pixels=%llu\n", CatTypeNames[i & CAT_TYPE_MASK],
	(i & CAT_GOURAUD) ? ", Gouraud" : "", (i & CAT_RMW) ? ", reads framebuffer" : "", (i & CAT_MESH) ? ", mesh" : "", (i & CAT_UCLIP) ? ", user clip" : "",
	(unsigned long long)s.cat_prims[i], (unsigned long long)s.cat_mismatch[i]);
 }
}

void HWR_Invalidate(void)
{
 PassValid = false;
 Pending.valid = false;
 LastEndValid[0] = LastEndValid[1] = false;
 LastPresent.valid = false;
 DispSeq = 0;
}

int64 HWR_EmuHookUS;
int64 HWR_EmuWaitUS;
static unsigned PassChunkPrims;	// Primitives in the current piece of the pass.
static bool Enqueue(PassBuf* const b);

namespace
{
struct HookTimer
{
 const int64 t0 = Time::MonoUS();
 ~HookTimer() { HWR_EmuHookUS += Time::MonoUS() - t0; }
};
}

void HWR_PassBegin(void)
{
 HookTimer ht;

 if(SUBPIX_Active)
  SUBPIX_DrawStart();

 PassChunkPrims = 0;
 PassValid = false;
 PassDirty = false;
 PassPrims = 0;
 PassFallbacks = 0;
 Pending.valid = false;

 if(!CurPass)
 {
  if(!(CurPass = GetBuf()))
   return;
 }

 CurPass->clear();
 PassValid = true;

 if(MDFN_UNLIKELY(ForceModes))
  ApplyForceModes();
 //
 // Start out with the GPU framebuffer identical to the software one, so that erases, CPU writes between passes,
 // save state loads, etc. don't need to be tracked separately.  The same goes for VRAM.
 //
 PassWhich = (FBDrawWhichPtr == FB[1]);
 {
  const bool keep = LastEndValid[PassWhich] && !memcmp(FBDrawWhichPtr, LastEnd[PassWhich], sizeof(LastEnd[0]));
  const size_t o = AppendWords(4);

  LastEndValid[PassWhich] = false;	// Until this pass has ended well.

  if(o != (size_t)-1)
  {
   PassBuf& b = *CurPass;

   b[o + 0] = OP_TARGET;
   b[o + 1] = PassWhich;
   b[o + 2] = keep;
   b[o + 3] = NewEpoch[PassWhich];
   NewEpoch[PassWhich] = false;
  }

  if(PassValid && !keep)
   AppendUpload(0, 0, FBW, FBH);
 }

 if(PassValid && SpriteFilter)
  AppendColors();

 if(PassValid)
  AppendVRAM(0, VRAMWords);

 VRAMDirtyMin = ~0U;
 VRAMDirtyMax = 0;
}

void HWR_CmdBegin(const uint16* cmd_data, const uint32 cmd_addr)
{
 if(!PassValid)
  return;

 Pending.valid = true;
 Pending.textured = false;
 Pending.gpu = SetupPrim(cmd_data, cmd_addr);
 Pending.textured = Pending.gpu && !(cmd_data[0] & 0x4);
 Pending.eos = (bool)(FBCR & FBCR_EOS);
}

void HWR_CmdEnd(const uint16* cmd_data)
{
 if(!PassValid)
  return;

 if(Pending.valid && Pending.gpu)
 {
  // VRAM writes made while a sprite was being drawn belong to it.
  if(Pending.textured)
   FlushVRAMDirty(true);

  PassPrims++;
 }
 else
 {
  AppendFallback(cmd_data);
  PassFallbacks++;
 }

 Pending.valid = false;

 //
 // When the result is going to be displayed, hand what there is of the pass to the render thread every so often, so
 // the GPU can get going while the rest is emulated(rather than starting when the pass ends, which leaves the VDP2
 // renderer waiting for it).  The render thread carries the pass over from one piece to the next.  A pass that later
 // turns out to be unusable(aborted, CPU writes) isn't vouched for at its end, so its framebuffer gets uploaded again
 // before it's next drawn into or displayed, whatever the earlier pieces did.
 //
 if(Scale > 1 && PassValid && ++PassChunkPrims >= 32)
 {
  PassBuf* const next = GetBuf();

  if(next)
  {
   HookTimer ht;

   PassChunkPrims = 0;

   if(Enqueue(CurPass))
   {
    CurPass = next;
    CurPass->clear();
   }
   else
   {
    RecycleBuf(next);
    PassValid = false;
    PassesSkipped++;
   }
  }
 }
}

void HWR_FBWrite(void)
{
 PassDirty = true;
}

void HWR_FBCRWrite(void)
{
 //
 // High-speed shrink looks at the even/odd select bit when each line is set up.
 //
 if(PassValid && Pending.valid && Pending.textured && Pending.eos != (bool)(FBCR & FBCR_EOS))
 {
  Pending.eos = (bool)(FBCR & FBCR_EOS);

  FlushVRAMDirty(true);	// Keep things in order.

  const size_t o = AppendWords(3);

  if(o != (size_t)-1)
  {
   PassBuf& b = *CurPass;

   b[o + 0] = OP_EOS_AT;
   b[o + 1] = (uint16)(int16)PrimData.iter;
   b[o + 2] = Pending.eos;
  }
 }
}

void HWR_VRAMWrite(const uint32 word_addr)
{
 if(PassValid)
 {
  //
  // The VDP1 reads texels as it draws, so a write made while a sprite is being drawn affects only the lines that
  // come after.  The CPU only runs between calls to the drawing code, and PrimData.iter tells how far that has got.
  //
  if(Pending.valid && Pending.textured)
  {
   const int32 iter = PrimData.iter;

   if(VRAMDirtyMin <= VRAMDirtyMax && iter != VRAMDirtyIter)
    FlushVRAMDirty(true);

   VRAMDirtyIter = iter;
  }

  VRAMDirtyMin = std::min<uint32>(VRAMDirtyMin, word_addr);
  VRAMDirtyMax = std::max<uint32>(VRAMDirtyMax, word_addr);
 }
}

//
// Hands a buffer to the render thread.  When the result is going to be displayed, nothing may be lost, so the emulation
// thread waits for room(for a bounded time, in case the render thread is in trouble).
//
static bool Enqueue(PassBuf* const b)
{
 const int64 t0 = Time::MonoUS();
 const int64 deadline = t0 + 2000000;
 struct WaitTimer
 {
  const int64 t0;
  ~WaitTimer() { HWR_EmuWaitUS += Time::MonoUS() - t0; }
 } wt{t0};

 for(;;)
 {
  const bool give_up = (Scale <= 1 || Time::MonoUS() >= deadline);
  bool queued = false;

  MThreading::Mutex_Lock(QMutex);
  if(QCount < (sizeof(QSlot) / sizeof(QSlot[0])))
  {
   QSlot[QCount++] = b;
   queued = true;
  }
  else if(give_up)
   Stats.dropped++;
  MThreading::Mutex_Unlock(QMutex);

  if(queued)
  {
   MThreading::Sem_Post(QSem);
   return true;
  }

  if(give_up)
   return false;

  MThreading::Sem_TimedWait(QSpaceSem, 5);
 }
}

void HWR_FrameStart(void)
{
 HookTimer ht;

 DispSeq = 0;

 if(FBDrawWhichPtr != LastDrawPtr)
 {
  LastDrawPtr = FBDrawWhichPtr;
  NewEpoch[(FBDrawWhichPtr == FB[1])] = true;
 }

 if(Scale <= 1)
  return;

 const unsigned disp = (FBDrawWhichPtr == FB[1]) ? 0 : 1;

 if(TVMR & (TVMR_ROTATE | TVMR_8BPP))
  return;

 if(!LastEndValid[disp] || memcmp(FB[disp], LastEnd[disp], sizeof(LastEnd[0])))
  return;

 // The sprite filter depends on the colors, too(they may all have been black, and are being faded in now).
 VDP2::SpriteColorState colors;
 bool same_colors = true;

 if(SpriteFilter)
 {
  VDP2::GetSpriteColorState(&colors);
  same_colors = LastPresent.valid && !memcmp(&colors, &LastPresent.colors, sizeof(colors));
 }

 // Same contents as last time?
 if(LastPresent.valid && LastPresent.which == disp && LastPresent.gen == LastEndGen[disp] && same_colors)
 {
  DispSeq = LastPresent.seq;
  return;
 }

 PassBuf* const b = GetBuf();

 if(!b)
  return;

 try
 {
  b->clear();
  b->resize(4 + (SpriteFilter ? (1 + ColorStateWords) : 0));
 }
 catch(...)
 {
  RecycleBuf(b);
  return;
 }

 if(!++PresentSeqCounter)
  PresentSeqCounter++;

 uint16* d = b->data();

 if(SpriteFilter)
 {
  *d++ = OP_COLORS;
  memcpy(d, &colors, sizeof(colors));
  d += ColorStateWords;
  LastPresent.colors = colors;
 }

 d[0] = OP_PRESENT;
 d[1] = disp;
 d[2] = PresentSeqCounter & 0xFFFF;
 d[3] = PresentSeqCounter >> 16;

 if(!Enqueue(b))
 {
  RecycleBuf(b);
  LastPresent.valid = false;
  return;
 }

 LastPresent.valid = true;
 LastPresent.which = disp;
 LastPresent.gen = LastEndGen[disp];
 LastPresent.seq = PresentSeqCounter;
 DispSeq = PresentSeqCounter;
}

uint32 HWR_DisplaySeq(void)
{
 return DispSeq;
}

const uint16* HWR_DisplayRows(const uint32 seq, const unsigned line, unsigned* scale, size_t* pitch, size_t* mask_offs)
{
 *mask_offs = 0;

 if(!seq || line >= (unsigned)FBH)
  return nullptr;

 // Sequence numbers only go up(the wrap after four billion frames isn't handled).
 const uint64 need = ((uint64)seq << 32) | (line + 1);

 if(PresentProgress.load(std::memory_order_acquire) < need)
 {
  const int64 deadline = Time::MonoUS() + 1000000;
  bool ready;

  PresentWaiting.fetch_add(1);

  while(!(ready = (PresentProgress.load(std::memory_order_acquire) >= need)) && Time::MonoUS() < deadline)
   MThreading::Sem_TimedWait(PresentSem, 1);

  PresentWaiting.fetch_sub(1);

  if(!ready)
   return nullptr;
 }

 const unsigned slot = seq & 1;

 if(PresentBufSeq[slot] != seq)
  return nullptr;

 *scale = Scale;
 *pitch = PresentRowWords;
 *mask_offs = MeshBlend ? (size_t)352 * Scale : 0;

 return &PresentBuf[slot][(size_t)line * Scale * PresentRowWords];
}

void HWR_PassEnd(const bool aborted)
{
 if(!PassValid)
  return;

 HookTimer ht;

 PassValid = false;
 Pending.valid = false;

 if(aborted || PassDirty)
 {
  PassesSkipped++;
  return;
 }
 //
 //
 PassBuf& b = *CurPass;
 const size_t o = b.size();

 try
 {
  b.resize(o + 3 + FBWords);
 }
 catch(...)
 {
  PassesSkipped++;
  return;
 }

 b[o + 0] = OP_END;
 b[o + 1] = std::min<uint32>(0xFFFF, PassPrims);
 b[o + 2] = std::min<uint32>(0xFFFF, PassFallbacks);
 memcpy(&b[o + 3], FBDrawWhichPtr, FBWords * sizeof(uint16));

 const bool dump_req = (MDFN_UNLIKELY(HWR_DumpRequest) && PassPrims);

 if(dump_req)
  b[o + 0] = OP_DUMPREQ;	// Same layout as OP_END.
 //
 //
 if(Enqueue(CurPass))
 {
  if(dump_req)
   HWR_DumpRequest = 0;

  CurPass = nullptr;

  memcpy(LastEnd[PassWhich], FBDrawWhichPtr, sizeof(LastEnd[0]));
  LastEndValid[PassWhich] = true;
  LastEndGen[PassWhich]++;
 }
 //
 //
 if(++PassesSinceReport >= 600)
 {
  PassesSinceReport = 0;
  PrintStats();
 }
}

//
//
// Render thread side
//
//
#ifdef _WIN32
 #define HWR_GLAPI __stdcall
#else
 #define HWR_GLAPI
#endif

#define HWR_GLFUNCS(X)	\
 X(uint32, GetError, (void))	\
 X(void, Finish, (void))	\
 X(void, Flush, (void))	\
 X(const uint8*, GetString, (uint32))	\
 X(void, Viewport, (int32, int32, int32, int32))	\
 X(void, Enable, (uint32))	\
 X(void, Disable, (uint32))	\
 X(void, PixelStorei, (uint32, int32))	\
 X(void, ReadPixels, (int32, int32, int32, int32, uint32, uint32, void*))	\
 X(void, ReadBuffer, (uint32))	\
 X(void, DrawBuffers, (int32, const uint32*))	\
 X(void, ActiveTexture, (uint32))	\
 X(void, GenTextures, (int32, uint32*))	\
 X(void, BindTexture, (uint32, uint32))	\
 X(void, DeleteTextures, (int32, const uint32*))	\
 X(void, TexImage2D, (uint32, int32, int32, int32, int32, int32, uint32, uint32, const void*))	\
 X(void, TexSubImage2D, (uint32, int32, int32, int32, int32, int32, uint32, uint32, const void*))	\
 X(void, CopyTexSubImage2D, (uint32, int32, int32, int32, int32, int32, int32, int32))	\
 X(void, TexParameteri, (uint32, uint32, int32))	\
 X(void, GenFramebuffers, (int32, uint32*))	\
 X(void, BindFramebuffer, (uint32, uint32))	\
 X(void, DeleteFramebuffers, (int32, const uint32*))	\
 X(void, FramebufferTexture2D, (uint32, uint32, uint32, uint32, int32))	\
 X(uint32, CheckFramebufferStatus, (uint32))	\
 X(void, BlitFramebuffer, (int32, int32, int32, int32, int32, int32, int32, int32, uint32, uint32))	\
 X(uint32, CreateShader, (uint32))	\
 X(void, ShaderSource, (uint32, int32, const char* const*, const int32*))	\
 X(void, CompileShader, (uint32))	\
 X(void, GetShaderiv, (uint32, uint32, int32*))	\
 X(void, GetShaderInfoLog, (uint32, int32, int32*, char*))	\
 X(void, DeleteShader, (uint32))	\
 X(uint32, CreateProgram, (void))	\
 X(void, AttachShader, (uint32, uint32))	\
 X(void, LinkProgram, (uint32))	\
 X(void, GetProgramiv, (uint32, uint32, int32*))	\
 X(void, GetProgramInfoLog, (uint32, int32, int32*, char*))	\
 X(void, UseProgram, (uint32))	\
 X(void, DeleteProgram, (uint32))	\
 X(int32, GetUniformLocation, (uint32, const char*))	\
 X(void, Uniform1i, (int32, int32))	\
 X(void, GenVertexArrays, (int32, uint32*))	\
 X(void, BindVertexArray, (uint32))	\
 X(void, DeleteVertexArrays, (int32, const uint32*))	\
 X(void, GenBuffers, (int32, uint32*))	\
 X(void, BindBuffer, (uint32, uint32))	\
 X(void, DeleteBuffers, (int32, const uint32*))	\
 X(void, BufferData, (uint32, ptrdiff_t, const void*, uint32))	\
 X(void*, MapBufferRange, (uint32, ptrdiff_t, ptrdiff_t, uint32))	\
 X(uint8, UnmapBuffer, (uint32))	\
 X(void, EnableVertexAttribArray, (uint32))	\
 X(void, VertexAttribIPointer, (uint32, int32, uint32, int32, const void*))	\
 X(void, VertexAttribDivisor, (uint32, uint32))	\
 X(void, DrawArraysInstanced, (uint32, int32, int32, int32))

#define HWR_GLDECL(ret, name, args) static ret (HWR_GLAPI *gl##name) args = nullptr;
HWR_GLFUNCS(HWR_GLDECL)
#undef HWR_GLDECL

enum : uint32
{
 HGL_TRIANGLES = 0x0004,
 HGL_TRIANGLE_STRIP = 0x0005,
 HGL_DITHER = 0x0BD0,
 HGL_BLEND = 0x0BE2,
 HGL_UNPACK_ALIGNMENT = 0x0CF5,
 HGL_PACK_ALIGNMENT = 0x0D05,
 HGL_TEXTURE_2D = 0x0DE1,
 HGL_SHORT = 0x1402,
 HGL_UNSIGNED_SHORT = 0x1403,
 HGL_RENDERER = 0x1F01,
 HGL_VERSION = 0x1F02,
 HGL_NEAREST = 0x2600,
 HGL_TEXTURE_MAG_FILTER = 0x2800,
 HGL_TEXTURE_MIN_FILTER = 0x2801,
 HGL_TEXTURE_WRAP_S = 0x2802,
 HGL_TEXTURE_WRAP_T = 0x2803,
 HGL_CLAMP_TO_EDGE = 0x812F,
 HGL_TEXTURE_MAX_LEVEL = 0x813D,
 HGL_R16UI = 0x8234,
 HGL_TEXTURE0 = 0x84C0,
 HGL_ARRAY_BUFFER = 0x8892,
 HGL_STREAM_DRAW = 0x88E0,
 HGL_STREAM_READ = 0x88E1,
 HGL_RGBA8 = 0x8058,
 HGL_RGBA8UI = 0x8D7C,
 HGL_BGRA = 0x80E1,
 HGL_UNSIGNED_BYTE = 0x1401,
 HGL_PIXEL_PACK_BUFFER = 0x88EB,
 HGL_MAP_READ_BIT = 0x0001,
 HGL_FRAGMENT_SHADER = 0x8B30,
 HGL_VERTEX_SHADER = 0x8B31,
 HGL_COMPILE_STATUS = 0x8B81,
 HGL_LINK_STATUS = 0x8B82,
 HGL_FRAMEBUFFER_COMPLETE = 0x8CD5,
 HGL_READ_FRAMEBUFFER = 0x8CA8,
 HGL_DRAW_FRAMEBUFFER = 0x8CA9,
 HGL_COLOR_BUFFER_BIT = 0x4000,
 HGL_COLOR_ATTACHMENT0 = 0x8CE0,
 HGL_FRAMEBUFFER = 0x8D40,
 HGL_RGBA16UI = 0x8D76,
 HGL_RED_INTEGER = 0x8D94,
 HGL_RGBA_INTEGER = 0x8D99
};

// Texture units.
enum : unsigned
{
 TU_VRAM = 0,	// All of VRAM, 512 words per row.
 TU_BG,		// Copy of the framebuffer for primitives that read it.
 TU_CLUT,	// Color lookup tables of the sprites being drawn, one per row.
 TU_SCRATCH,	// Whatever is being uploaded to(normally the framebuffer).
 TU_OUTPUT,	// Output copy of the framebuffer.
 TU_COLORS	// Colors of all framebuffer words, 256 per row("ss.vdp1.sprite_filter"); see RT_SetColors().
};

//
// One instance per line; 6 attributes of 4 signed 16-bit integers each.
//
enum
{
 IN_X0 = 0, IN_Y0, IN_X1, IN_Y1,			// End points, after the VDP1's pre-clipping.
 IN_G0, IN_G1, IN_MODE, IN_COLOR,			// Gouraud values at the end points, command mode and color words(color mode 1: row in the lookup table texture).
 IN_TSTART, IN_TINC, IN_TE0, IN_TEINC,			// Texture coordinate stepper.
 IN_TEADJ, IN_NSTOP, IN_FLAGS, IN_CAT,			// ...; number of texture steps at which the second end code is hit.
 IN_SCX, IN_SCY, IN_TEXLO, IN_TEXHI,			// System clip; address of the texture row in VRAM, split into 9-bit halves.
 IN_UX0, IN_UY0, IN_UX1, IN_UY1,			// User clip
 IN_PRIM, IN_FSIZE, IN_FROW, IN_FROWPOS,		// Number of the primitive since the framebuffer's epoch began(low 16 bits); for sprites to be filtered as they're drawn(otherwise 0), width in texels / 8 | height << 6, texture row, and position in the row(0...256).
 //
 IN__COUNT
};

enum : int16
{
 INF_AA       = 0x1,	// Anti-aliasing pixels(sprites and polygons, not lines).
 INF_TEXTURED = 0x2
};

//
// "ss.vdp1.sprite_filter": smooths the stairs that slanted and curved edges in a sprite's artwork are when enlarged, with
// the edge detection rules of xBR(level 2; by Hyllian), but without its blending: the VDP1 deals in framebuffer words that
// only the VDP2 turns into colors, and that carry priority and color calculation bits too, so two of them can't be mixed.
// Each enlarged pixel gets the word of the original pixel it's in, or that of one next to it.  Colors(as of when the drawing
// began or the picture was displayed; see OP_COLORS) are only looked at to decide where the edges are.
//
// It's done in two places:
//
//	* Sprites that aren't zoomed(CAT_BLOCKS), in the output pass, on the framebuffer.  Characters are put together from
//	  many of those, often no larger than 16x16, and edges have to continue from one to the next.  Each of their original
//	  pixels is exactly one block of enlarged pixels(see BlockSteps()), so the original picture is still there to be
//	  looked at.
//
//	* All other sprites as they're drawn, on their pattern: what's in the framebuffer was already drawn at the higher
//	  resolution, and has lost the shape of the texels.
//
// The shader that this is made part of provides:
//	FWord(): framebuffer word of the original pixel(or texel) at an offset from the current one, or FNOTHING.
//	FAllowed(): whether the word at an offset may be used in place of the current one.
//
static const char* const SpriteFilterSrc = R"(
#define SPRITE_FILTER 1
uniform usampler2D uColors;	// For each framebuffer word: luma, color differences, kind; see RT_SetColors().
const uint FNOTHING = 0x10000u;	// Transparent texel

uint FWord(ivec2 o);
bool FAllowed(ivec2 o);

uvec4 FColor(uint w)
{
 return (w == FNOTHING) ? uvec4(0u, 0u, 0u, 255u) : texelFetch(uColors, ivec2(int(w & 255u), int(w >> 8)), 0);
}

// Twice xBR's color distance(so that it's a whole number).
int FDist(uvec4 a, uvec4 b)
{
 ivec3 d = abs(ivec3(a.rgb) - ivec3(b.rgb));

 return (a.a != b.a) ? 320 : (2 * d.x + d.y + d.z);
}

//
// p: position in the original pixel, 0 to 1.  Returns the offset of the original pixel whose word is to be used.
//
// The current pixel is E.  Each of its corners is looked at in turn, with these pixels around it(turned accordingly):
//
//	. B C .
//	D E F F4
//	G H I I4
//	. H5 I5 .
//
ivec2 EdgeFilter(vec2 p)
{
 const int EQ = 24;	// Colors closer than this are the same.
 uint we = FWord(ivec2(0));
 ivec2 ret = ivec2(0);
 int best = -1;

 p -= 0.5;

 for(int r = 0; r < 4; r++)
 {
  ivec2 x = ivec2((r == 0) ? 1 : ((r == 2) ? -1 : 0), (r == 1) ? 1 : ((r == 3) ? -1 : 0));	// Towards F
  ivec2 y = ivec2(-x.y, x.x);	// Towards H
  float px = dot(p, vec2(x));
  float py = dot(p, vec2(y));
  // Beyond the line that would cut off this corner, for an edge at 45 degrees, a flat one, and a steep one?
  bool in_e = (px + py) > 0.5;
  bool in_l = (px + 2.0 * py) > 0.5;
  bool in_u = (2.0 * px + py) > 0.5;

  if(!in_e && !in_l && !in_u)
   continue;

  if(FWord(x) == we || FWord(y) == we)
   continue;

  if(!FAllowed(x) && !FAllowed(y))
   continue;

  uvec4 e = FColor(we);
  uvec4 b = FColor(FWord(-y));
  uvec4 c = FColor(FWord(x - y));
  uvec4 d = FColor(FWord(-x));
  uvec4 f = FColor(FWord(x));
  uvec4 g = FColor(FWord(y - x));
  uvec4 h = FColor(FWord(y));
  uvec4 i = FColor(FWord(x + y));
  uvec4 f4 = FColor(FWord(2 * x));
  uvec4 i4 = FColor(FWord(2 * x + y));
  uvec4 h5 = FColor(FWord(2 * y));
  uvec4 i5 = FColor(FWord(x + 2 * y));
  int ec = FDist(e, c), eg = FDist(e, g), ei = FDist(e, i), ef = FDist(e, f), eh = FDist(e, h);
  int fb = FDist(f, b), fi4 = FDist(f, i4), hd = FDist(h, d), hi5 = FDist(h, i5);

  // Is there an edge between E and I(from H to F), rather than one that E and I are both on?
  if((ec + eg + FDist(i, h5) + FDist(i, f4) + 4 * FDist(h, f)) >= (hd + hi5 + fi4 + fb + 4 * ei))
   continue;

  if(!((fb >= EQ && FDist(f, c) >= EQ) || (hd >= EQ && FDist(h, g) >= EQ) ||
	(ei < EQ && ((FDist(f, f4) >= EQ && fi4 >= EQ) || (FDist(h, h5) >= EQ && hi5 >= EQ))) || eg < EQ || ec < EQ))
   continue;

  int fg = FDist(f, g), hc = FDist(h, c);
  bool flat_edge = (2 * fg <= hc) && eg >= EQ && FDist(d, g) >= EQ;
  bool steep_edge = (2 * hc <= fg) && ec >= EQ && FDist(b, c) >= EQ;

  if(in_e || (in_l && flat_edge) || (in_u && steep_edge))
  {
   ivec2 o = (ef <= eh) ? x : y;
   int strength = min(ef, eh);

   if(strength > best && FAllowed(o))
   {
    best = strength;
    ret = o;
   }
  }
 }

 return ret;
}
)";

static const char* const VertexShaderSrc = R"(#version 330 core
layout(location = 0) in ivec4 aP;
layout(location = 1) in ivec4 aG;
layout(location = 2) in ivec4 aT;
layout(location = 3) in ivec4 aT2;
layout(location = 4) in ivec4 aC;
layout(location = 5) in ivec4 aU;
layout(location = 6) in ivec4 aX;
uniform int uSerialBase;
uniform int uScale;
flat out int vSerial;
flat out ivec4 vP;	// x0, y0, flags, category
flat out ivec4 vL;	// x-major, major length, minor length, error offset
flat out ivec4 vL2;	// major increment, minor increment, anti-aliasing pixel type, texture row address
flat out ivec4 vT;	// texture coordinate start, increment, initial error, error increment
flat out ivec4 vM;	// mode, color, texture error adjustment, end code stop
flat out ivec4 vC;	// system clip x, y, initial Gouraud value, unused
flat out ivec4 vU;	// user clip
flat out ivec3 vGs;	// Gouraud, per component: direction
flat out ivec3 vGi;	// ...whole steps per pixel(signed)
flat out ivec3 vGinc;	// ...error increment
flat out ivec3 vGadj;	// ...error adjustment
flat out ivec3 vGe0;	// ...initial error
#ifdef SPRITE_FILTER
flat out ivec4 vF;	// pattern to be filtered: width(0 if it isn't to be), height, row, position in the row(0...256)
#endif
void main()
{
 int dx = aP.z - aP.x;
 int dy = aP.w - aP.y;
 int adx = abs(dx);
 int ady = abs(dy);
 bool xmaj = !(ady > adx);
 int ada = xmaj ? adx : ady;
 int adb = xmaj ? ady : adx;
 int da = xmaj ? dx : dy;
 int db = xmaj ? dy : dx;
 int ainc = (da >= 0) ? 1 : -1;
 int binc = (db >= 0) ? 1 : -1;
 bool aa = (aT2.z & 1) != 0;
 int aoff = -ada - 1;
 int aat = 0;

 if(!aa && da < 0)
  aoff = -ada;

 // The extra pixel fills the corner of each step; which corner depends on the direction of the line.
 if(aa)
 {
  if(xmaj)
   aat = (ainc != binc) ? 2 : 1;
  else
   aat = (ainc == binc) ? 2 : 1;
 }

 // Primitive number, for the gap filling in the output pass(uSerialBase + gl_InstanceID would be the line number).
 vSerial = aX.x & 0xFFFF;
#ifdef SPRITE_FILTER
 vF = ivec4((aX.y & 63) << 3, (aX.y >> 6) & 255, aX.z, aX.w);
#endif
 vP = ivec4(aP.x, aP.y, aT2.z, aT2.w);
 vL = ivec4(xmaj ? 1 : 0, ada, adb, aoff);
 vL2 = ivec4(ainc, binc, aat, (aC.z & 511) | ((aC.w & 511) << 9));
 vT = aT;
 vM = ivec4(aG.z & 0xFFFF, aG.w & 0xFFFF, aT2.x, aT2.y);
 vU = aU;
 //
 // Gouraud stepper setup; see GourauderTheTerrible::Setup().
 //
 {
  int len = ada + 1;
  int gs = aG.x & 0x7FFF;
  int ge = aG.y & 0x7FFF;
  int gb = gs;

  for(int c = 0; c < 3; c++)
  {
   int sv = (gs >> (c * 5)) & 31;
   int ev = (ge >> (c * 5)) & 31;
   int dg = ev - sv;
   int adg = abs(dg);
   int sg = (dg >= 0) ? 1 : -1;
   int neg = (dg < 0) ? 1 : 0;
   int mul = 1 << (c * 5);
   int inc, adj, err;
   int ints = 0;

   if(len <= adg)
   {
    inc = (adg + 1) * 2;
    adj = len * 2;
    err = adg + 1 - (len * 2 + neg);

    if(err >= 0)
    {
     int q = err / adj + 1;

     gb += sg * q * mul;
     err -= q * adj;
    }
    ints = inc / adj;
    inc -= ints * adj;
   }
   else
   {
    inc = adg * 2;
    adj = (len - 1) * 2;
    err = len - (len * 2 - neg);

    if(err >= 0)
    {
     gb += sg * mul;
     err -= adj;
    }

    if(inc >= adj)
    {
     ints = 1;
     inc -= adj;
    }
   }

   vGs[c] = sg;
   vGi[c] = sg * ints;
   vGinc[c] = inc;
   vGadj[c] = adj;
   vGe0[c] = -err - 1;
  }

  vC = ivec4(aC.x, aC.y, gb, 0);
 }
 //
 // A thin quad around the line; the fragment shader decides which of the pixels in it are really part of the line.
 // The padding is lopsided so that the diagonal of the quad doesn't pass exactly through pixel centers(a quad that is
 // exactly one pixel was seen to produce no fragment at all).
 //
 {
  float i = float(gl_VertexID & 1);
  float j = float(gl_VertexID >> 1);
  float ext = (adb == 0) ? 0.25 : 1.0;
  float hw0 = (adb == 0) ? 0.75 : 2.0;
  float hw1 = (adb == 0) ? 0.875 : 2.125;
  float a0 = float(xmaj ? aP.x : aP.y);
  float a1 = float(xmaj ? aP.z : aP.w);
  float b0 = float(xmaj ? aP.y : aP.x);
  float ae = mix(min(a0, a1) - ext, max(a0, a1) + 1.125 + ext, i);
  float slope = (ada == 0) ? 0.0 : (float(db) / float(da));
  float be = b0 + 0.5 + (ae - (a0 + 0.5)) * slope + mix(-hw0, hw1, j);
  vec2 pos = xmaj ? vec2(ae, be) : vec2(be, ae);

  gl_Position = vec4(pos.x / (256.0 * float(uScale)) - 1.0, pos.y / (128.0 * float(uScale)) - 1.0, 0.0, 1.0);
 }
}
)";

static const char* const FragmentShaderSrc = R"(#version 330 core
uniform usampler2D uVRAM;
uniform usampler2D uBg;
uniform usampler2D uCLUT;
uniform int uScale;
uniform int uEpoch;
uniform int uMeshBlend;
flat in ivec4 vP;
flat in ivec4 vL;
flat in ivec4 vL2;
flat in ivec4 vT;
flat in ivec4 vM;
flat in ivec4 vC;
flat in ivec4 vU;
flat in ivec3 vGs;
flat in ivec3 vGi;
flat in ivec3 vGinc;
flat in ivec3 vGadj;
flat in ivec3 vGe0;
flat in int vSerial;
#ifdef SPRITE_FILTER
flat in ivec4 vF;
#endif
// Framebuffer word, category of the primitive, number of the line within the pass(for debugging), and epoch.  These go into
// one render target on purpose: with separate targets, an Intel driver was seen to end up with the value of one line
// in one target and of another line in the other target, where two consecutive lines drew the same pixel.
layout(location = 0) out uvec4 oOut;

int vram(int a)
{
 a &= 0x3FFFF;
 return int(texelFetch(uVRAM, ivec2(a & 511, a >> 9), 0).r);
}

// Number of steps along the minor axis taken by the time pixel k(1-based) of the line is plotted; see DrawLine().
int msteps(int k)
{
 if(vL.y == 0)
  return 0;

 int e = vL.w + (k - 1) * 2 * vL.z;

 return (e < 0) ? 0 : (e / max(2 * vL.y, 1) + 1);
}

int gapply(int pix, int g)
{
 int r = clamp((pix & 31) + (g & 31) - 16, 0, 31);
 int gr = clamp(((pix >> 5) & 31) + ((g >> 5) & 31) - 16, 0, 31);
 int b = clamp(((pix >> 10) & 31) + ((g >> 10) & 31) - 16, 0, 31);

 return (pix & 0x8000) | r | (gr << 5) | (b << 10);
}

#ifdef SPRITE_FILTER
int fcol;	// Column of the current texel(its row is vF.z).

bool FAllowed(ivec2 o)
{
 return true;
}

// Same as in main(), except that end codes don't end anything(sprites where they would aren't filtered).
uint FWord(ivec2 o)
{
 int cm = (vM.x >> 3) & 7;
 bool ecd = (vM.x & 0x80) != 0;
 bool spd = (vM.x & 0x40) != 0;
 int t = clamp(fcol + o.x, 0, vF.x - 1);
 int base = vL2.w + (clamp(vF.z + o.y, 0, vF.y - 1) - vF.z) * (vF.x >> ((cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0)));
 int c;

 if(cm <= 1)
 {
  c = (vram(base + (t >> 2)) >> (((t & 3) ^ 3) << 2)) & 0xF;

  if((!ecd && c == 0xF) || (!spd && c == 0))
   return FNOTHING;

  return (cm == 0) ? uint(c | (vM.y & 0xFFF0)) : texelFetch(uCLUT, ivec2(c, vM.y), 0).r;
 }
 else if(cm <= 4)
 {
  int m = (cm == 2) ? 0x3F : ((cm == 3) ? 0x7F : 0xFF);

  c = (vram(base + (t >> 1)) >> (((t & 1) ^ 1) << 3)) & 0xFF;

  if((!ecd && c == 0xFF) || (!spd && c == 0))
   return FNOTHING;

  return uint((c & m) | (vM.y & 0xFFFF & ~m));
 }

 c = vram(base + t);

 return ((!ecd && (c & 0xC000) == 0x4000) || (!spd && c < 0x4000)) ? FNOTHING : uint(c);
}
#endif

void main()
{
 ivec2 f = ivec2(gl_FragCoord.xy);
 bool xmaj = (vL.x != 0);
 int a = xmaj ? f.x : f.y;
 int b = xmaj ? f.y : f.x;
 int a0 = xmaj ? vP.x : vP.y;
 int b0 = xmaj ? vP.y : vP.x;
 int km = (a - a0) * vL2.x + 1;
 int k = 0;
 //
 // Which pixel of the line is this, if any?
 //
 if(km >= 1 && km <= (vL.y + 1) && b == (b0 + vL2.y * msteps(km)))
  k = km;
 else if(vL2.z == 1)
 {
  if(km >= 2 && km <= (vL.y + 1))
  {
   int s1 = msteps(km - 1);

   if(msteps(km) > s1 && b == (b0 + vL2.y * s1))
    k = km;
  }
 }
 else if(vL2.z == 2)
 {
  int kk = km + 1;

  if(kk >= 2 && kk <= (vL.y + 1))
  {
   int s2 = msteps(kk);

   if(s2 > msteps(kk - 1) && b == (b0 + vL2.y * s2))
    k = kk;
  }
 }

 if(k == 0)
  discard;
 //
 // Clipping and mesh
 //
 int mode = vM.x;
 {
  bool in_s = (f.x <= vC.x && f.y <= vC.y);
  bool in_u = (f.x >= vU.x && f.x <= vU.z && f.y >= vU.y && f.y <= vU.w);

  if((mode & 0x400) != 0)
  {
   if((mode & 0x200) == 0)
   {
    if(!(in_s && in_u))
     discard;
   }
   else if(!in_s || in_u)
    discard;
  }
  else if(!in_s)
   discard;
 }

 bool hole = (mode & 0x100) != 0 && (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0;
 bool mblend = uMeshBlend != 0 && (mode & 0x8100) == 0x100;	// See the end.

 if(hole && !mblend)
  discard;
 //
 // Texel; see TexFetch().
 //
 int pix = vM.y;

 if((vP.z & 2) != 0)
 {
  int n = 0;
  {
   int e = vT.z + (k - 1) * vT.w;

   if(vM.z > 0 && e >= 0)
    n = e / max(vM.z, 1) + 1;
  }

  if(n >= vM.w)	// Line ended at the second end code.
   discard;

  int t = vT.x + vT.y * n;
  int base = vL2.w;
  int color = vM.y;
  int cm = (mode >> 3) & 7;
  bool ecd = (mode & 0x80) != 0;
  bool spd = (mode & 0x40) != 0;
  int rtd;

#ifdef SPRITE_FILTER
  if(vF.x != 0)
  {
   // How far it is from the step to this texel to the step to the next one.
   float u = (vM.z > 0) ? clamp(float(vT.z + (k - 1) * vT.w + vM.z) / float(vM.z) - float(n), 0.0, 1.0) : 0.5;

   fcol = t;

   ivec2 o = EdgeFilter(vec2((vT.y >= 0) ? u : (1.0 - u), float(vF.w) / 256.0));

   t += o.x;
   base += o.y * (vF.x >> ((cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0)));
  }
#endif

  if(cm <= 1)
  {
   rtd = (vram(base + (t >> 2)) >> (((t & 3) ^ 3) << 2)) & 0xF;

   if(!ecd && rtd == 0xF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 0)
    pix = rtd | (color & 0xFFF0);
   else
    pix = int(texelFetch(uCLUT, ivec2(rtd, color), 0).r);
  }
  else if(cm <= 4)
  {
   rtd = (vram(base + (t >> 1)) >> (((t & 1) ^ 1) << 3)) & 0xFF;

   if(!ecd && rtd == 0xFF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 2)
    pix = (rtd & 0x3F) | (color & 0xFFC0);
   else if(cm == 3)
    pix = (rtd & 0x7F) | (color & 0xFF80);
   else
    pix = rtd | (color & 0xFF00);
  }
  else
  {
   rtd = (cm >= 6) ? vram(0) : vram(base + t);

   if(!ecd && (rtd & 0xC000) == 0x4000)
    discard;

   if(!spd && rtd < 0x4000)
    discard;

   pix = rtd;
  }
 }
 //
 // Gouraud value at this pixel; see GourauderTheTerrible::Step().
 //
 bool gouraud = ((mode & 0x8004) == 0x4);
 int g = vC.z;

 if(gouraud)
 {
  int m = k - 1;

  for(int c = 0; c < 3; c++)
  {
   int cnt = m * vGi[c];
   int num = m * vGinc[c] - vGe0[c];

   if(vGadj[c] > 0 && num > 0)
    cnt += vGs[c] * ((num - 1) / max(vGadj[c], 1) + 1);

   g += cnt * (1 << (c * 5));
  }
 }
 //
 // Color calculation; see PlotPixel().
 //
 if((mode & 0x8000) != 0)
  pix = int(texelFetch(uBg, f, 0).r) | 0x8000;
 else
 {
  bool half_bg = (mode & 0x1) != 0;
  bool half_fg = (mode & 0x2) != 0;

  if(half_bg)
  {
   int bg = int(texelFetch(uBg, f, 0).r);

   if((bg & 0x8000) != 0)
   {
    if(half_fg)
    {
     if(gouraud)
      pix = gapply(pix, g);

     pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;
    }
    else
     pix = gouraud ? 0 : (((bg & 0x7BDE) >> 1) | (bg & 0x8000));
   }
   else
   {
    if(half_fg)
    {
     if(gouraud)
      pix = gapply(pix, g);
    }
    else
     pix = gouraud ? 0 : bg;
   }
  }
  else
  {
   if(gouraud)
    pix = gapply(pix, g);

   if(half_fg)
    pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);
  }
 }

 int cat = vP.w;
 //
 // "ss.vdp1.mesh_blend": instead of drawing every other original pixel, every pixel is drawn as the average of what the
 // mesh would leave there(the pixel as drawn, or what was under it).  uBg holds the framebuffer as it was before the
 // primitive, so pixels drawn more than once aren't mixed again.  Mixed pixels aren't marked as mesh, so the output
 // pass fills gaps next to them as usual.
 //
 // Only RGB colors can be mixed here.  Otherwise(palette colors, or nothing under the mesh but the VDP2's layers) the
 // mesh is drawn as usual, and its pixels and its holes(written back unchanged) are marked(CAT_MESHAREA) for the VDP2
 // renderer to mix: each original pixel with the one beside it, which is the other half of the mesh.
 //
 if(mblend)
 {
  uvec4 bgt = texelFetch(uBg, f, 0);
  int bg = int(bgt.r);

  if((pix & 0x8000) != 0 && (bg & 0x8000) != 0)
  {
   pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;
   cat &= ~0x20;
  }
  else if(hole)
  {
   oOut = uvec4(bgt.r, bgt.g | 0x100u, bgt.b, bgt.a);
   return;
  }
  else
   cat |= 0x100;
 }

 oOut = uvec4(uint(pix & 0xFFFF), uint(cat), uint(vSerial & 0xFFFF), uint(uEpoch));
}
)";

//
// At scale above 1(and "ss.vdp1.triangles"), opaque sprites and polygons are drawn as one instance each, of two
// triangles that cover the primitive with room to spare; the fragment shader decides exactly which pixels are part of
// it, and what the VDP1 would put there.  Everything is worked out at the original size, from the original vertices
// (at the centers of their pixels, or with "ss.vdp1.subpixel", where the game calculated them), for the center of each
// enlarged pixel:
//
//	* Coverage: the quadrilateral, made larger by half an original pixel in each direction(every point within half a
//	  pixel of it, horizontally and vertically).  That's what the VDP1's lines cover, with the pixels they pass
//	  through and the extra pixel at each step; a rectangle covers exactly the blocks its original pixels became, and
//	  primitives that meet at the original size meet when enlarged(not only those that share vertices).
//	  With the vertices where the game calculated them, primitives that share vertices meet exactly, and only half
//	  an enlarged pixel is added(as for primitives drawn line by line at the enlarged size); half an original pixel
//	  would show as steps where the edges of two such primitives continue each other.
//
//	* Texture and Gouraud shading: the VDP1 draws a quadrilateral as lines from one edge(A to D) to the other(B to C),
//	  stepping through texture rows from line to line and through texels along each line, so the texture coordinates
//	  are bilinear in the quadrilateral's two parameters.  The two parameters are recovered, and VileTex's and
//	  GourauderTheTerrible's stepping rules(enlarging and shrinking) are applied at that fractional position.  At the
//	  centers of the original pixels this gives the texels the VDP1 uses; an unscaled sprite comes out exactly as its
//	  enlarged original.
//
// Everything else(primitives that read the framebuffer, quadrilaterals that aren't convex or have no area, texture
// rows with more than one end code, VRAM written while the primitive is being drawn, color modes 6 and 7) is drawn line
// by line, in order.
//
enum
{
 TI_X0 = 0, TI_Y0, TI_X1, TI_Y1,	// Vertices A and B(original size, local coordinates applied).
 TI_X2, TI_Y2, TI_X3, TI_Y3,		// ...C and D.
 TI_G0, TI_G1, TI_G2, TI_G3,		// Gouraud values at A, B, C and D.
 TI_MODE, TI_COLOR, TI_CAT, TI_PRIM,	// Command mode and color words, category, primitive number.
 TI_TEXLO, TI_TEXHI, TI_TW, TI_TH,	// Texture address in VRAM split into 9-bit halves; width and height in texels.
 TI_UX0, TI_UY0, TI_UX1, TI_UY1,	// User clip(framebuffer pixels)
 TI_SCX, TI_SCY, TI_FLAGS, TI_DMAX,	// System clip(framebuffer pixels); flags(TIF_*); steps along the edges.
 TI_FX0, TI_FY0, TI_FX1, TI_FY1,	// What to add to vertices A and B, in 1/256 pixel("ss.vdp1.subpixel"; otherwise 0).
 TI_FX2, TI_FY2, TI_FX3, TI_FY3,	// ...C and D.
 //
 TI__COUNT
};

enum : int16
{
 TIF_TEXTURED = 0x2,
 TIF_HINV = 0x4,
 TIF_VINV = 0x8,
 TIF_HSS = 0x10,	// High-speed shrink
 TIF_EOS = 0x20,	// Even/odd coordinate select(FBCR) as it was for the primitive
 TIF_CCW = 0x40,	// Vertices go around counterclockwise(as displayed).
 TIF_FILTER = 0x100,	// "ss.vdp1.sprite_filter": to be filtered as it's drawn.
 TIF_EXACT = 0x80	// Vertices are where the game calculated them, and it's not a rectangle: covers only half an enlarged pixel more.
};

static const char* const TriVertexShaderSrc = R"(#version 330 core
layout(location = 0) in ivec4 aV0;
layout(location = 1) in ivec4 aV1;
layout(location = 2) in ivec4 aG;
layout(location = 3) in ivec4 aM;
layout(location = 4) in ivec4 aT;
layout(location = 5) in ivec4 aU;
layout(location = 6) in ivec4 aS;
layout(location = 7) in ivec4 aF0;
layout(location = 8) in ivec4 aF1;
uniform int uScale;
flat out vec4 vV0;	// vertices A, B
flat out vec4 vV1;	// C, D
flat out vec4 vQ0;	// bilinear mapping: A, B - A
flat out vec4 vQ1;	// D - A, A - B + C - D
flat out ivec4 vG;	// Gouraud values at the vertices
flat out ivec4 vM;	// mode, color, category, primitive
flat out ivec4 vT;	// texture address, width, height, flags
flat out ivec4 vU;	// user clip
flat out ivec4 vS;	// system clip x, y, edge steps, orientation(1 or -1)
const int Corner[6] = int[6](0, 1, 2, 0, 2, 3);
void main()
{
 // (Exact: there are no more than 21 bits in a coordinate.)
 vec4 p0 = vec4(aV0) + vec4(aF0) * (1.0 / 256.0);
 vec4 p1 = vec4(aV1) + vec4(aF1) * (1.0 / 256.0);
 vec2 v[4] = vec2[4](p0.xy, p0.zw, p1.xy, p1.zw);
 int orient = ((aS.z & 0x40) == 0) ? 1 : -1;
 //
 // Move the corner out so that both of its edges are well beyond the half pixel of coverage(the quadrilateral is
 // convex; vertices that coincide with this one are skipped over).
 //
 int i = Corner[gl_VertexID];
 int ip = (i + 3) & 3;
 int inx = (i + 1) & 3;

 if(v[ip] == v[i])
  ip = (ip + 3) & 3;

 if(v[ip] == v[i])
  ip = (ip + 3) & 3;

 if(v[inx] == v[i])
  inx = (inx + 1) & 3;

 if(v[inx] == v[i])
  inx = (inx + 1) & 3;

 float S = float(uScale);
 vec2 d0 = normalize(v[i] - v[ip]);
 vec2 d1 = normalize(v[inx] - v[i]);
 vec2 n0 = float(orient) * vec2(d0.y, -d0.x);
 vec2 n1 = float(orient) * vec2(d1.y, -d1.x);
 vec2 pos = (v[i] + 0.5) * S + (n0 + n1) * ((0.75 * S + 1.0) / max(1.0 + dot(n0, n1), 1.0 / 4096.0));

 gl_Position = vec4(pos.x / (256.0 * S) - 1.0, pos.y / (128.0 * S) - 1.0, 0.0, 1.0);

 vV0 = p0;
 vV1 = p1;
 vQ0 = vec4(v[0], v[1] - v[0]);
 vQ1 = vec4(v[3] - v[0], v[0] - v[1] + v[2] - v[3]);
 vG = aG & 0x7FFF;
 vM = aM & 0xFFFF;
 vT = ivec4((aT.x & 511) | ((aT.y & 511) << 9), aT.z, aT.w, aS.z);
 vU = aU;
 vS = ivec4(aS.x, aS.y, aS.w, orient);
}
)";

static const char* const TriFragmentShaderSrc = R"(#version 330 core
uniform usampler2D uVRAM;
uniform int uScale;
uniform int uEpoch;
flat in vec4 vV0;
flat in vec4 vV1;
flat in vec4 vQ0;
flat in vec4 vQ1;
flat in ivec4 vG;
flat in ivec4 vM;
flat in ivec4 vT;
flat in ivec4 vU;
flat in ivec4 vS;
layout(location = 0) out uvec4 oOut;

int vram(int a)
{
 a &= 0x3FFFF;
 return int(texelFetch(uVRAM, ivec2(a & 511, a >> 9), 0).r);
}

float cr(vec2 a, vec2 b)
{
 return a.x * b.y - a.y * b.x;
}

// Which of the steps 0 through d the VDP1 is on at position 'pos'(0 to len - 1, fractional) of 'len' pixels; see
// VileTex::Setup() and PreStep().  At whole positions it's what they give(for a forward direction).
int vstep(float pos, float len, int d)
{
 if(d <= 0)
  return 0;

 float fd = float(d);
 int n;

 if(len > fd)	// More pixels than steps
  n = int(floor(pos * fd / (len - 1.0) + (len - 2.0) / (2.0 * (len - 1.0))));
 else
  n = int(floor((pos + 0.5) * (fd + 1.0) / len));

 return clamp(n, 0, d);
}

#ifdef SPRITE_FILTER
// How far into step n(what vstep() returned for the same arguments) that is, 0 to 1.
float vstepf(float pos, float len, int d, int n)
{
 if(d <= 0)
  return 0.5;

 float fd = float(d);
 float x = (len > fd) ? (pos * fd / (len - 1.0) + (len - 2.0) / (2.0 * (len - 1.0))) : ((pos + 0.5) * (fd + 1.0) / len);

 return clamp(x - float(n), 0.0, 1.0);
}

ivec2 ftexel;	// Column and row of the current texel.

bool FAllowed(ivec2 o)
{
 return true;
}

// Same as in main().
uint FWord(ivec2 o)
{
 int cm = (vM.x >> 3) & 7;
 bool ecd = (vM.x & 0x80) != 0;
 bool spd = (vM.x & 0x40) != 0;
 int t = clamp(ftexel.x + o.x, 0, vT.y - 1);
 int base = vT.x + clamp(ftexel.y + o.y, 0, vT.z - 1) * (vT.y >> ((cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0)));
 int c;

 if(cm <= 1)
 {
  c = (vram(base + (t >> 2)) >> (((t & 3) ^ 3) << 2)) & 0xF;

  if((!ecd && c == 0xF) || (!spd && c == 0))
   return FNOTHING;

  return uint((cm == 0) ? (c | (vM.y & 0xFFF0)) : vram(((vM.y & 0xFFFC) << 2) | c));
 }
 else if(cm <= 4)
 {
  int m = (cm == 2) ? 0x3F : ((cm == 3) ? 0x7F : 0xFF);

  c = (vram(base + (t >> 1)) >> (((t & 1) ^ 1) << 3)) & 0xFF;

  if((!ecd && c == 0xFF) || (!spd && c == 0))
   return FNOTHING;

  return uint((c & m) | (vM.y & 0xFFFF & ~m));
 }

 c = vram(base + t);

 return ((!ecd && (c & 0xC000) == 0x4000) || (!spd && c < 0x4000)) ? FNOTHING : uint(c);
}
#endif

// Gouraud value(one component) at position 'pos' of 'len' pixels, going from g0 to g1.
int gstep(int g0, int g1, float pos, float len)
{
 int n = vstep(pos, len, abs(g1 - g0));

 return (g1 >= g0) ? (g0 + n) : (g0 - n);
}

// Distance from h to the nearest point of the line at position t(clamped to 0...1) between the edges, within the
// quadrilateral; see main().
float invdist(vec2 h, vec2 e, vec2 ef, vec2 g, float t)
{
 t = clamp(t, 0.0, 1.0);

 vec2 ld = e + g * t;
 vec2 ln = h - ef * t;
 float s = clamp(dot(ln, ld) / max(dot(ld, ld), 1.0e-12), 0.0, 1.0);

 return length(ln - ld * s);
}

int gapply(int pix, int g)
{
 int r = clamp((pix & 31) + (g & 31) - 16, 0, 31);
 int gr = clamp(((pix >> 5) & 31) + ((g >> 5) & 31) - 16, 0, 31);
 int b = clamp(((pix >> 10) & 31) + ((g >> 10) & 31) - 16, 0, 31);

 return (pix & 0x8000) | r | (gr << 5) | (b << 10);
}

void main()
{
 ivec2 f = ivec2(gl_FragCoord.xy);
 vec2 q = (vec2(f) + 0.5) / float(uScale) - 0.5;	// Center of this pixel, at the original size.
 //
 // Within half a pixel of the quadrilateral, horizontally and vertically?  (Inside its bounding box made larger by
 // half a pixel, and no further outside each edge than (|n.x| + |n.y|) / 2 for the edge's unit normal n.)
 //
 {
  float hp = ((vT.w & 0x80) != 0) ? (0.5 / float(uScale)) : 0.5;
  vec2 v[4] = vec2[4](vV0.xy, vV0.zw, vV1.xy, vV1.zw);
  vec2 bmin = min(min(v[0], v[1]), min(v[2], v[3])) - hp;
  vec2 bmax = max(max(v[0], v[1]), max(v[2], v[3])) + hp;

  if(any(lessThan(q, bmin)) || any(greaterThan(q, bmax)))
   discard;

  for(int k = 0; k < 4; k++)
  {
   vec2 a = v[k];
   vec2 ed = v[(k + 1) & 3] - a;

   if(cr(ed, q - a) * float(vS.w) < -hp * (abs(ed.x) + abs(ed.y)) - 1.0e-3)
    discard;
  }
 }
 //
 // Clipping and mesh
 //
 int mode = vM.x;
 {
  bool in_s = (f.x <= vS.x && f.y <= vS.y);
  bool in_u = (f.x >= vU.x && f.x <= vU.z && f.y >= vU.y && f.y <= vU.w);

  if((mode & 0x400) != 0)
  {
   if((mode & 0x200) == 0)
   {
    if(!(in_s && in_u))
     discard;
   }
   else if(!in_s || in_u)
    discard;
  }
  else if(!in_s)
   discard;
 }

 if((mode & 0x100) != 0 && (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0)
  discard;
 //
 // Position within the quadrilateral at the original size: s along the lines(from edge A-D to edge B-C), t along the
 // edges(from A-B to D-C).  P(s, t) = A + (B - A)s + (D - A)t + (A - B + C - D)st.
 //
 vec2 a = vQ0.xy;
 vec2 e = vQ0.zw;
 vec2 ef = vQ1.xy;
 vec2 g = vQ1.zw;
 vec2 h = q - a;
 float k2 = cr(g, ef);
 float k1 = cr(e, ef) + cr(h, g);
 float k0 = cr(h, e);
 float t;

 if(abs(k2) <= abs(k1) * 1.0e-6)
  t = (k1 != 0.0) ? (-k0 / k1) : 0.0;
 else
 {
  float w = sqrt(max(k1 * k1 - 4.0 * k0 * k2, 0.0));
  float qq = -0.5 * (k1 + ((k1 >= 0.0) ? w : -w));	// (Without cancellation, for quadrilaterals close to parallelograms)
  float t0 = qq / k2;
  float t1 = (qq != 0.0) ? (k0 / qq) : t0;

  // The root in(or nearer to) 0...1; beside a thin quadrilateral, that's the line whose extension passes through this
  // pixel, as with the extra pixels the VDP1's lines have.  Both can be within(or close to) 0...1 where an edge has no
  // length(a triangle, with two vertices in one place): the line through there is a single point, and that value of
  // t is always a root.  Then it's the root whose point(within the quadrilateral) is nearer to this pixel.
  float o0 = abs(t0 - clamp(t0, 0.0, 1.0));
  float o1 = abs(t1 - clamp(t1, 0.0, 1.0));

  if(max(o0, o1) <= 0.25)
   t = (invdist(h, e, ef, g, t1) < invdist(h, e, ef, g, t0)) ? t1 : t0;
  else
   t = (o1 < o0) ? t1 : t0;
 }

 vec2 ld = e + g * t;	// The line through this pixel.
 vec2 ln = h - ef * t;
 float s = (abs(ld.x) >= abs(ld.y)) ? ((ld.x != 0.0) ? (ln.x / ld.x) : 0.0) : (ln.y / ld.y);
 //
 // Where lines are less than a pixel apart, the VDP1 draws each pixel several times, and the last line(largest t)
 // that reaches it wins, on average half a pixel less half the spacing of the lines further on: move on to that line,
 // at the same position along the major axis.
 //
 {
  float r = abs(cr(ld, ef + g * s)) / max(max(abs(ld.x), abs(ld.y)), 1.0e-6);	// Minor-axis movement per unit of t.
  float sp = min(r / max(float(vS.z), 1.0), 1.0);	// Spacing of the lines.

  t = min(t + (0.5 - 0.5 * sp) / max(r, 1.0e-6), max(t, 1.0));
  ld = e + g * t;
  ln = h - ef * t;
  s = (abs(ld.x) >= abs(ld.y)) ? ((ld.x != 0.0) ? (ln.x / ld.x) : 0.0) : (ln.y / ld.y);
 }
 float len = max(abs(ld.x), abs(ld.y)) + 1.0;	// Pixels in that line.

 s = clamp(s, 0.0, 1.0);
 t = clamp(t, 0.0, 1.0);
 //
 // Texel; see TexFetch().
 //
 int pix = vM.y;

 if((vT.w & 2) != 0)
 {
  int cm = (mode >> 3) & 7;
  int shift = (cm <= 1) ? 2 : ((cm <= 4) ? 1 : 0);
  float rows = float(vS.z) + 1.0;
  float rpos = t * float(vS.z);
  float cpos = s * (len - 1.0);
  int row = vstep(((vT.w & 8) != 0) ? (rows - 1.0 - rpos) : rpos, rows, vT.z - 1);
  float cpos_d = ((vT.w & 4) != 0) ? (len - 1.0 - cpos) : cpos;
  int tx;

  // High-speed shrink, on lines with fewer pixels than texels: every other texel, even or odd ones.
  if((vT.w & 16) != 0 && (len - 1.0) < float(vT.y - 1))
   tx = (vstep(cpos_d, len, (vT.y - 1) >> 1) << 1) | ((vT.w >> 5) & 1);
  else
   tx = vstep(cpos_d, len, vT.y - 1);
#ifdef SPRITE_FILTER
  if((vT.w & 0x100) != 0)
  {
   ftexel = ivec2(tx, row);

   ivec2 o = EdgeFilter(vec2(vstepf(cpos_d, len, vT.y - 1, tx), vstepf(((vT.w & 8) != 0) ? (rows - 1.0 - rpos) : rpos, rows, vT.z - 1, row)));

   tx += o.x;
   row += o.y;
  }
#endif
  int base = vT.x + row * (vT.y >> shift);
  int color = vM.y;
  bool ecd = (mode & 0x80) != 0;
  bool spd = (mode & 0x40) != 0;
  int rtd;

  if(cm <= 1)
  {
   rtd = (vram(base + (tx >> 2)) >> (((tx & 3) ^ 3) << 2)) & 0xF;

   if(!ecd && rtd == 0xF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 0)
    pix = rtd | (color & 0xFFF0);
   else	// Lookup table in VRAM(as it was when the primitive was drawn: VRAM written during it is never drawn this way).
    pix = vram(((color & 0xFFFC) << 2) | rtd);
  }
  else if(cm <= 4)
  {
   rtd = (vram(base + (tx >> 1)) >> (((tx & 1) ^ 1) << 3)) & 0xFF;

   if(!ecd && rtd == 0xFF)
    discard;

   if(!spd && rtd == 0)
    discard;

   if(cm == 2)
    pix = (rtd & 0x3F) | (color & 0xFFC0);
   else if(cm == 3)
    pix = (rtd & 0x7F) | (color & 0xFF80);
   else
    pix = rtd | (color & 0xFF00);
  }
  else
  {
   rtd = vram(base + tx);

   if(!ecd && (rtd & 0xC000) == 0x4000)
    discard;

   if(!spd && rtd < 0x4000)
    discard;

   pix = rtd;
  }
 }
 //
 // Gouraud shading, and color calculation(half-luminance is the only kind left that doesn't read the framebuffer).
 //
 if((mode & 0x4) != 0)
 {
  // Stepped along the edges, then along the line between the values reached there; see GourauderTheTerrible.
  vec2 bc = ef + g;
  float len_ad = max(abs(ef.x), abs(ef.y));
  float len_bc = max(abs(bc.x), abs(bc.y));
  int gv = 0;

  for(int c = 0; c < 15; c += 5)
  {
   int gl = gstep((vG.x >> c) & 31, (vG.w >> c) & 31, t * len_ad, len_ad + 1.0);
   int gr = gstep((vG.y >> c) & 31, (vG.z >> c) & 31, t * len_bc, len_bc + 1.0);

   gv |= gstep(gl, gr, s * (len - 1.0), len) << c;
  }

  pix = gapply(pix, gv);
 }

 if((mode & 0x2) != 0)
  pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);

 oOut = uvec4(uint(pix & 0xFFFF), uint(vM.z), uint(vM.w), uint(uEpoch));
}
)";

static std::vector<int16> TriBuf;	// Instances(TI_*) not yet drawn; only one of TriBuf and InstBuf has anything in it at a time.
static uint32 GLTriProg, GLTriVAO, GLTriVBO;
static int32 GLTriEpochLoc;
static uint32 PassTriPrims;
static uint32 PassTriRejects[6];	// See Stats.tri_rejects.

static uint32 GLTex, GLBgTex, GLVRAMTex, GLCLUTTex, GLFBO, GLProg, GLVAO, GLVBO;
static uint32 GLOutTex, GLOutFBO, GLFillProg, GLFillVAO;
static uint32 GLPackTex, GLPackFBO, GLPackProg;	// Output copies for display: 352 * scale / 2 by 256 * scale, two words per RGBA8 texel.
static int32 GLPackEpochLoc;
static uint32 GLUpTex, GLUpFBO;
static uint16 FBEpoch[2];
static uint32 FBPrims[2];	// Primitives drawn into each framebuffer since its epoch began.
static uint32 CurPrimSerial;	// Number of the primitive being drawn, stored with each pixel; at most 0xFFFE.
static unsigned CurWhich;
static int32 GLEpochLoc, GLFillEpochLoc;
static uint32 GLColorsTex;
static VDP2::SpriteColorState ColorsState;	// What GLColorsTex was made from.
static bool ColorsValid;
static uint8 ColorsBuf[0x10000][4];
static uint32 GLTexFB[2], GLFBOFB[2];	// One per VDP1 framebuffer; GLTex and GLFBO are the ones being drawn into.

enum : unsigned { CLUTRowsMax = 1024 };
static uint16 CLUTBuf[CLUTRowsMax * 16];	// Lookup tables used by the instances in InstBuf.
static unsigned CLUTRows;
static uint16 CurCLUT[16];			// Lookup table of the sprite being added.
static int CurCLUTRow;				// Its row in CLUTBuf, or -1 if it's not in there(yet, or anymore).
static int32 GLSerialBaseLoc;
static uint16 SerialBuf[FBWords];	// Debugging aid: which line of the pass drew each pixel last(low 16 bits of its number).
static std::vector<int16> InstBuf;
static std::vector<uint16> DumpPrimBuf;	// Scale experiment: number of the first line, command words and local coordinates of each primitive.
static std::vector<int16> DumpInstBuf;	// All of a pass' instances, kept only when dumping is enabled.
static uint16 ReadbackBuf[FBWords];
static uint8 CatBuf[FBWords];
static uint16 TexelBuf[FBWords * 4];	// Framebuffer texels on their way to or from the GPU: word, category, line number, unused.
static uint16 RVRAM[VRAMWords];		// The render thread's copy of VRAM.
static uint64 PassLines;
static int64 PassTUpload, PassTDraw, PassTFinish;
static int64 PassTBusy;	// Render thread time spent on the earlier pieces of the pass.
static bool RT_InPass;	// In the middle of a pass handed over in pieces.
static uint32 PassCatPrims[0x100];

static uint32 CompileShader(const uint32 type, const char* src)
{
 const uint32 sh = glCreateShader(type);
 int32 status = 0;

 if(!sh)
  return 0;

 glShaderSource(sh, 1, &src, nullptr);
 glCompileShader(sh);
 glGetShaderiv(sh, HGL_COMPILE_STATUS, &status);

 if(!status)
 {
  int32 len = 0;

  glGetShaderInfoLog(sh, sizeof(RTInfo) - 1, &len, RTInfo);
  RTInfo[std::min<size_t>(sizeof(RTInfo) - 1, std::max<int32>(0, len))] = 0;
  glDeleteShader(sh);
  return 0;
 }

 return sh;
}

//
// Output pass.  Copies the framebuffer, and(optional) fills in pixels that nothing drew in the current epoch but that have
// pixels drawn in it on both sides, less than one original pixel apart, horizontally or vertically.  Such gaps appear between
// primitives whose edges only coincide after rounding to whole original pixels.  The framebuffer itself isn't altered,
// so nothing that's drawn later sees the filled-in pixels.
//
static const char* const FillVertexShaderSrc = R"(#version 330 core
void main()
{
 gl_Position = vec4(float(gl_VertexID & 1) * 2.0 - 1.0, float(gl_VertexID >> 1) * 2.0 - 1.0, 0.0, 1.0);
}
)";

static const char* const FillFragmentShaderSrc = R"(#version 330 core
uniform usampler2D uFB;
uniform int uScale;
uniform int uFill;
uniform int uMask;
uniform int uEpoch;
#ifdef PACKED
// Output copy for display: two words per texel, read back as bytes(GL_BGRA order), which drivers handle fastest.
layout(location = 0) out vec4 oPacked;
#else
layout(location = 0) out uvec4 oOut;
#endif
const int MAX_SCALE = 8;	// Largest "ss.vdp1.scale".

//
// 0 for a pixel not drawn by the GPU since the framebuffer's epoch began, else 1 + the number of the primitive that
// drew it last(primitives are numbered in drawing order).
//
uint key(ivec2 p, ivec2 sz, out bool mesh, out bool marea)
{
 mesh = false;
 marea = false;

 if(p.x < 0 || p.y < 0 || p.x >= sz.x || p.y >= sz.y)
  return 0u;

 uvec4 t = texelFetch(uFB, p, 0);

 if((t.g & 0x80u) == 0u || t.a != uint(uEpoch))
  return 0u;

 mesh = (t.g & 0x20u) != 0u;
 marea = (t.g & 0x100u) != 0u;

 return t.b + 1u;
}

//
// uFill == 2("ss.vdp1.subpixel"): with the vertices where the game calculated them, primitives that share vertices meet
// exactly, and what's narrower than an original pixel but was drawn is really that narrow, so nothing is filled there(it
// would eat into the edges).  What's left are holes where a game left a polygon out because it had no height or width in
// whole pixels; most games don't draw anything else there.  Those are filled, by the same rules as below.
//
uvec4 FillUndrawn(ivec2 f, uvec4 c)
{
 ivec2 sz = textureSize(uFB, 0);
 bool m, ma;

 if(key(f, sz, m, ma) != 0u)
  return c;

 bool hole = (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0;
 ivec2 src = f;
 int best_len = uScale;

 for(int axis = 0; axis < 2; axis++)
 {
  ivec2 d = (axis == 0) ? ivec2(1, 0) : ivec2(0, 1);
  uint a = 0u, b = 0u;
  bool ha = false, hb = false;
  int l = 0, r = 0;

  for(int i = 1; i < MAX_SCALE; i++)
  {
   if(a == 0u)
   {
    a = key(f - d * i, sz, m, ma);
    ha = (hole && m) || ma;
    l = i;
   }

   if(b == 0u)
   {
    b = key(f + d * i, sz, m, ma);
    hb = hole && m;
    r = i;
   }
  }

  int len = l + r - 1;

  if(a != 0u && b != 0u && a != b && !ha && !hb && len < best_len)
  {
   best_len = len;
   src = f - d * l;
  }
 }

 if(src != f)
 {
  c = texelFetch(uFB, src, 0);
  c.g = 2u;
 }

 return c;
}

//
// A run of pixels narrower than one original pixel(horizontally or vertically) is a gap if the pixels on both sides of
// it were drawn by two different primitives, both drawn later than anything in the run(or the run was never drawn).
// That's where edges that only meet after rounding to whole original pixels(T-junctions) fall apart at the higher
// resolution, letting whatever was drawn earlier, or nothing, show through.  Runs bounded by the same primitive on
// both sides are left alone: a single primitive leaves no gaps of its own, so those are transparent texels or mesh.
// Of the runs a pixel belongs to, the one bounded by the latest-drawn pair is used, and the pixel takes the value of
// the pixel to the left of(or above) it.
//
// Mesh holes are whole original pixels, and the enlarged edges of other primitives cut through them; what's left of a
// hole beside a mesh primitive's pixel looks like a gap between two primitives, but the mesh primitive never draws
// there.  So in a hole(odd original pixel), runs bounded by a pixel of a mesh primitive aren't filled.
//
// Nor is anything filled from a pixel marked for the VDP2 renderer to mix as a mesh(CAT_MESHAREA): the copy wouldn't
// be marked(see MeshArea()), and would show the mesh's color as is.
//
uvec4 OutPix(ivec2 f)
{
 uvec4 c = texelFetch(uFB, f, 0);

 if(uFill == 2)
  return FillUndrawn(f, c);

 if(uFill != 0)
 {
  ivec2 sz = textureSize(uFB, 0);
  bool mf, af;
  uint kf = key(f, sz, mf, af);
  bool hole = (((f.x / uScale) ^ (f.y / uScale)) & 1) != 0;
  ivec2 src = f;
  uint best_min = 0u;
  int best_len = uScale;

  // Loop bounds are constants(MAX_SCALE) so the compiler can unroll the loops and keep the arrays in registers.
  for(int axis = 0; axis < 2; axis++)
  {
   ivec2 d = (axis == 0) ? ivec2(1, 0) : ivec2(0, 1);
   uint kl[MAX_SCALE], kr[MAX_SCALE], ml[MAX_SCALE], mr[MAX_SCALE];	// Keys at distance i, and the largest key strictly between there and f(f included).
   bool hl[MAX_SCALE], hr[MAX_SCALE];	// Key at distance i is a mesh primitive's, and f is in a hole(or on the left, to be mixed by VDP2).
   uint mL = kf;
   uint mR = kf;

   for(int i = 1; i < MAX_SCALE; i++)
   {
    kl[i] = 0u;
    kr[i] = 0u;
    hl[i] = false;
    hr[i] = false;
    ml[i] = mL;
    mr[i] = mR;

    if(i < uScale)
    {
     bool m, ma;

     kl[i] = key(f - d * i, sz, m, ma);
     hl[i] = (hole && m) || ma;
     kr[i] = key(f + d * i, sz, m, ma);
     hr[i] = hole && m;
     mL = max(mL, kl[i]);
     mR = max(mR, kr[i]);
    }
   }

   // Nothing later than f within reach on one side: no run to fill along this axis.
   if(mL == kf || mR == kf)
    continue;

   for(int l = 1; l < MAX_SCALE; l++)
   {
    for(int r = 1; (l + r) <= MAX_SCALE; r++)
    {
     uint a = kl[l];
     uint b = kr[r];
     uint lo = min(a, b);
     int len = l + r - 1;

     if(len < uScale && a != b && !hl[l] && !hr[r] && max(ml[l], mr[r]) < lo && (lo > best_min || (lo == best_min && len < best_len)))
     {
      best_min = lo;
      best_len = len;
      src = f - d * l;
     }
    }
   }
  }

  if(best_min != 0u)
  {
   c = texelFetch(uFB, src, 0);
   c.g = 2u;
  }
 }

 return c;
}

#ifdef SPRITE_FILTER
ivec2 fpix;	// Current original pixel.
uint fcat;	// Its category.

// An original pixel is a block of uScale x uScale pixels.  The one in the middle stands for it; at the edges of polygons
// and such, where the block isn't of one piece, that's most likely what the original pixel would have been.
uvec4 FTexel(ivec2 o)
{
 return texelFetch(uFB, clamp(fpix + o, ivec2(0), textureSize(uFB, 0) / uScale - 1) * uScale + uScale / 2, 0);
}

uint FWord(ivec2 o)
{
 return FTexel(o).r;
}

// Only the edges of(and in) sprites made of blocks, and none that a mesh is involved in.
bool FAllowed(ivec2 o)
{
 uint c = FTexel(o).g;

 return (c & 0x120u) == 0u && ((c | fcat) & 0x200u) != 0u;
}

// c: what OutPix() returned for f.
uvec4 FilterPix(ivec2 f, uvec4 c)
{
 fpix = f / uScale;

 uvec4 t = FTexel(ivec2(0));

 // Leave it alone if it was filled in, is part of a mesh, or wasn't drawn by what the middle of the block was drawn by.
 if(c.g == 2u || ((c.g | t.g) & 0x120u) != 0u || c.b != t.b || c.a != t.a)
  return c;

 fcat = t.g;

 ivec2 o = EdgeFilter((vec2(f - fpix * uScale) + 0.5) / float(uScale));

 return (o != ivec2(0)) ? FTexel(o) : c;
}
#endif

#ifdef PACKED
//
// "ss.vdp1.mesh_blend": each row of the output copy is followed by a bitmap of the pixels to be mixed as a mesh by the
// VDP2 renderer(CAT_MESHAREA), 16 pixels per word, starting with the lowest bit.  The bits are those of the pixels as
// drawn, not as filled in by OutPix(): working that out costs as much as the rest of the output pass, and gaps are
// next to never filled inside a mesh(a mesh primitive's own pixels have no gaps, and runs in its holes that border
// its pixels aren't filled).
//
const int MASK_X = 176 * uScale;	// First texel of the bitmap.

bool MeshArea(ivec2 f)
{
 return (texelFetch(uFB, f, 0).g & 0x100u) != 0u;
}

uint MaskWord(int y, int n)
{
 uint r = 0u;

 for(int b = 0; b < 16; b++)
 {
  if(MeshArea(ivec2(n * 16 + b, y)))
   r |= 1u << b;
 }

 return r;
}
#endif

void main()
{
 ivec2 p = ivec2(gl_FragCoord.xy);
#ifdef PACKED
 uint w0, w1;

 if(uMask != 0 && p.x >= MASK_X)
 {
  w0 = MaskWord(p.y, (p.x - MASK_X) * 2 + 0);
  w1 = MaskWord(p.y, (p.x - MASK_X) * 2 + 1);
 }
 else
 {
#ifdef SPRITE_FILTER
  ivec2 f0 = ivec2(p.x * 2 + 0, p.y);
  ivec2 f1 = ivec2(p.x * 2 + 1, p.y);

  w0 = FilterPix(f0, OutPix(f0)).r;
  w1 = FilterPix(f1, OutPix(f1)).r;
#else
  w0 = OutPix(ivec2(p.x * 2 + 0, p.y)).r;
  w1 = OutPix(ivec2(p.x * 2 + 1, p.y)).r;
#endif
 }

 // Memory order of GL_BGRA: B, G, R, A = low and high byte of w0, low and high byte of w1.
 oPacked = vec4(float(w1 & 0xFFu), float(w0 >> 8), float(w0 & 0xFFu), float(w1 >> 8)) * (1.0 / 255.0);
#else
#ifdef SPRITE_FILTER
 oOut = FilterPix(p, OutPix(p));
#else
 oOut = OutPix(p);
#endif
#endif
}
)";

static uint32 RT_MakeProgram(const char* vs_src, const char* fs_src)
{
 const uint32 vs = CompileShader(HGL_VERTEX_SHADER, vs_src);

 if(!vs)
  return 0;

 const uint32 fs = CompileShader(HGL_FRAGMENT_SHADER, fs_src);

 if(!fs)
 {
  glDeleteShader(vs);
  return 0;
 }

 const uint32 prog = glCreateProgram();
 int32 status = 0;

 glAttachShader(prog, vs);
 glAttachShader(prog, fs);
 glLinkProgram(prog);
 glGetProgramiv(prog, HGL_LINK_STATUS, &status);
 glDeleteShader(vs);
 glDeleteShader(fs);

 if(!status)
 {
  int32 len = 0;

  glGetProgramInfoLog(prog, sizeof(RTInfo) - 1, &len, RTInfo);
  RTInfo[std::min<size_t>(sizeof(RTInfo) - 1, std::max<int32>(0, len))] = 0;
  glDeleteProgram(prog);
  return 0;
 }

 return prog;
}

static uint32 MakeTexture(const unsigned unit, const uint32 iformat, const int32 w, const int32 h, const uint32 format)
{
 uint32 tex = 0;

 glActiveTexture(HGL_TEXTURE0 + unit);
 glGenTextures(1, &tex);
 glBindTexture(HGL_TEXTURE_2D, tex);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAX_LEVEL, 0);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, HGL_CLAMP_TO_EDGE);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, HGL_CLAMP_TO_EDGE);
 glTexImage2D(HGL_TEXTURE_2D, 0, iformat, w, h, 0, format, HGL_UNSIGNED_SHORT, nullptr);

 return tex;
}

// A fragment shader with SpriteFilterSrc made part of it, if it's going to be used.
static std::string FilterShader(const char* fs_src)
{
 std::string ret = fs_src;

 if(SpriteFilter)
  ret.insert(ret.find('\n') + 1, SpriteFilterSrc);

 return ret;
}

static bool RT_InitGL(void)
{
 trio_snprintf(RTInfo, sizeof(RTInfo), "unknown error");

 if(!MDFND_OSGL_MakeCurrent(GLCtx, true))
 {
  trio_snprintf(RTInfo, sizeof(RTInfo), "could not make OpenGL context current");
  return false;
 }

 #define HWR_GLLOAD(ret, name, args)										\
	if(!(gl##name = (ret (HWR_GLAPI *) args)MDFND_OSGL_GetProcAddress(GLCtx, "gl" #name)))			\
	{													\
	 trio_snprintf(RTInfo, sizeof(RTInfo), "missing OpenGL function gl%s", #name);				\
	 return false;												\
	}
 HWR_GLFUNCS(HWR_GLLOAD)
 #undef HWR_GLLOAD
 //
 //
 glDisable(HGL_DITHER);
 glDisable(HGL_BLEND);
 glPixelStorei(HGL_UNPACK_ALIGNMENT, 1);
 glPixelStorei(HGL_PACK_ALIGNMENT, 1);
 //
 // Framebuffer: raw VDP1 framebuffer words, not colors, plus the category of the primitive that drew each pixel.
 //
 GLVRAMTex = MakeTexture(TU_VRAM, HGL_R16UI, 512, VRAMWords / 512, HGL_RED_INTEGER);
 GLBgTex = MakeTexture(TU_BG, HGL_RGBA16UI, FBW * Scale, FBH * Scale, HGL_RGBA_INTEGER);
 GLCLUTTex = MakeTexture(TU_CLUT, HGL_R16UI, 16, CLUTRowsMax, HGL_RED_INTEGER);

 GLUpTex = MakeTexture(TU_SCRATCH, HGL_RGBA16UI, FBW, FBH, HGL_RGBA_INTEGER);
 glGenFramebuffers(1, &GLUpFBO);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLUpFBO);
 glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLUpTex, 0);

 if(glCheckFramebufferStatus(HGL_FRAMEBUFFER) != HGL_FRAMEBUFFER_COMPLETE)
 {
  trio_snprintf(RTInfo, sizeof(RTInfo), "upload framebuffer object is incomplete");
  return false;
 }
 CLUTRows = 0;
 CurCLUTRow = -1;
 GLOutTex = MakeTexture(TU_OUTPUT, HGL_R16UI, FBW * Scale, FBH * Scale, HGL_RED_INTEGER);
 glGenFramebuffers(1, &GLOutFBO);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLOutFBO);
 glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLOutTex, 0);

 GLPackTex = MakeTexture(TU_OUTPUT, HGL_RGBA8, PresentRowWords / 2, FBH * Scale, HGL_BGRA);
 glGenFramebuffers(1, &GLPackFBO);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLPackFBO);
 glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLPackTex, 0);

 if(glCheckFramebufferStatus(HGL_FRAMEBUFFER) != HGL_FRAMEBUFFER_COMPLETE)
 {
  trio_snprintf(RTInfo, sizeof(RTInfo), "output framebuffer object is incomplete");
  return false;
 }

 for(int i = 1; i >= 0; i--)
 {
  static const uint32 bufs[1] = { HGL_COLOR_ATTACHMENT0 };

  GLTexFB[i] = MakeTexture(TU_SCRATCH, HGL_RGBA16UI, FBW * Scale, FBH * Scale, HGL_RGBA_INTEGER);

  glGenFramebuffers(1, &GLFBOFB[i]);
  glBindFramebuffer(HGL_FRAMEBUFFER, GLFBOFB[i]);
  glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLTexFB[i], 0);

  if(glCheckFramebufferStatus(HGL_FRAMEBUFFER) != HGL_FRAMEBUFFER_COMPLETE)
  {
   trio_snprintf(RTInfo, sizeof(RTInfo), "framebuffer object is incomplete");
   return false;
  }

  glDrawBuffers(1, bufs);
  glReadBuffer(HGL_COLOR_ATTACHMENT0);
 }
 GLTex = GLTexFB[0];
 GLFBO = GLFBOFB[0];

 if(SpriteFilter)
  GLColorsTex = MakeTexture(TU_COLORS, HGL_RGBA8UI, 256, 256, HGL_RGBA_INTEGER);
 ColorsValid = false;

 // Row 0 of the texture is line 0 of the VDP1 framebuffer; there's no vertical flip anywhere.
 glViewport(0, 0, FBW * Scale, FBH * Scale);
 //
 // Shaders
 //
 {
  //
  // The scale and whether to fill are built into the output pass's shader as constants, which lets the compiler
  // unroll its loops to the exact bounds(and leaves a plain copy when not filling); much faster on some GPUs.
  //
  {
   std::string fs = FilterShader(FillFragmentShaderSrc);
   const auto subst = [&fs](const char* from, const std::string& to) { const size_t pos = fs.find(from); if(pos != std::string::npos) fs.replace(pos, strlen(from), to); };

   subst("uniform int uScale;", "const int uScale = " + std::to_string(Scale) + ";");
   subst("uniform int uFill;", std::string("const int uFill = ") + std::to_string((Scale > 1) ? FillGaps : FILL_NONE) + ";");
   subst("uniform int uMask;", std::string("const int uMask = ") + (MeshBlend ? "1" : "0") + ";");
   subst("const int MAX_SCALE = 8;", "const int MAX_SCALE = " + std::to_string(std::max<unsigned>(2, Scale)) + ";");

   if(!(GLFillProg = RT_MakeProgram(FillVertexShaderSrc, fs.c_str())))
    return false;

   fs.insert(fs.find('\n') + 1, "#define PACKED 1\n");

   if(!(GLPackProg = RT_MakeProgram(FillVertexShaderSrc, fs.c_str())))
    return false;

   glUseProgram(GLPackProg);
   glUniform1i(glGetUniformLocation(GLPackProg, "uFB"), TU_SCRATCH);
   glUniform1i(glGetUniformLocation(GLPackProg, "uColors"), TU_COLORS);
   GLPackEpochLoc = glGetUniformLocation(GLPackProg, "uEpoch");
  }

  glUseProgram(GLFillProg);
  glUniform1i(glGetUniformLocation(GLFillProg, "uFB"), TU_SCRATCH);
  glUniform1i(glGetUniformLocation(GLFillProg, "uColors"), TU_COLORS);
  glUniform1i(glGetUniformLocation(GLFillProg, "uScale"), Scale);
  glUniform1i(glGetUniformLocation(GLFillProg, "uFill"), (Scale > 1) ? FillGaps : FILL_NONE);
  GLFillEpochLoc = glGetUniformLocation(GLFillProg, "uEpoch");

  {
   std::string vs = VertexShaderSrc;

   if(SpriteFilter)
    vs.insert(vs.find('\n') + 1, "#define SPRITE_FILTER 1\n");

   if(!(GLProg = RT_MakeProgram(vs.c_str(), FilterShader(FragmentShaderSrc).c_str())))
    return false;
  }

  glUseProgram(GLProg);
  glUniform1i(glGetUniformLocation(GLProg, "uVRAM"), TU_VRAM);
  glUniform1i(glGetUniformLocation(GLProg, "uBg"), TU_BG);
  glUniform1i(glGetUniformLocation(GLProg, "uCLUT"), TU_CLUT);
  glUniform1i(glGetUniformLocation(GLProg, "uColors"), TU_COLORS);
  glUniform1i(glGetUniformLocation(GLProg, "uScale"), Scale);
  glUniform1i(glGetUniformLocation(GLProg, "uMeshBlend"), MeshBlend);
  GLSerialBaseLoc = glGetUniformLocation(GLProg, "uSerialBase");
  GLEpochLoc = glGetUniformLocation(GLProg, "uEpoch");
  FBEpoch[0] = FBEpoch[1] = 1;
  CurWhich = 0;
  glUniform1i(GLEpochLoc, 1);
 }
 //
 // Vertex state
 //
 {
  const int32 stride = IN__COUNT * sizeof(int16);

  glGenVertexArrays(1, &GLFillVAO);
  glGenVertexArrays(1, &GLVAO);
  glBindVertexArray(GLVAO);
  glGenBuffers(1, &GLVBO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);

  for(unsigned i = 0; i < (IN__COUNT / 4); i++)
  {
   glEnableVertexAttribArray(i);
   glVertexAttribIPointer(i, 4, HGL_SHORT, stride, (const void*)(size_t)(i * 4 * sizeof(int16)));
   glVertexAttribDivisor(i, 1);
  }
 }
 //
 // Opaque sprites and polygons as triangles; see TriVertexShaderSrc.
 //
 if(Triangles)
 {

  if(!(GLTriProg = RT_MakeProgram(TriVertexShaderSrc, FilterShader(TriFragmentShaderSrc).c_str())))
   return false;

  glUseProgram(GLTriProg);
  glUniform1i(glGetUniformLocation(GLTriProg, "uVRAM"), TU_VRAM);
  glUniform1i(glGetUniformLocation(GLTriProg, "uColors"), TU_COLORS);
  glUniform1i(glGetUniformLocation(GLTriProg, "uScale"), Scale);
  GLTriEpochLoc = glGetUniformLocation(GLTriProg, "uEpoch");
  glUseProgram(GLProg);

  glGenVertexArrays(1, &GLTriVAO);
  glBindVertexArray(GLTriVAO);
  glGenBuffers(1, &GLTriVBO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLTriVBO);

  for(unsigned i = 0; i < (TI__COUNT / 4); i++)
  {
   glEnableVertexAttribArray(i);
   glVertexAttribIPointer(i, 4, HGL_SHORT, TI__COUNT * sizeof(int16), (const void*)(size_t)(i * 4 * sizeof(int16)));
   glVertexAttribDivisor(i, 1);
  }

  glBindVertexArray(GLVAO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);
 }

 if(glGetError())
 {
  trio_snprintf(RTInfo, sizeof(RTInfo), "OpenGL error during initialization");
  return false;
 }

 {
  const char* r = (const char*)glGetString(HGL_RENDERER);
  const char* v = (const char*)glGetString(HGL_VERSION);

  trio_snprintf(RTInfo, sizeof(RTInfo), "%s, OpenGL %s", r ? r : "?", v ? v : "?");
 }

 return true;
}

static void RT_KillGL(void)
{
 if(GLTriProg && glDeleteProgram)
  glDeleteProgram(GLTriProg);

 if(GLTriVBO && glDeleteBuffers)
  glDeleteBuffers(1, &GLTriVBO);

 if(GLTriVAO && glDeleteVertexArrays)
  glDeleteVertexArrays(1, &GLTriVAO);

 GLTriProg = GLTriVBO = GLTriVAO = 0;

 if(glDeleteProgram && GLProg)
  glDeleteProgram(GLProg);

 if(glDeleteProgram && GLFillProg)
  glDeleteProgram(GLFillProg);

 if(glDeleteProgram && GLPackProg)
  glDeleteProgram(GLPackProg);

 if(glDeleteFramebuffers && GLPackFBO)
  glDeleteFramebuffers(1, &GLPackFBO);

 if(glDeleteTextures && GLPackTex)
  glDeleteTextures(1, &GLPackTex);

 GLPackProg = GLPackFBO = GLPackTex = 0;

 if(glDeleteVertexArrays && GLFillVAO)
  glDeleteVertexArrays(1, &GLFillVAO);

 if(glDeleteFramebuffers && GLOutFBO)
  glDeleteFramebuffers(1, &GLOutFBO);

 if(glDeleteTextures && GLOutTex)
  glDeleteTextures(1, &GLOutTex);

 GLFillProg = GLFillVAO = GLOutFBO = GLOutTex = 0;

 if(glDeleteBuffers && GLVBO)
  glDeleteBuffers(1, &GLVBO);

 for(auto& pbo : GLPackPBO)
 {
  if(glDeleteBuffers && pbo)
   glDeleteBuffers(1, &pbo);
  pbo = 0;
 }
 GLPackPBOSize = 0;

 if(glDeleteVertexArrays && GLVAO)
  glDeleteVertexArrays(1, &GLVAO);

 for(unsigned i = 0; i < 2; i++)
 {
  if(glDeleteFramebuffers && GLFBOFB[i])
   glDeleteFramebuffers(1, &GLFBOFB[i]);

  if(glDeleteTextures && GLTexFB[i])
   glDeleteTextures(1, &GLTexFB[i]);

  GLFBOFB[i] = GLTexFB[i] = 0;
 }

 if(glDeleteFramebuffers && GLUpFBO)
  glDeleteFramebuffers(1, &GLUpFBO);

 if(glDeleteTextures && GLUpTex)
  glDeleteTextures(1, &GLUpTex);

 GLUpFBO = GLUpTex = 0;

 if(glDeleteTextures)
 {

  if(GLBgTex)
   glDeleteTextures(1, &GLBgTex);

  if(GLCLUTTex)
   glDeleteTextures(1, &GLCLUTTex);

  if(GLVRAMTex)
   glDeleteTextures(1, &GLVRAMTex);

  if(GLColorsTex)
   glDeleteTextures(1, &GLColorsTex);
 }
 GLColorsTex = 0;

 GLProg = GLVBO = GLVAO = GLFBO = GLTex = GLBgTex = GLVRAMTex = GLCLUTTex = 0;

 MDFND_OSGL_MakeCurrent(GLCtx, false);
}

static void RT_Flush(void)
{
 const size_t count = InstBuf.size() / IN__COUNT;
 const size_t tri_count = TriBuf.size() / TI__COUNT;

 if(tri_count)
 {
  glUseProgram(GLTriProg);
  glUniform1i(GLTriEpochLoc, FBEpoch[CurWhich]);
  glBindVertexArray(GLTriVAO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLTriVBO);
  glBufferData(HGL_ARRAY_BUFFER, TriBuf.size() * sizeof(int16), TriBuf.data(), HGL_STREAM_DRAW);
  glDrawArraysInstanced(HGL_TRIANGLES, 0, 6, tri_count);
  glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);
  glBindVertexArray(GLVAO);
  glUseProgram(GLProg);
  TriBuf.clear();
 }

 if(!count)
  return;

 if(CLUTRows)
 {
  glActiveTexture(HGL_TEXTURE0 + TU_CLUT);
  glTexSubImage2D(HGL_TEXTURE_2D, 0, 0, 0, 16, CLUTRows, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, CLUTBuf);
  CLUTRows = 0;
 }
 CurCLUTRow = -1;

 glBufferData(HGL_ARRAY_BUFFER, InstBuf.size() * sizeof(int16), InstBuf.data(), HGL_STREAM_DRAW);
 glUniform1i(GLSerialBaseLoc, (int32)PassLines);
 glDrawArraysInstanced(HGL_TRIANGLE_STRIP, 0, 4, count);

 if(MDFN_UNLIKELY(!DumpDir.empty()))
  DumpInstBuf.insert(DumpInstBuf.end(), InstBuf.begin(), InstBuf.end());

 PassLines += count;
 InstBuf.clear();
}

//
// What the lines of a primitive have in common.
//
struct RPrim
{
 uint16 mode;
 uint16 color;
 int32 scx, scy;				// As stored, 13 bits.
 int32 ux0, uy0, ux1, uy1;			// As stored, 13 bits.
 bool eos;
 bool mblend;	// Mesh drawn half-transparent("ss.vdp1.mesh_blend"): reads one copy of the framebuffer, made before the primitive.
 uint8 cat;
 //
 bool exact_w, exact_h;	// Enlarged, but not zoomed by the game in the direction of the pattern's rows, or columns: use BlockSteps().
 //
 // "ss.vdp1.sprite_filter"; see RT_SetupFilter().
 //
 bool blocks;	// exact_w and exact_h, so texels come out as exact blocks, which get marked CAT_BLOCKS.
 int16 fsize, frow, frowpos;	// Filtered as it's drawn: IN_FSIZE, IN_FROW and IN_FROWPOS, the last two for the next line.  Otherwise 0.
};

static INLINE bool RT_TexelIsEndCode(const unsigned cm, const uint32 base, const uint32 t)
{
 switch(cm)
 {
  case 0:
  case 1:
	return ((RVRAM[(base + (t >> 2)) & 0x3FFFF] >> (((t & 0x3) ^ 0x3) << 2)) & 0xF) == 0xF;

  case 2:
  case 3:
  case 4:
	return ((RVRAM[(base + (t >> 1)) & 0x3FFFF] >> (((t & 0x1) ^ 0x1) << 3)) & 0xFF) == 0xFF;

  case 5:
	return (RVRAM[(base + t) & 0x3FFFF] & 0xC000) == 0x4000;

  default:
	return (RVRAM[0] & 0xC000) == 0x4000;
 }
}

//
// Primitives that read the framebuffer(half-transparency, shadow, MSB on) are given a copy of it to read from.  The VDP1
// draws some pixels more than once within a primitive, and each time it reads what it wrote before, so the copy has to
// be current whenever a line may touch a pixel that an earlier line of the same primitive touched.  A line never
// touches the same pixel twice, and horizontal lines on different rows can't touch the same pixel, so:
//
//	* Horizontal lines are drawn together, with one copy of the area of the whole primitive, for as long as each
//	  is on a row of its own.
//
//	* Any other line is drawn by itself, with a copy of just the area around it.
//
static struct
{
 bool full_valid;		// The copy covers the primitive, and reflects everything but the lines in InstBuf.
 int32 x0, y0, x1, y1;		// Area of the primitive, clamped to the framebuffer.
 uint32 rows[16384 / 32];	// Rows used by the lines in InstBuf.
} RMW;

static void RT_Flush(void);

static void RT_CopyBg(int32 x0, int32 y0, int32 x1, int32 y1)
{
 x0 = std::max<int32>(x0, 0);
 y0 = std::max<int32>(y0, 0);
 x1 = std::min<int32>(x1, FBW * Scale - 1);
 y1 = std::min<int32>(y1, FBH * Scale - 1);

 if(x0 <= x1 && y0 <= y1)
 {
  glActiveTexture(HGL_TEXTURE0 + TU_BG);
  glCopyTexSubImage2D(HGL_TEXTURE_2D, 0, x0, y0, x0, y0, x1 + 1 - x0, y1 + 1 - y0);
 }
}

// Call before adding each line of a primitive that reads the framebuffer.
static void RT_RMWLine(const line_vertex& p0, const line_vertex& p1)
{
 const bool wide = (Scale > 1);
 const int32 ax = wide ? p0.x : sign_x_to_s32(11, p0.x);
 const int32 ay = wide ? p0.y : sign_x_to_s32(11, p0.y);
 const int32 bx = wide ? p1.x : sign_x_to_s32(11, p1.x);
 const int32 by = wide ? p1.y : sign_x_to_s32(11, p1.y);

 if(ay == by)
 {
  const unsigned row = ay & 0x3FFF;

  if(!RMW.full_valid || (RMW.rows[row >> 5] & (1U << (row & 0x1F))))
  {
   RT_Flush();
   RT_CopyBg(RMW.x0, RMW.y0, RMW.x1, RMW.y1);
   RMW.full_valid = true;
   memset(RMW.rows, 0, sizeof(RMW.rows));
  }

  RMW.rows[row >> 5] |= 1U << (row & 0x1F);
 }
 else
 {
  RT_Flush();
  RT_CopyBg(std::min<int32>(ax, bx) - 1, std::min<int32>(ay, by) - 1, std::max<int32>(ax, bx) + 1, std::max<int32>(ay, by) + 1);
  RMW.full_valid = false;	// Whatever comes next has to flush this line, and make a new copy.
 }
}

//
// Sets a stepper up to go from tstart to tend with a step of 'sf' every Scale pixels(or lines), for sprites that aren't
// zoomed(in that direction).  At the enlarged size, the VDP1's own rule gives the first and last texel half the room of the
// others(as it does for any enlarged sprite), so that texels don't line up with the original pixels, and are not all the same
// size: 3, 4 or 5 pixels at 4x.
//
// (Everything is doubled so that error is where the middle of a pixel is, for the sprite filter.)
//
static INLINE void BlockSteps(VileTex& t, const int32 tstart, const int32 tend, const int32 sf)
{
 t.t = tstart * sf;
 t.tinc = (tend >= tstart) ? sf : -sf;
 t.error = 1 - 2 * (int32)Scale;
 t.error_inc = 2;
 t.error_adj = 2 * Scale;
}

//
// Adds one line; the equivalent of SetupDrawLine().  Returns true if the VDP1's pre-clipping reduced the line to a point,
// in which case nothing was added unless 'force' is true.
//
static bool RT_AddLine(const RPrim& pr, line_vertex p0, line_vertex p1, const bool aa, const bool textured, const uint32 tex_base, const bool force)
{
 const uint16 mode = pr.mode;
 const bool wide = (Scale > 1);
 const int32 S = Scale;

 // In drawing order with primitives drawn as triangles.
 if(MDFN_UNLIKELY(!TriBuf.empty()))
  RT_Flush();

 // Clipping bounds in framebuffer pixels.
 const int32 c_scx = (pr.scx & 0x3FF) * S + (S - 1);
 const int32 c_scy = (pr.scy & 0x3FF) * S + (S - 1);
 const int32 c_ux0 = (pr.ux0 & 0x3FF) * S;
 const int32 c_uy0 = (pr.uy0 & 0x3FF) * S;
 const int32 c_ux1 = (pr.ux1 & 0x3FF) * S + (S - 1);
 const int32 c_uy1 = (pr.uy1 & 0x3FF) * S + (S - 1);
 bool clipped = false;

 if(wide)
 {
  // Same tests as below, without the 13-bit arithmetic.
  if(!(mode & 0x800))
  {
   bool swapped;

   if((mode & 0x600) == 0x400)
   {
    clipped |= (p0.x > c_ux1 && p1.x > c_ux1) || (p0.x < c_ux0 && p1.x < c_ux0);
    clipped |= (p0.y > c_uy1 && p1.y > c_uy1) || (p0.y < c_uy0 && p1.y < c_uy0);
    swapped = (p0.y == p1.y) && (p0.x < c_ux0 || p0.x > c_ux1);
   }
   else
   {
    clipped |= (p0.x > c_scx && p1.x > c_scx) || (p0.x < 0 && p1.x < 0);
    clipped |= (p0.y > c_scy && p1.y > c_scy) || (p0.y < 0 && p1.y < 0);
    swapped = (p0.y == p1.y) && (p0.x < 0 || p0.x > c_scx);
   }

   if(clipped)
    p1 = p0;
   else if(swapped)
    std::swap(p0, p1);
  }
 }
 else
 {
  p0.x &= 0x1FFF;
  p0.y &= 0x1FFF;
  p1.x &= 0x1FFF;
  p1.y &= 0x1FFF;
 }

 if(!wide && !(mode & 0x800))	// Pre-clipping not disabled
 {
  bool swapped = false;

  if((mode & 0x600) == 0x400)
  {
   clipped |= (bool)((((pr.ux1 - p0.x) & (pr.ux1 - p1.x)) | ((p0.x - pr.ux0) & (p1.x - pr.ux0))) & 0x1000);
   clipped |= (bool)((((pr.uy1 - p0.y) & (pr.uy1 - p1.y)) | ((p0.y - pr.uy0) & (p1.y - pr.uy0))) & 0x1000);

   swapped = (p0.y == p1.y) & ((p0.x < pr.ux0) | (p0.x > pr.ux1));
  }
  else
  {
   clipped |= (bool)((((pr.scx - p0.x) & (pr.scx - p1.x)) | (p0.x & p1.x)) & 0x1000);
   clipped |= (bool)((((pr.scy - p0.y) & (pr.scy - p1.y)) | (p0.y & p1.y)) & 0x1000);

   swapped = (p0.y == p1.y) & (p0.x > pr.scx);
  }

  if(clipped)
   p1 = p0;
  else if(swapped)
   std::swap(p0, p1);
 }

 if(clipped && !force)
  return true;
 //
 //
 const int32 dx = wide ? (p1.x - p0.x) : sign_x_to_s32(13, p1.x - p0.x);
 const int32 dy = wide ? (p1.y - p0.y) : sign_x_to_s32(13, p1.y - p0.y);
 const int32 max_adx_ady = std::max<int32>(abs(dx), abs(dy));
 const int32 x0 = wide ? p0.x : sign_x_to_s32(11, p0.x);
 const int32 y0 = wide ? p0.y : sign_x_to_s32(11, p0.y);
 int16 rec[IN__COUNT];

 rec[IN_X0] = x0;
 rec[IN_Y0] = y0;
 rec[IN_X1] = x0 + dx;
 rec[IN_Y1] = y0 + dy;
 rec[IN_G0] = (int16)p0.g;
 rec[IN_G1] = (int16)p1.g;
 rec[IN_MODE] = (int16)mode;
 rec[IN_COLOR] = (int16)pr.color;
 rec[IN_TSTART] = 0;
 rec[IN_TINC] = 0;
 rec[IN_TE0] = -1;
 rec[IN_TEINC] = 0;
 rec[IN_TEADJ] = 0;
 rec[IN_NSTOP] = 0x7FFF;
 rec[IN_FLAGS] = (aa ? INF_AA : 0) | (textured ? INF_TEXTURED : 0);
 rec[IN_CAT] = pr.cat | (pr.blocks ? CAT_BLOCKS : 0);
 rec[IN_SCX] = c_scx;
 rec[IN_SCY] = c_scy;
 rec[IN_TEXLO] = tex_base & 0x1FF;
 rec[IN_TEXHI] = (tex_base >> 9) & 0x1FF;
 rec[IN_UX0] = c_ux0;
 rec[IN_UY0] = c_uy0;
 rec[IN_UX1] = c_ux1;
 rec[IN_UY1] = c_uy1;
 rec[IN_PRIM] = (int16)CurPrimSerial;
 rec[IN_FSIZE] = rec[IN_FROW] = rec[IN_FROWPOS] = 0;

 if(textured)
 {
  const unsigned cm = (mode >> 3) & 0x7;
  const bool hss = (max_adx_ady < abs(p1.t - p0.t)) && (mode & 0x1000);
  VileTex t;

  if(hss)
   t.Setup(max_adx_ady + 1, p0.t >> 1, p1.t >> 1, 2, pr.eos);
  else
   t.Setup(max_adx_ady + 1, p0.t, p1.t);

  if(pr.exact_w)
   BlockSteps(t, p0.t, p1.t, 1);

  if(!hss)
  {
   rec[IN_FSIZE] = pr.fsize;
   rec[IN_FROW] = pr.frow;
   rec[IN_FROWPOS] = pr.frowpos;
  }

  if(cm == 1)
  {
   if(CurCLUTRow < 0)
   {
    if(CLUTRows == CLUTRowsMax)
     RT_Flush();

    memcpy(&CLUTBuf[CLUTRows * 16], CurCLUT, sizeof(CurCLUT));
    CurCLUTRow = CLUTRows++;
   }
   rec[IN_COLOR] = CurCLUTRow;
  }

  rec[IN_TSTART] = t.t;
  rec[IN_TINC] = t.tinc;
  rec[IN_TE0] = t.error;
  rec[IN_TEINC] = t.error_inc;
  rec[IN_TEADJ] = t.error_adj;
  //
  // The line ends when the second end code is fetched, counting the texels that are skipped over when shrinking.
  //
  if(!(mode & 0x80) && !hss)
  {
   int ec_count = 2;

   if(RT_TexelIsEndCode(cm, tex_base, t.t))
    ec_count--;

   if(t.error_adj > 0)
   {
    const int32 e_last = t.error + max_adx_ady * t.error_inc;
    const int32 n_total = (e_last >= 0) ? (e_last / t.error_adj + 1) : 0;

    for(int32 n = 1; n <= n_total; n++)
    {
     if(RT_TexelIsEndCode(cm, tex_base, t.t + n * t.tinc))
     {
      if(--ec_count <= 0)
      {
       rec[IN_NSTOP] = std::min<int32>(n, 0x7FFF);
       break;
      }
     }
    }
   }
  }
 }

 InstBuf.insert(InstBuf.end(), rec, rec + IN__COUNT);

 return clipped;
}

//
// "ss.vdp1.subpixel": where in their original pixels the vertices are, in units of 1/SUBPIX_ONE pixel.
//
// frac: what the game rounded away from each coordinate, or SUBPIX_UNKNOWN; see SUBPIX_GetVRAM().  Most games round down,
// so that on average it's half a pixel, which is also what the middle of a pixel's block amounts to; that's what's used
// where nothing is known.
//
// Returns 1 or 2 if it's a rectangle with horizontal and vertical sides: 1 if the first side(A to B) is horizontal, 2 if
// it's vertical.  Otherwise 0.
//
static unsigned VertexFractions(const unsigned type, const unsigned n, const int32 (*v)[2], const int16* const frac, int32 (*f)[2])
{
 bool any = false;

 for(unsigned i = 0; i < n * 2; i++)
  any |= (frac[i] != SUBPIX_UNKNOWN && frac[i] != 0);

 // If all there is is whole numbers, they weren't calculated in fractions of a pixel to begin with.
 for(unsigned i = 0; i < n * 2; i++)
  f[i >> 1][i & 1] = (any && frac[i] != SUBPIX_UNKNOWN) ? frac[i] : (SUBPIX_ONE / 2);

 if(type > 0x4 || n != 4)
  return 0;

 // Whether two vertices are really in the same column or row.
 auto const same = [&](const unsigned a, const unsigned b, const unsigned xy) -> bool
 {
  return v[a][xy] == v[b][xy] && abs(f[a][xy] - f[b][xy]) <= (SUBPIX_ONE / 64);
 };

 // ...and if they are, they have to stay there.
 if(same(0, 1, 1) && same(2, 3, 1) && same(0, 3, 0) && same(1, 2, 0))
 {
  f[1][1] = f[0][1];
  f[3][1] = f[2][1];
  f[3][0] = f[0][0];
  f[2][0] = f[1][0];
  return 1;
 }

 if(same(0, 1, 0) && same(2, 3, 0) && same(0, 3, 1) && same(1, 2, 1))
 {
  f[1][0] = f[0][0];
  f[3][0] = f[2][0];
  f[3][1] = f[0][1];
  f[2][1] = f[1][1];
  return 2;
 }

 return 0;
}

//
// Scale experiment: vertices in framebuffer pixels.  A pixel of the original becomes a block of Scale x Scale pixels, so
// something that covered columns x0 through x1 has to cover Scale * x0 through Scale * x1 + (Scale - 1).  That's done
// for primitives that are rectangles with horizontal and vertical sides(or else 2D games would have gaps between
// their tiles), and the rectangle as a whole is moved by its fraction; the vertices of anything else are just moved to
// where they are in their blocks(the middle, if that isn't known), so that primitives that share vertices keep sharing
// them.
//
// rect, f: from VertexFractions().
//
static void ScaleVerts(const unsigned rect, const unsigned n, int32 (*v)[2], const int32 (*f)[2])
{
 const int32 S = Scale;

 if(rect)
 {
  const bool ra = (rect == 1);
  // Which vertices are on the far side, per axis.
  unsigned side_x = ra ? 0x6 : 0xC;	// Bit per vertex
  unsigned side_y = ra ? 0xC : 0x6;

  if(ra ? (v[0][0] > v[1][0]) : (v[0][0] > v[2][0]))
   side_x ^= 0xF;

  if(ra ? (v[0][1] > v[2][1]) : (v[0][1] > v[1][1]))
   side_y ^= 0xF;

  for(unsigned i = 0; i < 4; i++)
  {
   v[i][0] = v[i][0] * S + (((f[i][0] - SUBPIX_ONE / 2) * S) >> 12) + (((side_x >> i) & 1) ? (S - 1) : 0);
   v[i][1] = v[i][1] * S + (((f[i][1] - SUBPIX_ONE / 2) * S) >> 12) + (((side_y >> i) & 1) ? (S - 1) : 0);
  }
  return;
 }

 for(unsigned i = 0; i < n; i++)
 {
  v[i][0] = v[i][0] * S + ((f[i][0] * S) >> 12);
  v[i][1] = v[i][1] * S + ((f[i][1] * S) >> 12);
 }
}
static_assert(SUBPIX_ONE == (1 << 12), "SUBPIX_ONE changed; shifts need to be adjusted.");

// EdgeStepper::Setup() without the 13-bit arithmetic(which Step() doesn't depend on, as long as nothing overflows).
static void WideEdgeSetup(EdgeStepper& e, const bool gourauden, const line_vertex& p0, const line_vertex& p1, const int32 dmax)
{
 const int32 dx = p1.x - p0.x;
 const int32 dy = p1.y - p0.y;
 const int32 abs_dx = abs(dx);
 const int32 abs_dy = abs(dy);
 const int32 max_adxdy = std::max<int32>(abs_dx, abs_dy);

 e.x = p0.x;
 e.x_inc = (dx >= 0) ? 1 : -1;
 e.x_error_inc =  (2 * abs_dx);
 e.x_error_adj = -(2 * max_adxdy);
 e.x_error = (max_adxdy - (2 * max_adxdy)) - 1;
 e.x_error_cmp = (dy < 0) ? -1 : 0;

 e.y = p0.y;
 e.y_inc = (dy >= 0) ? 1 : -1;
 e.y_error_inc =  (2 * abs_dy);
 e.y_error_adj = -(2 * max_adxdy);
 e.y_error = (max_adxdy - (2 * max_adxdy)) - 1;
 e.y_error_cmp = (dx < 0) ? -1 : 0;

 e.d_error = dmax - (2 * dmax) - 1;
 e.d_error_inc =  (2 * max_adxdy);
 e.d_error_adj = -(2 * dmax);
 e.d_error_cmp = (((abs_dy > abs_dx) ? dy : dx) < 0) ? -1 : 0;

 if(gourauden)
  e.g.Setup(max_adxdy + 1, p0.g, p1.g);
}

//
// Sprites and polygons; the equivalent of SpriteBase() + SpriteResumeBase(), and CMD_PolygonG_T() + PolygonResumeBase().
//
static void RT_ApplyVRAM(const uint16* p);

// 0 if convex(including triangles with two vertices in one place) and not folded back on itself; 1 if it has no area;
// 2 otherwise.
static unsigned QuadShape(const int32 (*v)[2])
{
 int64 area2 = 0;

 for(unsigned i = 0; i < 4; i++)
  area2 += (int64)v[i][0] * v[(i + 1) & 3][1] - (int64)v[(i + 1) & 3][0] * v[i][1];

 if(!area2)
  return 1;

 for(unsigned i = 0; i < 4; i++)
 {
  const int64 ax = v[i][0] - v[(i + 3) & 3][0];
  const int64 ay = v[i][1] - v[(i + 3) & 3][1];
  const int64 bx = v[(i + 1) & 3][0] - v[i][0];
  const int64 by = v[(i + 1) & 3][1] - v[i][1];
  const int64 z = ax * by - ay * bx;

  // With an edge of length 0, the other three vertices are a triangle(there's area), which is convex.
  if((!ax && !ay) || (!bx && !by))
   continue;

  if(!z)
  {
   if((ax * bx + ay * by) < 0)
    return 2;
  }
  else if((z > 0) != (area2 > 0))
   return 2;
 }

 return 0;
}

// Whether any row of the texture has two or more end codes(at the second, the VDP1 stops drawing the line).
static bool RT_TexHasEndCodePairs(const unsigned cm, const uint32 tex_base, const uint32 w, const uint32 h)
{
 const uint32 row_words = w >> spr_w_shift_tab[cm];

 for(uint32 y = 0; y < h; y++)
 {
  const uint32 base = tex_base + y * row_words;
  unsigned n = 0;

  for(uint32 x = 0; x < w; x++)
  {
   if(RT_TexelIsEndCode(cm, base, x) && ++n >= 2)
    return true;
  }
 }

 return false;
}

//
// Adds a sprite or polygon as triangles(see TriVertexShaderSrc), if it can be.  p: Gouraud values at the vertices(in
// .g); ov: original vertices; rect, f: from VertexFractions().
//
static bool RT_AddTriQuad(const RPrim& pr, const uint16* cmd, const line_vertex* p, const int32 (*ov)[2], const unsigned rect, const int32 (*f)[2], const uint32 tex_base, const int32 dmax1, const bool textured, const uint16* vp, const uint16* const ve)
{
 const uint16 mode = pr.mode;
 const unsigned cm = (mode >> 3) & 0x7;
 const uint32 w = ((cmd[0x5] >> 8) & 0x3F) << 3;
 const uint32 h = cmd[0x5] & 0xFF;
 const int32 S = Scale;

 if((pr.cat & CAT_RMW) || pr.mblend)
 {
  PassTriRejects[0]++;
  return false;
 }

 // VRAM written while the primitive was being drawn has to be applied between its lines.
 // And with high-speed shrink, a change to the even/odd coordinate select bit.
 while(vp < ve && (vp[0] == OP_VRAM_AT || vp[0] == OP_EOS_AT))
 {
  if(vp[0] == OP_VRAM_AT || (mode & 0x1000))
  {
   PassTriRejects[1]++;
   return false;
  }

  vp += 3;
 }

 if(textured)
 {
  if(cm >= 6 || !w || !h)
  {
   PassTriRejects[2]++;
   return false;
  }

  if(!(mode & 0x80) && RT_TexHasEndCodePairs(cm, tex_base, w, h))
  {
   PassTriRejects[3]++;
   return false;
  }
 }

 // Vertices relative to the centers of their original pixels, and their positions, in units of 1/256 pixel.
 int32 fo[4][2];
 int32 fv[4][2];
 int64 area2 = 0;
 bool exact = false;

 for(unsigned i = 0; i < 4; i++)
 {
  for(unsigned xy = 0; xy < 2; xy++)
  {
   fo[i][xy] = (f[i][xy] - SUBPIX_ONE / 2) >> 4;
   fv[i][xy] = (ov[i][xy] * 256) + fo[i][xy];
   exact |= (!rect && fo[i][xy]);
  }
 }

 for(unsigned i = 0; i < 4; i++)
  area2 += (int64)fv[i][0] * fv[(i + 1) & 3][1] - (int64)fv[(i + 1) & 3][0] * fv[i][1];

 if(const unsigned shape = QuadShape(fv))
 {
  PassTriRejects[3 + shape]++;
  return false;
 }

 // In drawing order with primitives drawn line by line.
 if(!InstBuf.empty())
  RT_Flush();

 int16 rec[TI__COUNT];

 for(unsigned i = 0; i < 4; i++)
 {
  rec[TI_X0 + (i << 1)] = ov[i][0];
  rec[TI_Y0 + (i << 1)] = ov[i][1];
  rec[TI_FX0 + (i << 1)] = fo[i][0];
  rec[TI_FY0 + (i << 1)] = fo[i][1];
  rec[TI_G0 + i] = (int16)p[i].g;
 }

 rec[TI_MODE] = (int16)mode;
 rec[TI_COLOR] = (int16)pr.color;
 rec[TI_CAT] = pr.cat | (pr.blocks ? CAT_BLOCKS : 0);
 rec[TI_PRIM] = (int16)CurPrimSerial;
 rec[TI_TEXLO] = tex_base & 0x1FF;
 rec[TI_TEXHI] = (tex_base >> 9) & 0x1FF;
 rec[TI_TW] = w;
 rec[TI_TH] = h;
 rec[TI_UX0] = (pr.ux0 & 0x3FF) * S;
 rec[TI_UY0] = (pr.uy0 & 0x3FF) * S;
 rec[TI_UX1] = (pr.ux1 & 0x3FF) * S + (S - 1);
 rec[TI_UY1] = (pr.uy1 & 0x3FF) * S + (S - 1);
 rec[TI_SCX] = (pr.scx & 0x3FF) * S + (S - 1);
 rec[TI_SCY] = (pr.scy & 0x3FF) * S + (S - 1);
 rec[TI_FLAGS] = (textured ? TIF_TEXTURED : 0) | (((cmd[0] >> 4) & 0x1) ? TIF_HINV : 0) | (((cmd[0] >> 5) & 0x1) ? TIF_VINV : 0) | ((mode & 0x1000) ? TIF_HSS : 0) | (pr.eos ? TIF_EOS : 0) | ((area2 < 0) ? TIF_CCW : 0) | (exact ? TIF_EXACT : 0) | (pr.fsize ? TIF_FILTER : 0);
 rec[TI_DMAX] = dmax1;

 TriBuf.insert(TriBuf.end(), rec, rec + TI__COUNT);
 PassTriPrims++;

 return true;
}

//
// Finds out in which directions an enlarged sprite has one texel for each original pixel(see BlockSteps()).  ov: original
// vertices; rect, f: from VertexFractions().
//
static void RT_SetupExact(RPrim& pr, const uint16* cmd, const int32 (*ov)[2], const unsigned rect, const int32 (*f)[2])
{
 const int32 w = ((cmd[0x5] >> 8) & 0x3F) << 3;
 const int32 h = cmd[0x5] & 0xFF;
 const unsigned wa = (rect == 1) ? 0 : 1;	// Axis that the rows of the pattern are along.

 if(!rect)
  return;

 for(unsigned i = 0; i < 4; i++)
 {
  if(f[i][0] != SUBPIX_ONE / 2 || f[i][1] != SUBPIX_ONE / 2)	// Not where the command has it.
   return;
 }

 pr.exact_w = (abs(ov[1][wa] - ov[0][wa]) == (w - 1));
 pr.exact_h = (abs(ov[3][!wa] - ov[0][!wa]) == (h - 1));
}

//
// "ss.vdp1.sprite_filter": decides how a sprite is going to be filtered(see SpriteFilterSrc), after RT_SetupExact().  v:
// enlarged vertices.
//
static void RT_SetupFilter(RPrim& pr, const uint16* cmd, const int32 (*v)[2], const uint32 tex_base)
{
 const unsigned cm = (pr.mode >> 3) & 0x7;
 const int32 w = ((cmd[0x5] >> 8) & 0x3F) << 3;
 const int32 h = cmd[0x5] & 0xFF;

 if(!w || !h || cm >= 6)
  return;

 pr.blocks = pr.exact_w && pr.exact_h;

 if(pr.blocks)
  return;

 // There's nothing to smooth unless texels come out larger than one pixel, and where some are left out, those next to each
 // other in the pattern aren't on the screen.
 const auto len = [&](const unsigned a, const unsigned b) -> int32 { return std::max<int32>(abs(v[a][0] - v[b][0]), abs(v[a][1] - v[b][1])) + 1; };
 const int32 lw = std::max<int32>(len(0, 1), len(3, 2));
 const int32 lh = std::max<int32>(len(0, 3), len(1, 2));

 if(lw < w || lh < h || (lw == w && lh == h))
  return;

 // What comes after the second end code in a row isn't part of the sprite, but the filter wouldn't know.
 if(!(pr.mode & 0x80) && RT_TexHasEndCodePairs(cm, tex_base, w, h))
  return;

 pr.fsize = (w >> 3) | (h << 6);
}

static void RT_AddQuad(RPrim& pr, const uint16* r, const uint16*& vp, const uint16* const ve)
{
 const uint16* const cmd = &r[PR_CMD];
 const bool textured = !(cmd[0] & 0x4);
 const bool gourauden = (bool)(pr.mode & 0x4);
 const uint32 w = ((cmd[0x5] >> 8) & 0x3F) << 3;
 line_vertex lp[2];
 PrimSetup ps;

 memcpy(&ps, &r[PR_SETUP], sizeof(ps));
 //
 // Don't merge e0 and e1 into a single array; see the comment about gcc bug #113255 in vdp1_sprite.cpp.
 //
 EdgeStepper e0 = ps.e0;
 EdgeStepper e1 = ps.e1;
 VileTex big_t = ps.big_t;
 const uint32 tex_base = ps.tex_base;
 const int32 dmax1 = ps.iter;
 int32 dmax = ps.iter;
 const bool wide = (Scale > 1);

 if(wide)
 {
  int32 v[4][2];
  int32 ov[4][2];
  int32 f[4][2];
  line_vertex p[4];

  ComputeVerts(cmd, (int16)r[PR_LX], (int16)r[PR_LY], v);
  memcpy(ov, v, sizeof(v));

  const unsigned rect = VertexFractions(cmd[0] & 0x7, 4, v, (const int16*)&r[PR_FRAC], f);

  ScaleVerts(rect, 4, v, f);

  if(textured)
  {
   RT_SetupExact(pr, cmd, ov, rect, f);

   if(SpriteFilter)
    RT_SetupFilter(pr, cmd, v, tex_base);
  }

  for(unsigned i = 0; i < 4; i++)
  {
   p[i].x = v[i][0];
   p[i].y = v[i][1];
   p[i].g = 0;
   p[i].t = 0;
  }

  if(gourauden)
  {
   // The Gouraud table as the VDP1 latched it isn't recorded, but what the edges start and end with is close enough.
   EdgeStepper t0 = ps.e0;
   EdgeStepper t1 = ps.e1;

   p[0].g = t0.g.Current();
   p[1].g = t1.g.Current();

   for(int32 i = 0; i < dmax1; i++)
   {
    t0.Step<true>();
    t1.Step<true>();
   }

   p[3].g = t0.g.Current();
   p[2].g = t1.g.Current();
  }

  if(Triangles && RT_AddTriQuad(pr, cmd, p, ov, rect, f, tex_base, dmax1, textured, vp, ve))
   return;

  dmax =                      abs(p[3].x - p[0].x);
  dmax = std::max<int32>(dmax, abs(p[3].y - p[0].y));
  dmax = std::max<int32>(dmax, abs(p[2].x - p[1].x));
  dmax = std::max<int32>(dmax, abs(p[2].y - p[1].y));

  WideEdgeSetup(e0, gourauden, p[0], p[3], dmax);
  WideEdgeSetup(e1, gourauden, p[1], p[2], dmax);

  if(textured)
  {
   const unsigned cm = (pr.mode >> 3) & 0x7;
   const uint32 h = cmd[0x5] & 0xFF;
   const bool v_inv = (cmd[0] >> 5) & 0x1;
   int32 tv[2];

   tv[0 ^ v_inv] = 0;
   tv[1 ^ v_inv] = h ? (h - 1) : 0;

   big_t.Setup(dmax + 1, tv[0], tv[1], w >> spr_w_shift_tab[cm]);

   if(pr.exact_h)
    BlockSteps(big_t, tv[0], tv[1], w >> spr_w_shift_tab[cm]);
  }
 }

 lp[0].t = lp[1].t = 0;
 lp[0].g = lp[1].g = 0;

 if(textured)
 {
  const bool h_inv = (cmd[0] >> 4) & 0x1;

  lp[0 ^ h_inv].t = 0;
  lp[1 ^ h_inv].t = w ? (w - 1) : 0;
 }

 for(int32 iter = dmax; iter >= 0; iter--)
 {
  uint32 line_tex_base = 0;

  // VRAM and register writes made when this line was the next to be drawn.
  // (The line numbers are those of the software renderer.)
  const int32 iter1 = (wide && dmax) ? (int32)((int64)iter * dmax1 / dmax) : iter;

  while(MDFN_UNLIKELY(vp < ve && (vp[0] == OP_VRAM_AT || vp[0] == OP_EOS_AT) && (int16)vp[1] >= iter1))
  {
   if(vp[0] == OP_EOS_AT)
   {
    pr.eos = (bool)vp[2];
    vp += 3;
   }
   else
   {
    RT_Flush();
    RT_ApplyVRAM(vp + 2);
    vp += 6 + (size_t)(vp[4] | ((uint32)vp[5] << 16));
   }
  }

  lp[0].x = e0.x;
  lp[0].y = e0.y;
  lp[1].x = e1.x;
  lp[1].y = e1.y;

  if(gourauden)
  {
   lp[0].g = e0.g.Current();
   lp[1].g = e1.g.Current();
  }

  if(textured)
  {
   const int32 row_offs = big_t.PreStep();

   line_tex_base = tex_base + row_offs;

   if(pr.fsize)
   {
    // As in the fragment shader: how far it is from the step to this row to the step to the next one.
    const int32 adj = big_t.error_adj;
    const int32 pos = (adj > 0) ? (int32)std::min<int64>(256, std::max<int64>(0, (int64)256 * (big_t.error - big_t.error_inc + adj) / adj)) : 128;

    pr.frow = row_offs / abs(big_t.tinc);
    pr.frowpos = (big_t.tinc >= 0) ? pos : (256 - pos);
   }
  }

  if((pr.cat & CAT_RMW) && !pr.mblend)
   RT_RMWLine(lp[0], lp[1]);

  RT_AddLine(pr, lp[0], lp[1], true, textured, line_tex_base, !iter);

  if(gourauden)
  {
   e0.Step<true>();
   e1.Step<true>();
  }
  else
  {
   e0.Step<false>();
   e1.Step<false>();
  }
 }
}

//
// Lines and polylines; the equivalent of RESUME_Line().
//
static void RT_AddLines(const RPrim& pr, const uint16* r)
{
 const uint16* const cmd = &r[PR_CMD];
 const uint32 num_lines = (cmd[0] & 0x1) ? 4 : 1;
 const int32 lx = (int16)r[PR_LX];
 const int32 ly = (int16)r[PR_LY];
 int32 f[4][2];

 VertexFractions(cmd[0] & 0x7, 4, nullptr, (const int16*)&r[PR_FRAC], f);

 for(uint32 iter = 0; iter < num_lines; iter++)
 {
  line_vertex lp[2];

  lp[0].x = sign_x_to_s32(13, cmd[0x6 + (((iter << 1) + 0) & 0x7)] & 0x1FFF) + lx;
  lp[0].y = sign_x_to_s32(13, cmd[0x7 + (((iter << 1) + 0) & 0x7)] & 0x1FFF) + ly;
  lp[1].x = sign_x_to_s32(13, cmd[0x6 + (((iter << 1) + 2) & 0x7)] & 0x1FFF) + lx;
  lp[1].y = sign_x_to_s32(13, cmd[0x7 + (((iter << 1) + 2) & 0x7)] & 0x1FFF) + ly;
  lp[0].t = lp[1].t = 0;
  lp[0].g = lp[1].g = 0;

  if(pr.mode & 0x4)
  {
   lp[0].g = r[PR_G0 + ((iter + 0) & 0x3)];
   lp[1].g = r[PR_G0 + ((iter + 1) & 0x3)];
  }

  if(Scale > 1)
  {
   //
   // Scale experiment: as many lines side by side as it takes to cover the blocks of pixels that the pixels of the
   // original line have become.  Moved by how far the vertices are from the middle of their pixels.
   //
   const int32 S = Scale;
   int32 base[2][2];

   for(unsigned i = 0; i < 2; i++)
   {
    base[i][0] = lp[i].x * S + (((f[(iter + i) & 3][0] - SUBPIX_ONE / 2) * S) >> 12);
    base[i][1] = lp[i].y * S + (((f[(iter + i) & 3][1] - SUBPIX_ONE / 2) * S) >> 12);
   }

   const int32 dx = base[1][0] - base[0][0];
   const int32 dy = base[1][1] - base[0][1];
   const bool ymaj = (abs(dy) > abs(dx));
   const int32 dmaj = ymaj ? dy : dx;

   for(int32 j = 0; j < S; j++)
   {
    for(unsigned i = 0; i < 2; i++)
    {
     const bool low_end = (dmaj >= 0) ? (i == 0) : (i == 1);
     const int32 maj = base[i][ymaj] + (low_end ? 0 : (S - 1));
     const int32 mnr = base[i][!ymaj] + j;

     lp[i].x = ymaj ? mnr : maj;
     lp[i].y = ymaj ? maj : mnr;
    }

    if((pr.cat & CAT_RMW) && !pr.mblend)
     RT_RMWLine(lp[0], lp[1]);

    RT_AddLine(pr, lp[0], lp[1], false, false, 0, true);
   }
   continue;
  }

  if((pr.cat & CAT_RMW) && !pr.mblend)
   RT_RMWLine(lp[0], lp[1]);

  RT_AddLine(pr, lp[0], lp[1], false, false, 0, true);
 }
}

static void RT_AddPrim(const uint16* r, const uint16*& vp, const uint16* const ve)
{
 const uint16* const cmd = &r[PR_CMD];
 const unsigned type = cmd[0] & 0x7;
 RPrim pr;

 CurPrimSerial = std::min<uint32>(FBPrims[CurWhich]++, 0xFFFE);

 pr.mode = cmd[0x2];
 pr.color = cmd[0x3];
 pr.scx = r[PR_SCX];
 pr.scy = r[PR_SCY];
 pr.ux0 = r[PR_UX0];
 pr.uy0 = r[PR_UY0];
 pr.ux1 = r[PR_UX1];
 pr.uy1 = r[PR_UY1];
 pr.eos = (bool)(r[PR_FLAGS] & PRF_EOS);

 const bool msb_on = (bool)(pr.mode & 0x8000);
 const bool rmw = msb_on || (pr.mode & 0x1);

 pr.exact_w = pr.exact_h = pr.blocks = false;
 pr.fsize = pr.frow = pr.frowpos = 0;
 pr.mblend = MeshBlend && (pr.mode & 0x8100) == 0x100;
 pr.cat = CAT_GPU | type;

 if((pr.mode & 0x8004) == 0x4)
  pr.cat |= CAT_GOURAUD;

 if(rmw)
  pr.cat |= CAT_RMW;

 if(pr.mode & 0x100)
  pr.cat |= CAT_MESH;

 if(pr.mode & 0x400)
  pr.cat |= CAT_UCLIP;

 PassCatPrims[pr.cat]++;

 if(MDFN_UNLIKELY(Scale > 1 && !DumpDir.empty()))
 {
  const uint32 first = PassLines + InstBuf.size() / IN__COUNT;

  DumpPrimBuf.push_back(first & 0xFFFF);
  DumpPrimBuf.push_back(first >> 16);
  DumpPrimBuf.insert(DumpPrimBuf.end(), cmd, cmd + 16);
  DumpPrimBuf.push_back(r[PR_LX]);
  DumpPrimBuf.push_back(r[PR_LY]);
 }

 if(type < 0x4 && ((pr.mode >> 3) & 0x7) == 1 && memcmp(CurCLUT, &r[PR_CLUT], sizeof(CurCLUT)))
 {
  memcpy(CurCLUT, &r[PR_CLUT], sizeof(CurCLUT));
  CurCLUTRow = -1;
 }
 if(rmw || pr.mblend)
 {
  int32 v[4][2];
  const unsigned n = ComputeVerts(cmd, (int16)r[PR_LX], (int16)r[PR_LY], v);
  int32 x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;
  int32 margin = 0;

  // How far the vertices are from where the command has them, rounded up.
  for(unsigned i = 0; i < 8; i++)
   if((int16)r[PR_FRAC + i] != SUBPIX_UNKNOWN)
    margin = std::max<int32>(margin, (abs((int16)r[PR_FRAC + i]) + SUBPIX_ONE - 1) / SUBPIX_ONE);

  margin++;

  for(unsigned i = 0; i < n; i++)
  {
   x0 = std::min<int32>(x0, v[i][0]);
   y0 = std::min<int32>(y0, v[i][1]);
   x1 = std::max<int32>(x1, v[i][0]);
   y1 = std::max<int32>(y1, v[i][1]);
  }

  // See RT_RMWLine().
  RT_Flush();
  RMW.full_valid = false;
  RMW.x0 = (x0 - margin) * (int32)Scale;
  RMW.y0 = (y0 - margin) * (int32)Scale;
  RMW.x1 = (x1 + 1 + margin) * (int32)Scale - 1;
  RMW.y1 = (y1 + 1 + margin) * (int32)Scale - 1;

  // A mesh drawn half-transparent reads the framebuffer as it was before the primitive, for all of its lines.
  if(pr.mblend)
   RT_CopyBg(RMW.x0, RMW.y0, RMW.x1, RMW.y1);
 }

 if(type >= 0x5)
  RT_AddLines(pr, r);
 else
  RT_AddQuad(pr, r, vp, ve);

 if(rmw)
  RT_Flush();
}

static INLINE void RT_DumpPix(uint8* d, const uint16 w)
{
 d[0] = ((w >>  0) & 0x1F) << 3;
 d[1] = ((w >>  5) & 0x1F) << 3;
 d[2] = ((w >> 10) & 0x1F) << 3;
}

static INLINE bool RT_IsNear(const uint16 a, const uint16 b)
{
 bool n = !((a ^ b) & 0x8000);

 for(unsigned shift = 0; shift < 15; shift += 5)
 {
  const int d = (int)((a >> shift) & 0x1F) - (int)((b >> shift) & 0x1F);

  n &= (d >= -1 && d <= 1);
 }

 return n;
}

//
// Writes a 512x768 PPM: software framebuffer, GPU framebuffer, and a dimmed software framebuffer with the mismatched
// pixels marked(yellow: within +-1, red: GPU drew nothing, blue: GPU drew too much, magenta: both drew, differently).
// Framebuffer words are shown as if they were all RGB, which is wrong for palette pixels, but good enough to see shapes.
//
static void RT_Dump(const uint16* ref, const uint16* init, const uint64 pass, const unsigned prims, const uint32 mismatch)
{
 try
 {
  static uint8 img[FBWords * 3 * 3];
  char fn[64];
  char hdr[32];

  for(size_t i = 0; i < FBWords; i++)
  {
   const uint16 a = ReadbackBuf[i];
   const uint16 b = ref[i];
   uint8* const d = &img[(FBWords * 2 + i) * 3];

   RT_DumpPix(&img[i * 3], b);
   RT_DumpPix(&img[(FBWords + i) * 3], a);
   RT_DumpPix(d, b);
   d[0] >>= 2;
   d[1] >>= 2;
   d[2] >>= 2;

   if(a != b)
   {
    if(RT_IsNear(a, b))
    { d[0] = 0xFF; d[1] = 0xFF; d[2] = 0x00; }
    else if(init && a == init[i])
    { d[0] = 0xFF; d[1] = 0x00; d[2] = 0x00; }
    else if(init && b == init[i])
    { d[0] = 0x30; d[1] = 0x60; d[2] = 0xFF; }
    else
    { d[0] = 0xFF; d[1] = 0x00; d[2] = 0xFF; }
   }
  }

  trio_snprintf(fn, sizeof(fn), "/hwr-%08llu-p%u-m%u.ppm", (unsigned long long)pass, prims, (unsigned)mismatch);
  trio_snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n", (int)FBW, (int)FBH * 3);

  FileStream fp(DumpDir + fn, FileStream::MODE_WRITE);

  fp.write(hdr, strlen(hdr));
  fp.write(img, sizeof(img));
  fp.close();
  //
  // The instances that were drawn, for working out which line is responsible for a difference.
  //
  trio_snprintf(fn, sizeof(fn), "/hwr-%08llu.inst", (unsigned long long)pass);

  FileStream ifp(DumpDir + fn, FileStream::MODE_WRITE);

  ifp.write(DumpInstBuf.data(), DumpInstBuf.size() * sizeof(int16));
  ifp.close();
  //
  // ...and which of them drew each pixel last(0xFFFF where a copy from the software framebuffer did).
  //
  trio_snprintf(fn, sizeof(fn), "/hwr-%08llu.serial", (unsigned long long)pass);

  FileStream sfp(DumpDir + fn, FileStream::MODE_WRITE);

  sfp.write(SerialBuf, sizeof(SerialBuf));
  sfp.close();
  //
  // Raw framebuffer words(software, then GPU), and the render thread's copy of VRAM as it is at the end of the pass.
  //
  trio_snprintf(fn, sizeof(fn), "/hwr-%08llu.raw", (unsigned long long)pass);

  FileStream rfp(DumpDir + fn, FileStream::MODE_WRITE);

  rfp.write(ref, FBWords * sizeof(uint16));
  rfp.write(ReadbackBuf, sizeof(ReadbackBuf));
  rfp.close();

  trio_snprintf(fn, sizeof(fn), "/hwr-%08llu.vram", (unsigned long long)pass);

  FileStream vfp(DumpDir + fn, FileStream::MODE_WRITE);

  vfp.write(RVRAM, sizeof(RVRAM));
  vfp.close();
 }
 catch(...)
 {
  // Debugging aid only; stop trying.
  DumpCount = DumpLimit;
 }
}

static void RT_Compare(const uint16* ref, const uint16* init, const unsigned prims, const unsigned fallbacks)
{
 static uint32 cat_mismatch[0x100];
 uint32 mismatch = 0;
 uint32 close_count = 0;
 uint32 missing = 0;
 uint32 extra = 0;
 uint32 interior = 0;

 glReadPixels(0, 0, FBW, FBH, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT, TexelBuf);

 for(size_t i = 0; i < FBWords; i++)
 {
  ReadbackBuf[i] = TexelBuf[(i << 2) + 0];
  CatBuf[i] = TexelBuf[(i << 2) + 1];
  SerialBuf[i] = TexelBuf[(i << 2) + 2];
 }

 memset(cat_mismatch, 0, sizeof(cat_mismatch));

 for(size_t i = 0; i < FBWords; i++)
 {
  const uint16 a = ReadbackBuf[i];
  const uint16 b = ref[i];

  if(MDFN_UNLIKELY(a != b))
  {
   const size_t x = i & (FBW - 1);
   const size_t y = i >> 9;

   mismatch++;
   close_count += RT_IsNear(a, b);
   cat_mismatch[CatBuf[i]]++;

   if(init)
   {
    missing += (a == init[i]);
    extra += (b == init[i]);
   }

   interior += (x > 0 && x < (FBW - 1) && y > 0 && y < (FBH - 1) &&
		ReadbackBuf[i - 1] != ref[i - 1] && ReadbackBuf[i + 1] != ref[i + 1] &&
		ReadbackBuf[i - FBW] != ref[i - FBW] && ReadbackBuf[i + FBW] != ref[i + FBW]);
  }
 }

 uint64 pass;
 bool new_worst;

 MThreading::Mutex_Lock(QMutex);
 pass = Stats.passes++;
 Stats.prims += prims;
 Stats.lines += PassLines;
 Stats.tri_prims += PassTriPrims;
 for(unsigned i = 0; i < 6; i++)
  Stats.tri_rejects[i] += PassTriRejects[i];
 Stats.t_upload += PassTUpload;
 Stats.t_draw += PassTDraw;
 Stats.t_finish += PassTFinish;
 Stats.fallbacks += fallbacks;
 Stats.pix_mismatch += mismatch;
 Stats.pix_near += close_count;
 Stats.pix_missing += missing;
 Stats.pix_extra += extra;
 Stats.pix_interior += interior;
 new_worst = (mismatch > Stats.worst_pass);
 Stats.worst_pass = std::max<uint32>(Stats.worst_pass, mismatch);

 for(unsigned i = 0; i < 0x100; i++)
 {
  Stats.cat_prims[i] += PassCatPrims[i];
  Stats.cat_mismatch[i] += cat_mismatch[i];
 }
 MThreading::Mutex_Unlock(QMutex);

 // Every new worst pass, the first few passes with mismatches in each category, and a sample of the others.
 bool cat_dump = false;

 if(MDFN_UNLIKELY(!DumpDir.empty()) && mismatch)
 {
  for(unsigned i = 0; i < 0x100; i++)
  {
   if(cat_mismatch[i] && CatDumps[i] < 3)
   {
    CatDumps[i]++;
    cat_dump = true;
   }
  }
 }

 if(MDFN_UNLIKELY(!DumpDir.empty()) && mismatch && DumpCount < DumpLimit && (new_worst || cat_dump || !(pass % 500)))
 {
  DumpCount++;
  RT_Dump(ref, init, pass, prims, mismatch);
 }
}

//
// Scale experiment: end of a pass.  If asked to, writes the framebuffer words to a file: "HWRS", scale(32 bits), the GPU
// framebuffer(512 * scale by 256 * scale words), and the software renderer's framebuffer(512 by 256 words).
//
static std::vector<uint16> WideBuf;
static unsigned WideDumpCount;

// Leaves the output framebuffer bound; RT_OutputEnd() goes back to drawing.
static void RT_OutputBegin(const unsigned which)
{
 glBindFramebuffer(HGL_FRAMEBUFFER, GLOutFBO);
 glUseProgram(GLFillProg);
 glUniform1i(GLFillEpochLoc, FBEpoch[which & 1]);
 glBindVertexArray(GLFillVAO);
 glDrawArraysInstanced(HGL_TRIANGLE_STRIP, 0, 4, 1);
}

static void RT_OutputEnd(void)
{
 glBindVertexArray(GLVAO);
 glUseProgram(GLProg);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLFBO);
}

static void RT_WideEnd(const uint16* ref, const unsigned prims, const unsigned fallbacks, const bool dump)
{
 uint64 pass;

 MThreading::Mutex_Lock(QMutex);
 pass = Stats.passes++;
 Stats.prims += prims;
 Stats.lines += PassLines;
 Stats.tri_prims += PassTriPrims;
 for(unsigned i = 0; i < 6; i++)
  Stats.tri_rejects[i] += PassTriRejects[i];
 Stats.t_upload += PassTUpload;
 Stats.t_draw += PassTDraw;
 Stats.t_finish += PassTFinish;
 Stats.fallbacks += fallbacks;

 for(unsigned i = 0; i < 0x100; i++)
  Stats.cat_prims[i] += PassCatPrims[i];
 MThreading::Mutex_Unlock(QMutex);

 if(dump && !DumpDir.empty())
 {
  try
  {
   const size_t count = FBWords * Scale * Scale;
   const uint32 scale = Scale;
   char fn[64];

   WideBuf.resize(count * 4);
   glReadPixels(0, 0, FBW * Scale, FBH * Scale, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT, WideBuf.data());

   // Line numbers first(debugging aid, as with the comparison dumps), since the words are compacted in place.
   {
    std::vector<uint16> ser(count);

    for(size_t i = 0; i < count; i++)
     ser[i] = WideBuf[(i << 2) + 2];

    trio_snprintf(fn, sizeof(fn), "/wide-%04u.serial", WideDumpCount);
    FileStream sfp(DumpDir + fn, FileStream::MODE_WRITE);
    sfp.write(ser.data(), count * sizeof(uint16));
    sfp.close();

    trio_snprintf(fn, sizeof(fn), "/wide-%04u.inst", WideDumpCount);
    FileStream ifp(DumpDir + fn, FileStream::MODE_WRITE);
    ifp.write(DumpInstBuf.data(), DumpInstBuf.size() * sizeof(int16));
    ifp.close();

    trio_snprintf(fn, sizeof(fn), "/wide-%04u.prims", WideDumpCount);
    FileStream pfp(DumpDir + fn, FileStream::MODE_WRITE);
    pfp.write(DumpPrimBuf.data(), DumpPrimBuf.size() * sizeof(uint16));
    pfp.close();
   }

   for(size_t i = 0; i < count; i++)
    WideBuf[i] = WideBuf[i << 2];

   trio_snprintf(fn, sizeof(fn), "/wide-%04u-pass%08llu.bin", WideDumpCount++, (unsigned long long)pass);

   FileStream fp(DumpDir + fn, FileStream::MODE_WRITE);

   fp.write("HWRS", 4);
   fp.write(&scale, 4);
   fp.write(WideBuf.data(), count * sizeof(uint16));
   fp.write(ref, FBWords * sizeof(uint16));
   fp.close();

   if(FillGaps || SpriteFilter)
   {
    // The same, after the output pass.
    RT_OutputBegin(CurWhich);
    glReadPixels(0, 0, FBW * Scale, FBH * Scale, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, WideBuf.data());
    RT_OutputEnd();

    trio_snprintf(fn, sizeof(fn), "/wide-%04u.fill", WideDumpCount - 1);
    FileStream ffp(DumpDir + fn, FileStream::MODE_WRITE);
    ffp.write(WideBuf.data(), count * sizeof(uint16));
    ffp.close();
   }
  }
  catch(...)
  {
  }
 }
}

static void RT_SetTarget(const unsigned which, const bool new_epoch)
{
 CurWhich = which & 1;
 GLTex = GLTexFB[CurWhich];
 GLFBO = GLFBOFB[CurWhich];

 if(new_epoch)
 {
  if(!++FBEpoch[CurWhich])
   FBEpoch[CurWhich]++;

  FBPrims[CurWhich] = 0;
 }
 glUniform1i(GLEpochLoc, FBEpoch[CurWhich]);

 glBindFramebuffer(HGL_FRAMEBUFFER, GLFBO);
 glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
 glBindTexture(HGL_TEXTURE_2D, GLTex);
}

// Wakes up all of the threads that wait for the output copy.
static void RT_PresentPost(void)
{
 for(int i = std::max<int>(1, PresentWaiting.load()); i > 0; i--)
  MThreading::Sem_Post(PresentSem);
}

//
// Makes the output copy of a framebuffer, and brings the part of it that can be displayed over to this side.
//
static void RT_Present(const unsigned which, const uint32 seq)
{
 const unsigned slot = seq & 1;
 const unsigned w = PresentRowWords / 2;	// Texels per row of the packed output.
 unsigned lines_done = 0;

 try
 {
  const int64 t0 = Time::MonoUS();

  if(MDFN_UNLIKELY(PresentSplitTiming))
  {
   glFinish();
   PresentWaitUS.fetch_add(Time::MonoUS() - t0, std::memory_order_relaxed);
  }

  PresentBuf[slot].resize((size_t)PresentRowWords * FBH * Scale);
  PresentBufSeq[slot] = seq;

  glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
  glBindTexture(HGL_TEXTURE_2D, GLTexFB[which & 1]);
  glBindFramebuffer(HGL_FRAMEBUFFER, GLPackFBO);
  glUseProgram(GLPackProg);
  glUniform1i(GLPackEpochLoc, FBEpoch[which & 1]);
  glBindVertexArray(GLFillVAO);
  //
  // In bands of lines, each read back through its own buffer, so the VDP2 renderer can get going on the first lines
  // while the rest are still being worked on.
  //
  const size_t band_bytes = (size_t)PresentBandLines * Scale * PresentRowWords * sizeof(uint16);
  bool use_pbo = true;

  for(unsigned i = 0; i < PresentBands; i++)
  {
   if(!GLPackPBO[i])
    glGenBuffers(1, &GLPackPBO[i]);

   if(!GLPackPBO[i])
   {
    use_pbo = false;
    break;
   }
  }

  for(unsigned i = 0; i < PresentBands; i++)
  {
   const int32 y0 = i * PresentBandLines * Scale;
   const int32 h = PresentBandLines * Scale;

   glViewport(0, y0, w, h);
   glDrawArraysInstanced(HGL_TRIANGLE_STRIP, 0, 4, 1);

   if(use_pbo)
   {
    glBindBuffer(HGL_PIXEL_PACK_BUFFER, GLPackPBO[i]);
    if(GLPackPBOSize != band_bytes)
     glBufferData(HGL_PIXEL_PACK_BUFFER, band_bytes, nullptr, HGL_STREAM_READ);
    glReadPixels(0, y0, w, h, HGL_BGRA, HGL_UNSIGNED_BYTE, nullptr);
   }
  }

  if(use_pbo)
  {
   GLPackPBOSize = band_bytes;
   glFlush();
  }

  if(MDFN_UNLIKELY(PresentSplitTiming))
  {
   const int64 t1 = Time::MonoUS();

   glFinish();
   PresentPassUS.fetch_add(Time::MonoUS() - t1, std::memory_order_relaxed);
  }

  for(unsigned i = 0; i < PresentBands; i++)
  {
   uint8* const dest = (uint8*)&PresentBuf[slot][(size_t)i * PresentBandLines * Scale * PresentRowWords];
   bool done = false;

   if(use_pbo)
   {
    glBindBuffer(HGL_PIXEL_PACK_BUFFER, GLPackPBO[i]);

    if(const void* const m = glMapBufferRange(HGL_PIXEL_PACK_BUFFER, 0, band_bytes, HGL_MAP_READ_BIT))
    {
     memcpy(dest, m, band_bytes);
     done = true;
    }
    glUnmapBuffer(HGL_PIXEL_PACK_BUFFER);
   }

   if(!done)
   {
    glBindBuffer(HGL_PIXEL_PACK_BUFFER, 0);
    glReadPixels(0, i * PresentBandLines * Scale, w, PresentBandLines * Scale, HGL_BGRA, HGL_UNSIGNED_BYTE, dest);
   }

   lines_done = (i + 1) * PresentBandLines;
   PresentProgress.store(((uint64)seq << 32) | lines_done, std::memory_order_release);
   RT_PresentPost();
  }
  glBindBuffer(HGL_PIXEL_PACK_BUFFER, 0);
  glViewport(0, 0, FBW * Scale, FBH * Scale);
  RT_OutputEnd();
  glBindTexture(HGL_TEXTURE_2D, GLTex);

  PresentCount.fetch_add(1, std::memory_order_relaxed);
  PresentUS.fetch_add(Time::MonoUS() - t0, std::memory_order_relaxed);
 }
 catch(...)
 {
  PresentBufSeq[slot] = 0;
 }

 if(lines_done < (unsigned)FBH)
 {
  PresentBufSeq[slot] = 0;
  PresentProgress.store(((uint64)seq << 32) | FBH, std::memory_order_release);
  RT_PresentPost();
 }
}

//
// p: address(low 16 bits, high bits), count(low 16 bits, high bits), data.  Anything drawn so far must have been flushed.
//
static void RT_ApplyVRAM(const uint16* p)
{
 const uint32 addr = p[0] | ((uint32)p[1] << 16);
 const uint32 count = p[2] | ((uint32)p[3] << 16);

 if(count && addr < VRAMWords && count <= (VRAMWords - addr))
 {
  const uint32 row0 = addr >> 9;
  const uint32 row1 = (addr + count - 1) >> 9;

  memcpy(&RVRAM[addr], p + 4, count * sizeof(uint16));
  glActiveTexture(HGL_TEXTURE0 + TU_VRAM);
  glTexSubImage2D(HGL_TEXTURE_2D, 0, 0, row0, 512, row1 + 1 - row0, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, &RVRAM[row0 << 9]);
 }
}

//
// Works out what color each of the 65536 framebuffer words is displayed as, for the sprite filter to tell edges by; see
// T_DrawSpriteData() in vdp2_render.cpp.  p: a VDP2::SpriteColorState.  Anything drawn so far must have been flushed.
//
// Bytes: luma, color differences(+ 128), and the kind of word: 0 if there's nothing to see, 1 for a color, 2 for a shadow on
// what's underneath.  The others are 0 unless it's a color.
//
static void RT_SetColors(const uint16* p)
{
 if(ColorsValid && !memcmp(p, &ColorsState, sizeof(ColorsState)))
  return;

 memcpy(&ColorsState, p, sizeof(ColorsState));
 ColorsValid = true;
 //
 // Priority number, whether the highest bit is a shadow(or sprite window) bit, dot color; by sprite type.
 //
 static const struct { uint8 pr_shift, pr_mask; bool sd; uint16 dc_mask; } types[0x10] =
 {
  { 14, 0x3, false, 0x7FF }, { 13, 0x7, false, 0x7FF }, { 14, 0x1, true,  0x7FF }, { 13, 0x3, true,  0x7FF },
  { 13, 0x3, true,  0x3FF }, { 12, 0x7, true,  0x7FF }, { 12, 0x7, true,  0x3FF }, { 12, 0x7, true,  0x1FF },
  {  7, 0x1, false, 0x07F }, {  7, 0x1, false, 0x03F }, {  6, 0x3, false, 0x03F }, {  0, 0x0, false, 0x03F },
  {  7, 0x1, false, 0x0FF }, {  7, 0x1, false, 0x0FF }, {  6, 0x3, false, 0x0FF }, {  0, 0x0, false, 0x0FF }
 };
 const VDP2::SpriteColorState& s = ColorsState;
 const unsigned type = s.spctl & 0xF;
 const bool win = s.spctl & 0x10;
 const bool rgb_mode = s.spctl & 0x20;
 const unsigned cao = ((s.craofb >> 4) & 0x7) << 8;
 const auto& ty = types[type];
 const uint32 shadow = 2U << 24;
 uint32 pal[2][2048];	// [1]: darkened by the sprite's own shadow bit
 bool vis[8];
 const auto yuv = [](const int32 r, const int32 g, const int32 b) -> uint32
 {
  const uint32 y = (19595 * r + 38470 * g + 7471 * b + 32768) >> 16;
  const uint32 u = (-11076 * r - 21692 * g + 32768 * b + 128 * 65536 + 32767) >> 16;
  const uint32 v = (32768 * r - 27460 * g - 5308 * b + 128 * 65536 + 32767) >> 16;

  return y | (u << 8) | (v << 16) | (1U << 24);
 };
 const auto yuv15 = [&yuv](const uint32 c) -> uint32 { return yuv((c & 0x1F) << 3, ((c >> 5) & 0x1F) << 3, ((c >> 10) & 0x1F) << 3); };

 for(unsigned i = 0; i < 2048; i++)
 {
  if(s.cram_mode >= 2)
  {
   const uint16 hi = s.cram[i & 0x3FF];
   const uint16 lo = s.cram[0x400 | (i & 0x3FF)];

   pal[0][i] = yuv(lo & 0xFF, lo >> 8, hi & 0xFF);
   pal[1][i] = yuv((lo & 0xFF) >> 1, lo >> 9, (hi & 0xFF) >> 1);
  }
  else
  {
   pal[0][i] = yuv15(s.cram[i]);
   pal[1][i] = yuv15((s.cram[i] >> 1) & 0x3DEF);
  }
 }

 for(unsigned i = 0; i < 8; i++)
  vis[i] = (bool)((s.pris[i >> 1] >> ((i & 1) << 3)) & 0x7);

 for(unsigned w = 0; w < 0x10000; w++)
 {
  uint32 c;

  if(rgb_mode && (w & 0x8000))
  {
   const bool tp = (type & 0x8) ? !(w & 0xFF) : (win && type >= 0x2 && !(w & 0x7FFF));

   c = (tp || !vis[0]) ? 0 : yuv15(w);
  }
  else
  {
   const unsigned src = (type & 0x8) ? (w & 0xFF) : w;
   const unsigned dc = src & ty.dc_mask;
   const bool sd = ty.sd && (src & 0x8000);

   if(!src || !vis[(src >> ty.pr_shift) & ty.pr_mask])
    c = 0;
   else if(dc == (ty.dc_mask & ~1U))
    c = shadow;
   else if(sd && !(src & 0x7FFF))
    c = (!win && (s.sdctl & 0x100)) ? shadow : 0;
   else
    c = pal[sd && !win][(cao + dc) & 0x7FF];
  }

  MDFN_en32lsb(ColorsBuf[w], c);
 }

 glActiveTexture(HGL_TEXTURE0 + TU_COLORS);
 glTexSubImage2D(HGL_TEXTURE_2D, 0, 0, 0, 256, 256, HGL_RGBA_INTEGER, HGL_UNSIGNED_BYTE, ColorsBuf);
}

static void RT_RenderPass(const PassBuf& b)
{
 const uint16* p = b.data();
 const uint16* const e = p + b.size();
 // Every pass starts with an upload of the whole framebuffer; it's used to classify mismatches.
 const uint16* const init = (b.size() >= (9 + FBWords) && p[0] == OP_TARGET && p[4] == OP_UPLOAD && p[7] == FBW && p[8] == FBH) ? (p + 9) : nullptr;
 // A later piece of a pass(scale above 1), or an output copy request that came in the middle of one.
 const bool cont = RT_InPass && (p == e || p[0] != OP_TARGET);
 const int64 t_start = Time::MonoUS();
 bool first_upload = !cont;

 if(!cont)
 {
  RT_InPass = false;
  PassTBusy = 0;
  PassTUpload = 0;
  PassLines = 0;
  memset(PassCatPrims, 0, sizeof(PassCatPrims));
  InstBuf.clear();
  DumpInstBuf.clear();
  DumpPrimBuf.clear();
  TriBuf.clear();
  PassTriPrims = 0;
  memset(PassTriRejects, 0, sizeof(PassTriRejects));
 }

 while(p < e)
 {
  switch(*p++)
  {
   default:
	// Corrupt buffer; shouldn't happen.
	p = e;
	break;

   case OP_UPLOAD:
	RT_Flush();
	{
	const int64 t_up = Time::MonoUS();
	const uint16 up_cat = first_upload ? 0 : CAT_SWCOPY;
	const bool first_up = first_upload;

	first_upload = false;
	glActiveTexture(HGL_TEXTURE0 + TU_SCRATCH);
	glBindTexture(HGL_TEXTURE_2D, GLTex);
	{
	 const size_t count = (size_t)p[2] * p[3];

	 for(size_t i = 0; i < count; i++)
	 {
	  TexelBuf[(i << 2) + 0] = p[4 + i];
	  TexelBuf[(i << 2) + 1] = up_cat;	// Not drawn by the GPU.
	  TexelBuf[(i << 2) + 2] = 0xFFFF;
	  TexelBuf[(i << 2) + 3] = first_up ? 0 : FBEpoch[CurWhich];
	 }
	 if(Scale > 1)
	 {
	  // Into a texture of the original size, and enlarged from there by the GPU.
	  const int32 S = Scale;
	  const int32 ux = p[0], uy = p[1], uw = p[2], uh = p[3];

	  glBindTexture(HGL_TEXTURE_2D, GLUpTex);
	  glTexSubImage2D(HGL_TEXTURE_2D, 0, ux, uy, uw, uh, HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT, TexelBuf);
	  glBindTexture(HGL_TEXTURE_2D, GLTex);
	  glBindFramebuffer(HGL_READ_FRAMEBUFFER, GLUpFBO);
	  glBlitFramebuffer(ux, uy, ux + uw, uy + uh, ux * S, uy * S, (ux + uw) * S, (uy + uh) * S, HGL_COLOR_BUFFER_BIT, HGL_NEAREST);
	  glBindFramebuffer(HGL_READ_FRAMEBUFFER, GLFBO);
	 }
	 else
	  glTexSubImage2D(HGL_TEXTURE_2D, 0, p[0], p[1], p[2], p[3], HGL_RGBA_INTEGER, HGL_UNSIGNED_SHORT, TexelBuf);
	}
	PassTUpload += Time::MonoUS() - t_up;
	}
	p += 4 + (size_t)p[2] * p[3];
	break;

   case OP_TARGET:
	RT_SetTarget(p[0], p[2] || !p[1]);
	RT_InPass = true;
	p += 3;
	break;

   case OP_PRESENT:
	RT_Present(p[0], p[1] | ((uint32)p[2] << 16));
	p += 3;
	break;

   case OP_COLORS:
	RT_Flush();
	RT_SetColors(p);
	p += ColorStateWords;
	break;

   case OP_VRAM:
	RT_Flush();
	RT_ApplyVRAM(p);
	p += 4 + (size_t)(p[2] | ((uint32)p[3] << 16));
	break;

   case OP_PRIM:
	{
	 const uint16* vp = p + PR__COUNT;

	 RT_AddPrim(p, vp, e);
	 p = vp;
	}
	break;

   case OP_EOS_AT:	// Too late to matter to the primitive.
	p += 2;
	break;

   case OP_VRAM_AT:	// Whatever the primitive didn't get to(written after its last line, or it was clipped away).
	RT_Flush();
	RT_ApplyVRAM(p + 1);
	p += 5 + (size_t)(p[3] | ((uint32)p[4] << 16));
	break;

   case OP_DUMPREQ:
   case OP_END:
	RT_Flush();
	{
	 const int64 t_a = Time::MonoUS();

	 glFinish();
	 PassTFinish = Time::MonoUS() - t_a;
	 PassTDraw = PassTBusy + (t_a - t_start) - PassTUpload;
	}
	RT_InPass = false;
	if(Scale > 1)
	 RT_WideEnd(p + 2, p[0], p[1], p[-1] == OP_DUMPREQ);
	else
	 RT_Compare(p + 2, init, p[0], p[1]);
	p += 2 + FBWords;
	break;
  }
 }

 if(RT_InPass)
 {
  // More of the pass to come; get the GPU going on what there is(drivers may otherwise hold on to the commands).
  RT_Flush();
  glFlush();
  PassTBusy += Time::MonoUS() - t_start;
 }
 else
 {
  InstBuf.clear();
  TriBuf.clear();
 }
}

static int RThreadEntry(void* data)
{
 const bool ok = RT_InitGL();

 if(!ok)
  RT_KillGL();

 RTInitStatus.store(ok ? 1 : -1, std::memory_order_release);
 MThreading::Sem_Post(InitSem);

 if(!ok)
  return 0;
 //
 //
 for(;;)
 {
  PassBuf* buf = nullptr;
  bool exit_req;

  MThreading::Mutex_Lock(QMutex);
  if(QCount)
  {
   buf = QSlot[0];
   QCount--;
   for(unsigned i = 0; i < QCount; i++)
    QSlot[i] = QSlot[i + 1];
   QSlot[QCount] = nullptr;
  }
  exit_req = RTExit;
  MThreading::Mutex_Unlock(QMutex);

  if(buf)
   MThreading::Sem_Post(QSpaceSem);

  if(buf)
  {
   try
   {
    RT_RenderPass(*buf);
   }
   catch(...)
   {
    // Out of memory growing the instance buffer; just lose the pass.
    InstBuf.clear();
    TriBuf.clear();
   }
   RecycleBuf(buf);
  }
  else if(exit_req)
   break;
  else
   MThreading::Sem_Wait(QSem);
 }

 RT_KillGL();

 return 0;
}

//
//
//
void HWR_Init(const unsigned renderer, const unsigned scale, const bool fill_gaps, const bool triangles, const bool mesh_blend, const bool subpixel, const bool sprite_filter)
{
 HWR_Active = false;

 if(renderer != RENDERER_OPENGL)
  return;

 try
 {
  QCount = 0;
  FreeCount = 0;
  RTExit = false;
  memset(&Stats, 0, sizeof(Stats));
  memset(FallbackReasons, 0, sizeof(FallbackReasons));
  memset(CatDumps, 0, sizeof(CatDumps));
  PassesSkipped = 0;
  PassesSinceReport = 0;
  PassValid = false;
  Pending.valid = false;
  RTInitStatus.store(0, std::memory_order_release);

  DumpCount = 0;
  DumpDir.clear();
  if(const char* dd = getenv("MDFN_SS_VDP1_HWR_DUMP"))
   DumpDir = dd;

  ForceModes = 0;
  ForceModesCounter = 0;
  if(const char* fm = getenv("MDFN_SS_VDP1_HWR_FORCEMODES"))
   ForceModes = atoi(fm);

  Scale = std::min<unsigned>(8, std::max<unsigned>(1, scale));
  FillGaps = fill_gaps ? FILL_ALL : (subpixel ? FILL_UNDRAWN : FILL_NONE);

  Triangles = (Scale > 1) && triangles;
  MeshBlend = (Scale > 1) && mesh_blend;
  SpriteFilter = (Scale > 1) && sprite_filter;
  PresentRowWords = 352 * Scale + (MeshBlend ? 352 * Scale / 16 : 0);
  HWR_DumpRequest = 0;

  LastEndValid[0] = LastEndValid[1] = false;
  LastEndGen[0] = LastEndGen[1] = 0;
  NewEpoch[0] = NewEpoch[1] = true;
  LastDrawPtr = nullptr;
  LastPresent.valid = false;
  DispSeq = 0;
  PresentSeqCounter = 0;
  PresentBufSeq[0] = PresentBufSeq[1] = 0;
  PresentProgress.store(0, std::memory_order_release);
  PresentCount.store(0, std::memory_order_release);
  PresentUS.store(0, std::memory_order_release);
  PresentWaitUS.store(0, std::memory_order_release);
  PresentPassUS.store(0, std::memory_order_release);
  PresentSplitTiming = (getenv("MDFN_SS_PERF") != nullptr);

  if(!(GLCtx = MDFND_OSGL_Create(3, 3)))
   throw MDFN_Error(0, _("could not create an OpenGL 3.3 core profile context"));

  QMutex = MThreading::Mutex_Create();
  QSem = MThreading::Sem_Create();
  QSpaceSem = MThreading::Sem_Create();
  PresentSem = MThreading::Sem_Create();
  InitSem = MThreading::Sem_Create();
  RThread = MThreading::Thread_Create(RThreadEntry, NULL, "MDFN VDP1 HWR");

  while(!RTInitStatus.load(std::memory_order_acquire))
   MThreading::Sem_TimedWait(InitSem, 10);

  if(RTInitStatus.load(std::memory_order_acquire) < 0)
   throw MDFN_Error(0, "%s", RTInfo);

  MDFN_printf(_("VDP1 hardware renderer: OpenGL (%s)\n"), RTInfo);
  if(Scale > 1)
   MDFN_printf(_(" Drawing at %ux for display%s; no comparison against the software renderer is made.\n"), Scale, (FillGaps == FILL_ALL) ? _(", filling gaps") : "");
  else
   MDFN_printf(_(" Comparison against the software renderer only; displayed output is unaffected.\n"));
  if(ForceModes)
   MDFN_printf(_(" MDFN_SS_VDP1_HWR_FORCEMODES is set: drawing commands are being altered for testing; the game will not look right.\n"));

  HWR_Active = true;
 }
 catch(std::exception& e)
 {
  MDFN_Notify(MDFN_NOTICE_WARNING, _("VDP1 hardware renderer unavailable, using the software renderer: %s"), e.what());
  HWR_Kill();
 }
}

void HWR_Kill(void)
{
 const bool was_active = HWR_Active;

 HWR_Active = false;

 if(RThread)
 {
  MThreading::Mutex_Lock(QMutex);
  RTExit = true;
  MThreading::Mutex_Unlock(QMutex);
  MThreading::Sem_Post(QSem);

  MThreading::Thread_Wait(RThread, NULL);
  RThread = nullptr;
 }

 if(was_active)
  PrintStats();

 if(GLCtx)
 {
  MDFND_OSGL_Destroy(GLCtx);
  GLCtx = nullptr;
 }

 for(unsigned i = 0; i < QCount; i++)
  delete QSlot[i];
 QCount = 0;

 for(unsigned i = 0; i < FreeCount; i++)
  delete FreeList[i];
 FreeCount = 0;

 delete CurPass;
 CurPass = nullptr;

 if(InitSem)
 {
  MThreading::Sem_Destroy(InitSem);
  InitSem = nullptr;
 }

 if(QSem)
 {
  MThreading::Sem_Destroy(QSem);
  QSem = nullptr;
 }

 if(QSpaceSem)
 {
  MThreading::Sem_Destroy(QSpaceSem);
  QSpaceSem = nullptr;
 }

 if(PresentSem)
 {
  MThreading::Sem_Destroy(PresentSem);
  PresentSem = nullptr;
 }

 LastEndValid[0] = LastEndValid[1] = false;
 LastPresent.valid = false;
 DispSeq = 0;

 if(QMutex)
 {
  MThreading::Mutex_Destroy(QMutex);
  QMutex = nullptr;
 }

 PassValid = false;
 Pending.valid = false;
}

}

}
