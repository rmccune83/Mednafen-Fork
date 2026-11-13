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
// Milestone 1: proof of concept.
//
// The software renderer in vdp1*.cpp keeps running unmodified and remains the only thing the emulated system,
// VDP2, save states, and the display ever see.  This file taps the command stream at command boundaries, and
// replays it on a separate thread into a 512x256 16-bit integer OpenGL framebuffer:
//
//	* Non-textured polygons(command 0x4) in replace mode, flat or Gouraud-shaded, are rasterized by the GPU.
//
//	* Everything else is "drawn" by copying the bounding box of the command out of the software framebuffer
//	  after the software renderer has finished with it.
//
// At the end of each drawing pass the GPU framebuffer is read back and compared against the software
// framebuffer, and statistics are printed periodically.  Nothing is ever written back into the emulator.
//
// Known limitations of the proof of concept:
//
//	* Passes that are aborted mid-primitive, or during which the CPU wrote to the framebuffer, aren't compared.
//
//	* Quads are drawn as two triangles plus an outline, not swept line-by-line like the real thing, so some
//	  differences along edges(and with non-convex quads) are expected.
//

#include "ss.h"
#include <mednafen/mednafen.h>
#include <mednafen/MThreading.h>
#include <mednafen/FileStream.h>
#include "vdp1.h"
#include "vdp1_common.h"
#include "vdp1_hwr.h"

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

// Give up on capturing a pass if it gets absurdly large(runaway command table, etc.).
enum : size_t { PassWordsLimit = 48 * 1024 * 1024 };

enum : uint16
{
 // x, y, w, h, followed by w * h framebuffer words.
 OP_UPLOAD = 1,

 // PR__COUNT words; see the PR_* enum below.
 OP_POLYGON,

 // polygon count, fallback count, followed by FBWords framebuffer words to compare against.
 OP_END
};

enum
{
 PR_GOURAUD = 0,
 PR_COLOR,
 PR_X0, PR_Y0, PR_X1, PR_Y1, PR_X2, PR_Y2, PR_X3, PR_Y3,
 PR_G0, PR_G1, PR_G2, PR_G3,
 PR_SX, PR_SY, PR_SW, PR_SH,	// Scissor rectangle; SW == 0 means the polygon is entirely clipped.
 //
 PR__COUNT
};

typedef std::vector<uint16> PassBuf;

//
// Emulation thread state.
//
static PassBuf* CurPass = nullptr;
static bool PassValid = false;
static bool PassDirty = false;
static uint32 PassPolys, PassFallbacks;

static struct
{
 bool valid;
 bool gpu;
 uint16 rec[PR__COUNT];
} Pending;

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

static PassBuf* QSlot[2];
static unsigned QCount;
static PassBuf* FreeList[4];
static unsigned FreeCount;
static bool RTExit;

static struct
{
 uint64 passes;		// Passes compared.
 uint64 dropped;	// Passes dropped because the render thread was behind.
 uint64 polys;		// Polygons drawn by the GPU.
 uint64 fallbacks;	// Commands copied from the software framebuffer.
 uint64 pix_mismatch;	// Pixels that differ at all.
 uint64 pix_near;	// ...of which each color component is within +-1.
 uint64 pix_missing;	// ...of which the GPU pixel still has the value from the start of the pass(GPU drew nothing there).
 uint64 pix_extra;	// ...of which the software pixel still has the value from the start of the pass(GPU drew too much).
 uint64 pix_interior;	// ...of which all four neighbors are mismatched too(not a one-pixel-wide edge difference).
 uint32 worst_pass;	// Largest number of mismatched pixels in a single pass.
} Stats;

//
// Debugging aid: if the environment variable MDFN_SS_VDP1_HWR_DUMP names a directory, images of passes with mismatches
// are written there(only the render thread touches these after initialization).
//
static std::string DumpDir;
static unsigned DumpCount;
enum : unsigned { DumpLimit = 48 };

static std::atomic<int> RTInitStatus;
static char RTInfo[256];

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

static bool AppendUpload(const int32 x, const int32 y, const int32 w, const int32 h)
{
 PassBuf& b = *CurPass;
 const size_t o = b.size();

 if((o + 5 + (size_t)w * h) > PassWordsLimit)
 {
  PassValid = false;
  return false;
 }

 try
 {
  b.resize(o + 5 + (size_t)w * h);
 }
 catch(...)
 {
  PassValid = false;
  return false;
 }

 b[o + 0] = OP_UPLOAD;
 b[o + 1] = x;
 b[o + 2] = y;
 b[o + 3] = w;
 b[o + 4] = h;

 for(int32 yy = 0; yy < h; yy++)
  memcpy(&b[o + 5 + (size_t)yy * w], &FBDrawWhichPtr[((y + yy) << 9) + x], w * sizeof(uint16));

 return true;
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
 int32 xs[4], ys[4];
 unsigned n = 0;

 switch(cmd[0] & 0xF)
 {
  default:
	return false;

  case 0x0:	// Normal sprite
	{
	 const int32 w = ((cmd[0x5] >> 8) & 0x3F) << 3;
	 const int32 h = cmd[0x5] & 0xFF;

	 xs[0] = sign_x_to_s32(13, cmd[0x6]);
	 ys[0] = sign_x_to_s32(13, cmd[0x7]);
	 xs[1] = xs[0] + std::max<int32>(w, 1) - 1;
	 ys[1] = ys[0] + std::max<int32>(h, 1) - 1;
	 n = 2;
	}
	break;

  case 0x1:	// Scaled sprite
	{
	 const unsigned zp = (cmd[0] >> 8) & 0xF;
	 const int32 zp_x = sign_x_to_s32(13, cmd[0x6]);
	 const int32 zp_y = sign_x_to_s32(13, cmd[0x7]);
	 const int32 adw = abs(sign_x_to_s32(13, cmd[0x8]));
	 const int32 adh = abs(sign_x_to_s32(13, cmd[0x9]));

	 xs[0] = zp_x - adw;
	 xs[1] = zp_x + adw;
	 xs[2] = (zp & 0x3) ? zp_x : sign_x_to_s32(13, cmd[0xA]);

	 ys[0] = zp_y - adh;
	 ys[1] = zp_y + adh;
	 ys[2] = (zp >> 2) ? zp_y : sign_x_to_s32(13, cmd[0xB]);
	 n = 3;
	}
	break;

  case 0x2:	// Distorted sprite
  case 0x3:
  case 0x4:	// Polygon
  case 0x5:	// Polyline
  case 0x7:
	for(unsigned i = 0; i < 4; i++)
	{
	 xs[i] = sign_x_to_s32(13, cmd[0x6 + (i << 1)]);
	 ys[i] = sign_x_to_s32(13, cmd[0x7 + (i << 1)]);
	}
	n = 4;
	break;

  case 0x6:	// Line
	for(unsigned i = 0; i < 2; i++)
	{
	 xs[i] = sign_x_to_s32(13, cmd[0x6 + (i << 1)]);
	 ys[i] = sign_x_to_s32(13, cmd[0x7 + (i << 1)]);
	}
	n = 2;
	break;
 }

 int32 x0 = 0x7FFFFFFF, y0 = 0x7FFFFFFF, x1 = -0x7FFFFFFF, y1 = -0x7FFFFFFF;

 for(unsigned i = 0; i < n; i++)
 {
  const int32 x = xs[i] + LocalX;
  const int32 y = ys[i] + LocalY;

  // The software renderer's coordinates wrap; don't try to reason about it, just let the caller use something bigger.
  if(x < -1024 || x > 1023 || y < -1024 || y > 1023)
   return false;

  x0 = std::min<int32>(x0, x);
  y0 = std::min<int32>(y0, y);
  x1 = std::max<int32>(x1, x);
  y1 = std::max<int32>(y1, y);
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
// Decides if a polygon command is something the GPU path handles, and if so, latches everything needed to draw it.
//
static void SetupPolygon(const uint16* cmd)
{
 const uint16 mode = cmd[0x2];

 if(mode & 0x8000)		// MSB on
  return;

 if((mode & 0x7) != 0x0 && (mode & 0x7) != 0x4)	// Only replace, and replace with Gouraud.
  return;

 if(mode & 0x100)		// Mesh
  return;

 if((mode & 0x600) == 0x600)	// User clip, outside mode
  return;

 if(!FBModeSupported())
  return;
 //
 //
 int32 cx0 = 0;
 int32 cy0 = 0;
 int32 cx1 = SysClipX & 0x3FF;
 int32 cy1 = SysClipY & 0x3FF;

 if(cx1 >= FBW || cy1 >= FBH)
  return;

 if(mode & 0x400)	// User clip, inside mode
 {
  cx0 = std::max<int32>(cx0, UserClipX0 & 0x3FF);
  cy0 = std::max<int32>(cy0, UserClipY0 & 0x3FF);
  cx1 = std::min<int32>(cx1, UserClipX1 & 0x3FF);
  cy1 = std::min<int32>(cy1, UserClipY1 & 0x3FF);
 }
 //
 // Whether a non-textured primitive is drawn at all depends on a dummy texel fetch; replicate what RESUME_Polygon() does,
 // taking care to not disturb the end code counter(which is save-stated).
 //
 if(((mode >> 3) & 0x7) < 0x6)
 {
  const int32 ec_save = LineData.ec_count;
  const bool opaque = ((int32)TexFetchTab[(mode >> 3) & 0x1F](0xFFFFFFFF) >= 0);
  LineData.ec_count = ec_save;

  if(!opaque)
   return;
 }
 //
 //
 uint16* const r = Pending.rec;

 for(unsigned i = 0; i < 4; i++)
 {
  const int32 x = sign_x_to_s32(13, cmd[0x6 + (i << 1)]) + LocalX;
  const int32 y = sign_x_to_s32(13, cmd[0x7 + (i << 1)]) + LocalY;

  if(x < -1024 || x > 1023 || y < -1024 || y > 1023)
   return;

  r[PR_X0 + (i << 1)] = (uint16)(int16)x;
  r[PR_Y0 + (i << 1)] = (uint16)(int16)y;
 }

 r[PR_GOURAUD] = (bool)(mode & 0x4);
 r[PR_COLOR] = cmd[0x3];

 {
  const uint16* gtb = &VRAM[cmd[0xE] << 2];

  for(unsigned i = 0; i < 4; i++)
   r[PR_G0 + i] = (mode & 0x4) ? (gtb[i] & 0x7FFF) : 0;
 }

 if(cx0 <= cx1 && cy0 <= cy1)
 {
  r[PR_SX] = cx0;
  r[PR_SY] = cy0;
  r[PR_SW] = cx1 + 1 - cx0;
  r[PR_SH] = cy1 + 1 - cy0;
 }
 else
  r[PR_SX] = r[PR_SY] = r[PR_SW] = r[PR_SH] = 0;

 Pending.gpu = true;
}

static void PrintStats(void)
{
 decltype(Stats) s;

 MThreading::Mutex_Lock(QMutex);
 s = Stats;
 MThreading::Mutex_Unlock(QMutex);

 const double total_pix = (double)s.passes * FBWords;

 MDFN_printf("[VDP1-HWR] passes compared=%llu skipped=%u dropped=%llu, GPU polygons=%llu, software copies=%llu, mismatched pixels=%llu (%.5f%%; %llu within +-1; %llu GPU missing, %llu GPU extra, %llu interior; worst pass=%u)\n",
	(unsigned long long)s.passes, (unsigned)PassesSkipped, (unsigned long long)s.dropped,
	(unsigned long long)s.polys, (unsigned long long)s.fallbacks,
	(unsigned long long)s.pix_mismatch, (total_pix > 0) ? (100.0 * s.pix_mismatch / total_pix) : 0.0,
	(unsigned long long)s.pix_near, (unsigned long long)s.pix_missing, (unsigned long long)s.pix_extra,
	(unsigned long long)s.pix_interior, (unsigned)s.worst_pass);
}

void HWR_Invalidate(void)
{
 PassValid = false;
 Pending.valid = false;
}

void HWR_PassBegin(void)
{
 PassValid = false;
 PassDirty = false;
 PassPolys = 0;
 PassFallbacks = 0;
 Pending.valid = false;

 if(!CurPass)
 {
  if(!(CurPass = GetBuf()))
   return;
 }

 CurPass->clear();
 PassValid = true;
 //
 // Start out with the GPU framebuffer identical to the software one, so that erases, CPU writes between passes,
 // save state loads, etc. don't need to be tracked separately.
 //
 AppendUpload(0, 0, FBW, FBH);
}

void HWR_CmdBegin(const uint16* cmd_data)
{
 if(!PassValid)
  return;

 Pending.valid = true;
 Pending.gpu = false;

 if((cmd_data[0] & 0xF) == 0x4)
  SetupPolygon(cmd_data);
}

void HWR_CmdEnd(const uint16* cmd_data)
{
 if(!PassValid)
  return;

 if(Pending.valid && Pending.gpu && FBModeSupported())
 {
  if(Pending.rec[PR_SW])
  {
   PassBuf& b = *CurPass;

   if((b.size() + 1 + PR__COUNT) > PassWordsLimit)
    PassValid = false;
   else
   {
    try
    {
     b.push_back(OP_POLYGON);
     b.insert(b.end(), Pending.rec, Pending.rec + PR__COUNT);
    }
    catch(...)
    {
     PassValid = false;
    }
   }
  }
  PassPolys++;
 }
 else
 {
  AppendFallback(cmd_data);
  PassFallbacks++;
 }

 Pending.valid = false;
}

void HWR_FBWrite(void)
{
 PassDirty = true;
}

void HWR_PassEnd(const bool aborted)
{
 if(!PassValid)
  return;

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
 b[o + 1] = std::min<uint32>(0xFFFF, PassPolys);
 b[o + 2] = std::min<uint32>(0xFFFF, PassFallbacks);
 memcpy(&b[o + 3], FBDrawWhichPtr, FBWords * sizeof(uint16));
 //
 //
 bool queued = false;

 MThreading::Mutex_Lock(QMutex);
 if(QCount < (sizeof(QSlot) / sizeof(QSlot[0])))
 {
  QSlot[QCount++] = CurPass;
  queued = true;
 }
 else
  Stats.dropped++;
 MThreading::Mutex_Unlock(QMutex);

 if(queued)
 {
  CurPass = nullptr;
  MThreading::Sem_Post(QSem);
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
 X(const uint8*, GetString, (uint32))	\
 X(void, Viewport, (int32, int32, int32, int32))	\
 X(void, Scissor, (int32, int32, int32, int32))	\
 X(void, Enable, (uint32))	\
 X(void, Disable, (uint32))	\
 X(void, PixelStorei, (uint32, int32))	\
 X(void, ReadPixels, (int32, int32, int32, int32, uint32, uint32, void*))	\
 X(void, GenTextures, (int32, uint32*))	\
 X(void, BindTexture, (uint32, uint32))	\
 X(void, DeleteTextures, (int32, const uint32*))	\
 X(void, TexImage2D, (uint32, int32, int32, int32, int32, int32, uint32, uint32, const void*))	\
 X(void, TexSubImage2D, (uint32, int32, int32, int32, int32, int32, uint32, uint32, const void*))	\
 X(void, TexParameteri, (uint32, uint32, int32))	\
 X(void, GenFramebuffers, (int32, uint32*))	\
 X(void, BindFramebuffer, (uint32, uint32))	\
 X(void, DeleteFramebuffers, (int32, const uint32*))	\
 X(void, FramebufferTexture2D, (uint32, uint32, uint32, uint32, int32))	\
 X(uint32, CheckFramebufferStatus, (uint32))	\
 X(uint32, CreateShader, (uint32))	\
 X(void, ShaderSource, (uint32, int32, const char* const*, const int32*))	\
 X(void, CompileShader, (uint32))	\
 X(void, GetShaderiv, (uint32, uint32, int32*))	\
 X(void, GetShaderInfoLog, (uint32, int32, int32*, char*))	\
 X(void, DeleteShader, (uint32))	\
 X(uint32, CreateProgram, (void))	\
 X(void, AttachShader, (uint32, uint32))	\
 X(void, BindAttribLocation, (uint32, uint32, const char*))	\
 X(void, LinkProgram, (uint32))	\
 X(void, GetProgramiv, (uint32, uint32, int32*))	\
 X(void, GetProgramInfoLog, (uint32, int32, int32*, char*))	\
 X(void, UseProgram, (uint32))	\
 X(void, DeleteProgram, (uint32))	\
 X(void, GenVertexArrays, (int32, uint32*))	\
 X(void, BindVertexArray, (uint32))	\
 X(void, DeleteVertexArrays, (int32, const uint32*))	\
 X(void, GenBuffers, (int32, uint32*))	\
 X(void, BindBuffer, (uint32, uint32))	\
 X(void, DeleteBuffers, (int32, const uint32*))	\
 X(void, BufferData, (uint32, ptrdiff_t, const void*, uint32))	\
 X(void, EnableVertexAttribArray, (uint32))	\
 X(void, VertexAttribPointer, (uint32, int32, uint32, uint8, int32, const void*))	\
 X(void, DrawArrays, (uint32, int32, int32))

#define HWR_GLDECL(ret, name, args) static ret (HWR_GLAPI *gl##name) args = nullptr;
HWR_GLFUNCS(HWR_GLDECL)
#undef HWR_GLDECL

enum : uint32
{
 HGL_LINES = 0x0001,
 HGL_TRIANGLES = 0x0004,
 HGL_DITHER = 0x0BD0,
 HGL_BLEND = 0x0BE2,
 HGL_SCISSOR_TEST = 0x0C11,
 HGL_UNPACK_ALIGNMENT = 0x0CF5,
 HGL_PACK_ALIGNMENT = 0x0D05,
 HGL_TEXTURE_2D = 0x0DE1,
 HGL_UNSIGNED_SHORT = 0x1403,
 HGL_FLOAT = 0x1406,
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
 HGL_ARRAY_BUFFER = 0x8892,
 HGL_STREAM_DRAW = 0x88E0,
 HGL_FRAGMENT_SHADER = 0x8B30,
 HGL_VERTEX_SHADER = 0x8B31,
 HGL_COMPILE_STATUS = 0x8B81,
 HGL_LINK_STATUS = 0x8B82,
 HGL_FRAMEBUFFER_COMPLETE = 0x8CD5,
 HGL_COLOR_ATTACHMENT0 = 0x8CE0,
 HGL_FRAMEBUFFER = 0x8D40,
 HGL_RED_INTEGER = 0x8D94
};

static const char* const VertexShaderSrc =
"#version 330 core\n"
"in vec2 aPos;\n"
"in vec4 aA;\n"
"in vec4 aB;\n"
"in vec4 aG;\n"
"in vec2 aC;\n"
"flat out vec4 vA;\n"
"flat out vec4 vB;\n"
"flat out vec4 vG;\n"
"flat out vec2 vC;\n"
"void main()\n"
"{\n"
" vA = aA;\n"
" vB = aB;\n"
" vG = aG;\n"
" vC = aC;\n"
" gl_Position = vec4(aPos.x / 256.0 - 1.0, aPos.y / 128.0 - 1.0, 0.0, 1.0);\n"
"}\n";

//
// vA: vertex 0 and 1 positions, vB: vertex 2 and 3 positions, vG: Gouraud table words, vC: (color, Gouraud enable)
//
// Gouraud shading on the VDP1 is interpolated along the two edges 0->3 and 1->2, and then along the line between them,
// which is bilinear interpolation over the quad; so recover the quad-space coordinates of the pixel being shaded with an
// inverse bilinear mapping instead of relying on per-triangle interpolation.
//
static const char* const FragmentShaderSrc =
"#version 330 core\n"
"flat in vec4 vA;\n"
"flat in vec4 vB;\n"
"flat in vec4 vG;\n"
"flat in vec2 vC;\n"
"out uint oPix;\n"
"float cr(vec2 a, vec2 b) { return a.x * b.y - a.y * b.x; }\n"
"vec2 invbil(vec2 p, vec2 a, vec2 b, vec2 c, vec2 d)\n"
"{\n"
" vec2 e = b - a;\n"
" vec2 f = d - a;\n"
" vec2 g = a - b + c - d;\n"
" vec2 h = p - a;\n"
" float k2 = cr(g, f);\n"
" float k1 = cr(e, f) + cr(h, g);\n"
" float k0 = cr(h, e);\n"
" float u = 0.0;\n"
" float v = 0.0;\n"
" if(abs(k2) < 0.001)\n"
" {\n"
"  if(abs(k1) > 0.000001)\n"
"   v = -k0 / k1;\n"
" }\n"
" else\n"
" {\n"
"  float w = sqrt(max(k1 * k1 - 4.0 * k0 * k2, 0.0));\n"
"  float v1 = (-k1 - w) / (2.0 * k2);\n"
"  float v2 = (-k1 + w) / (2.0 * k2);\n"
"  v = (v1 >= -0.01 && v1 <= 1.01) ? v1 : v2;\n"
" }\n"
" vec2 den = e + g * v;\n"
" vec2 num = h - f * v;\n"
" if(abs(den.x) > abs(den.y))\n"
"  u = num.x / den.x;\n"
" else if(abs(den.y) > 0.000001)\n"
"  u = num.y / den.y;\n"
" return clamp(vec2(u, v), 0.0, 1.0);\n"
"}\n"
"vec3 unp(float w)\n"
"{\n"
" int i = int(w + 0.5);\n"
" return vec3(float(i & 31), float((i >> 5) & 31), float((i >> 10) & 31));\n"
"}\n"
"void main()\n"
"{\n"
" int pix = int(vC.x + 0.5);\n"
" if(vC.y > 0.5)\n"
" {\n"
"  vec2 uv = invbil(gl_FragCoord.xy - vec2(0.5), vA.xy, vA.zw, vB.xy, vB.zw);\n"
"  vec3 g = mix(mix(unp(vG.x), unp(vG.y), uv.x), mix(unp(vG.w), unp(vG.z), uv.x), uv.y);\n"
"  ivec3 gi = ivec3(floor(g + vec3(0.5)));\n"
"  ivec3 c = ivec3(pix & 31, (pix >> 5) & 31, (pix >> 10) & 31);\n"
"  c = clamp(c + gi - ivec3(16), ivec3(0), ivec3(31));\n"
"  pix = (pix & 0x8000) | c.x | (c.y << 5) | (c.z << 10);\n"
" }\n"
" oPix = uint(pix);\n"
"}\n";

enum : unsigned { VertsPerPoly = 6 + 8 };
enum : unsigned { FloatsPerVert = 16 };

static uint32 GLTex, GLFBO, GLProg, GLVAO, GLVBO;
static std::vector<float> VertBuf;
static std::vector<uint16> ScissorBuf;	// 4 entries per polygon in VertBuf
static uint16 ReadbackBuf[FBWords];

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
 // Framebuffer: raw VDP1 framebuffer words, not colors.
 //
 glGenTextures(1, &GLTex);
 glBindTexture(HGL_TEXTURE_2D, GLTex);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAX_LEVEL, 0);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, HGL_CLAMP_TO_EDGE);
 glTexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, HGL_CLAMP_TO_EDGE);
 glTexImage2D(HGL_TEXTURE_2D, 0, HGL_R16UI, FBW, FBH, 0, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, nullptr);

 glGenFramebuffers(1, &GLFBO);
 glBindFramebuffer(HGL_FRAMEBUFFER, GLFBO);
 glFramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, GLTex, 0);

 if(glCheckFramebufferStatus(HGL_FRAMEBUFFER) != HGL_FRAMEBUFFER_COMPLETE)
 {
  trio_snprintf(RTInfo, sizeof(RTInfo), "framebuffer object is incomplete");
  return false;
 }

 // Row 0 of the texture is line 0 of the VDP1 framebuffer; there's no vertical flip anywhere.
 glViewport(0, 0, FBW, FBH);
 //
 // Shaders
 //
 {
  const uint32 vs = CompileShader(HGL_VERTEX_SHADER, VertexShaderSrc);

  if(!vs)
   return false;

  const uint32 fs = CompileShader(HGL_FRAGMENT_SHADER, FragmentShaderSrc);

  if(!fs)
  {
   glDeleteShader(vs);
   return false;
  }

  int32 status = 0;

  GLProg = glCreateProgram();
  glAttachShader(GLProg, vs);
  glAttachShader(GLProg, fs);
  glBindAttribLocation(GLProg, 0, "aPos");
  glBindAttribLocation(GLProg, 1, "aA");
  glBindAttribLocation(GLProg, 2, "aB");
  glBindAttribLocation(GLProg, 3, "aG");
  glBindAttribLocation(GLProg, 4, "aC");
  glLinkProgram(GLProg);
  glGetProgramiv(GLProg, HGL_LINK_STATUS, &status);
  glDeleteShader(vs);
  glDeleteShader(fs);

  if(!status)
  {
   int32 len = 0;

   glGetProgramInfoLog(GLProg, sizeof(RTInfo) - 1, &len, RTInfo);
   RTInfo[std::min<size_t>(sizeof(RTInfo) - 1, std::max<int32>(0, len))] = 0;
   return false;
  }

  glUseProgram(GLProg);
 }
 //
 // Vertex state
 //
 {
  const int32 stride = FloatsPerVert * sizeof(float);

  glGenVertexArrays(1, &GLVAO);
  glBindVertexArray(GLVAO);
  glGenBuffers(1, &GLVBO);
  glBindBuffer(HGL_ARRAY_BUFFER, GLVBO);

  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, HGL_FLOAT, 0, stride, (const void*)(0 * sizeof(float)));
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 4, HGL_FLOAT, 0, stride, (const void*)(2 * sizeof(float)));
  glEnableVertexAttribArray(2);
  glVertexAttribPointer(2, 4, HGL_FLOAT, 0, stride, (const void*)(6 * sizeof(float)));
  glEnableVertexAttribArray(3);
  glVertexAttribPointer(3, 4, HGL_FLOAT, 0, stride, (const void*)(10 * sizeof(float)));
  glEnableVertexAttribArray(4);
  glVertexAttribPointer(4, 2, HGL_FLOAT, 0, stride, (const void*)(14 * sizeof(float)));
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
 if(glDeleteProgram && GLProg)
  glDeleteProgram(GLProg);

 if(glDeleteBuffers && GLVBO)
  glDeleteBuffers(1, &GLVBO);

 if(glDeleteVertexArrays && GLVAO)
  glDeleteVertexArrays(1, &GLVAO);

 if(glDeleteFramebuffers && GLFBO)
  glDeleteFramebuffers(1, &GLFBO);

 if(glDeleteTextures && GLTex)
  glDeleteTextures(1, &GLTex);

 GLProg = GLVBO = GLVAO = GLFBO = GLTex = 0;

 MDFND_OSGL_MakeCurrent(GLCtx, false);
}

static void RT_AddPoly(const uint16* r)
{
 float pos[4][2];
 float common[14];

 for(unsigned i = 0; i < 4; i++)
 {
  pos[i][0] = (int16)r[PR_X0 + (i << 1)];
  pos[i][1] = (int16)r[PR_Y0 + (i << 1)];
 }

 for(unsigned i = 0; i < 4; i++)
 {
  common[0 + (i << 1)] = pos[i][0];
  common[1 + (i << 1)] = pos[i][1];
  common[8 + i] = r[PR_G0 + i];
 }
 common[12] = r[PR_COLOR];
 common[13] = r[PR_GOURAUD];
 //
 // Two triangles for the interior, and then the outline as lines, since the VDP1 draws all pixels along
 // a primitive's edges.
 //
 static const uint8 order[VertsPerPoly] = { 0, 1, 2,  0, 2, 3,   0, 1,  1, 2,  2, 3,  3, 0 };
 const size_t o = VertBuf.size();

 VertBuf.resize(o + VertsPerPoly * FloatsPerVert);

 for(unsigned i = 0; i < VertsPerPoly; i++)
 {
  float* const d = &VertBuf[o + i * FloatsPerVert];

  // Pixel centers.
  d[0] = pos[order[i]][0] + 0.5f;
  d[1] = pos[order[i]][1] + 0.5f;
  memcpy(d + 2, common, sizeof(common));
 }

 ScissorBuf.insert(ScissorBuf.end(), r + PR_SX, r + PR_SX + 4);
}

static void RT_Flush(void)
{
 const size_t count = ScissorBuf.size() / 4;

 if(!count)
  return;

 glBufferData(HGL_ARRAY_BUFFER, VertBuf.size() * sizeof(float), VertBuf.data(), HGL_STREAM_DRAW);
 glEnable(HGL_SCISSOR_TEST);

 // Draw order must be preserved between polygons, so no batching of the triangles separately from the lines.
 for(size_t i = 0; i < count; i++)
 {
  const uint16* const s = &ScissorBuf[i * 4];

  glScissor(s[0], s[1], s[2], s[3]);
  glDrawArrays(HGL_TRIANGLES, i * VertsPerPoly, 6);
  glDrawArrays(HGL_LINES, i * VertsPerPoly + 6, 8);
 }

 glDisable(HGL_SCISSOR_TEST);

 VertBuf.clear();
 ScissorBuf.clear();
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
static void RT_Dump(const uint16* ref, const uint16* init, const uint64 pass, const unsigned polys, const uint32 mismatch)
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

  trio_snprintf(fn, sizeof(fn), "/hwr-%08llu-p%u-m%u.ppm", (unsigned long long)pass, polys, (unsigned)mismatch);
  trio_snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n", (int)FBW, (int)FBH * 3);

  FileStream fp(DumpDir + fn, FileStream::MODE_WRITE);

  fp.write(hdr, strlen(hdr));
  fp.write(img, sizeof(img));
  fp.close();
 }
 catch(...)
 {
  // Debugging aid only; stop trying.
  DumpCount = DumpLimit;
 }
}

static void RT_Compare(const uint16* ref, const uint16* init, const unsigned polys, const unsigned fallbacks)
{
 uint32 mismatch = 0;
 uint32 close_count = 0;
 uint32 missing = 0;
 uint32 extra = 0;
 uint32 interior = 0;

 glReadPixels(0, 0, FBW, FBH, HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, ReadbackBuf);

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
 Stats.polys += polys;
 Stats.fallbacks += fallbacks;
 Stats.pix_mismatch += mismatch;
 Stats.pix_near += close_count;
 Stats.pix_missing += missing;
 Stats.pix_extra += extra;
 Stats.pix_interior += interior;
 new_worst = (mismatch > Stats.worst_pass);
 Stats.worst_pass = std::max<uint32>(Stats.worst_pass, mismatch);
 MThreading::Mutex_Unlock(QMutex);

 // Every new worst pass, and a sample of the others.
 if(MDFN_UNLIKELY(!DumpDir.empty()) && mismatch && DumpCount < DumpLimit && (new_worst || !(pass % 500)))
 {
  DumpCount++;
  RT_Dump(ref, init, pass, polys, mismatch);
 }
}

static void RT_RenderPass(const PassBuf& b)
{
 const uint16* p = b.data();
 const uint16* const e = p + b.size();
 // Every pass starts with an upload of the whole framebuffer; it's used to classify mismatches.
 const uint16* const init = (b.size() >= (5 + FBWords) && p[0] == OP_UPLOAD && p[3] == FBW && p[4] == FBH) ? (p + 5) : nullptr;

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
	glTexSubImage2D(HGL_TEXTURE_2D, 0, p[0], p[1], p[2], p[3], HGL_RED_INTEGER, HGL_UNSIGNED_SHORT, p + 4);
	p += 4 + (size_t)p[2] * p[3];
	break;

   case OP_POLYGON:
	RT_AddPoly(p);
	p += PR__COUNT;
	break;

   case OP_END:
	RT_Flush();
	RT_Compare(p + 2, init, p[0], p[1]);
	p += 2 + FBWords;
	break;
  }
 }

 VertBuf.clear();
 ScissorBuf.clear();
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
   QSlot[0] = QSlot[1];
   QSlot[1] = nullptr;
   QCount--;
  }
  exit_req = RTExit;
  MThreading::Mutex_Unlock(QMutex);

  if(buf)
  {
   try
   {
    RT_RenderPass(*buf);
   }
   catch(...)
   {
    // Out of memory growing the vertex buffer; just lose the pass.
    VertBuf.clear();
    ScissorBuf.clear();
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
void HWR_Init(const unsigned renderer)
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
  PassesSkipped = 0;
  PassesSinceReport = 0;
  PassValid = false;
  Pending.valid = false;
  RTInitStatus.store(0, std::memory_order_release);

  DumpCount = 0;
  DumpDir.clear();
  if(const char* dd = getenv("MDFN_SS_VDP1_HWR_DUMP"))
   DumpDir = dd;

  if(!(GLCtx = MDFND_OSGL_Create(3, 3)))
   throw MDFN_Error(0, _("could not create an OpenGL 3.3 core profile context"));

  QMutex = MThreading::Mutex_Create();
  QSem = MThreading::Sem_Create();
  InitSem = MThreading::Sem_Create();
  RThread = MThreading::Thread_Create(RThreadEntry, NULL, "MDFN VDP1 HWR");

  while(!RTInitStatus.load(std::memory_order_acquire))
   MThreading::Sem_TimedWait(InitSem, 10);

  if(RTInitStatus.load(std::memory_order_acquire) < 0)
   throw MDFN_Error(0, "%s", RTInfo);

  MDFN_printf(_("VDP1 hardware renderer: OpenGL (%s)\n"), RTInfo);
  MDFN_printf(_(" Proof of concept: comparison against the software renderer only; displayed output is unaffected.\n"));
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
