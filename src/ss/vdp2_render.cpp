/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* vdp2_render.cpp - VDP2 Rendering
**  Copyright (C) 2016-2019 Mednafen Team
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

// TODO: 31KHz monitor mode.
// When implementing GetRegister(), remember RPRCTL and window x start and end registers can
//  change outside of direct register writes
// Ignore T4-T7 in hires and 31KHz monitor mode.

#include "ss.h"
#include <mednafen/mednafen.h>
#include <mednafen/Time.h>
#include <mednafen/MThreading.h>
#include "vdp2_common.h"
#include "vdp2_render.h"
#include "vdp1_hwr.h"

#include <atomic>
#include <type_traits>
#include <stddef.h>

#ifdef __SSE2__
 #include <emmintrin.h>
#endif

namespace MDFN_IEN_SS
{

//uint8 vdp2rend_prepad_bss

static EmulateSpecStruct* espec = NULL;
static bool PAL;
static bool CorrectAspect;
static bool ShowHOverscan;
static bool DoHBlend;
//
// More than 1 when the VDP1 hardware renderer's enlarged output is to be displayed: each line becomes OutScale rows of
// OutScale times as many pixels.  Everything that follows from it is skipped when it's 1.
//
static unsigned OutScale = 1;
enum : unsigned { OutScaleMax = 8 };
static bool RotHires;		// "ss.vdp2.rotation_hires"; only with OutScale > 1.
static bool OutScaleSplit;	// Debugging aid(environment variable MDFN_SS_VDP2_SPLIT): left half of each line from the software renderer.
static bool PerfReport;		// MDFN_SS_PERF: frame rate and waiting times every 600 frames.
static int64 PerfEndWaitUS;
static int LineVisFirst, LineVisLast;
static uint32 NextOutLine;
static bool Clock28M;
static unsigned VisibleLines;
static VDP2Rend_LIB LIB[256];
static INLINE int64 PerfTime(void)
{
 return MDFN_UNLIKELY(PerfReport) ? Time::MonoUS() : 0;
}

static const uint16 DummyTileNT[8 * 8 * 4 / sizeof(uint16)] = { 0 };

// Which of 16 words are different, by bit.
static INLINE uint32 WideDiff16(const uint16* const a, const uint16* const b)
{
#ifdef __SSE2__
 const __m128i d0 = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(a + 0)), _mm_loadu_si128((const __m128i*)(b + 0)));
 const __m128i d1 = _mm_cmpeq_epi16(_mm_loadu_si128((const __m128i*)(a + 8)), _mm_loadu_si128((const __m128i*)(b + 8)));

 return _mm_movemask_epi8(_mm_packs_epi16(d0, d1)) ^ 0xFFFF;
#else
 uint32 ret = 0;

 for(unsigned i = 0; i < 16; i += 4)
 {
  uint64 a4, b4;

  memcpy(&a4, a + i, sizeof(a4));
  memcpy(&b4, b + i, sizeof(b4));

  if(MDFN_UNLIKELY(a4 != b4))
  {
   for(unsigned s = 0; s < 4; s++)
    ret |= (uint32)(a[i + s] != b[i + s]) << (i + s);
  }
 }

 return ret;
#endif
}

#ifdef __SSE2__
// From 64 bits compared as two halves for each of 4 64-bit values, to a bit for each value whose halves are both the same.
static INLINE uint32 WideMaskBits(const __m128i c0, const __m128i c1)
{
 const __m128 f0 = _mm_castsi128_ps(c0);
 const __m128 f1 = _mm_castsi128_ps(c1);

 return _mm_movemask_ps(_mm_and_ps(_mm_shuffle_ps(f0, f1, 0x88), _mm_shuffle_ps(f0, f1, 0xDD)));
}
#endif

// Which of the first count(up to 8) values are the same, by bit; higher bits are undefined.  a[count] must exist, if count is odd.
template<unsigned count>
static INLINE uint32 WideEqual(const uint64* const a, const uint64* const b)
{
#ifdef __SSE2__
 const auto cmp = [a, b](const unsigned n) { return _mm_cmpeq_epi32(_mm_loadu_si128((const __m128i*)&a[(n < count) ? n : 0]), _mm_loadu_si128((const __m128i*)&b[(n < count) ? n : 0])); };
 uint32 ret = WideMaskBits(cmp(0), cmp(2));

 if(count > 4)
  ret |= WideMaskBits(cmp(4), cmp(6)) << 4;

 return ret;
#else
 uint32 ret = 0;

 for(unsigned n = 0; n < count; n++)
  ret |= (uint32)(a[n] == b[n]) << n;

 return ret;
#endif
}

// Likewise, with one value to compare with, after masking.
template<unsigned count>
static INLINE uint32 WideEqual(const uint64* const a, const uint64 mask, const uint64 b)
{
#ifdef __SSE2__
 const __m128i m = _mm_set1_epi64x(mask);
 const __m128i r = _mm_set1_epi64x(b);
 const auto cmp = [a, m, r](const unsigned n) { return _mm_cmpeq_epi32(_mm_and_si128(_mm_loadu_si128((const __m128i*)&a[(n < count) ? n : 0]), m), r); };
 uint32 ret = WideMaskBits(cmp(0), cmp(2));

 if(count > 4)
  ret |= WideMaskBits(cmp(4), cmp(6)) << 4;

 return ret;
#else
 uint32 ret = 0;

 for(unsigned n = 0; n < count; n++)
  ret |= (uint32)((a[n] & mask) == b) << n;

 return ret;
#endif
}

// Stores v at those of the first count(up to 8) places whose bits are set.
template<unsigned count>
static INLINE void WideFill(uint32* const p, const uint32 bits, const uint32 v)
{
#ifdef __SSE2__
 if(count > 3)
 {
  const __m128i vv = _mm_set1_epi32(v);
  const __m128i b = _mm_set1_epi32(bits);

  for(unsigned n = 0; n + 4 <= count; n += 4)
  {
   const __m128i sel = n ? _mm_set_epi32(0x80, 0x40, 0x20, 0x10) : _mm_set_epi32(0x8, 0x4, 0x2, 0x1);
   const __m128i m = _mm_cmpeq_epi32(_mm_and_si128(b, sel), sel);
   const __m128i old = _mm_loadu_si128((const __m128i*)&p[n]);

   _mm_storeu_si128((__m128i*)&p[n], _mm_or_si128(_mm_and_si128(m, vv), _mm_andnot_si128(m, old)));
  }
 }

 for(unsigned n = count & ~3; n < count; n++)
#else
 for(unsigned n = 0; n < count; n++)
#endif
  p[n] = ((bits >> n) & 1) ? v : p[n];
}

//
// Everything a line is drawn from, and the code that draws it.  Each rendering thread has one of these to itself, with its own copy
// of the VDP2's memory and registers; see RThreadEntry().
//
struct LineRenderer
{

int64 WideT[8];	// Microseconds: all of DrawLine(), waiting for the enlarged sprite rows, widening, sprite + window, mixing, comparing, sprite data, rotation layer.
uint64 WideLines[2];	// Lines drawn, lines drawn with enlarged sprite rows.
uint64 WidePix[2];	// Output pixels in rows with enlarged sprite data, and of those, how many had to be mixed.
uint32 ScaleTmp[704 + 64];	// A line at its original size, on its way to being enlarged.

uint16 VRAM[262144];
uint16 CRAM[2048];

uint8 HRes, VRes;
bool BorderMode;
uint8 InterlaceMode;
enum { IM_NONE, IM_ILLEGAL, IM_SINGLE, IM_DOUBLE };

bool CRKTE;
uint8 CRAM_Mode;
enum
{
 CRAM_MODE_RGB555_1024	= 0,
 CRAM_MODE_RGB555_2048	= 1,
 CRAM_MODE_RGB888_1024	= 2,
 CRAM_MODE_ILLEGAL	= 3
};
uint8 VRAM_Mode;
uint8 RDBS_Mode;

uint8 VCPRegs[4][8];

uint32 UserLayerEnableMask;
//
//
//
uint16 BGON;
uint16 MZCTL;
uint8 MosaicVCount;

uint8 SFSEL;
uint16 SFCODE;

uint16 CHCTLA;
uint16 CHCTLB;

uint16 BMPNA;
uint8 BMPNB;

uint16 PNCN[4];
uint16 PNCNR;

uint16 PLSZ;
uint16 MPOFN;
uint16 MPOFR;

uint8 MapRegs[4][4];
uint8 RotMapRegs[2][16];
//
uint16 XScrollI[4], YScrollI[4];
uint8 XScrollF[2], YScrollF[2];

uint16 ZMCTL;
uint16 SCRCTL;
uint32 LineScrollAddr[2];
uint32 VCScrollAddr;
uint32 VCLast[2];

uint16 XCoordInc[2], YCoordInc[2];
uint32 YCoordAccum[2];
uint32 MosEff_YCoordAccum[2];

uint32 CurXScrollIF[2];
uint32 CurYScrollIF[2];
uint16 CurXCoordInc[2];
uint32 CurLSA[2];

uint16 NBG23_YCounter[2];
uint16 MosEff_NBG23_YCounter[2];
//
uint8 RPMD;
uint8 KTCTL[2];
uint16 OVPNR[2];
//
uint32 BKTA;
uint32 CurBackTabAddr;
uint16 CurBackColor;

uint32 LCTA;
uint32 CurLCTabAddr;
uint16 CurLCColor;

uint8 LineColorEn;

uint16 SFPRMD;
uint16 CCCTL;
uint16 SFCCMD;
//
uint8 NBGPrioNum[4];
uint8 RBG0PrioNum;

uint8 NBGCCRatio[4];
uint8 RBG0CCRatio;
uint8 LineColorCCRatio;
uint8 BackCCRatio;

//
struct
{
 uint16 XStart, XEnd;
 uint32 LineWinAddr;
 bool LineWinEn;
 //
 bool YMet;
 uint16 CurXStart, CurXEnd;
 uint32 CurLineWinAddr;
} Window[2];

uint8 WinControl[8];
enum
{
 WINLAYER_NBG0 = 0,
 WINLAYER_NBG1 = 1,
 WINLAYER_NBG2 = 2,
 WINLAYER_NBG3 = 3,
 WINLAYER_RBG0 = 4,
 WINLAYER_SPRITE = 5,
 WINLAYER_ROTPARAM = 6,
 WINLAYER_CC = 7,
};

std::array<unsigned, 5> WinPieces;
//
uint8 SpriteCCCond;
uint8 SpriteCCNum;
uint8 SPCTL_Low;

uint16 SDCTL;

uint8 SpritePrioNum[8];
uint8 SpriteCCRatio[8];

uint8 SpriteCCLUT[8];	// Temp optimization data
uint8 SpriteCC3Mask; 	// Temp optimization data

//
uint8 CRAMAddrOffs_NBG[4];
uint8 CRAMAddrOffs_RBG0;
uint8 CRAMAddrOffs_Sprite;
//
uint8 ColorOffsEn;
uint8 ColorOffsSel;

//enum
//{
// COLOFFS_ENSEL_NBG0 = 0,
// COLOFFS_ENSEL_NBG1 = 0,
//};

int32 ColorOffs[2][3];	// [A,B] [R << 0, G << 8, B << 16]

template<bool IsRot>
struct TileFetcher
{
 const uint16* VRAM;	// Set by Start().
 unsigned CRAOffs;

 bool BMSCC;
 bool BMSPR;
 unsigned BMPalNo;
 unsigned BMSize;

 unsigned PlaneSize;
 unsigned PlaneOver;
 uint16 PlaneOverChar;
 bool PNDSize;
 bool CharSize;
 bool AuxMode;
 unsigned Supp;

 //
 //
 //
 unsigned BMOffset;
 unsigned BMWShift;
 unsigned BMWMask;
 unsigned BMHMask;

 uint32 adj_map_regs[IsRot ? 16 : 4];
 uint32 doxm, doym;

 bool nt_ok[4];
 bool cg_ok[4];

 // n=0...3, NBG0...3
 // n=4, RBG0
 // n=5, RBG1
 INLINE void Start(const LineRenderer& lr, const unsigned n, const bool bmen, const unsigned map_offset, const uint8* map_regs)
 {
  VRAM = lr.VRAM;
  BMOffset = map_offset << 16;
  BMWShift = ((BMSize & 2) ? 10 : 9);
  BMWMask = (1U << BMWShift) - 8;
  BMHMask = (BMSize & 1) ? 0x1FF : 0xFF;

  const unsigned psshift = (13 - PNDSize - (CharSize << 1));

  for(unsigned i = 0; i < (IsRot ? 16 : 4); i++)
  {
   adj_map_regs[i] = ((map_offset << 6) + (map_regs[i] &~ PlaneSize)) << psshift;
  }

  if(IsRot)
  {
   if(bmen)
   {
    doxm = ~(BMWMask + 7);
    doym = ~BMHMask;
   }
   else
   {
    doxm = ~((1U << ((9 + (bool)(PlaneSize & 0x1)) + (IsRot ? 2 : 1))) - 1);
    doym = ~((1U << ((9 + (bool)(PlaneSize & 0x2)) + (IsRot ? 2 : 1))) - 1);
   }

   if(PlaneOver == 0)
    doxm = doym = 0;
   else if(PlaneOver == 3)
    doxm = doym = ~511;
  }

  // Kludgeyness:
  for(unsigned bank = 0; bank < 4; bank++)
  {
   const unsigned esb = bank & (2 | ((lr.VRAM_Mode >> (bank >> 1)) & 1));
   const uint8 rdbs = (lr.RDBS_Mode >> (esb << 1)) & 0x3;

   if(IsRot)
   {
    if(!(lr.BGON & 0x20) || n == 4)
    {
     nt_ok[bank] = (rdbs == RDBS_NAME) && (bank < 2 || !(lr.BGON & 0x20));
     cg_ok[bank] = (rdbs == RDBS_CHAR) && (bank < 2 || !(lr.BGON & 0x20));
    }
    else
    {
     nt_ok[bank] = (bank == 3);
     cg_ok[bank] = (bank == 2);
    }
   }
   else
   {
    nt_ok[bank] = false;
    cg_ok[bank] = false;

    if((lr.BGON & 0x20) && (bank & 0x2))
    {
     //
    }
    else if(!(lr.BGON & 0x10) || rdbs == RDBS_UNUSED)
    {
     for(unsigned ac = 0; ac < ((lr.HRes & 0x6) ? 4 : 8); ac++)
     {
      if(lr.VCPRegs[esb][ac] == (VCP_NBG0_CG + n))
       cg_ok[bank] = true;

      if(lr.VCPRegs[esb][ac] == (VCP_NBG0_NT + n))
       nt_ok[bank] = true;
     }
    }
   }
  }

  #if 1
  pcco = 0;
  spr = false;
  scc = false;
  tile_vrb = nullptr;
  cellx_xor = 0;
  #endif
 }

 //
 //
 //
 uint32 pcco;
 bool spr;
 bool scc;
 const uint16* tile_vrb;
 uint32 cellx_xor;

 template<unsigned TA_bpp>
 INLINE bool Fetch(const bool bmen, const uint32 ix, const uint32 iy)
 {
  size_t cg_addr;
  uint32 palno;
  bool is_outside = false;

  if(IsRot)
   is_outside = (ix & doxm) | (iy & doym);

  if(bmen)
  {
   palno = BMPalNo;
   spr = BMSPR;
   scc = BMSCC;
   cellx_xor = (ix &~ 0x7);
   cg_addr = (BMOffset + ((((ix & BMWMask) + ((iy & BMHMask) << BMWShift)) * TA_bpp) >> 4)) & 0x3FFFF;
  }
  else
  {
   bool vflip, hflip;
   uint16 charno;
   uint32 mapidx, planeidx, planeoffs, pageoffs;
   const uint16* pnd;
   uint32 celly;
   size_t nt_addr;

   if(IsRot)
    mapidx = ((ix >> (9 + (bool)(PlaneSize & 0x1))) & 0x3) | ((iy >> (9 + (bool)(PlaneSize & 0x2) - 2)) & 0xC);
   else
    mapidx = ((ix >> (9 + (bool)(PlaneSize & 0x1))) & 0x1) | ((iy >> (9 + (bool)(PlaneSize & 0x2) - 1)) & 0x2);

   planeidx = ((ix >> 9) & PlaneSize & 0x1) | ((iy >> (9 - 1)) & PlaneSize & 0x2);
   planeoffs = planeidx << (13 - PNDSize - (CharSize << 1));
   pageoffs = ((((ix >> 3) & 0x3F) >> CharSize) + ((((iy >> 3) & 0x3F) >> CharSize) << (6 - CharSize))) << (1 - PNDSize);
   nt_addr = (adj_map_regs[mapidx] + planeoffs + pageoffs) & 0x3FFFF;

   pnd = &VRAM[nt_addr];
   if(!nt_ok[nt_addr >> 16])
    pnd = DummyTileNT;

   if(IsRot && is_outside && PlaneOver == 1)
   {
    pnd = &PlaneOverChar;
    goto OverCharCase;
   }

   if(!PNDSize)
   {
    uint16 tmp = pnd[0];

    palno = tmp & 0x7F;
    vflip = (bool)(tmp & 0x8000);
    hflip = (bool)(tmp & 0x4000);
    spr = (bool)(tmp & 0x2000);
    scc = (bool)(tmp & 0x1000);
    charno = pnd[1] & 0x7FFF;
   }
   else
   {
    OverCharCase:;
    uint16 tmp = pnd[0];

    if(TA_bpp >= 8)
     palno = ((tmp >> 12) & 0x7) << 4;
    else
     palno = ((tmp >> 12) & 0xF) | (((Supp >> 5) & 0x7) << 4);
    spr = (bool)(Supp & 0x200);
    scc = (bool)(Supp & 0x100);

    if(!AuxMode)
    {
     vflip = (bool)(tmp & 0x800);
     hflip = (bool)(tmp & 0x400);

     if(CharSize)
      charno = ((tmp & 0x3FF) << 2) + ((Supp & 0x1C) << 10) + (Supp & 0x3);
     else
      charno = (tmp & 0x3FF) + ((Supp & 0x1F) << 10);
    }
    else
    {
     hflip = vflip = false;

     if(CharSize)
      charno = ((tmp & 0xFFF) << 2) + ((Supp & 0x10) << 10) + (Supp & 0x3);
     else
      charno = (tmp & 0xFFF) + ((Supp & 0x1C) << 10);
    }
   }

   if(CharSize)
   {
    uint32 cidx = (((ix >> 3) ^ hflip) & 0x1) + (((iy >> 2) ^ (vflip << 1)) & 0x2);
    charno = (charno + cidx * (TA_bpp >> 2)) & 0x7FFF;
   }

   cellx_xor = (ix &~ 0x7) | (hflip ? 0x7 : 0x0);
   celly = (iy & 0x7) ^ (vflip ? 0x7 : 0);
   cg_addr = ((charno << 4) + ((celly * TA_bpp) >> 1)) & 0x3FFFF;
  }
  tile_vrb = &VRAM[cg_addr];

  if(!cg_ok[cg_addr >> 16])
  {
   //printf("Goop: %08zx, %d %02x, %016llx %016llx %016llx %016llx\n", cg_addr, TA_bpp, VRAM_Mode, MDFN_de64lsb(VCPRegs[0]), MDFN_de64lsb(VCPRegs[1]), MDFN_de64lsb(VCPRegs[2]), MDFN_de64lsb(VCPRegs[3]));
   tile_vrb = DummyTileNT;
  }

  //
  //
  //
  pcco = ((palno << 4) &~ ((1U << (TA_bpp & 0x1F)) - 1)) + CRAOffs;

  return IsRot && is_outside && (PlaneOver & 2);
 }
};

struct RotVars
{
 int32 Xsp, Ysp;// .10
 int32 Xp, Yp;	// .10
 int32 dX, dY;	// .10

 int32 kx, ky;	// .16

 bool use_coeff;
 uint32 base_coeff;

 TileFetcher<true> tf;
};

struct
{
 uint64 spr[704 * OutScaleMax];
 uint64 rbg0[704 * OutScaleMax];
 union
 {
  uint64 nbg[4][8 + 704 * OutScaleMax + 8];
  struct
  {
   uint8 dummy[sizeof(nbg) / 2];
   uint16 vcscr[2][88 + 1 + 1];	// + 1 for fine x scroll != 0, + 1 for pointer shenanigans in FetchVCScroll
  };
  struct
  {
   uint8 rotdummy[sizeof(nbg) / 4];
   uint8 rotabsel[352];	// Also used as a scratch buffer in T_DrawRBG() to handle mosaic-related junk.
   RotVars rotv[2];
   uint32 rotcoeff[352];
  };
 };
 alignas(16) uint8 lc[704 * OutScaleMax];
} LB;

//
// "ss.vdp2.rotation_hires": the rotation layers(RBG0, RBG1) with a sample of their maps for each output pixel of the enlarged
// mix, instead of one per original pixel.  What DrawLine() needs for it is kept here, as the line buffers above share memory
// with what the rotation layers are drawn from.
//
enum { WR_XSP = 0, WR_YSP, WR_XP, WR_YP, WR_DX, WR_DY, WR_KX, WR_KY, WR_COUNT };

struct WideRotLine
{
 int32 v[WR_COUNT];	// As in RotVars.
 uint32 KA, DKAx;	// Coefficient table position at the left edge, and per original pixel.  .10
};

struct WideRotLayer
{
 RotVars rotv[2];
 uint8 ab[352];		// Rotation parameter set used, and whether the coefficient says transparent, per original pixel.
 uint8 tp[352];
 bool any_tp;

 WideRotLine line[2][2];	// [parameter set][this line, the next line]
 bool used[2];
 bool uniform;		// One parameter set and one coefficient for the whole line.
 int32 k[2][2][352 + 1];	// Coefficients: [parameter set][this line, the next line][original pixel], only [0] if uniform.

 void (LineRenderer::*draw)(WideRotLayer* wl);
 uint32 pix_base_or;
 uint32 prio_max;	// Highest priority a pixel of the layer can have, as in bits 8 ... 15 of a line buffer entry.
 uint8 sf_layer;	// For MakeSFCodeLUT().
 uint8 win_layer;
 uint64* buf;		// Line buffer.

 //
 // Per original pixel(of the possibly doubled line):
 //
 uint64 win[704][2];	// What the windows do to the layer, as WideWinMask; coefficient transparency, too.
 uint64 ref[704];	// The original resolution line's entries.

 //
 // Per output pixel: the last row drawn, what was there before that, map coordinates for this row and the last one, and the
 // parameter set(not if uniform).
 //
 uint64 row[704 * OutScaleMax + 8];
 uint64 before[704 * OutScaleMax];
 uint32 ix[2][704 * OutScaleMax];
 uint32 iy[2][704 * OutScaleMax];
 uint8 p[704 * OutScaleMax];
};

struct
{
 // From SetupRotVars().
 bool bank_tab[4];
 bool perdot;

 WideRotLayer layer[2];		// RBG0, RBG1
 WideRotLayer* act[2];		// Those with anything to draw enlarged on the current line.
 unsigned act_count;		// Everything below is only valid if there are any.

 uint32 prio_max;	// Highest of the layers' prio_max.

 //
 // Per original pixel(of the possibly doubled line):
 //
 uint8 sw[704];		// Sprite window bit of the original resolution line.
 bool vis[704];		// The layers can make a difference here with the original line's sprite pixel.
 uint8 top_prio[704];	// Highest priority of the other scroll layers, as in bits 8 ... 15 of an entry...
 bool top_hides[704];	// ...and whether that pixel hides the rotation layers when it's the topmost one.
 bool wide_sw;		// Use the enlarged sprite data's sprite window bit.

 //
 // For one output row.  Runs of output pixels to work out coordinates or draw the layers for: first, and one past the last.
 //
 uint16 runs[704 * 2][2];
 unsigned run_count;
 unsigned cur;		// Which of the layers' coordinates are this row's.
 //
 // Original pixels whose output pixels in the row depend on the layers, by bit which of those have different sprite data from the
 // last row's(all if there's nothing to compare with), and whether the layers had to be drawn.
 //
 uint16 cells[704];
 uint8 cell_diff[704];
 bool cell_drawn[704];
 //
 // About the last output row done, per original pixel: is the sprite data the original resolution line's, can the layers make a
 // difference with it, and is what's in WideRowPix the same for any contents of the layers?
 //
 bool same[704];
 bool need[704];
 bool keep[704];
 bool drawn[704];	// Whether the layers' row and coordinates are valid.
 //
 // What's different in the row's sprite data, by word, 16 in each: from the last row's, from the original resolution line's, and
 // from the word to the left.
 //
 uint16 last_diff[352 * OutScaleMax / 16 + 1];
 uint16 ref_diff[352 * OutScaleMax / 16 + 1];
 uint16 left_diff[352 * OutScaleMax / 16 + 1];
} WideRot;

int32 WideRotKRow[2][352 + 1];	// For WideRotCoords().

enum : int32 { WideRotNoCoeff = -0x7FFFFFFF - 1 };	// Coefficient with the MSB(transparent, or use the other parameter set) set.

// ColorOffsEn, etc. ?...hmm, discrepancy with ColorCalcEn and LineColorEn...
enum
{
 LAYER_NBG0 = 0,
 //LAYER_RBG1 = 0,
 LAYER_NBG1 = 1,
 //LAYER_EXBG = 1,
 LAYER_NBG2 = 2,
 LAYER_NBG3 = 3,

 LAYER_RBG0 = 4,
 LAYER_BACK = 5, // Line color?
 LAYER_SPRITE = 6,
};

//
//
//
uint32 ColorCache[2048];
void CacheCRE(const unsigned cri)
{
 if(CRAM_Mode & CRAM_MODE_RGB888_1024)
 {
  (ColorCache + 0x000)[cri >> 1] = (ColorCache + 0x400)[cri >> 1] = (((CRAM + 0x000)[(cri >> 1) & 0x3FF] & 0x80FF) << 16) | ((CRAM + 0x400)[(cri >> 1) & 0x3FF] << 0);
 }
 else
 {
  const uint16 t = CRAM[cri & ((CRAM_Mode == CRAM_MODE_RGB555_1024) ? 0x3FF : 0x7FF)];
  const uint32 col = ((t << 3) & 0xF8) | ((t << 6) & 0xF800) | ((t << 9) & 0xF80000) | ((t << 16) & 0x80000000);

  if(CRAM_Mode == CRAM_MODE_RGB555_1024)
   (ColorCache + 0x000)[cri & 0x3FF] = (ColorCache + 0x400)[cri & 0x3FF] = col;
  else
   ColorCache[cri] = col;
 }
}

void RecalcColorCache(void)
{
 if(CRAM_Mode & CRAM_MODE_RGB888_1024)
 {
  for(unsigned i = 0; i < 2048; i += 2)
   CacheCRE(i);
 }
 else
 {
  const unsigned count = (CRAM_Mode == CRAM_MODE_RGB555_2048) ? 2048 : 1024;

  for(unsigned i = 0; i < count; i++)
   CacheCRE(i);
 }
}

//
// Register writes seem to always be 16-bit
//
INLINE void RegsWrite(uint32 A, uint16 V)
{
 A &= 0x1FE;

 switch(A)
 {
  default:
	break;

  case 0x00:
	//DisplayOn = (V >> 15) & 0x1;
	BorderMode = (V >> 8) & 0x1;
	InterlaceMode = (V >> 6) & 0x3;
	VRes = (V >> 4) & 0x3;
	HRes = (V >> 0) & 0x7;
	break;

  case 0x02:
	//ExLatchEnable = (V >> 9) & 0x1;
	//ExSyncEnable = (V >> 8) & 0x1;

	//DispAreaSelect = (V >> 1) & 0x1;
	//ExBGEnable = (V >> 0) & 0x1;
	break;

  case 0x0E:
	{
	 const unsigned old_CRAM_Mode = CRAM_Mode;

	 CRKTE = (V >> 15) & 0x1;
	 CRAM_Mode = (V >> 12) & 0x3;;
	 VRAM_Mode = (V >> 8) & 0x3;
	 RDBS_Mode = V & 0xFF;

	 if(old_CRAM_Mode != CRAM_Mode)
	  RecalcColorCache();
	}
	break;
  //
  case 0x10:
  case 0x12:
  case 0x14:
  case 0x16:
  case 0x18:
  case 0x1A:
  case 0x1C:
  case 0x1E:
	{
	 uint8* const b = &VCPRegs[(A >> 2) & 3][(A & 0x2) << 1];
	 b[0] = (V >> 12) & 0xF;
	 b[1] = (V >>  8) & 0xF;
	 b[2] = (V >>  4) & 0xF;
	 b[3] = (V >>  0) & 0xF;
	}
	break;
  //
  case 0x20:
	BGON = V & 0x1F3F;
	break;

  case 0x22:
	MZCTL = V & 0xFF1F;
	break;

  case 0x24:
	SFSEL = V & 0x1F;
	break;

  case 0x26:
	SFCODE = V;
	break;

  case 0x28:
	CHCTLA = V & 0x3F7F;
	break;

  case 0x2A:
	CHCTLB = V & 0x7733;
	break;

  case 0x2C:
	BMPNA = V & 0x3737;
	break;

  case 0x2E:
	BMPNB = V & 0x37;
	break;

  //
  case 0x30:
  case 0x32:
  case 0x34:
  case 0x36:
	PNCN[(A & 0x6) >> 1] = V & 0xC3FF;
	break;

  case 0x38:
	PNCNR = V & 0xC3FF;
	break;

  //
  case 0x3A:
	PLSZ = V;	// Plane size
	break;

  case 0x3C:
	MPOFN = V & 0x7777;	// Map offset NBG
	break;

  case 0x3E:
	MPOFR = V & 0x0077;	// Map offset RBG
	break;
  //
  case 0x40:
  case 0x42:
  case 0x44:
  case 0x46:
  case 0x48:
  case 0x4A:
  case 0x4C:
  case 0x4E:
	MapRegs[(A & 0xC) >> 2][(A & 0x2) + 0] = (V >> 0) & 0x3F;
	MapRegs[(A & 0xC) >> 2][(A & 0x2) + 1] = (V >> 8) & 0x3F;
	break;

  case 0x50: case 0x52: case 0x54: case 0x56: case 0x58: case 0x5A: case 0x5C: case 0x5E:
  case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A: case 0x6C: case 0x6E:
	RotMapRegs[(bool)(A & 0x20)][(A & 0xE) + 0] = (V >> 0) & 0x3F;
	RotMapRegs[(bool)(A & 0x20)][(A & 0xE) + 1] = (V >> 8) & 0x3F;
	break;
  //
  case 0x70:
  case 0x80:
	XScrollI[A >> 7] = V & 0x7FF;
	break;

  case 0x72:
  case 0x82:
	XScrollF[A >> 7] = (V >> 8) & 0xFF;
	break;

  case 0x74:
  case 0x84:
	YScrollI[A >> 7] = V & 0x7FF;
	break;

  case 0x76:
  case 0x86:
	YScrollF[A >> 7] = (V >> 8) & 0xFF;
	break;

  case 0x78:
  case 0x88:
	XCoordInc[A >> 7] = (XCoordInc[A >> 7] & 0xFF) | ((V & 0x7) << 8);
	break;

  case 0x7A:
  case 0x8A:
	XCoordInc[A >> 7] = (XCoordInc[A >> 7] & 0x700) | ((V >> 8) & 0xFF);
	break;

  case 0x7C:
  case 0x8C:
	YCoordInc[A >> 7] = (YCoordInc[A >> 7] & 0xFF) | ((V & 0x7) << 8);
	break;

  case 0x7E:
  case 0x8E:
	YCoordInc[A >> 7] = (YCoordInc[A >> 7] & 0x700) | ((V >> 8) & 0xFF);
	break;

  case 0x90:
  case 0x94:
	XScrollI[2 + (bool)(A & 0x4)] = V & 0x7FF;
	break;

  case 0x92:
  case 0x96:
	{
	 const unsigned which = (bool)(A & 0x4);

	 NBG23_YCounter[which] = YScrollI[2 + which] = V & 0x7FF;
	}
	break;

  case 0x98:
	ZMCTL = V & 0x0303;
	break;

  case 0x9A:
	SCRCTL = V & 0x3F3F;
	break;

  case 0x9C:
	VCScrollAddr = (VCScrollAddr & 0xFFFF) | ((V & 0x7) << 16);
	break;

  case 0x9E:
	VCScrollAddr = (VCScrollAddr & 0x70000) | (V & 0xFFFE);
	break;

  case 0xA0:
	LineScrollAddr[0] = (LineScrollAddr[0] & 0xFFFF) | ((V & 0x7) << 16);
	break;

  case 0xA2:
	LineScrollAddr[0] = (LineScrollAddr[0] & 0x70000) | (V & 0xFFFE);
	break;

  case 0xA4:
	LineScrollAddr[1] = (LineScrollAddr[1] & 0xFFFF) | ((V & 0x7) << 16);
	break;

  case 0xA6:
	LineScrollAddr[1] = (LineScrollAddr[1] & 0x70000) | (V & 0xFFFE);
	break;

  //
  case 0xA8:
	LCTA = (LCTA & 0xFFFF) | ((V & 0x8007) << 16);
	break;

  case 0xAA:
	LCTA = (LCTA & ~0xFFFF) | V;
	break;

  case 0xAC:
	BKTA = (BKTA & 0xFFFF) | ((V & 0x8007) << 16);
	break;

  case 0xAE:
	BKTA = (BKTA & ~0xFFFF) | V;
	break;
  //
  case 0xB0:
	RPMD = V & 0x3;
	break;

  case 0xB4:
	KTCTL[0] = (V >> 0) & 0x1F;
	KTCTL[1] = (V >> 8) & 0x1F;
	break;

  case 0xB8:
	OVPNR[0] = V;
	break;

  case 0xBA:
	OVPNR[1] = V;
	break;

  //
  case 0xC0: Window[0].XStart = V & 0x3FF; break;
  case 0xC4: Window[0].XEnd = V & 0x3FF; break;

  case 0xC8: Window[1].XStart = V & 0x3FF; break;
  case 0xCC: Window[1].XEnd = V & 0x3FF; break;

  case 0xD0:
  case 0xD2:
  case 0xD4:
	WinControl[(A & 0x6) + 0] = (V >> 0) & 0xBF;
	WinControl[(A & 0x6) + 1] = (V >> 8) & 0xBF;
	break;

  case 0xD6:
	WinControl[(A & 0x6) + 0] = (V >> 0) & 0x8F;	// Rot
	WinControl[(A & 0x6) + 1] = (V >> 8) & 0xBF;	// CC
	break;

  case 0xD8:
  case 0xDC:
	{
	 const unsigned w = (A & 0x4) >> 2;

	 Window[w].LineWinEn = (bool)(V & 0x8000);
	 Window[w].LineWinAddr = (Window[w].LineWinAddr & 0xFFFF) | ((V & 0x7) << 16);
	}
	break;

  case 0xDA:
  case 0xDE:
	{
	 const unsigned w = (A & 0x4) >> 2;

	 Window[w].LineWinAddr = (Window[w].LineWinAddr & 0x70000) | (V & 0xFFFE);
	}
	break;

  //
  case 0xE0:
	SpriteCCCond = (V >> 12) & 0x3;
	SpriteCCNum = (V >> 8) & 0x7;
	SPCTL_Low = V & 0x3F;
	break;	

  case 0xE2:
	SDCTL = V & 0x13F;
	break;

  case 0xE4:
	CRAMAddrOffs_NBG[0] = (V >>  0) & 0x7;
	CRAMAddrOffs_NBG[1] = (V >>  4) & 0x7;
	CRAMAddrOffs_NBG[2] = (V >>  8) & 0x7;
	CRAMAddrOffs_NBG[3] = (V >> 12) & 0x7;
	break;

  case 0xE6:
	CRAMAddrOffs_RBG0 = (V >> 0) & 0x7;
	CRAMAddrOffs_Sprite = (V >> 4) & 0x7;
	break;

  case 0xE8:
	LineColorEn = V & 0x3F;
	break;

  case 0xEA:
	SFPRMD = V & 0x3FF;
	break;

  case 0xEC:
	CCCTL = V & 0xF77F;
	break;

  case 0xEE:
	SFCCMD = V & 0x3FF;
	break;

  case 0xF0:
  case 0xF2:
  case 0xF4:
  case 0xF6:
	SpritePrioNum[(A & 0x6) + 0] = ((V >> 0) & 0x7);
	SpritePrioNum[(A & 0x6) + 1] = ((V >> 8) & 0x7);
	break;

  case 0xF8:
	NBGPrioNum[0] = (V >> 0) & 0x7;
	NBGPrioNum[1] = (V >> 8) & 0x7;
	break;

  case 0xFA:
	NBGPrioNum[2] = (V >> 0) & 0x7;
	NBGPrioNum[3] = (V >> 8) & 0x7;
	break;

  case 0xFC:
	RBG0PrioNum = (V >> 0) & 0x7;
	break;

  case 0x100:
  case 0x102:
  case 0x104:
  case 0x106:
	SpriteCCRatio[(A & 0x6) + 0] = (V >> 0) & 0x1F;
	SpriteCCRatio[(A & 0x6) + 1] = (V >> 8) & 0x1F;
	break;

  case 0x108:
  case 0x10A:
	NBGCCRatio[(A & 0x2) + 0] = (V >> 0) & 0x1F;
	NBGCCRatio[(A & 0x2) + 1] = (V >> 8) & 0x1F;
	break;

  case 0x10C:
	RBG0CCRatio = V & 0x1F;
	break;

  case 0x10E:
	LineColorCCRatio = (V >> 0) & 0x1F;
	BackCCRatio = (V >> 8) & 0x1F;
	break;

  case 0x110:
	ColorOffsEn = V & 0x7F;
	break;

  case 0x112:
	ColorOffsSel = V & 0x7F;
	break;

  case 0x114: // A Red
  case 0x116: // A Green
  case 0x118: // A Blue
  case 0x11A: // B Red
  case 0x11C: // B Green
  case 0x11E: // B Blue
	{
	 const unsigned ab = (A >= 0x11A);
	 const unsigned wcc = ((A - 0x114) >> 1) % 3;

	 ColorOffs[ab][wcc] = (uint32)sign_x_to_s32(9, V) << (wcc << 3);
	}
	break;
 }
}

template<typename T>
INLINE void MemW(uint32 A, const uint16 DB)
{
 A &= 0x1FFFFF;

 //
 // VRAM
 //
 if(A < 0x100000)
 {
  const size_t vri = (A & 0x7FFFF) >> 1;
  const unsigned mask = (sizeof(T) == 2) ? 0xFFFF : (0xFF00 >> ((A & 1) << 3));

  VRAM[vri] = (VRAM[vri] &~ mask) | (DB & mask);

  return;
 }

 //
 // CRAM
 //
 if(A < 0x180000)
 {
  const unsigned cri = (A & 0xFFF) >> 1;

  switch(CRAM_Mode)
  {
    case CRAM_MODE_RGB555_1024:
	(CRAM + 0x000)[cri & 0x3FF] = DB;
	(CRAM + 0x400)[cri & 0x3FF] = DB;
	CacheCRE(cri);
	break;

    case CRAM_MODE_RGB555_2048:
	CRAM[cri] = DB;
	CacheCRE(cri);
	break;

    case CRAM_MODE_RGB888_1024:
    case CRAM_MODE_ILLEGAL:
    default:
	CRAM[((cri >> 1) & 0x3FF) | ((cri & 1) << 10)] = DB;
	CacheCRE(cri);
	break;
  }

  return;
 }

 //
 // Registers
 //
 if(A < 0x1C0000)
 {
  RegsWrite(A, DB);

  return;
 }
}


void Reset(bool powering_up)
{
 if(powering_up)
 {
  memset(VRAM, 0, sizeof(VRAM));
  memset(CRAM, 0, sizeof(CRAM));
 }
 //
 //
 CRKTE = false;
 CRAM_Mode = 0;
 VRAM_Mode = 0;
 RDBS_Mode = 0;
 HRes = 0;
 VRes = 0;
 BorderMode = false;
 InterlaceMode = 0;
 //
 memset(VCPRegs, 0, sizeof(VCPRegs));
 //
 BGON = 0;
 MZCTL = 0;
 MosaicVCount = 0;

 SFSEL = 0;
 SFCODE = 0;

 CHCTLA = 0;
 CHCTLB = 0;

 BMPNA = 0;
 BMPNB = 0;

 for(unsigned n = 0; n < 4; n++)
  PNCN[n] = 0;

 PNCNR = 0;

 PLSZ = 0;
 MPOFN = 0;
 MPOFR = 0;

 for(unsigned n = 0; n < 4; n++)
 {
  for(unsigned i = 0; i < 4; i++)
   MapRegs[n][i] = 0;
 }

 for(unsigned rn = 0; rn < 2; rn++)
 {
  for(unsigned i = 0; i < 16; i++)
   RotMapRegs[rn][i] = 0;
 }

 //
 for(unsigned n = 0; n < 4; n++)
 {
  XScrollI[n] = 0;
  YScrollI[n] = 0;

  if(n < 2)
  {
   XScrollF[n] = 0;
   YScrollF[n] = 0;

   XCoordInc[n] = 0;
   YCoordInc[n] = 0;
   YCoordAccum[n] = 0;
   MosEff_YCoordAccum[n] = 0;
  }
  else
  {
   NBG23_YCounter[n & 1] = 0;
   MosEff_NBG23_YCounter[n & 1] = 0;
  }
 }

 ZMCTL = 0;
 SCRCTL = 0;
 LineScrollAddr[0] = 0;
 LineScrollAddr[1] = 0;
 VCScrollAddr = 0;
 VCLast[0] = VCLast[1] = 0;

 for(unsigned n = 0; n < 2; n++)
 {
  CurXScrollIF[n] = 0;
  CurYScrollIF[n] = 0;
  CurLSA[n] = 0;
  CurXCoordInc[n] = 0;
 }

 for(unsigned n = 0; n < 4; n++)
  NBGPrioNum[n] = 0;

 RBG0PrioNum = 0;

 for(unsigned n = 0; n < 4; n++)
  NBGCCRatio[n] = 0;

 RBG0CCRatio = 0;
 LineColorCCRatio = 0;
 BackCCRatio = 0;

 for(unsigned w = 0; w < 2; w++)
 {
  Window[w].XStart = 0;
  Window[w].XEnd = 0;
  Window[w].LineWinAddr = 0;
  Window[w].LineWinEn = false;

  Window[w].YMet = false;
  Window[w].CurXStart = 0;
  Window[w].CurXEnd = 0;
  Window[w].CurLineWinAddr = 0;
 }

 for(unsigned i = 0; i < 8; i++)
  WinControl[i] = 0;

 //
 RPMD = 0;
 for(unsigned i = 0; i < 2; i++)
 {
  KTCTL[i] = 0;
  OVPNR[i] = 0;
 }
 //
 BKTA = 0;
 CurBackTabAddr = 0;
 CurBackColor = 0;

 LCTA = 0;
 CurLCTabAddr = 0;
 CurLCColor = 0;

 LineColorEn = 0;

 SFPRMD = 0;
 SFCCMD = 0;

 CCCTL = 0;
 //
 SpriteCCCond = 0;
 SpriteCCNum = 0;
 SPCTL_Low = 0;

 SDCTL = 0;
 //
 for(auto& spn : SpritePrioNum)
  spn = 0;
 //
 for(auto& scr : SpriteCCRatio)
  scr = 0;
 //
 for(auto& ao : CRAMAddrOffs_NBG)
  ao = 0;

 CRAMAddrOffs_RBG0 = 0;

 CRAMAddrOffs_Sprite = 0;
 //
 ColorOffsEn = 0;
 ColorOffsSel = 0;

 for(auto& co : ColorOffs)
  for(auto& coe : co)
   coe = 0;
}

// Prio(3 bits), color calc(1 bit), layer num(3 bits), 1 bit for palette/rgb format, 1 bit for line color enable, 1 bit for color offs enable, 1 bit for color offs select
//    1 bit for line color screen enable?, 1 bit allow sprite shadow, 1 bit do sprite shadow
// Prio, color calc, layer num

enum
{
 PIX_ISRGB_SHIFT = 0,	// original format, 0 = paletted, 1 = RGB
 PIX_LCE_SHIFT = 1,	// Line color enable
 PIX_COE_SHIFT = 2,	// Color offs enable
 PIX_COSEL_SHIFT = 3,	// Color offset select(which color offset registers to use)
 PIX_CCE_SHIFT = 4,	// Color calc enable

 //
 // Sprite shadow nonsense
 // Keep these in this order at these bit positions
 PIX_SHADEN_SHIFT = 5,	//
 PIX_DOSHAD_SHIFT = 6,
 PIX_SELFSHAD_SHIFT = 7,
 PIX_SHADHALVTEST8_VAL = 0x60,
 //
 //
 //
 //

 // 8 ... 15
 PIX_PRIO_TEST_SHIFT = 8,
 PIX_PRIO_SHIFT = PIX_PRIO_TEST_SHIFT + 3,

 //
 PIX_GRAD_SHIFT = 16,
 PIX_LAYER_CCE_SHIFT = 17,	// For extended color calculation

 // 24...31
 PIX_CCRATIO_SHIFT = 24,

 // 32 ... 55
 PIX_RGB_SHIFT = 32,

 //
 PIX_SWBIT_SHIFT = 56,

 // Reminder that highest bit can be == 1 when RGB data is pulled from ColorCache
 //SPECIAL_CCALC_SHIFT = 63
};

INLINE void GetCWV(const uint8 ctrl, const bool* const xmet, bool* cwv)
{
 const bool logic = (ctrl >> 7) & 1;	// 0 = OR, 1 = AND
 const bool w_enable[2] = { (bool)(ctrl & 0x02), (bool)(ctrl & 0x08) };
 const bool w_area[2] = { (bool)(ctrl & 0x01), (bool)(ctrl & 0x04) };
 const bool sw_enable = ctrl & 0x20;
 const bool sw_area = ctrl & 0x10;

 for(unsigned swinput = 0; swinput < 2; swinput++)
 {
  bool wval[2];
  bool swval;

  wval[0] = (w_enable[0] ? ((xmet[0] & Window[0].YMet) ^ w_area[0]) : logic);
  wval[1] = (w_enable[1] ? ((xmet[1] & Window[1].YMet) ^ w_area[1]) : logic);

  swval = sw_enable ? (swinput ^ sw_area) : logic;

  if(logic)
   cwv[swinput] = wval[0] & wval[1] & swval;
  else
   cwv[swinput] = wval[0] | wval[1] | swval;
 }
}

void GetWinRotAB(void)
{
 unsigned x = 0;

 for(unsigned piece = 0; piece < WinPieces.size(); piece++)
 {
  bool xmet[2];

  xmet[0] = ((x >= Window[0].CurXStart) & (x <= Window[0].CurXEnd));
  xmet[1] = ((x >= Window[1].CurXStart) & (x <= Window[1].CurXEnd));
  //
  //
  //
  bool cwv[2];

  GetCWV(WinControl[WINLAYER_ROTPARAM], xmet, cwv);

  if(HRes & 0x2)
  {
   for(; MDFN_LIKELY(x < WinPieces[piece]); x += 2)
    LB.rotabsel[x >> 1] = cwv[(LB.spr[x] >> PIX_SWBIT_SHIFT) & 1];
  }
  else
  {
   for(; MDFN_LIKELY(x < WinPieces[piece]); x++)
    LB.rotabsel[x] = cwv[(LB.spr[x] >> PIX_SWBIT_SHIFT) & 1];
  }
 }
}

//
// For the enlarged mix: copies of the 1x line buffers of the other layers, the output pixels that need mixing, and the
// sprite layer's window masks per 1x pixel(index: the sprite pixel's sprite window bit).
//
struct
{
 uint64 spr[704];	// Only for lines without enlarged sprite data.
 uint64 rbg0[704];
 uint64 nbg[4][704];
 uint8 lc[704];
} WideBak;

struct
{
 // One more than can be listed; see WideRotGather().
 uint16 word[704 * OutScaleMax + 1];
 uint16 i[704 * OutScaleMax + 1];
 uint16 j[704 * OutScaleMax + 1];
 uint32 out[704 * OutScaleMax];

 // Output pixels with the same 1x pixel and sprite word as an entry listed just before them in the same row: where
 // they go, and which entry.
 uint16 dup_j[704 * OutScaleMax + 1];
 uint16 dup_m[704 * OutScaleMax + 1];
 unsigned dup_count;
} WideComp;

// Per 1x pixel of the line: the last sprite word mixed for it in an earlier row(0x10000 = none yet), and the result.
struct
{
 uint32 word[704];
 uint32 out[704];
} WideCache;

uint64 WideWinMask[704][2];

// Output pixels of a row mixed as a mesh("ss.vdp1.mesh_blend"): where they go, and which pair of entries.  And per 1x
// pixel of the line, the last pair of sprite words mixed for it(1 << 32 | first | second << 16; 0 = none yet) and the
// result, as WideCache.
struct
{
 uint16 j[704 * OutScaleMax];
 uint16 m[704 * OutScaleMax];
 uint64 key[704];
 uint32 out[704];
} WideMB;

//
// The last output row done of the line, as its sprite words and mixed pixels(without blended meshes).  Before the first one, the
// 1x line's, enlarged.
//
alignas(16) uint16 WideRowWord[352 * OutScaleMax];
alignas(16) uint16 WideRefWord[352 * OutScaleMax];	// Always the 1x line's.
uint32 WideRowPix[704 * OutScaleMax];

template<unsigned OS>
void WideRowInit(const uint16* const sw_spr, const uint32* const mixed1x, const unsigned w, const bool hr)
{
 for(unsigned x = 0; x < (w >> hr); x++)
 {
  for(unsigned s = 0; s < OS; s++)
   WideRowWord[x * OS + s] = WideRefWord[x * OS + s] = sw_spr[x];
 }

 for(unsigned i = 0; i < w; i++)
 {
  for(unsigned s = 0; s < OS; s++)
   WideRowPix[i * OS + s] = mixed1x[i];
 }
}

static void (LineRenderer::*const WideRowInitTab[OutScaleMax - 1])(const uint16*, const uint32*, unsigned, bool);

//
// One output row of the enlarged mix: output pixels whose sprite word is the same as in the row before keep their mixed
// pixel.  Of the others, those with the same word as the 1x line at that position get the 1x line's mixed pixel, and
// likewise for a word already mixed for that position in an earlier row; the rest are listed in WideComp(repeats within
// the row separately).  Returns how many were listed.
//
template<unsigned OS, bool HR>
unsigned WideGather(const uint16* const src, const uint16* const sw_spr, const uint32* const mixed1x, const unsigned w)
{
 const unsigned sw = (w * OS) >> HR;	// Always a multiple of 16.
 unsigned k = 0;

 for(unsigned x0 = 0; x0 < sw; x0 += 16)
 {
  for(uint32 diff = WideDiff16(&src[x0], &WideRowWord[x0]); diff; diff &= diff - 1)
  {
   const unsigned x = x0 + MDFN_tzcount32(diff);
   const uint16 v = src[x];
   const uint16 ref = sw_spr[x / OS];

   WideRowWord[x] = v;

   for(unsigned s = 0; s <= (unsigned)HR; s++)
   {
    const unsigned j = (x << HR) + s;
    const unsigned i = j / OS;

    if(v == ref)
     WideRowPix[j] = mixed1x[i];
    else if(v == WideCache.word[i])
     WideRowPix[j] = WideCache.out[i];
    else if(k && WideComp.i[k - 1] == i && WideComp.word[k - 1] == v)
    {
     WideComp.dup_j[WideComp.dup_count] = j;
     WideComp.dup_m[WideComp.dup_count] = k - 1;
     WideComp.dup_count++;
    }
    else
    {
     WideComp.word[k] = v;
     WideComp.i[k] = i;
     WideComp.j[k] = j;
     k++;
    }
   }
  }
 }

 return k;
}

static unsigned (LineRenderer::*const WideGatherTab[OutScaleMax - 1][2])(const uint16*, const uint16*, const uint32*, unsigned);

// What ApplyWin() would do to a layer's pixels, as AND masks, per pixel and sprite window bit.
void MakeWinMasks(const unsigned wlayer, const unsigned w, uint64 (*const out)[2])
{
 unsigned x = 0;

 for(unsigned piece = 0; piece < WinPieces.size(); piece++)
 {
  bool xmet[2];

  xmet[0] = ((x >= Window[0].CurXStart) & (x <= Window[0].CurXEnd));
  xmet[1] = ((x >= Window[1].CurXStart) & (x <= Window[1].CurXEnd));
  //
  bool cwv[2];
  bool cc_cwv[2];

  GetCWV(WinControl[wlayer], xmet, cwv);
  GetCWV(WinControl[WINLAYER_CC], xmet, cc_cwv);

  uint64 masks[2];

  if(!((cwv[0] ^ cwv[1]) | (cc_cwv[0] ^ cc_cwv[1])))
  {
   if(cwv[0])
    masks[0] = ~(uint64)0xFFFFFFFF;
   else if(cc_cwv[0])
    masks[0] = ~(uint64)(1U << PIX_CCE_SHIFT);
   else
    masks[0] = ~(uint64)0;

   masks[1] = masks[0];
  }
  else
  {
   for(unsigned i = 0; i < 2; i++)
   {
    uint64 m = ~(uint64)0;

    if(cwv[i])
     m = ~(uint64)0xFFFFFFFF;

    if(cc_cwv[i])
     m &= ~(uint64)(1U << PIX_CCE_SHIFT);

    masks[i] = m;
   }
  }

  const unsigned bound = std::min<unsigned>(WinPieces[piece], w);

  for(; MDFN_LIKELY(x < bound); x++)
  {
   out[x][0] = masks[0];
   out[x][1] = masks[1];
  }

  x = std::max<unsigned>(x, WinPieces[piece]);
 }

 for(; x < w; x++)
  out[x][0] = out[x][1] = ~(uint64)0;
}

void ApplyWin(const unsigned wlayer, uint64* buf)
{
 unsigned x = 0;

 //printf("%d %d %d %d %d --- %d %d\n", WinPieces[0], WinPieces[1], WinPieces[2], WinPieces[3], WinPieces[4], Window[0].CurXStart, Window[0].CurXEnd);

 for(unsigned piece = 0; piece < WinPieces.size(); piece++)
 {
  bool xmet[2];

  xmet[0] = ((x >= Window[0].CurXStart) & (x <= Window[0].CurXEnd));
  xmet[1] = ((x >= Window[1].CurXStart) & (x <= Window[1].CurXEnd));

  //
  //
  //
  bool cwv[2];
  bool cc_cwv[2];

  GetCWV(WinControl[wlayer], xmet, cwv);
  GetCWV(WinControl[WINLAYER_CC], xmet, cc_cwv);

  if(!((cwv[0] ^ cwv[1]) | (cc_cwv[0] ^ cc_cwv[1])))	// Fast path(no sprite window, or sprite window wouldn't have an effect in this piece).
  {
   if(cwv[0])
   {
    for(; MDFN_LIKELY(x < WinPieces[piece]); x++)
     buf[x] &= ~(uint64)0xFFFFFFFF;
   }
   else if(cc_cwv[0])
   {
    for(; MDFN_LIKELY(x < WinPieces[piece]); x++)
     buf[x] &= ~(uint64)(1U << PIX_CCE_SHIFT);
   }
   x = WinPieces[piece];
  }
  else
  {
   uint64 masks[2];

   for(unsigned i = 0; i < 2; i++)
   {
    uint64 m = ~(uint64)0;

    if(cwv[i])
     m = ~(uint64)0xFFFFFFFF;

    if(cc_cwv[i])
     m &= ~(uint64)(1U << PIX_CCE_SHIFT);

    masks[i] = m;
   }

   for(; MDFN_LIKELY(x < WinPieces[piece]); x++)
   {
    buf[x] &= masks[(LB.spr[x] >> PIX_SWBIT_SHIFT) & 1];
   }
  }
 }
}

#if defined(__GNUC__) && !defined(__clang__)
 #pragma GCC push_options
 #pragma GCC optimize("no-unroll-loops,no-peel-loops,no-crossjumping")
#endif
NO_INLINE void ApplyHMosaic(const unsigned layer, uint64* buf, const unsigned w)
{
 if(!(MZCTL & (1U << layer)))
  return;

 const unsigned moz_horiz_param = ((MZCTL >> 8) & 0xF);
 const unsigned moz_wmax = w - moz_horiz_param;
 unsigned x = 0;

 switch(moz_horiz_param)
 {
  case 0x0: x = moz_wmax; break;
  case 0x1: for(; x < moz_wmax; x += 0x2) { auto b = buf[x]; buf[x + 1] = b; } break;
  case 0x2: for(; x < moz_wmax; x += 0x3) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; } break;
  case 0x3: for(; x < moz_wmax; x += 0x4) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; } break;
  case 0x4: for(; x < moz_wmax; x += 0x5) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; } break;
  case 0x5: for(; x < moz_wmax; x += 0x6) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; } break;
  case 0x6: for(; x < moz_wmax; x += 0x7) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; } break;
  case 0x7: for(; x < moz_wmax; x += 0x8) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; } break;
  case 0x8: for(; x < moz_wmax; x += 0x9) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; } break;
  case 0x9: for(; x < moz_wmax; x += 0xA) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; } break;
  case 0xA: for(; x < moz_wmax; x += 0xB) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; buf[x + 10] = b; } break;
  case 0xB: for(; x < moz_wmax; x += 0xC) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; buf[x + 10] = b; buf[x + 11] = b; } break;
  case 0xC: for(; x < moz_wmax; x += 0xD) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; buf[x + 10] = b; buf[x + 11] = b; buf[x + 12] = b; } break;
  case 0xD: for(; x < moz_wmax; x += 0xE) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; buf[x + 10] = b; buf[x + 11] = b; buf[x + 12] = b; buf[x + 13] = b; } break;
  case 0xE: for(; x < moz_wmax; x += 0xF) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; buf[x + 10] = b; buf[x + 11] = b; buf[x + 12] = b; buf[x + 13] = b; buf[x + 14] = b; } break;
  case 0xF: for(; x < moz_wmax; x += 0x10) { auto b = buf[x]; buf[x + 1] = b; buf[x + 2] = b; buf[x + 3] = b; buf[x + 4] = b; buf[x + 5] = b; buf[x + 6] = b; buf[x + 7] = b; buf[x + 8] = b; buf[x + 9] = b; buf[x + 10] = b; buf[x + 11] = b; buf[x + 12] = b; buf[x + 13] = b; buf[x + 14] = b; buf[x + 15] = b;} break;
 }
 assert(x <= w);

 for(auto b = buf[x]; x < w; x++)
  buf[x] = b;
}
#if defined(__GNUC__) && !defined(__clang__)
 #pragma GCC pop_options
#endif

//
// NBG0(HRES=0x1):
//   Cycle 0: OK
//   Cycle 1: OK
//
//   Cycle 2:
//	[Entry 0] [Entry 0] [Entry 1] [Entry 2]
//   Cycle 3 ... 7:
//	[Entry 44] [Entry 44] [Entry 0] [Entry 1]
//

void FetchVCScroll(const unsigned w)
{
 const bool vcon[2] = { (bool)(SCRCTL & BGON & !(MZCTL & 0x1)), (bool)((SCRCTL >> 8) & (BGON >> 1) & !(MZCTL & 0x2) & 0x1) };
 const unsigned max_cyc = (HRes & 0x6) ? 4 : 8;
 const unsigned tc = (w >> 3) + 1;
 uint32 tmp[2] = { VCLast[0], VCLast[1] };
 uint32 vcaddr = VCScrollAddr & 0x3FFFE;
 uint32 base[2];
 unsigned inc[8];
 uint8 VRMVCPCache[4][8];

 for(unsigned bank = 0; bank < 4; bank++)
 {
  //unsigned brm[4];
  //brm[bank] = bank & (2 | ((VRAM_Mode >> (bank >> 1)) & 1));
  const unsigned esb = bank & (2 | ((VRAM_Mode >> (bank >> 1)) & 1));
  memcpy(VRMVCPCache[bank], VCPRegs[esb], 8);
 }

 for(unsigned n = 0; n < 2; n++)
  base[n] = CurYScrollIF[n] + YCoordAccum[n];

 for(unsigned cyc = 0; cyc < max_cyc; cyc++)
 {
  unsigned do_inc = 0;

  for(unsigned bank = 0; bank < 4; bank++)
  {
   const unsigned act = VRMVCPCache[bank][cyc];

   do_inc |= vcon[0] & (act == VCP_NBG0_VCS);
   do_inc |= vcon[1] & (act == VCP_NBG1_VCS);
  }

  inc[cyc] = do_inc << 1;
 }

 for(unsigned tile = 0; MDFN_LIKELY(tile < tc); tile++)
 {
  for(unsigned cyc = 0; cyc < max_cyc; cyc++)
  {
   const unsigned act = VRMVCPCache[vcaddr >> 16][cyc];

   // NBG0
   if(vcon[0])
   {
    if(cyc == 3)
     LB.vcscr[0][tile] = ((base[0] + tmp[0]) >> 8);

    if(cyc == 3)
     tmp[0] = VCLast[0];

    if(act == VCP_NBG0_VCS)
    {
     VCLast[0] = (VRAM[vcaddr + 0] << 8) | (VRAM[vcaddr + 1] >> 8);
     if(cyc <= (1 + !tile))
      tmp[0] = VCLast[0];
    }
   }

   // NBG1
   if(vcon[1])
   {
    if(cyc == 4)
     LB.vcscr[1][tile] = ((base[1] + tmp[1]) >> 8);

    if(cyc == 4)
     tmp[1] = VCLast[1];

    if(act == VCP_NBG1_VCS)
    {
     VCLast[1] = (VRAM[vcaddr + 0] << 8) | (VRAM[vcaddr + 1] >> 8);
     if(cyc <= 2) //(2 + !tile)) // TODO: Check
      tmp[1] = VCLast[1];
    }
   }

   vcaddr = (vcaddr + inc[cyc]) & 0x3FFFE;
  }
 }
}

template<unsigned TA_PrioMode, unsigned TA_CCMode>
INLINE void MakeSFCodeLUT(const unsigned layer, int16* const sfcode_lut)
{
 const uint8 code = SFCODE >> (((SFSEL >> layer) & 1) << 3);

 for(unsigned i = 0; i < 8; i++)
 {
  uint16 tmp = 0xFFFF;

  if(!((code >> i) & 1))
  {
   if(TA_PrioMode & 2)
    tmp &= ~(1U << PIX_PRIO_SHIFT);

   if(TA_CCMode == 2)
    tmp &= ~(1U << PIX_CCE_SHIFT);
  }

  sfcode_lut[i] = tmp;
 }
}

INLINE uint32 rgb15_to_rgb24(uint16 src)
{
 return ((((src << 3) & 0xF8) | ((src << 6) & 0xF800) | ((src << 9) & 0xF80000) | ((src << 16) & 0x80000000)));;
}

template<bool TA_bmen, unsigned TA_bpp, bool TA_isrgb, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode, typename T>
INLINE uint64 MakeNBGRBGPix(T& tf, const uint32 pix_base_or, const int16* sfcode_lut, const uint32 ix, const uint32 iy)
{
 uint32 cellx = (ix ^ tf.cellx_xor);
 const uint16* vrb = &tf.tile_vrb[((cellx * TA_bpp) >> 4)];
 //
 //
 //
 uint32 pbor = pix_base_or;
 uint32 rgb24;
 bool opaque;

 if(TA_CCMode == 1 || (TA_CCMode == 2 && !TA_isrgb))
  pbor |= (tf.scc << PIX_CCE_SHIFT);

 if(TA_PrioMode == 1 || (TA_PrioMode == 2 && !TA_isrgb))
  pbor |= (tf.spr << PIX_PRIO_SHIFT);

 if(TA_isrgb)
 {
  if(TA_bpp == 32)
  {
   uint32 tmp = (vrb[0] << 16) | vrb[1];

   rgb24 = tmp & 0xFFFFFF;
   opaque = (bool)(tmp & 0x80000000);
  }
  else
  {
   uint32 tmp = vrb[0];

   rgb24 = rgb15_to_rgb24(tmp & 0x7FFF);
   opaque = (bool)(tmp & 0x8000);
  }

  if(TA_CCMode == 3)
   pbor |= (1 << PIX_CCE_SHIFT);
 }
 else
 {
  uint32 dcc;
  uint32 tmp = vrb[0]; //charno ^ (charno << 8); //vrb[0];

  if(TA_bpp == 16)
   dcc = tmp & 0x7FF;
  else if(TA_bpp == 8)
   dcc = (tmp >> (((cellx & 1) ^ 1) << 3)) & 0xFF;
  else
   dcc = (tmp >> (((cellx & 3) ^ 3) << 2)) & 0x0F;

  opaque = (bool)dcc;

  rgb24 = ColorCache[(tf.pcco + dcc) & 2047];

  if(TA_CCMode == 3)
   pbor |= ((int32)rgb24 >> 31) & (1 << PIX_CCE_SHIFT);
  //
  if(TA_PrioMode == 2 || TA_CCMode == 2)
   pbor &= *(const int16*)((const uint8*)sfcode_lut + (dcc & 0xE));
 }

 if(!TA_igntp && !opaque)
  pbor = 0;

 return pbor | ((uint64)rgb24 << PIX_RGB_SHIFT);
}

template<bool TA_bmen, unsigned TA_bpp, bool TA_isrgb, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode>
void T_DrawNBG(const unsigned n, uint64* bgbuf, const unsigned w, const uint32 pix_base_or)
{
 assert(n < 2);
 //
 //
 const bool VCSEn = ((SCRCTL >> (n << 3)) & 0x1) && !(MZCTL & (1U << n));
 //
 TileFetcher<false> tf;
 uint32 xcinc;
 uint32 xc;
 uint32 iy;
 int16 sfcode_lut[8];

 tf.CRAOffs = CRAMAddrOffs_NBG[n] << 8;
 //
 tf.BMSCC = ((BMPNA >> (4 + (n << 3))) & 1);
 tf.BMSPR = ((BMPNA >> (5 + (n << 3))) & 1);
 tf.BMPalNo = ((BMPNA >> (0 + (n << 3))) & 0x7) << 4;
 tf.BMSize = ((CHCTLA >> (2 + (n << 3))) & 0x3);
 //
 tf.PlaneSize = (PLSZ >> (n << 1)) & 0x3;
 tf.PNDSize = (PNCN[n] >> 15) & 1;	// 0 = 2 words, 1 = 1 word
 tf.CharSize = ((CHCTLA >> (0 + (n << 3))) & 1);
 tf.AuxMode = (PNCN[n] >> 14) & 1;
 tf.Supp = (PNCN[n] & 0x3FF); // Supplement bits when PNDSize == 1
 //
 tf.Start(*this, n, TA_bmen, (MPOFN >> (n << 2)) & 0x7, MapRegs[n]);

 MakeSFCodeLUT<TA_PrioMode, TA_CCMode>(n, sfcode_lut);

 xc = CurXScrollIF[n];
 iy = (CurYScrollIF[n] + MosEff_YCoordAccum[n]) >> 8;
 xcinc = CurXCoordInc[n];

 //if(line == 64)
 // printf("Mega %d: planesize=0x%1x charsize=%d pndsize=%d(auxmode=%d,supp=0x%04x) bpp=%d/%d ccmode=0x%04x SFSEL=0x%04x SFCODE=0x%04x SFCCMD=0x%04x\n", n, PlaneSize, CharSize, PNDSize, AuxMode, Supp, TA_bpp, TA_isrgb, TA_CCMode, SFSEL, SFCODE, SFCCMD);

 //printf("Mega %d %02x %d --- %04x %04x -- %04x --- lsa=0x%06x vcsa=0x%06x --- imode=0x%01x\n", TA_bpp, BMSize, w, xcinc, ycinc, SCRCTL, LineScrollAddr[n], VCScrollAddr, InterlaceMode);

 // Map: 2x2 planes
 // Plane: 1x1, 2x1, or 2x2 pages
 // Page: 64x64 cells
 // Character: 1x1, 2x2 cells
 // Cell: 8x8 dots
 uint32 prev_ix = ~0U;

 if(((ZMCTL >> (n << 3)) & 0x3) && VCSEn)
 {
  for(unsigned i = 0; MDFN_LIKELY(i < w); i++)
  {
   const uint32 ix = xc >> 8;
   iy = LB.vcscr[n][i >> 3];
   tf.Fetch<TA_bpp>(TA_bmen, ix, iy);
   //
   //
   //
   bgbuf[i] = MakeNBGRBGPix<TA_bmen, TA_bpp, TA_isrgb, TA_igntp, TA_PrioMode, TA_CCMode>(tf, pix_base_or, sfcode_lut, ix, iy);
   xc += xcinc;
  }
 }
 else
 {
  for(unsigned i = 0; MDFN_LIKELY(i < w); i++)
  {
   const uint32 ix = xc >> 8;

   if((ix >> 3) != prev_ix)
   {
    prev_ix = ix >> 3;
    //
    if(VCSEn)
     iy = LB.vcscr[n][(i + 7) >> 3];

    tf.Fetch<TA_bpp>(TA_bmen, ix, iy);
   }
   //
   //
   //
   bgbuf[i] = MakeNBGRBGPix<TA_bmen, TA_bpp, TA_isrgb, TA_igntp, TA_PrioMode, TA_CCMode>(tf, pix_base_or, sfcode_lut, ix, iy);
   xc += xcinc;
  }
 }
}

static void (LineRenderer::*const DrawNBG[2 /*bitmap enable*/][5/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(const unsigned n, uint64* bgbuf, const unsigned w, const uint32 pix_base_or);

template<bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode>
INLINE uint64 MakeNBG23Pix(uint32 dcc, uint32 pbor, const int16* sfcode_lut, uint32 colcacheoffs)
{
 uint32 rgb24;

 rgb24 = ColorCache[(colcacheoffs + dcc) & 2047];

 if(TA_CCMode == 3)
  pbor |= ((int32)rgb24 >> 31) & (1 << PIX_CCE_SHIFT);

 if(TA_PrioMode == 2 || TA_CCMode == 2)
  pbor &= *(const int16*)((const uint8*)sfcode_lut + (dcc & 0xE));

 if(!TA_igntp && !dcc)
  pbor = 0;

 return pbor + ((uint64)rgb24 << PIX_RGB_SHIFT);
}

//
// CCMode will be forced to 0 in the effective instantiation if corresponding NBG CCE bit in CCCTL is 0.
//
template<unsigned TA_bpp, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode>
void T_DrawNBG23(const unsigned n, uint64* bgbuf, const unsigned w, const uint32 pix_base_or)
{
 assert(n >= 2);
 TileFetcher<false> tf;
 int16 sfcode_lut[8];
 unsigned tc = 1 + (w >> 3);
 const unsigned xscr = XScrollI[n];
 const unsigned yscr = MosEff_NBG23_YCounter[n & 1];
 unsigned tx;

 tf.CRAOffs = CRAMAddrOffs_NBG[n] << 8;
 //
 tf.PlaneSize = (PLSZ >> (n << 1)) & 0x3;
 tf.PNDSize = (PNCN[n] >> 15) & 1;	// 0 = 2 words, 1 = 1 word
 tf.CharSize = ((CHCTLB >> (0 + ((n & 1) << 2))) & 1);
 tf.AuxMode = (PNCN[n] >> 14) & 1;
 tf.Supp = (PNCN[n] & 0x3FF); // Supplement bits when PNDSize == 1
 //
 tf.Start(*this, n, false, (MPOFN >> (n << 2)) & 0x7, MapRegs[n]);

 MakeSFCodeLUT<TA_PrioMode, TA_CCMode>(n, sfcode_lut);

 bgbuf -= xscr & 0x7;
 tx = xscr >> 3;

 //
 // Layer offset kludges
 //
 // Note: When/If adding new kludges, check that the NT and CG fetches for the layer each occur only in one bank, to safely handle other cases may require something more complex.
 // printf("(TA_bpp == %d && n == %d && VRAM_Mode == 0x%01x && (HRes & 0x6) == 0x%01x && MDFN_de64lsb(VCPRegs[0]) == 0x%016llxULL && MDFN_de64lsb(VCPRegs[1]) == 0x%016llxULL && MDFN_de64lsb(VCPRegs[2]) == 0x%016llxULL && MDFN_de64lsb(VCPRegs[3]) == 0x%016llxULL) || \n", TA_bpp, n, VRAM_Mode, HRes & 0x6, (unsigned long long)MDFN_de64lsb(VCPRegs[0]), (unsigned long long)MDFN_de64lsb(VCPRegs[1]), (unsigned long long)MDFN_de64lsb(VCPRegs[2]), (unsigned long long)MDFN_de64lsb(VCPRegs[3]));
 const uint32 lok_modestuff = (VRAM_Mode << 0) | ((HRes & 0x6) << 1) | (tf.PNDSize << 4) | (tf.CharSize << 5);
 //if(HRes & 0x6)
 // printf("(TA_bpp == %u && n == %u && lok_modestuff == 0x%02x && MDFN_de32lsb(VCPRegs[0]) == 0x%08x && MDFN_de32lsb(VCPRegs[1]) == 0x%08x && MDFN_de32lsb(VCPRegs[2]) == 0x%08x && MDFN_de32lsb(VCPRegs[3]) == 0x%08x) || \n", TA_bpp, n, lok_modestuff, MDFN_de32lsb(VCPRegs[0]), MDFN_de32lsb(VCPRegs[1]), MDFN_de32lsb(VCPRegs[2]), MDFN_de32lsb(VCPRegs[3]));

 if(MDFN_UNLIKELY(
  /* Akumajou Dracula X */ (TA_bpp == 4 && n == 3 && VRAM_Mode == 0x2 && (HRes & 0x6) == 0x0 && MDFN_de64lsb(VCPRegs[0]) == 0x0f0f070406060505ULL && MDFN_de64lsb(VCPRegs[1]) == 0x0f0f0f0f0f0f0f0fULL && MDFN_de64lsb(VCPRegs[2]) == 0x0f0f03000f0f0201ULL && MDFN_de64lsb(VCPRegs[3]) == 0x0f0f0f0f0f0f0f0fULL) ||
  /* Alien Trilogy      */ (TA_bpp == 4 && n == 3 && VRAM_Mode == 0x2 && (HRes & 0x6) == 0x0 && MDFN_de64lsb(VCPRegs[0]) == 0x07050f0f0f0f0606ULL && MDFN_de64lsb(VCPRegs[1]) == 0x0f0f0f0f0f0f0f0fULL && MDFN_de64lsb(VCPRegs[2]) == 0x0f0f0f0f0f0f0f0fULL && MDFN_de64lsb(VCPRegs[3]) == 0x0f0103020f0f0f0fULL) ||
  /* Daytona USA CCE    */ (TA_bpp == 4 && n == 2 && VRAM_Mode == 0x3 && (HRes & 0x6) == 0x0 && MDFN_de64lsb(VCPRegs[0]) == 0x0f0f0f0f00000404ULL && MDFN_de64lsb(VCPRegs[1]) == 0x0f0f0f060f0f0f0fULL && MDFN_de64lsb(VCPRegs[2]) == 0x0f0f0f0f0505070fULL && MDFN_de64lsb(VCPRegs[3]) == 0x0f0f03020f010f00ULL) ||
  /* Fighters Megamix   */ (TA_bpp == 4           && lok_modestuff == 0x17 && MDFN_de32lsb(VCPRegs[0]) == 0x0e0f0706 && MDFN_de32lsb(VCPRegs[1]) == 0x05050404 && MDFN_de32lsb(VCPRegs[2]) == 0x03020100 && MDFN_de32lsb(VCPRegs[3]) == 0x0f0f0f0f) ||
  /* Fighters Megamix   */ (TA_bpp == 4 && n == 2 && lok_modestuff == 0x17 && MDFN_de32lsb(VCPRegs[0]) == 0x0e0e0e06 && MDFN_de32lsb(VCPRegs[1]) == 0x0e0e0404 && MDFN_de32lsb(VCPRegs[2]) == 0x0e0e0200 && MDFN_de32lsb(VCPRegs[3]) == 0x0e0e0e0e) ||
  /* Fighters Megamix   */ (TA_bpp == 4 && n == 2 && lok_modestuff == 0x17 && MDFN_de32lsb(VCPRegs[0]) == 0x0f050506 && MDFN_de32lsb(VCPRegs[1]) == 0x0f0f0f04 && MDFN_de32lsb(VCPRegs[2]) == 0x0f020100 && MDFN_de32lsb(VCPRegs[3]) == 0x0f0f0f0f) ||
  /* Fighters Megamix   */ (TA_bpp == 4 && n == 2 && lok_modestuff == 0x17 && MDFN_de32lsb(VCPRegs[0]) == 0x0e0f0f06 && MDFN_de32lsb(VCPRegs[1]) == 0x0e050504 && MDFN_de32lsb(VCPRegs[2]) == 0x0e020100 && MDFN_de32lsb(VCPRegs[3]) == 0x0e0f0f0f) ||
  0))
 {
  for(unsigned i = 0; i < 8; i++)
   *bgbuf++ = 0;
  tc--;
 }

 while(MDFN_LIKELY(tc--))
 {
  uint32 pbor = pix_base_or;

  tf.Fetch<TA_bpp>(false, tx << 3, yscr);

  if(TA_CCMode == 1 || TA_CCMode == 2)
   pbor |= (tf.scc << PIX_CCE_SHIFT);

  if(TA_PrioMode == 1 || TA_PrioMode == 2)
   pbor |= (tf.spr << PIX_PRIO_SHIFT);
  //
  //
  #define mbp MakeNBG23Pix<TA_igntp, TA_PrioMode, TA_CCMode>

  if(TA_bpp == 8)
  {
   if(tf.cellx_xor & 0x7)
   {
    bgbuf[7] = mbp((uint8)(tf.tile_vrb[0] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[6] = mbp((uint8)(tf.tile_vrb[0] >>  0), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[5] = mbp((uint8)(tf.tile_vrb[1] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[4] = mbp((uint8)(tf.tile_vrb[1] >>  0), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[3] = mbp((uint8)(tf.tile_vrb[2] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[2] = mbp((uint8)(tf.tile_vrb[2] >>  0), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[1] = mbp((uint8)(tf.tile_vrb[3] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[0] = mbp((uint8)(tf.tile_vrb[3] >>  0), /**/pbor, sfcode_lut, tf.pcco);
   }
   else
   {
    bgbuf[0] = mbp((uint8)(tf.tile_vrb[0] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[1] = mbp((uint8)(tf.tile_vrb[0] >>  0), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[2] = mbp((uint8)(tf.tile_vrb[1] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[3] = mbp((uint8)(tf.tile_vrb[1] >>  0), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[4] = mbp((uint8)(tf.tile_vrb[2] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[5] = mbp((uint8)(tf.tile_vrb[2] >>  0), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[6] = mbp((uint8)(tf.tile_vrb[3] >>  8), /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[7] = mbp((uint8)(tf.tile_vrb[3] >>  0), /**/pbor, sfcode_lut, tf.pcco);
   }
  }
  else
  {
   if(tf.cellx_xor & 0x7)
   {
    bgbuf[7] = mbp((tf.tile_vrb[0] >>  12),       /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[6] = mbp((tf.tile_vrb[0] >>   8) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[5] = mbp((tf.tile_vrb[0] >>   4) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[4] = mbp((tf.tile_vrb[0] >>   0) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[3] = mbp((tf.tile_vrb[1] >>  12),       /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[2] = mbp((tf.tile_vrb[1] >>   8) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[1] = mbp((tf.tile_vrb[1] >>   4) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[0] = mbp((tf.tile_vrb[1] >>   0) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
   }
   else
   {
    bgbuf[0] = mbp((tf.tile_vrb[0] >>  12),       /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[1] = mbp((tf.tile_vrb[0] >>   8) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[2] = mbp((tf.tile_vrb[0] >>   4) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[3] = mbp((tf.tile_vrb[0] >>   0) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[4] = mbp((tf.tile_vrb[1] >>  12),       /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[5] = mbp((tf.tile_vrb[1] >>   8) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[6] = mbp((tf.tile_vrb[1] >>   4) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
    bgbuf[7] = mbp((tf.tile_vrb[1] >>   0) & 0xF, /**/pbor, sfcode_lut, tf.pcco);
   }
  }

  //
  //
  //
  tx++;
  bgbuf += 8;
 }
 #undef mbp
}

static void (LineRenderer::*const DrawNBG23[2/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(const unsigned n, uint64* bgbuf, const unsigned w, const uint32 pix_base_or);

INLINE uint32 GetCoeffAddr(const unsigned i, uint32 offset)
{
 const uint32 src_mask = (CRKTE ? 0x3FF : 0x3FFFF);

 offset >>= 10;
 offset <<= !(KTCTL[i] & 0x2);
 offset &= src_mask;

 return offset;
}

INLINE uint32 ReadCoeff(const unsigned i, const uint32 addr)
{
 const uint16* src = (CRKTE ? &CRAM[0x400] : VRAM);
 uint32 coeff;

 if(KTCTL[i] & 0x2)
 {
  const uint16 tmp = src[addr];
  coeff = (sign_x_to_s32(21, tmp << 6) & 0x00FFFFFF) | ((tmp & 0x8000) << 16);
  //printf("%d Coeff %08x, %04x -- %08x\n", i, offset, tmp, coeff);
 }
 else
 {
  const uint16* ea = &src[addr];
  coeff = (ea[0] << 16) | ea[1];
 }

 return coeff;
}

// Coefficient table reading can (temporarily) override kx, ky, and/or Xp
//
// When RBG1 is enabled, line color screen uses rotation parameter A coefficient table
//
// RBG1 always uses MSB of coefficient data as transparent bit.
//
// RBG1 requires RPMD == 0, or else bad things happen?

template<typename T>
void SetupRotVars(const T* rs, const unsigned rbg_w)
{
 const uint8 EffRPMD = ((BGON & 0x20) ? 0 : RPMD);

 if(EffRPMD < 2)
 {
  for(unsigned x = 0; MDFN_LIKELY(x < rbg_w); x++)
   LB.rotabsel[x] = RPMD;
 }
 else if(EffRPMD == 3)
  GetWinRotAB();

 //
 //
 //

 for(unsigned i = 0; i < 2; i++)
 {
  auto& r = LB.rotv[i];

  r.Xsp = rs[i].Xsp;
  r.Ysp = rs[i].Ysp;
  r.Xp = rs[i].Xp;
  r.Yp = rs[i].Yp;
  r.dX = rs[i].dX;
  r.dY = rs[i].dY;
  r.kx = rs[i].kx;
  r.ky = rs[i].ky;

  LB.rotv[i].tf.BMSCC = ((BMPNB >> 4) & 1);
  LB.rotv[i].tf.BMSPR = ((BMPNB >> 5) & 1);
  LB.rotv[i].tf.BMPalNo = ((BMPNB >> 0) & 0x7) << 4;
  LB.rotv[i].tf.BMSize = ((CHCTLB >> 10) & 0x1);

  //
  //
  //
  //
  //
  //
  if((BGON & 0x20) && i)
  {
   LB.rotv[1].tf.CRAOffs = CRAMAddrOffs_NBG[0] << 8;
   LB.rotv[1].tf.PNDSize = (PNCN[0] >> 15) & 1;
   LB.rotv[1].tf.CharSize = ((CHCTLA >> 0) & 1);
   LB.rotv[1].tf.AuxMode = (PNCN[0] >> 14) & 1;
   LB.rotv[1].tf.Supp = (PNCN[0] & 0x3FF);
  }
  else
  {
   LB.rotv[i].tf.CRAOffs = CRAMAddrOffs_RBG0 << 8;
   LB.rotv[i].tf.PNDSize = (PNCNR >> 15) & 1;
   LB.rotv[i].tf.CharSize = ((CHCTLB >> 8) & 1);
   LB.rotv[i].tf.AuxMode = (PNCNR >> 14) & 1;
   LB.rotv[i].tf.Supp = (PNCNR & 0x3FF);
  }
  LB.rotv[i].tf.PlaneSize = (PLSZ >> ( 8 + (i << 2))) & 0x3;
  LB.rotv[i].tf.PlaneOver = (PLSZ >> (10 + (i << 2))) & 0x3;
  LB.rotv[i].tf.PlaneOverChar = OVPNR[i];
  LB.rotv[i].tf.Start(*this, 4 + i, !i && ((CHCTLB >> 9) & 1), (MPOFR >> (i << 2)) & 0x7, RotMapRegs[i]);
 }

 //
 //
 //
 {
  bool bank_tab[4];

  for(unsigned i = 0; i < 4; i++)
   bank_tab[i] = ((RDBS_Mode >> (i << 1)) & 0x3) == RDBS_COEFF;
  //
  if(!(VRAM_Mode & 0x1))
   bank_tab[1] = bank_tab[0];

  if(!(VRAM_Mode & 0x2))
   bank_tab[3] = bank_tab[2];
  //
  // If CRKTE is 1, or the setting in RDBS for an active bank field is 0x1(COEFF), per-dot mode will be enabled.
  //
  // If the bank to read the coefficient from is not configured for coefficient reads, it should be treated as
  // if the value 0 were read.
  //
  // RBG1 being enabled doesn't seem to affect the calculation for determining if per-dot mode is enabled
  // or not, but having a coefficient read in bank B0/B1 with RBG1 enabled resulted in unstable,
  // inconsistent behavior in tests.  Reluctant to test further as it may be a sign of a potentially
  // damaging electrical conflict inside the VDP2.
  //
  const uint32 perdot_mask = (CRKTE || bank_tab[0] || bank_tab[1] || bank_tab[2] || bank_tab[3]) - 1;

/*
  //
  // Disable RBG1 handling here until inconsistencies across different test runs can be accounted for.
  //
  if(BGON & 0x20)
  {
   bank_tab[2] = false;
   //bank_tab[3] = false;
  }
*/
  //
  if(CRKTE)
   bank_tab[0] = bank_tab[1] = bank_tab[2] = bank_tab[3] = true;

  if(MDFN_UNLIKELY(RotHires))
  {
   memcpy(WideRot.bank_tab, bank_tab, sizeof(bank_tab));
   WideRot.perdot = !perdot_mask;
  }
  //
  //
  LB.rotv[0].use_coeff = (bool)(KTCTL[0] & 0x1);
  LB.rotv[1].use_coeff = (bool)(KTCTL[1] & 0x1);

  uint32 coeff[2];

  for(unsigned i = 0; i < 2; i++)
   LB.rotv[i].base_coeff = coeff[i] = ReadCoeff(i, GetCoeffAddr(i, rs[i].KAstAccum));

  //if(grumpus == 8)
  // printf("BankTab: %d %d %d %d, UC: %d %d, Coeff: @0x%05x=0x%08x @0x%05x=0x%08x, DKAx: %f %f\n", bank_tab[0], bank_tab[1], bank_tab[2], bank_tab[3], LB.rotv[0].use_coeff, LB.rotv[1].use_coeff, GetCoeffAddr(0, rs[0].KAstAccum), coeff[0], GetCoeffAddr(1, rs[1].KAstAccum), coeff[1], rs[0].DKAx / 1024.0, rs[1].DKAx / 1024.0);

  for(unsigned x = 0; MDFN_LIKELY(x < rbg_w); x++)
  {
   const unsigned i = ((EffRPMD == 2) ? 0 : LB.rotabsel[x]);
   const uint32 addr = GetCoeffAddr(i, rs[i].KAstAccum + (x * rs[i].DKAx));

#if 0
   if(!perdot_mask && !(bank_tab[addr >> 16]) && coeff[i])
    printf("BORP: %d %08x\n", i, coeff[i]);
#endif

   coeff[i] &= perdot_mask;
   if(bank_tab[addr >> 16])
    coeff[i] = ReadCoeff(i, addr);

   if(KTCTL[i] & 0x10)
    LB.lc[x] = (coeff[i] >> 24) & 0x7F;

   if(EffRPMD == 2)
   {
    uint32 tmp = coeff[0];

    LB.rotabsel[x] = tmp >> 31;

    if((int32)tmp < 0)
     tmp = coeff[1];

    LB.rotcoeff[x] = tmp;
   }
   else
    LB.rotcoeff[x] = coeff[i];
  }
 }
}

// const bool TA_bmen = ((rn == 1) ? false : ((CHCTLB >> 9) & 1));
template<bool TA_bmen, unsigned TA_bpp, bool TA_isrgb, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode>
void T_DrawRBG(const bool rn, uint64* bgbuf, const unsigned w, const uint32 pix_base_or)
{
 // Full color format selection for both RBG0 and RBG1
 // Bitmap only allowed for RBG0
 // RBG0 can use rot param A and B, RBG1 is fixed to rot param B
 // RBG1 shares setting bitfields with NBG0
 // 16 planes instead of 4 like with NBG*
 // Mosaic only has effect in the horizontal direction?
 //
 int16 sfcode_lut[8];

 MakeSFCodeLUT<TA_PrioMode, TA_CCMode>((rn ? 0 : 4), sfcode_lut);

 for(unsigned i = 0; MDFN_LIKELY(i < w); i++)
 {
  const unsigned ab = LB.rotabsel[i];
  auto& r = LB.rotv[ab];
  auto& tf = r.tf;
  uint32 Xp = r.Xp;
  int32 kx = r.kx;
  int32 ky = r.ky;
  bool rot_tp = false;

  if(r.use_coeff)
  {
   const uint32 coeff = (rn ? r.base_coeff : LB.rotcoeff[i]);

   rot_tp = ((int32)coeff < 0);

   const uint32 sext = sign_x_to_s32(24, coeff);
 
   switch((KTCTL[ab] >> 2) & 0x3)
   {
    case 0: kx = ky = sext; break;
    case 1: kx = sext; break;
    case 2: ky = sext; break;
    case 3: Xp = sext << 2; break;
   }
  }

  const uint32 ix = (  Xp + (uint32)(((int64)kx * (int32)(r.Xsp + (r.dX * i))) >> 16)) >> 10;
  const uint32 iy = (r.Yp + (uint32)(((int64)ky * (int32)(r.Ysp + (r.dY * i))) >> 16)) >> 10;

  rot_tp |= tf.Fetch<TA_bpp>(TA_bmen, ix, iy);

  LB.rotabsel[i] = rot_tp;
  //
  //
  //
  bgbuf[i] = MakeNBGRBGPix<TA_bmen, TA_bpp, TA_isrgb, TA_igntp, TA_PrioMode, TA_CCMode>(tf, pix_base_or, sfcode_lut, ix, iy);
 }
}

//template<unsigned TA_bpp, bool TA_isrgb, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode>
static void (LineRenderer::*const DrawRBG[2 /*bitmap enable*/][5/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(const bool rn, uint64* bgbuf, const unsigned w, const uint32 pix_base_or);

template<typename T>
INLINE void Doubleize(T* ptr, const int orig_len)
{
 for(int i = orig_len - 1; MDFN_LIKELY(i >= 0); i--)
 {
  auto tmp = *(ptr + i);

  *(ptr + (i << 1) + 0) = tmp;
  *(ptr + (i << 1) + 1) = tmp;
 }
}

void RBGPP(const unsigned layer, uint64* buf, const unsigned rbg_w)
{
 ApplyHMosaic(layer, buf, rbg_w);

 for(unsigned i = 0; i < rbg_w; i++)
 {
  uint64 tmp = buf[i];

  if(LB.rotabsel[i])
   tmp &= ~(uint64)0xFFFFFFFF;

  buf[i] = tmp;
 }

 if(HRes & 0x2)
  Doubleize(buf, rbg_w);

 ApplyWin(layer, buf);
}

//
// Enlarged rotation layer.
//

// The coefficient at a table position, as SetupRotVars() reads it.
INLINE int32 WideRotReadCoeff(const unsigned p, const uint32 accum, const bool per_line)
{
 const uint32 addr = GetCoeffAddr(p, accum);
 uint32 coeff = 0;

 if(per_line || WideRot.bank_tab[addr >> 16])
  coeff = ReadCoeff(p, addr);

 return ((int32)coeff < 0) ? (int32)WideRotNoCoeff : (int32)sign_x_to_s32(24, coeff);
}

//
// Coefficient in between two others, f = 0 ... 1.  Stays at the first one if the second is unusable, or so different that
// something begins or ends there.
//
// In perspective, the scale is in proportion to the distance, whose reciprocal changes evenly over the screen.  For other
// uses neighbors are close, and it makes no difference.
//
INLINE int32 WideRotMixCoeff(const int32 a, const int32 b, const double f, const bool is_position)
{
 if(a == b || f <= 0 || a == WideRotNoCoeff || b == WideRotNoCoeff)
  return a;

 if(is_position)	// Coefficient replaces Xp; .8
  return (std::abs(b - a) > (16 << 8)) ? a : (int32)(a + (b - a) * f);

 if(!a || !b || (a ^ b) < 0)
  return a;

 const int32 aa = std::abs(a), ab = std::abs(b);

 if(std::max<int32>(aa, ab) / 4 > std::min<int32>(aa, ab))
  return a;

 return (int32)((double)a * b / (b + f * ((double)a - b)));
}

INLINE bool WideRotSmooth(const int64 d1, const int64 d2)
{
 return std::abs(d1 - d2) <= (std::max<int64>(std::abs(d1), std::abs(d2)) / 2 + 16);
}

INLINE void WideRotGetLine(const VDP2Rend_LIB& lib, const unsigned p, WideRotLine* l)
{
 const auto& r = lib.rv[p];

 l->v[WR_XSP] = r.Xsp;
 l->v[WR_YSP] = r.Ysp;
 l->v[WR_XP] = r.Xp;
 l->v[WR_YP] = r.Yp;
 l->v[WR_DX] = r.dX;
 l->v[WR_DY] = r.dY;
 l->v[WR_KX] = r.kx;
 l->v[WR_KY] = r.ky;
 l->KA = r.KAstAccum;
 l->DKAx = r.DKAx;
}

INLINE void WideRotPredict(const VDP2Rend_LIB& lib, const unsigned p, const WideRotLine& l, WideRotLine* next)
{
 *next = l;
 next->v[WR_XSP] += lib.rv[p].dXspL;
 next->v[WR_YSP] += lib.rv[p].dYspL;
 next->KA += lib.rv[p].DKAst;
}

// Did the game change the parameters between the line before this one and this one?
INLINE bool WideRotChanged(const unsigned vdp2_line, const unsigned p)
{
 WideRotLine prev, pred, cur;

 WideRotGetLine(LIB[vdp2_line - 1], p, &prev);
 WideRotPredict(LIB[vdp2_line - 1], p, prev, &pred);
 WideRotGetLine(LIB[vdp2_line], p, &cur);

 // dXspL and dYspL are rounded.
 for(unsigned c = 0; c < WR_COUNT; c++)
 {
  if(std::abs((int64)pred.v[c] - cur.v[c]) > ((c == WR_XSP || c == WR_YSP) ? 2 : 0))
   return true;
 }

 return pred.KA != cur.KA || pred.DKAx != cur.DKAx;
}

//
// Parameters of this line, and of the next one.  The next line's aren't known yet, but unless the game intervenes they
// follow from this line's.  A game that changes them on one line(a split screen, say) has started something new, for
// which that's true as well.  If it does so line after line, the change from the previous line to this one is
// taken to go on, if it's an even one.
//
void WideRotGetLines(const unsigned vdp2_line, const unsigned p, WideRotLine* const l)
{

 WideRotGetLine(LIB[vdp2_line], p, &l[0]);
 WideRotPredict(LIB[vdp2_line], p, l[0], &l[1]);

 if(vdp2_line >= 2 && WideRotChanged(vdp2_line, p) && WideRotChanged(vdp2_line - 1, p))
 {
  WideRotLine p1, p2;
  bool smooth = true;

  WideRotGetLine(LIB[vdp2_line - 1], p, &p1);
  WideRotGetLine(LIB[vdp2_line - 2], p, &p2);

  for(unsigned c = 0; c < WR_COUNT; c++)
   smooth &= WideRotSmooth((int64)l[0].v[c] - p1.v[c], (int64)p1.v[c] - p2.v[c]);

  smooth &= WideRotSmooth((int32)(l[0].KA - p1.KA), (int32)(p1.KA - p2.KA));

  l[1] = l[0];

  if(smooth)
  {
   for(unsigned c = 0; c < WR_COUNT; c++)
    l[1].v[c] += l[0].v[c] - p1.v[c];

   l[1].KA += l[0].KA - p1.KA;
  }
 }
}

//
// Call after SetupRotVars(), and before DrawRBG().  rn as for DrawRBG(): 0 for RBG0, 1 for RBG1.  Adds
// the layer to WideRot.act if it has anything to draw on the line.
//
void WideRotSetup(const unsigned vdp2_line, const unsigned rbg_w, const bool rn, void (LineRenderer::*const draw)(WideRotLayer*), const uint32 pix_base_or, const uint32 prio_max)
{
 const uint8 EffRPMD = ((BGON & 0x20) ? 0 : RPMD);
 WideRotLayer* const wl = &WideRot.layer[rn];
 bool any = false;

 if((BGON & 0x20) && RPMD >= 2)
  return;

 wl->used[0] = wl->used[1] = false;
 wl->any_tp = false;

 for(unsigned x = 0; x < rbg_w; x++)
 {
  // RBG1 always uses parameter set B, with one coefficient per line.
  const unsigned p = rn ? 1 : LB.rotabsel[x];
  const bool tp = LB.rotv[p].use_coeff && (int32)(rn ? LB.rotv[p].base_coeff : LB.rotcoeff[x]) < 0;

  wl->ab[x] = p;
  wl->tp[x] = tp;
  wl->used[p] = true;
  wl->any_tp |= tp;
  any |= !tp;
 }

 if(!any)
  return;

 wl->uniform = !(wl->used[0] && wl->used[1]);

 for(unsigned p = 0; p < 2; p++)
 {
  if(!wl->used[p])
   continue;

  wl->rotv[p] = LB.rotv[p];
  WideRotGetLines(vdp2_line, p, wl->line[p]);

  if(!LB.rotv[p].use_coeff)
   continue;
  //
  // With the coefficient's MSB selecting the parameter set, set B's coefficient is read once per line.
  //
  const bool per_line = rn || !WideRot.perdot || (EffRPMD == 2 && p == 1);
  const bool is_position = ((KTCTL[p] >> 2) & 0x3) == 3;

  if(!per_line && wl->line[p][0].DKAx)
   wl->uniform = false;

  for(unsigned n = 0; n < 2; n++)
  {
   const WideRotLine& l = wl->line[p][n];
   const uint32 step = per_line ? 0 : l.DKAx;
   const bool frac = ((step | LIB[vdp2_line].rv[p].DKAst) & 0x3FF);	// Table position moves by fractions of an entry.
   uint32 accum = l.KA;

   for(unsigned x = 0; x <= rbg_w; x++, accum += step)
   {
    int32 k;

    if(x && !step)
     k = wl->k[p][n][0];
    else
    {
     k = WideRotReadCoeff(p, accum, per_line);

     if(frac && (accum & 0x3FF))
      k = WideRotMixCoeff(k, WideRotReadCoeff(p, accum + 0x400, per_line), (accum & 0x3FF) / 1024.0, is_position);
    }

    wl->k[p][n][x] = k;
   }
  }
 }

 wl->draw = draw;
 wl->pix_base_or = pix_base_or;
 wl->prio_max = prio_max << (PIX_PRIO_SHIFT - PIX_PRIO_TEST_SHIFT);
 wl->sf_layer = rn ? 0 : 4;
 wl->win_layer = rn ? WINLAYER_NBG0 : WINLAYER_RBG0;
 wl->buf = rn ? (LB.nbg[0] + 8) : LB.rbg0;

 WideRot.act[WideRot.act_count++] = wl;
}

//
// Map coordinates for the runs of output pixels, at q / den of the way from this line to the next.  nh is the number of
// output pixels per original pixel(before doubling for the high resolution modes); a template
// parameter so that there are no real divisions by it.
//
// The first output row and column of an original pixel are where the VDP2 takes its one sample, so a layer that's not
// zoomed or turned comes out as the original pixels, enlarged.  Without a coefficient table the same is arranged for
// layers that are mirrored or turned by right angles, whose samples go through the map backwards; with one, that would
// make the layer jump as it turns.
//
template<unsigned nh>
void WideRotCoords(WideRotLayer* const wl, const unsigned q, const unsigned den, const unsigned rbg_w)
{
 int64 v[2][WR_COUNT];
 auto& krow = WideRotKRow;
 uint32* const ix = wl->ix[WideRot.cur];
 uint32* const iy = wl->iy[WideRot.cur];
 const double f = (double)q / den;

 for(unsigned p = 0; p < 2; p++)
 {
  if(!wl->used[p])
   continue;

  const WideRotLine* const l = wl->line[p];

  for(unsigned c = 0; c < WR_COUNT; c++)
   v[p][c] = l[0].v[c] + ((int64)l[1].v[c] - l[0].v[c]) * (int32)q / (int32)den;

  if(wl->rotv[p].use_coeff)
  {
   const bool is_position = ((KTCTL[p] >> 2) & 0x3) == 3;

   for(unsigned x = 0; x <= (wl->uniform ? 0 : rbg_w); x++)
    krow[p][x] = WideRotMixCoeff(wl->k[p][0][x], wl->k[p][1][x], f, is_position);
  }
 }

 const auto apply_coeff = [this](const unsigned p, const int32 k, int64* Xp, int64* kx, int64* ky)
 {
  switch((KTCTL[p] >> 2) & 0x3)
  {
   case 0: *kx = *ky = k; break;
   case 1: *kx = k; break;
   case 2: *ky = k; break;
   case 3: *Xp = (int64)k * 4; break;
  }
 };

 if(wl->uniform)
 {
  const unsigned p = wl->used[1];
  const int64* const vp = v[p];
  int64 Xp = vp[WR_XP], kx = vp[WR_KX], ky = vp[WR_KY];

  if(wl->rotv[p].use_coeff)
   apply_coeff(p, krow[p][0], &Xp, &kx, &ky);

  // .30
  int64 u = (Xp * 65536 + kx * vp[WR_XSP]) * 16;
  int64 w = (vp[WR_YP] * 65536 + ky * vp[WR_YSP]) * 16;
  const int64 du = kx * vp[WR_DX] * 16 / (int32)nh;
  const int64 dw = ky * vp[WR_DY] * 16 / (int32)nh;

  if(!wl->rotv[p].use_coeff)
  {
   const WideRotLine* const l = wl->line[p];
   const int64 dul = (((int64)l[1].v[WR_XP] - l[0].v[WR_XP]) * 65536 + kx * ((int64)l[1].v[WR_XSP] - l[0].v[WR_XSP])) * 16;
   const int64 dwl = (((int64)l[1].v[WR_YP] - l[0].v[WR_YP]) * 65536 + ky * ((int64)l[1].v[WR_YSP] - l[0].v[WR_YSP])) * 16;

   u -= std::min<int64>(0, du) * (int32)(nh - 1) + std::min<int64>(0, dul) / (int32)den * (int32)(den - 1);
   w -= std::min<int64>(0, dw) * (int32)(nh - 1) + std::min<int64>(0, dwl) / (int32)den * (int32)(den - 1);
  }

  for(unsigned n = 0; n < WideRot.run_count; n++)
  {
   const unsigned bound = WideRot.runs[n][1];
   unsigned j = WideRot.runs[n][0];
   int64 uj = u + du * j;
   int64 wj = w + dw * j;

   for(; MDFN_LIKELY(j < bound); j++, uj += du, wj += dw)
   {
    ix[j] = (uint32)(uj >> 20) >> 10;
    iy[j] = (uint32)(wj >> 20) >> 10;
   }
  }
 }
 else
 {
  for(unsigned n = 0; n < WideRot.run_count; n++)
  {
   const unsigned bound = WideRot.runs[n][1];
   unsigned j = WideRot.runs[n][0];

   while(MDFN_LIKELY(j < bound))
   {
    const unsigned x = j / nh;
    const unsigned p = wl->ab[x];
    const bool use_coeff = wl->rotv[p].use_coeff;
    const int64* const vp = v[p];
    const int64 xsp = vp[WR_XSP] + vp[WR_DX] * x;
    const int64 ysp = vp[WR_YSP] + vp[WR_DY] * x;
    const int32 s_bound = std::min<unsigned>(nh, bound - x * nh);
    int32 s = j - x * nh;
    int64 Xp = vp[WR_XP], kx = vp[WR_KX], ky = vp[WR_KY];
    int64 k = 0, dk = 0;

    if(use_coeff)
    {
     k = krow[p][x];
     // Same tests as in between lines.
     dk = (WideRotMixCoeff(k, krow[p][x + 1], 1.0, ((KTCTL[p] >> 2) & 0x3) == 3) == k) ? 0 : (krow[p][x + 1] - k);
    }

    if(!dk)
    {
     if(use_coeff)
      apply_coeff(p, k, &Xp, &kx, &ky);

     const int64 u = Xp * 65536 + kx * xsp;
     const int64 w = vp[WR_YP] * 65536 + ky * ysp;
     const int64 du = kx * vp[WR_DX];
     const int64 dw = ky * vp[WR_DY];

     for(; s < s_bound; s++, j++)
     {
      ix[j] = (uint32)((u + du * s / (int32)nh) >> 16) >> 10;
      iy[j] = (uint32)((w + dw * s / (int32)nh) >> 16) >> 10;
     }
    }
    else
    {
     for(; s < s_bound; s++, j++)
     {
      apply_coeff(p, k + dk * s / (int32)nh, &Xp, &kx, &ky);

      ix[j] = (uint32)((Xp * 65536 + kx * xsp + kx * vp[WR_DX] * s / (int32)nh) >> 16) >> 10;
      iy[j] = (uint32)((vp[WR_YP] * 65536 + ky * ysp + ky * vp[WR_DY] * s / (int32)nh) >> 16) >> 10;
     }
    }
   }
  }
 }
}

// Entries that can't be seen are all the same.
INLINE uint64 WideRotNormalize(const uint64 pix)
{
 return ((uint32)pix & (0x7U << PIX_PRIO_SHIFT)) ? pix : 0;
}

// T_DrawRBG() for the runs of output pixels of one parameter set.
template<bool TA_bmen, unsigned TA_bpp, bool TA_isrgb, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode, bool TA_uniform>
INLINE void DrawWideRBGSet(WideRotLayer* const wl, const unsigned p, const int16* const sfcode_lut)
{
 TileFetcher<true> tf = wl->rotv[p].tf;	// A local copy is quite a bit faster.
 const uint32 pix_base_or = wl->pix_base_or;
 uint64* const row = wl->row;
 const uint32* const ixs = wl->ix[WideRot.cur];
 const uint32* const iys = wl->iy[WideRot.cur];
 uint32 last_ix = ~0U, last_iy = ~0U;
 bool rot_tp = false;
 uint64 pix = 0;

 for(unsigned n = 0; n < WideRot.run_count; n++)
 {
  const unsigned bound = WideRot.runs[n][1];

  for(unsigned j = WideRot.runs[n][0]; MDFN_LIKELY(j < bound); j++)
  {
   if(!TA_uniform && wl->p[j] != p)
    continue;

   const uint32 ix = ixs[j];
   const uint32 iy = iys[j];

   if(ix != last_ix || iy != last_iy)
   {
    if(((ix ^ last_ix) >> 3) || iy != last_iy)
     rot_tp = tf.template Fetch<TA_bpp>(TA_bmen, ix, iy);

    pix = MakeNBGRBGPix<TA_bmen, TA_bpp, TA_isrgb, TA_igntp, TA_PrioMode, TA_CCMode>(tf, pix_base_or, sfcode_lut, ix, iy);
    pix = rot_tp ? 0 : WideRotNormalize(pix);

    last_ix = ix;
    last_iy = iy;
   }

   row[j] = pix;
  }
 }
}

template<bool TA_bmen, unsigned TA_bpp, bool TA_isrgb, bool TA_igntp, unsigned TA_PrioMode, unsigned TA_CCMode>
void T_DrawWideRBG(WideRotLayer* const wl)
{
 int16 sfcode_lut[8];

 MakeSFCodeLUT<TA_PrioMode, TA_CCMode>(wl->sf_layer, sfcode_lut);

 if(wl->uniform)
  DrawWideRBGSet<TA_bmen, TA_bpp, TA_isrgb, TA_igntp, TA_PrioMode, TA_CCMode, true>(wl, wl->used[1], sfcode_lut);
 else
 {
  for(unsigned p = 0; p < 2; p++)
  {
   if(wl->used[p])
    DrawWideRBGSet<TA_bmen, TA_bpp, TA_isrgb, TA_igntp, TA_PrioMode, TA_CCMode, false>(wl, p, sfcode_lut);
  }
 }
}


// Same order as DrawRBG.
static void (LineRenderer::*const DrawWideRBG[2 /*bitmap enable*/][5/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(WideRotLayer* wl);

//
// Can the rotation layers make a difference to the picture at original pixel i, with this sprite pixel?  Not where something
// opaque that's not blended is above them, or where they're not displayed.
//
INLINE bool WideRotVisible(const unsigned i, const uint64 spr)
{
 const uint8 spr_prio = spr >> PIX_PRIO_TEST_SHIFT;
 const unsigned sw = WideRot.wide_sw ? ((spr >> PIX_SWBIT_SHIFT) & 1) : WideRot.sw[i];
 uint32 shown = 0;

 for(unsigned a = 0; a < WideRot.act_count; a++)
  shown |= (uint32)WideRot.act[a]->win[i][sw];

 if(!shown)
  return false;

 if(spr_prio >= WideRot.top_prio[i])
  return spr_prio < WideRot.prio_max || (spr & ((1U << PIX_CCE_SHIFT) | (1U << PIX_DOSHAD_SHIFT)));

 return !WideRot.top_hides[i];
}

//
// Before the rows of a line are mixed, while the line buffers still have the original resolution line: find the original
// pixels where the rotation layers can make a difference.
//
void WideRotPrepareMix(const unsigned w, const bool rbgdualen)
{
 const unsigned hr = (HRes & 0x2) >> 1;
 bool nbg_shown[4];	// Other scroll layers in the mix.

 for(unsigned n = 0; n < 4; n++)
  nbg_shown[n] = !rbgdualen && ((BGON >> n) & 1);

 if(BGON & 0x20)
  nbg_shown[0] = true;	// RBG1, unless:

 WideRot.prio_max = 0;

 for(unsigned a = 0; a < WideRot.act_count; a++)
 {
  WideRotLayer* const wl = WideRot.act[a];

  if(wl->win_layer == WINLAYER_NBG0)
   nbg_shown[0] = false;

  WideRot.prio_max = std::max<uint32>(WideRot.prio_max, wl->prio_max);

  MakeWinMasks(wl->win_layer, w, wl->win);

  for(unsigned i = 0; i < w; i++)
   wl->ref[i] = WideRotNormalize(wl->buf[i]);

  if(!wl->uniform)
  {
   const unsigned nh = OutScale << hr;

   for(unsigned x = 0; x < (w >> hr); x++)
    memset(&wl->p[x * nh], wl->ab[x], nh);
  }

  if(wl->any_tp)
  {
   for(unsigned i = 0; i < w; i++)
   {
    if(wl->tp[i >> hr])
    {
     wl->win[i][0] &= ~(uint64)0xFFFFFFFF;
     wl->win[i][1] &= ~(uint64)0xFFFFFFFF;
    }
   }
  }
 }

 //
 // The sprite window's effect on the other layers is worked out at the original resolution.  If one of them depends on it
 // too, it's likely to be shown where the rotation layer isn't, and the edges have to match.
 //
 WideRot.wide_sw = true;
 for(unsigned n = 0; n < 4; n++)
 {
  if(nbg_shown[n] && (WinControl[WINLAYER_NBG0 + n] & 0x20))
   WideRot.wide_sw = false;
 }

 for(unsigned i = 0; i < w; i++)
 {
  const uint64 spr = LB.spr[i];
  uint64 top = 0;
  uint8 top_prio = 0;

  WideRot.sw[i] = (spr >> PIX_SWBIT_SHIFT) & 1;

  for(int n = 3; n >= 0; n--)
  {
   if(!nbg_shown[n])
    continue;

   const uint64 pix = (LB.nbg[n] + 8)[i];
   const uint8 prio = pix >> PIX_PRIO_TEST_SHIFT;

   if(prio >= top_prio)
   {
    top = pix;
    top_prio = prio;
   }
  }

  WideRot.top_prio[i] = top_prio;
  WideRot.top_hides[i] = (top_prio > WideRot.prio_max) && !(top & (1U << PIX_CCE_SHIFT));
  WideRot.vis[i] = WideRotVisible(i, spr);
  //
  // As for a row with the original resolution line's sprite data.
  WideRot.same[i] = true;
  WideRot.need[i] = WideRot.vis[i];
  WideRot.keep[i] = true;
  WideRot.drawn[i] = false;
 }
}

// Call before DrawSpriteData()
INLINE void MakeSpriteCCLUT(void)
{
 const bool cce = ((CCCTL >> 6) & 1);

 for(unsigned pr = 0; pr < 8; pr++)
 {
  bool mask = false;

  switch(SpriteCCCond)
  {
   case 0: mask = (SpritePrioNum[pr] <= SpriteCCNum); break;
   case 1: mask = (SpritePrioNum[pr] == SpriteCCNum); break;
   case 2: mask = (SpritePrioNum[pr] >= SpriteCCNum); break;
  }
  SpriteCCLUT[pr] = (cce & mask) << PIX_CCE_SHIFT;
 }

 SpriteCC3Mask = 0;
 if(SpriteCCCond == 3 && cce)
  SpriteCC3Mask = 1U << PIX_CCE_SHIFT;
}

template<bool TA_HiRes, bool TA_TPShadSel, unsigned TA_SPCTL_Low>
void T_DrawSpriteData(const uint16* vdp1sb, const bool vdp1_hires8, unsigned w)
{
 const unsigned SpriteType = (TA_SPCTL_Low & 0xF);
 const bool SpriteWinEn = (TA_SPCTL_Low & 0x10);
 const bool SpriteColorMode = (TA_SPCTL_Low & 0x20);
 //
 const size_t cao = CRAMAddrOffs_Sprite << 8;
 uint32 spix_base_or = 0;

 spix_base_or |= ((ColorOffsEn >> 6) & 1) << PIX_COE_SHIFT;
 spix_base_or |= ((ColorOffsSel >> 6) & 1) << PIX_COSEL_SHIFT;
 spix_base_or |= ((LineColorEn >> 5/*5 here, not 6*/) & 1) << PIX_LCE_SHIFT;
 spix_base_or |= (((CCCTL >> 12) & 0x7) == 0x0) << PIX_GRAD_SHIFT;
 spix_base_or |= ((CCCTL >> 6) & 1) << PIX_LAYER_CCE_SHIFT;

 for(unsigned i = 0; MDFN_LIKELY(i < w); i++)
 {
  unsigned src;
  unsigned pr = 0, cc = 0;
  bool tp = false;
  uint64 spix;

  src = vdp1sb[i >> TA_HiRes];

  if(vdp1_hires8)
  {
   if(TA_HiRes)
    src = 0xFF00 | (src >> (((i & 1) ^ 1) << 3));
   else
    src = 0xFF00 | (src >> 8);
  }

  if(SpriteColorMode && (src & 0x8000))
  {
   spix = (uint64)rgb15_to_rgb24(src) << PIX_RGB_SHIFT;
   spix |= 1U << PIX_ISRGB_SHIFT;
   spix |= SpriteCC3Mask;

   if(SpriteType & 0x8)
    tp = !(src & 0xFF);
   else if(SpriteWinEn)
   {
    if(SpriteType >= 0x2 && SpriteType <= 0x7)
     tp = !(src & 0x7FFF);
   }
  }
  else
  {
   bool nshad = false;
   bool sd = false;
   unsigned dc;

   if(SpriteType & 0x8)
    src &= 0xFF;

   tp = !src;

   switch(SpriteType)
   {
     case 0x0:
	pr = (src >> 14) & 0x3;
	cc = (src >> 11) & 0x7;
	dc = src & 0x7FF;
	nshad = (dc == 0x7FE);
	break;

     case 0x1:
	pr = (src >> 13) & 0x7;
	cc = (src >> 11) & 0x3;
	dc = src & 0x7FF;
	nshad = (dc == 0x7FE);
	break;

     case 0x2:
	sd = (src >> 15) & 0x1;
	pr = (src >> 14) & 0x1;
	cc = (src >> 11) & 0x7;
	dc = src & 0x7FF;
	nshad = (dc == 0x7FE);
	break;

     case 0x3:
	sd = (src >> 15) & 0x1;
	pr = (src >> 13) & 0x3;
	cc = (src >> 11) & 0x3;
	dc = src & 0x7FF;
	nshad = (dc == 0x7FE);
	break;

     case 0x4:
	sd = (src >> 15) & 0x1;
	pr = (src >> 13) & 0x3;
	cc = (src >> 10) & 0x7;
	dc = src & 0x3FF;
	nshad = (dc == 0x3FE);
	break;

     case 0x5:
	sd = (src >> 15) & 0x1;
	pr = (src >> 12) & 0x7;
	cc = (src >> 11) & 0x1;
	dc = src & 0x7FF;
	nshad = (dc == 0x7FE);
	break;

     case 0x6:
	sd = (src >> 15) & 0x1;
	pr = (src >> 12) & 0x7;
	cc = (src >> 10) & 0x3;
	dc = src & 0x3FF;
	nshad = (dc == 0x3FE);
	break;

     case 0x7:
	sd = (src >> 15) & 0x1;
	pr = (src >> 12) & 0x7;
	cc = (src >>  9) & 0x7;
	dc = src & 0x1FF;
	nshad = (dc == 0x1FE);
	break;
     //
     //
     //
     case 0x8:
	pr = (src >> 7) & 0x1;
	dc = src & 0x7F;
	nshad = (dc == 0x7E);
	break;

     case 0x9:
	pr = (src >> 7) & 0x1;
	cc = (src >> 6) & 0x1;
	dc = src & 0x3F;
	nshad = (dc == 0x3E);
	break;

     case 0xA:
	pr = (src >> 6) & 0x3;
	dc = src & 0x3F;
	nshad = (dc == 0x3E);
	break;

     case 0xB:
	cc = (src >> 6) & 0x3;
	dc = src & 0x3F;
	nshad = (dc == 0x3E);
	break;
     //
     case 0xC:
	pr = (src >> 7) & 0x1;
	dc = src & 0xFF;
	nshad = (dc == 0xFE);
	break;

     case 0xD:
	pr = (src >> 7) & 0x1;
	cc = (src >> 6) & 0x1;
	dc = src & 0xFF;
	nshad = (dc == 0xFE);
	break;

     case 0xE:
	pr = (src >> 6) & 0x3;
	dc = src & 0xFF;
	nshad = (dc == 0xFE);
	break;

     case 0xF:
	cc = (src >> 6) & 0x3;
	dc = src & 0xFF;
	nshad = (dc == 0xFE);
	break;
   }
   //
   //
   //
   uint32 rgb24 = ColorCache[(cao + dc) & 0x7FF];

   spix = (uint64)rgb24 << PIX_RGB_SHIFT;

   spix |= ((int32)rgb24 >> 31) & SpriteCC3Mask;

   if(SpriteWinEn)	// Sprite window enable
    spix |= ((uint64)sd << PIX_SWBIT_SHIFT);

   if(nshad)
    spix |= 1 << PIX_DOSHAD_SHIFT;
   else
   {
    if(SpriteWinEn)
    {
     if(SpriteType >= 0x2 && SpriteType <= 0x7)
      tp = !(src & 0x7FFF);
    }
    else if(sd)
    {
     if(src & 0x7FFF)
      spix |= 1 << PIX_SELFSHAD_SHIFT;
     else if(TA_TPShadSel)
      spix |= 1 << PIX_DOSHAD_SHIFT;
     else
      tp = true;
    }
   }
  }

  spix |= spix_base_or;
  spix |= (tp ? 0 : SpritePrioNum[pr]) << PIX_PRIO_SHIFT;
  spix |= SpriteCCRatio[cc] << PIX_CCRATIO_SHIFT;
  spix |= SpriteCCLUT[pr];

  LB.spr[i] = spix;
 }
}

static void (LineRenderer::*const DrawSpriteData[2][2][0x40])(const uint16* vdp1sb, const bool vdp1_hires8, unsigned w);

//
// WideGather() for lines with enlarged rotation layers: draws them for the output pixels of the row that need it, and
// lists the pixels to mix.  DUAL if both are active.  src may be NULL, for the original resolution line's sprite data.  mrow: see the
// mesh mixing in DrawLine().
//
// A mixed pixel depends only on its place in the line, its sprite word and the layers' entries, and those only on their map
// coordinates.  So what's the same as in the last row is left alone.
//
// What becomes of a pixel changes from one to the next in much of the picture, too irregularly for branches to be
// predicted, hence the counters.
//
template<unsigned OS, bool HR, bool DUAL>
unsigned WideRotGather(const uint16* const src, const uint16* const mrow, const uint16* const sw_spr, const uint32* const mixed1x, const unsigned w, const unsigned q, const unsigned den)
{
 // The layers are needed for all pixels of meshes, whatever this one's sprite data is.
 const auto has_mesh = [mrow](const unsigned j0) { return mrow && (mrow[(j0 >> HR) >> 4] | mrow[((j0 + OS - 1) >> HR) >> 4]); };
 const auto add_run = [this](const unsigned j0)
 {
  unsigned& rc = WideRot.run_count;

  if(rc && WideRot.runs[rc - 1][1] == j0)
   WideRot.runs[rc - 1][1] = j0 + OS;
  else
  {
   WideRot.runs[rc][0] = j0;
   WideRot.runs[rc][1] = j0 + OS;
   rc++;
  }
 };
 const uint32 all = (1U << OS) - 1;
 // From bits by word of the row, to bits by output pixel of original pixel i.
 const auto pix_bits = [](const uint16* const word_bits, const unsigned i) -> uint32
 {
  const unsigned x0 = (i * OS) >> HR;
  const uint32 wb = (word_bits[x0 >> 4] | ((uint32)word_bits[(x0 >> 4) + 1] << 16)) >> (x0 & 0xF);

  if(!HR)
   return wb & ((1U << OS) - 1);

  uint32 ret = 0;

  for(unsigned s = 0; s < OS; s++)
   ret |= ((wb >> (((i * OS + s) >> 1) - x0)) & 1) << s;

  return ret;
 };
 unsigned cell_count = 0;
 unsigned k = 0;
 unsigned dc = 0;
 uint32 any_diff = 0;
 //
 // Of original pixel i's output pixels, those in changed are different from the last row's; lists those of them that are in listed, and
 // gives the others the 1x line's mixed pixel.  again: same as the pixel to the left.
 //
 const auto put = [&](const unsigned i, const uint32 changed, uint32 listed, uint32 again)
 {
  const unsigned j0 = i * OS;

  listed &= changed;
  again &= listed << 1;

  WideFill<OS>(&WideRowPix[j0], changed & ~listed, mixed1x[i]);

  for(; listed; listed &= listed - 1)
  {
   const unsigned s = MDFN_tzcount32(listed);
   const unsigned rep = (again >> s) & 1;

   WideComp.word[k] = src ? src[(j0 + s) >> HR] : 0;
   WideComp.i[k] = i;
   WideComp.j[k] = j0 + s;
   k += rep ^ 1;

   WideComp.dup_j[dc] = j0 + s;
   WideComp.dup_m[dc] = k - 1;
   dc += rep;
  }
 };
 const auto left_same = [&](const unsigned i) -> uint32
 {
  uint32 ret = ~pix_bits(WideRot.left_diff, i);

  if(HR)	// Two output pixels for each word.
   ret |= (i * OS & 1) ? 0x55 : 0xAA;

  return ret & ~(uint32)1;
 };

 if(src)
 {
  const unsigned sw = (w * OS) >> HR;	// Always a multiple of 16.

  for(unsigned x = 0; x < sw; x += 16)
   any_diff |= WideRot.last_diff[x >> 4] = WideDiff16(&src[x], &WideRowWord[x]);

  if(any_diff)
  {
   memcpy(WideRowWord, src, sw * sizeof(uint16));

   for(unsigned x = 0; x < sw; x += 16)
   {
    WideRot.ref_diff[x >> 4] = WideDiff16(&WideRowWord[x], &WideRefWord[x]);
    WideRot.left_diff[x >> 4] = x ? WideDiff16(&WideRowWord[x], &WideRowWord[x - 1]) : (WideDiff16(&WideRowWord[1], &WideRowWord[0]) << 1);
   }
  }
 }

 //
 // Where the sprite data isn't the last row's, find out if the layers can make a difference with it.  Most of what's not the
 // original resolution line's is detail in textures, which hides the layers as well as that does.
 //
 if(any_diff)
 {
  unsigned ac = 0;

  for(unsigned i = 0; i < w; i++)
  {
   if(!pix_bits(WideRot.last_diff, i))
    continue;

   const uint32 ref_diff = pix_bits(WideRot.ref_diff, i);

   WideRot.same[i] = !ref_diff;
   WideRot.need[i] = (ref_diff != all) & WideRot.vis[i];

   for(uint32 look = ref_diff & ~left_same(i); look; look &= look - 1)
   {
    WideComp.word[ac] = src[(i * OS + MDFN_tzcount32(look)) >> HR];
    WideComp.i[ac] = i;
    ac++;
   }
  }

  if(ac)
  {
   (this->*DrawSpriteData[0][(SDCTL >> 8) & 0x1][SPCTL_Low])(WideComp.word, false, ac);

   for(unsigned a = 0; a < ac; a++)
   {
    const unsigned i = WideComp.i[a];

    WideRot.need[i] |= WideRotVisible(i, LB.spr[a] & WideWinMask[i][(LB.spr[a] >> PIX_SWBIT_SHIFT) & 1]);
   }
  }
 }

 //
 // List what to mix where the layers don't matter, and where they do, find out what to draw.
 //
 WideRot.run_count = 0;

 for(unsigned i = 0; i < w; i++)
 {
  const unsigned j0 = i * OS;
  const bool need = WideRot.need[i] || has_mesh(j0);
  const uint32 diff = any_diff ? pix_bits(WideRot.last_diff, i) : 0;

  if(need)
  {
   add_run(j0);
   WideRot.cells[cell_count] = i;
   WideRot.cell_diff[cell_count] = WideRot.drawn[i] ? diff : all;
   cell_count++;
  }
  else if(diff || !WideRot.keep[i])
  {
   for(unsigned a = 0; a <= (unsigned)DUAL; a++)
    memset(&WideRot.act[a]->row[j0], 0, OS * sizeof(uint64));

   if(WideRot.same[i])
    put(i, WideRot.keep[i] ? diff : all, 0, 0);
   else
    put(i, WideRot.keep[i] ? diff : all, pix_bits(WideRot.ref_diff, i), left_same(i));
  }
  WideRot.keep[i] = !need;
  WideRot.drawn[i] = need;
 }

 if(cell_count)
 {
  const int64 t0 = PerfTime();
  unsigned nc = 0;

  WideRot.cur ^= 1;

  for(unsigned a = 0; a <= (unsigned)DUAL; a++)
   WideRotCoords<(OS << HR)>(WideRot.act[a], q, den, w >> HR);

  WideRot.run_count = 0;

  for(unsigned c = 0; c < cell_count; c++)
  {
   const unsigned i = WideRot.cells[c];
   const uint32 diff = WideRot.cell_diff[c];
   const unsigned j0 = i * OS;
   uint32 moved = 0;

   for(unsigned a = 0; a <= (unsigned)DUAL; a++)
   {
    const WideRotLayer* const wl = WideRot.act[a];

    for(unsigned s = 0; s < OS; s++)
     moved |= (wl->ix[0][j0 + s] ^ wl->ix[1][j0 + s]) | (wl->iy[0][j0 + s] ^ wl->iy[1][j0 + s]);
   }

   const bool draw = moved || diff == all;

   if(!draw && !diff)
    continue;

   if(draw)
   {
    for(unsigned a = 0; a <= (unsigned)DUAL; a++)
     memcpy(&WideRot.act[a]->before[j0], &WideRot.act[a]->row[j0], OS * sizeof(uint64));

    add_run(j0);
   }

   WideRot.cells[nc] = i;
   WideRot.cell_diff[nc] = diff;
   WideRot.cell_drawn[nc] = draw;
   nc++;
  }
  cell_count = nc;

  for(unsigned a = 0; a <= (unsigned)DUAL; a++)
   (this->*WideRot.act[a]->draw)(WideRot.act[a]);

  WideT[7] += PerfTime() - t0;
 }

 for(unsigned c = 0; c < cell_count; c++)
 {
  const unsigned i = WideRot.cells[c];
  const unsigned j0 = i * OS;
  uint32 changed = WideRot.cell_diff[c];
  uint32 again = ~(uint32)1;
  uint32 listed = 0;

  for(unsigned a = 0; a <= (unsigned)DUAL; a++)
  {
   const WideRotLayer* const wl = WideRot.act[a];
   const uint64* const row = &wl->row[j0];
   const uint64 win = wl->win[i][WideRot.sw[i]];

   // The row's entries are normalized, and the windows take away either all of the lower half, or nothing of the priority.
   listed |= ~WideEqual<OS>(row, (uint32)win ? win : 0, wl->ref[i]);
   again &= WideEqual<OS>(row + 1, row) << 1;

   if(WideRot.cell_drawn[c])
    changed |= ~WideEqual<OS>(row, &wl->before[j0]);
  }

  if(!WideRot.vis[i])
   listed = 0;

  if(!WideRot.same[i])
  {
   listed |= pix_bits(WideRot.ref_diff, i);
   again &= left_same(i);
  }

  put(i, changed & all, listed, again);
 }

 WideComp.dup_count = dc;

 return k;
}

static unsigned (LineRenderer::*const WideRotGatherTab[OutScaleMax - 1][2][2])(const uint16*, const uint16*, const uint16*, const uint32*, const unsigned, const unsigned, const unsigned);

// Puts the rotation layers' entries for the first count pixels in WideComp into the line buffers, with the windows applied.
// Call with the sprite entries in place.
void WideRotPutPix(const unsigned count)
{
 for(unsigned a = 0; a < WideRot.act_count; a++)
 {
  const WideRotLayer* const wl = WideRot.act[a];

  for(unsigned m = 0; m < count; m++)
  {
   const unsigned i = WideComp.i[m];

   wl->buf[m] = wl->row[WideComp.j[m]] & wl->win[i][WideRot.wide_sw ? ((LB.spr[m] >> PIX_SWBIT_SHIFT) & 1) : WideRot.sw[i]];
  }
 }
}

INLINE bool WideRotSamePix(const unsigned j0, const unsigned j1)
{
 bool same = true;

 for(unsigned a = 0; a < WideRot.act_count; a++)
  same &= (WideRot.act[a]->row[j0] == WideRot.act[a]->row[j1]);

 return same;
}

// Don't change these constants without also updating the template variable
// setup for the call into MixIt(and the contents of MixIt itself...).
enum
{
 MIXIT_SPECIAL_NONE = 0x0,
 MIXIT_SPECIAL_GRAD = 0x1,
 MIXIT_SPECIAL_EXCC_CRAM0 = 0x2,
 MIXIT_SPECIAL_EXCC_CRAM12 = 0x3,
 MIXIT_SPECIAL_EXCC_LINE_CRAM0 = 0x4,
 MIXIT_SPECIAL_EXCC_LINE_CRAM12 = 0x5,
 //
 MIXIT_SPECIAL_HIRES_CRAM12 = 0x6
};

template<bool TA_rbgdualen, unsigned TA_Special, bool TA_CCRTMD, bool TA_CCMD>
void T_MixIt(uint32* target, const unsigned vdp2_line, const unsigned w, const uint32 back_rgb24, const uint64* blursrc)
{
 //printf("MixIt: %d, %d, %d, %d\n", TA_rbgdualen, TA_Special, TA_CCRTMD, TA_CCMD);
 const uint32* lclut = &ColorCache[CurLCColor &~ 0x7F];
 uint32 blurprev[2];

 if(TA_Special == MIXIT_SPECIAL_GRAD)
  blurprev[0] = blurprev[1] = *blursrc >> PIX_RGB_SHIFT;

 uint32 line_pix_l;
 {
  line_pix_l = 0U << PIX_ISRGB_SHIFT;
  line_pix_l |= LineColorCCRatio << PIX_CCRATIO_SHIFT;
  line_pix_l |= ((CCCTL >> 5) & 1) << PIX_CCE_SHIFT;
  line_pix_l |= ((CCCTL >> 5) & 1) << PIX_LAYER_CCE_SHIFT;
 }

 //
 //
 uint64 back_pix;
 {
  back_pix = (uint64)back_rgb24 << PIX_RGB_SHIFT;
  back_pix |= 1U << PIX_ISRGB_SHIFT;
  back_pix |= ((ColorOffsEn >> 5) & 1) << PIX_COE_SHIFT;
  back_pix |= ((ColorOffsSel >> 5) & 1) << PIX_COSEL_SHIFT;
  back_pix |= ((SDCTL >> 5) & 1) << PIX_SHADEN_SHIFT;
  back_pix |= BackCCRatio << PIX_CCRATIO_SHIFT;
 }

 for(uint32 i = 0; MDFN_LIKELY(i < w); i++)
 {
  uint64 pix = back_pix;
  uint32 blurcake;

  //
  // Listed from lowest priority to greatest priority when prio levels are equal(back pixel has prio level of 0,
  // and should display on "top" of any other layers).
  //
  uint64 tmp_pix[8] =
  {
   (TA_rbgdualen ? 0 : (LB.nbg[3] + 8)[i]),
   (TA_rbgdualen ? 0 : (LB.nbg[2] + 8)[i]),
   (TA_rbgdualen ? 0 : (LB.nbg[1] + 8)[i]),
   (LB.nbg[0] + 8)[i],
   LB.rbg0[i],
   LB.spr[i],
   0/*null pixel*/,
   back_pix
  };
  uint64 pt;
  unsigned st;

  pt  = 0x01ULL << (uint8)(tmp_pix[0] >> PIX_PRIO_TEST_SHIFT);
  pt |= 0x02ULL << (uint8)(tmp_pix[1] >> PIX_PRIO_TEST_SHIFT);
  pt |= 0x04ULL << (uint8)(tmp_pix[2] >> PIX_PRIO_TEST_SHIFT);
  pt |= 0x08ULL << (uint8)(tmp_pix[3] >> PIX_PRIO_TEST_SHIFT);
  pt |= 0x10ULL << (uint8)(tmp_pix[4] >> PIX_PRIO_TEST_SHIFT);
  pt |= 0x20ULL << (uint8)(tmp_pix[5] >> PIX_PRIO_TEST_SHIFT);
  pt |= 0xC0ULL; // Back pixel(0x80) and null pixel(0x40)

  st = 63 ^ MDFN_lzcount64_0UD(pt);
  pt ^= 1ULL << st;
  pt |= 0x40;	// Restore the null!
  pix = tmp_pix[st & 0x7];

  if(pix & (1U << PIX_DOSHAD_SHIFT))
  {
   st = 63 ^ MDFN_lzcount64_0UD(pt);
   pt ^= 1ULL << st;
   pt |= 0x40;	// Restore the null!
   pix = tmp_pix[st & 0x7];
   pix |= (1U << PIX_DOSHAD_SHIFT);
  }

  //
  // Prevent blending with a transparent sprite shadow pixel beneath the topmost layer:
  //
  //if(tmp_pix[5] & (1U << PIX_DOSHAD_SHIFT))
  // pt &= ~0x2020202020202020ULL;
  static_assert((1U << PIX_DOSHAD_SHIFT) == 0x40, "PIX_DOSHAD_SHIFT is wrong value.");
  pt &= ~((((tmp_pix[5] >> 1) & 0x20) << (uint8)(tmp_pix[5] >> PIX_PRIO_TEST_SHIFT)));


  if(TA_Special == MIXIT_SPECIAL_GRAD)
  {
   const uint32 blurpie = blursrc[i] >> PIX_RGB_SHIFT;

   blurcake = ((blurprev[0] + blurprev[1]) - ((blurprev[0] ^ blurprev[1]) & 0x01010101)) >> 1;
   blurcake = ((blurcake + blurpie) - ((blurcake ^ blurpie) & 0x01010101)) >> 1;
   blurprev[0] = blurprev[1];
   blurprev[1] = blurpie;
  }

  //
  // Color calculation
  //
  if(pix & (1U << PIX_CCE_SHIFT))
  {
   uint64 pix2, pix3;

   st = 63 ^ MDFN_lzcount64_0UD(pt);
   pt ^= 1ULL << st;
   pt |= 0x40;	// Restore the null!
   pix2 = tmp_pix[st & 0x7];

   st = 63 ^ MDFN_lzcount64_0UD(pt);
   pt ^= 1ULL << st;
   pt |= 0x40;	// Restore the null!
   pix3 = tmp_pix[st & 0x7];

   if(TA_Special == MIXIT_SPECIAL_GRAD)
   {
    if((pix | pix2) & (1U << PIX_GRAD_SHIFT))
     pix2 = (uint32)pix2 | ((uint64)blurcake << PIX_RGB_SHIFT);	// Be sure to preserve the color calc ratio, at least.
   }
   else if(pix & (1U << PIX_LCE_SHIFT))
   {
    //
    // Line color
    //
    const uint64 pix4 = pix3;
    const uint32 line_pix_rgb = lclut[LB.lc[i]];
    pix3 = pix2;
    pix2 = line_pix_l | ((uint64)line_pix_rgb << PIX_RGB_SHIFT);

    if(TA_Special == MIXIT_SPECIAL_EXCC_LINE_CRAM0)
    {
     uint32 sec_rgb = line_pix_rgb;
     uint32 third_rgb = (pix3 >> PIX_RGB_SHIFT);

     if(pix3 & (1U << PIX_LAYER_CCE_SHIFT))
      third_rgb = (third_rgb >> 1) & 0x7F7F7F;

     sec_rgb = ((sec_rgb + third_rgb) - ((sec_rgb ^ third_rgb) & 0x01010101)) >> 1;
     pix2 = (uint32)pix2 | ((uint64)sec_rgb << PIX_RGB_SHIFT);
    }
    else if(TA_Special == MIXIT_SPECIAL_EXCC_LINE_CRAM12)
    {
     uint32 sec_rgb = line_pix_rgb;
     uint32 third_rgb = (pix3 >> PIX_RGB_SHIFT);

     if(pix3 & (1U << PIX_ISRGB_SHIFT))
     {
      if((pix3 & (1U << PIX_LAYER_CCE_SHIFT)) && (pix4 & (1U << PIX_ISRGB_SHIFT)))
      {
       const uint32 fourth_rgb = (pix4 >> PIX_RGB_SHIFT);
       third_rgb = ((third_rgb + fourth_rgb) - ((third_rgb ^ fourth_rgb) & 0x01010101)) >> 1;
      }

      sec_rgb = ((sec_rgb + third_rgb) - ((sec_rgb ^ third_rgb) & 0x01010101)) >> 1;
      pix2 = (uint32)pix2 | ((uint64)sec_rgb << PIX_RGB_SHIFT);
     }
    }
   }
   else
   {
    if(TA_Special == MIXIT_SPECIAL_EXCC_CRAM0 || TA_Special == MIXIT_SPECIAL_EXCC_CRAM12 || TA_Special == MIXIT_SPECIAL_EXCC_LINE_CRAM0 || TA_Special == MIXIT_SPECIAL_EXCC_LINE_CRAM12)
    {
     if(pix2 & (1U << PIX_LAYER_CCE_SHIFT))
     {
      if(TA_Special == MIXIT_SPECIAL_EXCC_CRAM0 || TA_Special == MIXIT_SPECIAL_EXCC_LINE_CRAM0 || (pix3 & (1U << PIX_ISRGB_SHIFT)))
      {
       uint32 sec_rgb = pix2 >> PIX_RGB_SHIFT;
       const uint32 third_rgb = (pix3 >> PIX_RGB_SHIFT);

       sec_rgb = ((sec_rgb + third_rgb) - ((sec_rgb ^ third_rgb) & 0x01010101)) >> 1;
       pix2 = (uint32)pix2 | ((uint64)sec_rgb << PIX_RGB_SHIFT);
      }
     }
    }
   }

   uint32 fore_rgb = pix >> PIX_RGB_SHIFT;
   uint32 sec_rgb = pix2 >> PIX_RGB_SHIFT;
   uint32 new_rgb;

   if(TA_Special == MIXIT_SPECIAL_HIRES_CRAM12 && !(pix2 & (1U << PIX_ISRGB_SHIFT)))
    sec_rgb = fore_rgb;

   if(TA_CCMD)	// Ignore ratio, add as-is.
   {
    new_rgb =  std::min<unsigned>(0x0000FF, (fore_rgb & 0x0000FF) + (sec_rgb & 0x0000FF));
    new_rgb |= std::min<unsigned>(0x00FF00, (fore_rgb & 0x00FF00) + (sec_rgb & 0x00FF00));
    new_rgb |= std::min<unsigned>(0xFF0000, (fore_rgb & 0xFF0000) + (sec_rgb & 0xFF0000));
   }
   else
   {
    unsigned fore_ratio = ((uint32)(TA_CCRTMD ? pix2 : pix) >> PIX_CCRATIO_SHIFT) ^ 0x1F;
    unsigned sec_ratio = 0x20 - fore_ratio;

    new_rgb =  ((((fore_rgb & 0x0000FF) * fore_ratio) + ((sec_rgb & 0x0000FF) * sec_ratio)) >> 5);
    new_rgb |= ((((fore_rgb & 0x00FF00) * fore_ratio) + ((sec_rgb & 0x00FF00) * sec_ratio)) >> 5) & 0x00FF00;
    new_rgb |= ((((fore_rgb & 0xFF0000) * fore_ratio) + ((sec_rgb & 0xFF0000) * sec_ratio)) >> 5) & 0xFF0000;
   }
   pix = ((uint64)new_rgb << 32) | (uint32)pix;
  }

  //
  // Color offset
  //
  if(pix & (1U << PIX_COE_SHIFT))
  {
   const unsigned sel = (pix >> PIX_COSEL_SHIFT) & 1;
   const uint32 rgb_tmp = pix >> PIX_RGB_SHIFT;
   int32 rt, gt, bt;

   rt = ColorOffs[sel][0] + (rgb_tmp & 0x000000FF);
   if(rt < 0) rt = 0;
   if(rt & 0x00000100) rt = 0x000000FF;

   gt = ColorOffs[sel][1] + (rgb_tmp & 0x0000FF00);
   if(gt < 0) gt = 0;
   if(gt & 0x00010000) gt = 0x0000FF00;

   bt = ColorOffs[sel][2] + (rgb_tmp & 0x00FF0000);
   if(bt < 0) bt = 0;
   if(bt & 0x01000000) bt = 0x00FF0000;

   pix = (uint32)pix | ((uint64)(uint32)(rt | gt | bt) << PIX_RGB_SHIFT);
  }

  //
  // Sprite shadow
  //
  if((uint8)pix >= PIX_SHADHALVTEST8_VAL)
   pix = (uint32)pix | ((pix >> 1) & 0x7F7F7F00000000ULL);

  target[i] = pix >> PIX_RGB_SHIFT;
 }
}

//template<bool TA_rbgdualen, unsigned TA_Special, bool TA_CCRTMD, bool TA_CCMD>
static void (LineRenderer::*const MixIt[2][7][2][2])(uint32* target, const unsigned vdp2_line, const unsigned w, const uint32 back_rgb24, const uint64* blursrc);

int32 ApplyHBlend(uint32* const target, int32 w)
{
 #define BHALF(m, n) ((((uint64)(m) + (n)) - (((m) ^ (n)) & 0x01010101)) >> 1)

 assert(w >= 4);

#if 1
 if(!(HRes & 0x2))
 {
  target[(w - 1) * 2 + 1] = target[w - 1];
  target[(w - 1) * 2 + 0] = BHALF(BHALF(target[w - 2], target[w - 1]), target[w - 1]);

  for(int32 x = w - 2; x > 0; x--)
  {
   uint32 ptxm1 = target[x - 1];
   uint32 ptx = target[x];
   uint32 ptxp1 = target[x + 1];
   uint32 ptxm1_ptx = BHALF(ptxm1, ptx);
   uint32 ptx_ptxp1 = BHALF(ptx, ptxp1);

   target[x * 2 + 0] = BHALF(ptxm1_ptx, ptx);
   target[x * 2 + 1] = BHALF(ptx_ptxp1, ptx);
  }

  target[1] = BHALF(BHALF(target[0], target[1]), target[0]);
  target[0] = target[0];

  return w << 1;
 }
 else
#else
 if(!(HRes & 0x2))
 {
  for(int32 x = w - 1; x >= 0; x--)
   target[x * 2 + 0] = target[x * 2 + 1] = target[x];

  w <<= 1;
 }
#endif
 {
  uint32 a = target[0];
  for(int32 x = 0; x < w - 1; x++)
  {
   uint32 b = target[x];
   uint32 c = target[x + 1];
   uint32 ac = BHALF(a, c);
   uint32 bac = BHALF(b, ac);

   target[x] = bac;
   a = b;
  }
  return w;
 }
 #undef BHALF
}

void ReorderRGB(uint32* target, const unsigned w, const unsigned Rshift, const unsigned Gshift, const unsigned Bshift)
{
 assert(!(w & 1));
 uint32* const bound = target + w;

 while(MDFN_LIKELY(target != bound))
 {
  const uint32 tmp0 = target[0];
  const uint32 tmp1 = target[1];

  target[0] = ((uint8)(tmp0 >>  0) << Rshift) |
	      ((uint8)(tmp0 >>  8) << Gshift) |
	      ((uint8)(tmp0 >> 16) << Bshift);

  target[1] = ((uint8)(tmp1 >>  0) << Rshift) |
	      ((uint8)(tmp1 >>  8) << Gshift) |
	      ((uint8)(tmp1 >> 16) << Bshift);

  target += 2;
 }
}

//
// The parts of DrawLine() that later lines depend on.
//
INLINE void LineBegin(const uint16 vdp2_line, const bool field)
{
 //
 // FIXME: Timing
 //
 if(vdp2_line == 0)
 {
  CurBackTabAddr = (BKTA & 0x7FFFF) + ((BKTA & 0x80000000) && InterlaceMode == IM_DOUBLE && field);
  CurLCTabAddr = (LCTA & 0x7FFFF) + ((LCTA & 0x80000000) && InterlaceMode == IM_DOUBLE && field);

  for(unsigned n = 0; n < 2; n++)
  {
   YCoordAccum[n] = (InterlaceMode == IM_DOUBLE && field) ? YCoordInc[n] : 0;

   CurLSA[n] = LineScrollAddr[n];

   if(InterlaceMode == IM_DOUBLE && field)
   {
    const uint8 sc = (SCRCTL >> (n << 3));
    const uint8 lss = ((sc >> 4) & 0x3);

    if(!lss)
     CurLSA[n] += ((bool)(sc & 0x2) + (bool)(sc & 0x4) + (bool)(sc & 0x8)) << 1;
   }
   //
   //
   NBG23_YCounter[n & 1] = YScrollI[2 + n];
  }

  for(unsigned d = 0; d < 2; d++)
  {
   Window[d].CurLineWinAddr = Window[d].LineWinAddr;

   if(InterlaceMode == IM_DOUBLE && field)
    Window[d].CurLineWinAddr += 2;
  }

  MosaicVCount = 0;
 }

 if(vdp2_line != 0xFFFF)
 {
  CurBackColor = VRAM[CurBackTabAddr & 0x3FFFF] & 0x7FFF;

  if(BKTA & 0x80000000)
   CurBackTabAddr += 1 << (InterlaceMode == IM_DOUBLE);
  //
  CurLCColor = VRAM[CurLCTabAddr & 0x3FFFF] & 0x07FF;
  if(LCTA & 0x80000000)
   CurLCTabAddr += 1 << (InterlaceMode == IM_DOUBLE);
 }
}

INLINE void LineScrollWindow(const uint16 vdp2_line, const bool field)
{
 //
 // Line scroll
 //
 const unsigned ls_comp_line = vdp2_line << (InterlaceMode == IM_DOUBLE);

 for(unsigned n = 0; n < 2; n++)
 {
  const uint8 sc = (SCRCTL >> (n << 3));
  const uint8 lss = ((sc >> 4) & 0x3);

  if((ls_comp_line & ((1 << lss) - 1)) == 0)
  {
   if(sc & 0x2)	// X
   {
    CurXScrollIF[n] = (VRAM[CurLSA[n] & 0x3FFFF] & 0x7FF) << 8;
    CurLSA[n]++;
    CurXScrollIF[n] |= VRAM[CurLSA[n] & 0x3FFFF] >> 8;
    CurLSA[n]++;

    CurXScrollIF[n] += (XScrollI[n] << 8) + XScrollF[n];
   }

   if(sc & 0x4) // Y
   {
    YCoordAccum[n] = 0;	// Don't (InterlaceMode == IM_DOUBLE && field)
    //
    CurYScrollIF[n] = (VRAM[CurLSA[n] & 0x3FFFF] & 0x7FF) << 8;
    CurLSA[n]++;
    CurYScrollIF[n] |= VRAM[CurLSA[n] & 0x3FFFF] >> 8;
    CurLSA[n]++;

    CurYScrollIF[n] += (YScrollI[n] << 8) + YScrollF[n];
    //printf("%d %d %08x: %08x \n", vdp2_line, n, CurLSA[n], CurYScrollIF[n]);
   }

   if(sc & 0x8) // X zoom
   {
    CurXCoordInc[n] = (VRAM[CurLSA[n] & 0x3FFFF] & 0x7) << 8;
    CurLSA[n]++;
    CurXCoordInc[n] |= VRAM[CurLSA[n] & 0x3FFFF] >> 8;
    CurLSA[n]++;
   }

   if(InterlaceMode == IM_DOUBLE && !lss)
    CurLSA[n] += ((bool)(sc & 0x2) + (bool)(sc & 0x4) + (bool)(sc & 0x8)) << 1;
  }

  if(!(sc & 0x2))
   CurXScrollIF[n] = (XScrollI[n] << 8) + XScrollF[n];

  if(!(sc & 0x4))
   CurYScrollIF[n] = (YScrollI[n] << 8) + YScrollF[n];

  if(!(sc & 0x8))
   CurXCoordInc[n] = XCoordInc[n];
 }

 //
 // Line Window
 //
 {
  for(unsigned d = 0; d < 2; d++)
  {
   if(Window[d].LineWinEn)
   {
    const uint16* vrt = &VRAM[Window[d].CurLineWinAddr & 0x3FFFE];

    Window[d].XStart = vrt[0] & 0x3FF;
    Window[d].XEnd = vrt[1] & 0x3FF;

    //printf("LWin %d, %d(%08x): %04x %04x\n", vdp2_line, d, Window[d].CurLineWinAddr & 0x3FFFE, vrt[0], vrt[1]);
   }
   //
   //
   //
   int32 xs = Window[d].XStart, xe = Window[d].XEnd;

   // FIXME: Kludge, until we can figure out what's going on.
   if(xs >= 0x380)
    xs = 0;

   // FIXME: Kludge, until we can figure out what's going on.
   if(xe >= 0x380)
   {
    xs = 2;
    xe = 0;
   }

   if(!(HRes & 0x2))
   {
    xs >>= 1;
    xe >>= 1;
   }
   Window[d].CurXStart = xs;
   Window[d].CurXEnd = xe;

   Window[d].CurLineWinAddr += 2 << (InterlaceMode == IM_DOUBLE);
  }
 }
}

INLINE void LineMosaicVCScroll(const bool field, const unsigned w)
{
 for(unsigned n = 0; n < 4; n++)
 {
  if(!MosaicVCount || !(MZCTL & (1U << n)))
  {
   if(n < 2)
   {
    MosEff_YCoordAccum[n] = YCoordAccum[n];	// Don't + (InterlaceMode == IM_DOUBLE && field)
   }
   else
   {
    MosEff_NBG23_YCounter[n & 1] = NBG23_YCounter[n & 1] + (InterlaceMode == IM_DOUBLE && field);
   }
  }
 }

 if(SCRCTL & 0x0101)
  FetchVCScroll(w);	// Call after handling line scroll, and before DrawNBG() stuff
}

INLINE void LineEnd(void)
{
 //
 //
 //
 // FIXME: Timing
 //
 for(unsigned n = 0; n < 2; n++)
 {
  YCoordAccum[n] += YCoordInc[n] << (InterlaceMode == IM_DOUBLE);
  NBG23_YCounter[n & 1] += 1 << (InterlaceMode == IM_DOUBLE);
 }

 if(MosaicVCount >= ((MZCTL >> 12) & 0xF))
  MosaicVCount = 0;
 else
  MosaicVCount++;
}

//
// For a line that another thread draws.  Must not look at anything that belongs to the frame(espec, LIB): when a thread that
// has fallen behind gets here, that may be the next one already.
//
NO_INLINE void SkipLine(const uint16 vdp2_line, const bool field)
{
 LineBegin(vdp2_line, field);

 if(vdp2_line != 0xFFFF)
 {
  LineScrollWindow(vdp2_line, field);
  LineMosaicVCScroll(field, ((HRes & 0x1) ? 352 : 320) << ((HRes & 0x2) >> 1));
  LineEnd();
 }
}

//
// In the high resolution modes, vertical cell scroll of NBG1 isn't fetched by FetchVCScroll(), and what's in the line buffer is
// used, left there by the line before.
//
INLINE bool LineNeedsLast(const uint16 vdp2_line)
{
 return vdp2_line != 0xFFFF && (HRes & 0x6) && (SCRCTL & 0x0100) && (BGON & 0x02);
}

NO_INLINE void DrawLine(const uint16 out_line, const uint16 vdp2_line, const bool field)
{
 uint32* target;
 const int32 tvdw = ((!CorrectAspect || Clock28M) ? 352 : 330) << ((HRes & 0x2) >> 1);
 const unsigned rbg_w = ((HRes & 0x1) ? 352 : 320);
 const unsigned w = ((HRes & 0x1) ? 352 : 320) << ((HRes & 0x2) >> 1);
 const int32 tvxo = std::max<int32>(0, (int32)(tvdw - w) >> 1);
 uint32 back_rgb24;
 uint32 border_ncf;

 const unsigned os = OutScale;
 int32 lw_tmp;
 int32& out_lw = MDFN_UNLIKELY(os > 1) ? lw_tmp : espec->LineWidths[out_line];
 int32 tadj_used = 0;
 bool wide_done = false;

 target = MDFN_UNLIKELY(os > 1) ? ScaleTmp : (espec->surface->pixels + out_line * espec->surface->pitchinpix);
 out_lw = tvdw;

 if(!ShowHOverscan)
 {
  const int32 ntdw = tvdw * 1024 / 1056;
  const int32 tadj = std::max<int32>(0, (int32)(espec->DisplayRect.x / os) - ((tvdw - ntdw) >> 1));

  tadj_used = tadj;

  //if(out_line == 100)
  // printf("tvdw=%d, ntdw=%d, tadj=%d --- tvdw+tadj=%d\n", tvdw, ntdw, tadj, tvdw + tadj);

  assert((tvdw + tadj) <= 704);

  target += tadj;
  out_lw = ntdw;
 }

 LineBegin(vdp2_line, field);

 back_rgb24 = rgb15_to_rgb24(CurBackColor);

 if(BorderMode)
  border_ncf = espec->surface->MakeColor((uint8)(back_rgb24 >> 0), (uint8)(back_rgb24 >> 8), (uint8)(back_rgb24 >> 16));
 else
  border_ncf = espec->surface->MakeColor(0, 0, 0);

 if(vdp2_line == 0xFFFF)
 {
  for(int32 i = 0; i < tvdw; i++)
   target[i] = border_ncf;
 }
 else
 {
  LineScrollWindow(vdp2_line, field);

  {
   for(unsigned d = 0; d < 2; d++)
    Window[d].YMet = LIB[vdp2_line].win_ymet[d];
   //
   //
   //
   WinPieces[0] = Window[0].CurXStart;
   WinPieces[1] = Window[0].CurXEnd + 1;
   WinPieces[2] = Window[1].CurXStart;
   WinPieces[3] = Window[1].CurXEnd + 1;
   WinPieces[4] = w;

   for(unsigned piece = 0; piece < WinPieces.size(); piece++)
    WinPieces[piece] = std::min<unsigned>(w, WinPieces[piece]);	// Almost forgot to do this...

   std::sort(WinPieces.begin(), WinPieces.end());
  }

  //
  //
  //
  if(vdp2_line == 64)
  {
   //printf("%d:%d, %d:%d (%d) --- %d:%d, %d:%d (%d)\n", Window[0].XStart, Window[0].YStart, Window[0].XEnd, Window[0].YEnd, Window[0].LineWinEn, Window[1].XStart, Window[1].YStart, Window[1].XEnd, Window[1].YEnd, Window[1].LineWinEn);
   //printf("SPCTL_Low: %02x, SDCTL: %03x, SpriteCCCond: %01x, CCNum: %01x -- %01x %01x %01x %01x %01x %01x %01x %01x \n", SPCTL_Low, SDCTL, SpriteCCCond, SpriteCCNum, SpriteCCRatio[0], SpriteCCRatio[1], SpriteCCRatio[2], SpriteCCRatio[3], SpriteCCRatio[4], SpriteCCRatio[5], SpriteCCRatio[6], SpriteCCRatio[7]);
   //printf("WinControl[WINLAYER_CC]=%02x\n", WinControl[WINLAYER_CC]);
  }

  //
  // Process sprite data before NBG0-3 and RBG0-1, but defer applying the window until after NBG and RBG are handled(so the sprite window
  // bit in the sprite linebuffer data isn't trashed prematurely).
  //
  if(MDFN_LIKELY(UserLayerEnableMask & (1U << 6)))
  {
   MakeSpriteCCLUT();
   (this->*DrawSpriteData[(HRes & 0x2) >> 0x1][(SDCTL >> 8) & 0x1][SPCTL_Low])(LIB[vdp2_line].vdp1_line, LIB[vdp2_line].vdp1_hires8, w);
  }
  else
   MDFN_FastArraySet(LB.spr, 0, w);
  //
  //
  //
  //
  //
  //
  //
  WideRot.act_count = 0;

  if(BGON & 0x30)
  {
   MDFN_FastArraySet(LB.lc, CurLCColor & 0x7F, rbg_w);
   SetupRotVars(LIB[vdp2_line].rv, rbg_w);
   if(HRes & 0x2)
    Doubleize(LB.lc, rbg_w);

   // RBG0
   if(MDFN_LIKELY(BGON & UserLayerEnableMask & 0x10))
   {
    const bool igntp = (BGON >> 12) & 1;
    const bool bmen = (CHCTLB >> 9) & 1;
    const unsigned colornum = std::min<unsigned>(4, (CHCTLB >> 12) & 0x7);	// TODO: Test 5 ... 7
    const unsigned priomode = (SFPRMD >> 8) & 0x3;
    const unsigned ccmode = (CCCTL & 0x10) ? ((SFCCMD >> 8) & 0x3) : 0;
    const uint32 prio = RBG0PrioNum;
    uint32 pix_base_or;

    pix_base_or = ((colornum >= 3) << PIX_ISRGB_SHIFT);
    pix_base_or |= ((ColorOffsEn >> 4) & 1) << PIX_COE_SHIFT;
    pix_base_or |= ((ColorOffsSel >> 4) & 1) << PIX_COSEL_SHIFT;
    pix_base_or |= ((LineColorEn >> 4) & 1) << PIX_LCE_SHIFT;
    pix_base_or |= RBG0CCRatio << PIX_CCRATIO_SHIFT;
    pix_base_or |= (((CCCTL >> 12) & 0x7) == 0x1) << PIX_GRAD_SHIFT;
    pix_base_or |= ((CCCTL >> 4) & 1) << PIX_LAYER_CCE_SHIFT;
    pix_base_or |= ((SDCTL >> 4) & 1) << PIX_SHADEN_SHIFT;

    if(ccmode == 0)
     pix_base_or |= ((CCCTL >> 4) & 1) << PIX_CCE_SHIFT;

    if(priomode >= 1)
     pix_base_or |= ((prio &~ 1) << PIX_PRIO_SHIFT);
    else
     pix_base_or |= (prio << PIX_PRIO_SHIFT);

    // Not with mosaic, whose large pixels are intended.
    if(MDFN_UNLIKELY(RotHires) && (prio | priomode) && !(MZCTL & 0x10) && !(HRes & 0x4))
     WideRotSetup(vdp2_line, rbg_w, 0, DrawWideRBG[bmen][colornum][igntp][priomode % 3][ccmode], pix_base_or, prio | (priomode ? 1 : 0));

    (this->*DrawRBG[bmen][colornum][igntp][priomode % 3][ccmode])(0, LB.rbg0, rbg_w, pix_base_or);
    RBGPP(4, LB.rbg0, rbg_w);
   }
   else
    MDFN_FastArraySet(LB.rbg0, 0, w);

   // RBG1
   if(BGON & UserLayerEnableMask & 0x20)
   {
    const bool igntp = (BGON >> 8) & 1;
    const unsigned colornum = std::min<unsigned>(4, (CHCTLA >> 4) & 0x7);	// TODO: Test 5 ... 7
    const unsigned priomode = (SFPRMD >> 0) & 0x3;
    const unsigned ccmode = (CCCTL & 0x01) ? ((SFCCMD >> 0) & 0x3) : 0;
    const uint32 prio = NBGPrioNum[0];
    uint32 pix_base_or;

    pix_base_or = (false << PIX_ISRGB_SHIFT);
    pix_base_or |= ((ColorOffsEn >> 0) & 1) << PIX_COE_SHIFT;
    pix_base_or |= ((ColorOffsSel >> 0) & 1) << PIX_COSEL_SHIFT;
    pix_base_or |= ((LineColorEn >> 0) & 1) << PIX_LCE_SHIFT;
    pix_base_or |= NBGCCRatio[0] << PIX_CCRATIO_SHIFT;
    pix_base_or |= (((CCCTL >> 12) & 0x7) == 0x2) << PIX_GRAD_SHIFT;
    pix_base_or |= ((CCCTL >> 0) & 1) << PIX_LAYER_CCE_SHIFT;
    pix_base_or |= ((SDCTL >> 0) & 1) << PIX_SHADEN_SHIFT;

    if(ccmode == 0)
     pix_base_or |= ((CCCTL >> 0) & 1) << PIX_CCE_SHIFT;

    if(priomode >= 1)
     pix_base_or |= ((prio &~ 1) << PIX_PRIO_SHIFT);
    else
     pix_base_or |= (prio << PIX_PRIO_SHIFT);

    if(MDFN_UNLIKELY(RotHires) && (prio | priomode) && !(MZCTL & 0x01) && !(HRes & 0x4))
     WideRotSetup(vdp2_line, rbg_w, 1, DrawWideRBG[false][colornum][igntp][priomode % 3][ccmode], pix_base_or, prio | (priomode ? 1 : 0));

    MDFN_FastArraySet(LB.rotabsel, 1, rbg_w);
    (this->*DrawRBG[false][colornum][igntp][priomode % 3][ccmode])(1, LB.nbg[0] + 8, rbg_w, pix_base_or);
    RBGPP(0, LB.nbg[0] + 8, rbg_w);
   }
   else if(BGON & 0x20)
    MDFN_FastArraySet(LB.nbg[0] + 8, 0, w);
  }
  else
  {
   MDFN_FastArraySet(LB.lc, CurLCColor & 0x7F, w);
   MDFN_FastArraySet(LB.rbg0, 0, w);
  }
  //
  //
  //
  LineMosaicVCScroll(field, w);

  if((BGON & 0x30) != 0x30)
  {
   for(unsigned n = (bool)(BGON & 0x20); n < 4; n++)
   {
    if(((BGON >> n) & 1) && MDFN_LIKELY((UserLayerEnableMask >> n) & 1))
    {
     const bool igntp = (BGON >> (n + 8)) & 1;
     bool bmen = false;
     unsigned colornum;
     unsigned priomode;
     unsigned ccmode;

     if(n < 2)
     {
      const unsigned nshift = (n & 1) << 3;

      bmen = (CHCTLA >> (1 + nshift)) & 1;
      colornum = (CHCTLA >> (4 + nshift)) & (n ? 0x3 : 0x7);
     }
     else	// n >= 2
     {
      const unsigned nshift = (n & 1) << 2;

      colornum = (CHCTLB >> (1 + nshift)) & 1;
     }

     if(colornum > 4) // TODO: test 5 ... 7
      colornum = 4;

     priomode = (SFPRMD >> (n << 1)) & 0x3;
     ccmode = (SFCCMD >> (n << 1)) & 0x3;
     if(!((CCCTL >> n) & 1))
      ccmode = 0;
     //
     //
     const uint32 prio = NBGPrioNum[n];
     uint32 pix_base_or;

     pix_base_or = ((colornum >= 3) << PIX_ISRGB_SHIFT);
     pix_base_or |= ((ColorOffsEn >> n) & 1) << PIX_COE_SHIFT;
     pix_base_or |= ((ColorOffsSel >> n) & 1) << PIX_COSEL_SHIFT;
     pix_base_or |= ((LineColorEn >> n) & 1) << PIX_LCE_SHIFT;
     pix_base_or |= NBGCCRatio[n] << PIX_CCRATIO_SHIFT;
     pix_base_or |= (((CCCTL >> 12) & 0x7) == (3 + n - !n)) << PIX_GRAD_SHIFT;
     pix_base_or |= ((CCCTL >> n) & 1) << PIX_LAYER_CCE_SHIFT;
     pix_base_or |= ((SDCTL >> n) & 1) << PIX_SHADEN_SHIFT;

     if(ccmode == 0)
      pix_base_or |= ((CCCTL >> n) & 1) << PIX_CCE_SHIFT;

     if(priomode >= 1)
      pix_base_or |= ((prio &~ 1) << PIX_PRIO_SHIFT);
     else
      pix_base_or |= (prio << PIX_PRIO_SHIFT);

     if(n < 2)
      (this->*DrawNBG[bmen][colornum][igntp][priomode % 3][ccmode])(n, LB.nbg[n] + 8, w, pix_base_or);
     else
      (this->*DrawNBG23[colornum][igntp][priomode % 3][ccmode])(n, LB.nbg[n] + 8, w, pix_base_or);

     ApplyHMosaic(n, LB.nbg[n] + 8, w);
     ApplyWin(n, LB.nbg[n] + 8);
    }
    else
     MDFN_FastArraySet(LB.nbg[n] + 8, 0, w);
   }
  }

  //
  //
  //
  //
  //
  // Apply window to sprite linebuffer after BG layers have windows applied.
  ApplyWin(WINLAYER_SPRITE, LB.spr);

  //
  for(int32 i = 0; i < tvxo; i++)
   target[i] = border_ncf;

  for(int32 i = tvxo + w; i < tvdw; i++)
   target[i] = border_ncf;

  {
   const bool rbgdualen = ((BGON & 0x30) == 0x30);
   unsigned special = MIXIT_SPECIAL_NONE;
   const bool CCRTMD = (bool)(CCCTL & 0x0200);
   const bool CCMD = (bool)(CCCTL & 0x0100);
   const uint64* const blurremap[8] = { LB.spr, LB.rbg0, LB.nbg[0] + 8, /*Dummy:*/LB.spr,
					 LB.nbg[1] + 8, LB.nbg[2] + 8, LB.nbg[3] + 8, /*Dummy:*/LB.spr
				       };
   const uint64* blursrc = blurremap[(CCCTL >> 12) & 0x7];

   if(!(HRes & 0x6))
   {
    if(CCCTL & 0x8000)
    {
     if(CRAM_Mode == 0)
      special = MIXIT_SPECIAL_GRAD;
    }
    else if(CCCTL & 0x0400)
    {
     special = 0x2;
     special += (bool)CRAM_Mode;
     special += (CCCTL >> 4) & 0x2;
    }
   }
   else
   {
    if(CRAM_Mode)
     special = MIXIT_SPECIAL_HIRES_CRAM12;
   }

   (this->*MixIt[rbgdualen][special][CCRTMD][CCMD])(target + tvxo, vdp2_line, w, back_rgb24, blursrc);
   ReorderRGB(target + tvxo, w, espec->surface->format.Rshift, espec->surface->format.Gshift, espec->surface->format.Bshift);
   //
   // Enlarged sprite layer from the VDP1 hardware renderer: mix the line again, once for each output row, with the
   // other layers enlarged to match.  (The sprite window's effect on the other layers stays as worked out above, from
   // the software renderer's line.)
   //
   // Likewise if there are enlarged rotation layers; that's possible without enlarged sprite data, too.
   //
   const bool wide_spr = (UserLayerEnableMask & (1U << 6)) && LIB[vdp2_line].vdp1_wide_seq && !LIB[vdp2_line].vdp1_hires8;

   if(MDFN_UNLIKELY(os > 1) && !(HRes & 0x4) && special != MIXIT_SPECIAL_GRAD && (wide_spr || WideRot.act_count))
   {
    const bool wide_rot = (WideRot.act_count > 0);
    unsigned ws = 0;
    size_t wpitch = 0;
    size_t mask_offs = 0;
    int64 wt0 = PerfTime();
    const uint16* wrows = wide_spr ? VDP1::HWR_DisplayRows(LIB[vdp2_line].vdp1_wide_seq, vdp2_line & 0xFF, &ws, &wpitch, &mask_offs) : nullptr;
    int64 wt1 = PerfTime();

    if(!wrows || ws != os)
    {
     wrows = nullptr;
     mask_offs = 0;
    }

    WideT[1] += wt1 - wt0;

    if((wrows || wide_rot) && (w * os) <= (704 * OutScaleMax))
    {
     //
     // Mixing is a function of each pixel's own entries in the line buffers(the gradation mode, which also uses
     // neighbours, isn't handled here), and the sprite window test depends only on the sprite data and x.  So an
     // output pixel whose enlarged sprite word equals the word the software renderer's line has at that position
     // comes out exactly as that pixel of the line mixed above, and is copied from it.  The others are gathered into
     // the start of the line buffers, mixed in one go, and put in place.  With enlarged rotation layers, their pixels
     // have to be the same too, or be hidden.
     //
     const unsigned ww = w * os;
     const unsigned hr = (HRes & 0x2) >> 1;
     const uint16* const sw_spr = LIB[vdp2_line].vdp1_line;
     const uint32* const mixed1x = target + tvxo;

     memcpy(WideBak.rbg0, LB.rbg0, w * sizeof(uint64));
     memcpy(WideBak.lc, LB.lc, w * sizeof(uint8));
     for(unsigned n = 0; n < 4; n++)
      memcpy(WideBak.nbg[n], LB.nbg[n] + 8, w * sizeof(uint64));
     if(!wrows)
      memcpy(WideBak.spr, LB.spr, w * sizeof(uint64));

     MakeWinMasks(WINLAYER_SPRITE, w, WideWinMask);

     if(wide_rot)
      WideRotPrepareMix(w, rbgdualen);
     (this->*WideRowInitTab[os - 2])(sw_spr, mixed1x, w, hr);

     for(unsigned i = 0; i < w; i++)
      WideCache.word[i] = 0x10000;

     if(mask_offs)
     {
      for(unsigned i = 0; i < w; i++)
       WideMB.key[i] = 0;
     }

     wt0 = PerfTime();
     WideT[2] += wt0 - wt1;

     for(unsigned r = 0; r < os; r++)
     {
      uint32* const wt = espec->surface->pixels + ((size_t)out_line * os + r) * espec->surface->pitchinpix + (size_t)(tadj_used + tvxo) * os;
      const uint16* const src = wrows ? (wrows + r * wpitch) : nullptr;

      // Same sprite data as the row above gives the same pixels.
      if(r && !wide_rot && !memcmp(src, src - wpitch, (ww >> hr) * sizeof(uint16)) && (!mask_offs || !memcmp(src + mask_offs, src + mask_offs - wpitch, ((ww >> hr) + 15) / 16 * sizeof(uint16))))
      {
       memcpy(wt, wt - espec->surface->pitchinpix, ww * sizeof(uint32));
       continue;
      }

      wt0 = PerfTime();
      WideComp.dup_count = 0;
      unsigned k;

      if(wide_rot)
      {
       // The two fields' lines are in between each other.
       const unsigned den = os << espec->InterlaceOn;
       const unsigned q = r + (espec->InterlaceOn ? (espec->InterlaceField * os) : 0);

       k = (this->*WideRotGatherTab[os - 2][hr][WideRot.act_count > 1])(src, (mask_offs ? (src + mask_offs) : nullptr), sw_spr, mixed1x, w, q, den);
      }
      else
       k = (this->*WideGatherTab[os - 2][hr])(src, sw_spr, mixed1x, w);

      const int64 wtg = PerfTime();

      WideT[5] += wtg - wt0;

      if(k)
      {
       if(k & 1)	// ReorderRGB() works on pairs; repeat the last one.
       {
        WideComp.word[k] = WideComp.word[k - 1];
        WideComp.i[k] = WideComp.i[k - 1];
        WideComp.j[k] = WideComp.j[k - 1];
        k++;
       }

       if(src)
        (this->*DrawSpriteData[0][(SDCTL >> 8) & 0x1][SPCTL_Low])(WideComp.word, false, k);
       WideT[6] += PerfTime() - wtg;

       for(unsigned m = 0; m < k; m++)
       {
        const unsigned i = WideComp.i[m];

        if(src)
         LB.spr[m] &= WideWinMask[i][(LB.spr[m] >> PIX_SWBIT_SHIFT) & 1];
        else
         LB.spr[m] = WideBak.spr[i];

        LB.rbg0[m] = WideBak.rbg0[i];
        LB.lc[m] = WideBak.lc[i];
        for(unsigned n = 0; n < 4; n++)
         LB.nbg[n][8 + m] = WideBak.nbg[n][i];
       }

       if(wide_rot)
        WideRotPutPix(k);

       wt1 = PerfTime();
       (this->*MixIt[rbgdualen][special][CCRTMD][CCMD])(WideComp.out, vdp2_line, k, back_rgb24, blursrc);
       ReorderRGB(WideComp.out, k, espec->surface->format.Rshift, espec->surface->format.Gshift, espec->surface->format.Bshift);

       for(unsigned m = 0; m < k; m++)
       {
        const unsigned i = WideComp.i[m];

        WideRowPix[WideComp.j[m]] = WideComp.out[m];
        WideCache.word[i] = WideComp.word[m];
        WideCache.out[i] = WideComp.out[m];
       }

       for(unsigned d = 0; d < WideComp.dup_count; d++)
        WideRowPix[WideComp.dup_j[d]] = WideComp.out[WideComp.dup_m[d]];

       WideT[3] += wt1 - wt0;
       WideT[4] += PerfTime() - wt1;
      }
      else
       WideT[3] += PerfTime() - wt0;

      memcpy(wt, WideRowPix, ww * sizeof(uint32));
      //
      // "ss.vdp1.mesh_blend": meshes the VDP1 hardware renderer couldn't mix itself(palette colors, or nothing under
      // them but the VDP2's layers) are marked in a bitmap after the row, holes included.  The sprite word one
      // original pixel to the left or right of a marked one is the other half of the mesh(the mesh's color if this
      // is a hole, what's under the mesh if not).  Both words are mixed with this pixel's other layers, and the two
      // results averaged, in pairs of entries in the line buffers.
      //
      if(mask_offs)
      {
       const uint16* const mrow = src + mask_offs;
       const unsigned sw = ww >> hr;	// Sprite words in the row.
       const unsigned max_pairs = (704 * OutScaleMax) / 2;
       unsigned n = 0;	// Pairs listed.
       unsigned q = 0;	// Output pixels listed.
       const auto marked = [mrow](unsigned x) { return (bool)((mrow[x >> 4] >> (x & 0xF)) & 1); };
       const auto mix_pairs = [&]()
       {
        (this->*DrawSpriteData[0][(SDCTL >> 8) & 0x1][SPCTL_Low])(WideComp.word, false, n * 2);

        for(unsigned m = 0; m < n * 2; m++)
        {
         const unsigned i = WideComp.i[m];

         LB.spr[m] &= WideWinMask[i][(LB.spr[m] >> PIX_SWBIT_SHIFT) & 1];
         LB.rbg0[m] = WideBak.rbg0[i];
         LB.lc[m] = WideBak.lc[i];
         for(unsigned b = 0; b < 4; b++)
          LB.nbg[b][8 + m] = WideBak.nbg[b][i];
        }

        if(wide_rot)
         WideRotPutPix(n * 2);

        (this->*MixIt[rbgdualen][special][CCRTMD][CCMD])(WideComp.out, vdp2_line, n * 2, back_rgb24, blursrc);
        ReorderRGB(WideComp.out, n * 2, espec->surface->format.Rshift, espec->surface->format.Gshift, espec->surface->format.Bshift);

        for(unsigned m = 0; m < n; m++)
        {
         const uint32 a = WideComp.out[m * 2 + 0];
         const uint32 b = WideComp.out[m * 2 + 1];
         const uint32 o = ((a >> 1) & 0x7F7F7F7F) + ((b >> 1) & 0x7F7F7F7F) + (a & b & 0x01010101);
         const unsigned i = WideComp.i[m * 2];

         WideComp.out[m * 2] = o;
         WideMB.key[i] = ((uint64)1 << 32) | WideComp.word[m * 2 + 0] | ((uint32)WideComp.word[m * 2 + 1] << 16);
         WideMB.out[i] = o;
        }

        for(unsigned e = 0; e < q; e++)
         wt[WideMB.j[e]] = WideComp.out[WideMB.m[e] * 2];

        n = 0;
        q = 0;
       };

       for(unsigned mw = 0; mw < (sw + 15) / 16; mw++)
       {
        if(!mrow[mw])
         continue;

        for(unsigned x = mw * 16; x < std::min<unsigned>(sw, mw * 16 + 16); x++)
        {
         unsigned px;

         if(!marked(x))
          continue;

         if((x + os) < sw && marked(x + os))
          px = x + os;
         else if(x >= os && marked(x - os))
          px = x - os;
         else
          continue;

         const uint16 a = src[x];
         const uint16 b = src[px];

         if(a == b)
          continue;

         for(unsigned s = 0; s <= hr; s++)
         {
          const unsigned j = (x << hr) + s;
          const unsigned i = j / os;

          if(!wide_rot && WideMB.key[i] == (((uint64)1 << 32) | a | ((uint32)b << 16)))
          {
           wt[j] = WideMB.out[i];
           continue;
          }

          if(!n || WideComp.i[n * 2 - 2] != i || WideComp.word[n * 2 - 2] != a || WideComp.word[n * 2 - 1] != b || (wide_rot && !WideRotSamePix(WideComp.j[n * 2 - 2], j)))
          {
           if(n == max_pairs)
            mix_pairs();

           WideComp.word[n * 2 + 0] = a;
           WideComp.word[n * 2 + 1] = b;
           WideComp.i[n * 2 + 0] = i;
           WideComp.i[n * 2 + 1] = i;
           WideComp.j[n * 2 + 0] = j;
           WideComp.j[n * 2 + 1] = j;
           n++;
          }
          WideMB.j[q] = j;
          WideMB.m[q] = n - 1;
          q++;
         }
        }
       }

       if(n)
        mix_pairs();
      }

      WidePix[0] += ww;
      WidePix[1] += k;
     }
     // For lines that use what's left from the line before; see LineNeedsLast().
     memcpy(LB.nbg[2] + 8, WideBak.nbg[2], w * sizeof(uint64));
     wide_done = true;
     WideLines[1]++;
    }
   }
  }

  LineEnd();
 }

 //
 //
 //
 if(MDFN_UNLIKELY(os > 1))
 {
  //
  // Enlarge the line(or just what's to the sides of the part that's been done already).  No horizontal blend here.
  //
  const int32 dx0 = espec->DisplayRect.x / os;
  const int32 dx1 = std::min<int32>(704, dx0 + out_lw);
  const int32 skip0 = wide_done ? (tadj_used + tvxo + (OutScaleSplit ? (int32)(w >> 1) : 0)) : dx1;
  const int32 skip1 = wide_done ? (tadj_used + tvxo + (int32)w) : dx1;

  for(unsigned r = 0; r < os; r++)
  {
   const size_t row = (size_t)out_line * os + r;
   uint32* const d = espec->surface->pixels + row * espec->surface->pitchinpix;

   for(int32 x = dx0; x < dx1; x++)
   {
    if(x >= skip0 && x < skip1)
    {
     x = skip1 - 1;
     continue;
    }

    const uint32 v = ScaleTmp[x];

    for(unsigned k = 0; k < os; k++)
     d[(size_t)x * os + k] = v;
   }
   espec->LineWidths[row] = out_lw * os;
  }
 }
 else if(DoHBlend)
 {
  espec->LineWidths[out_line] = ApplyHBlend(espec->surface->pixels + out_line * espec->surface->pitchinpix + espec->DisplayRect.x, espec->LineWidths[out_line]);

  // Kind of late, but meh. ;p
  assert((espec->DisplayRect.x + espec->LineWidths[out_line]) <= 704);
 }
}
// Everything but the statistics at the start.
void CopyState(const LineRenderer& from)
{
 const size_t offs = offsetof(LineRenderer, VRAM);

 memcpy((uint8*)this + offs, (const uint8*)&from + offs, sizeof(LineRenderer) - offs);
}

void StateAction(StateMem* sm, const unsigned load, const bool data_only, uint16 (&rr)[0x100], uint16 (&cr)[2048], uint16 (&vr)[262144])
{
 SFORMAT StateRegs[] =
 {
  SFVAR(Clock28M),	// DUBIOUS

  SFVAR(MosaicVCount),

  SFVAR(VCLast),

  SFVAR(YCoordAccum),
  SFVAR(MosEff_YCoordAccum),

  SFVAR(CurXScrollIF),
  SFVAR(CurYScrollIF),
  SFVAR(CurXCoordInc),
  SFVAR(CurLSA),

  SFVAR(NBG23_YCounter),
  SFVAR(MosEff_NBG23_YCounter),

  SFVAR(CurBackTabAddr),
  SFVAR(CurBackColor),

  SFVAR(CurLCTabAddr),
  SFVAR(CurLCColor),

  // XStart and XEnd can be modified by line window processing.
  SFVAR(Window->XStart, 2, sizeof(*Window), Window),
  SFVAR(Window->XEnd, 2, sizeof(*Window), Window),
  SFVAR(Window->CurXStart, 2, sizeof(*Window), Window),
  SFVAR(Window->CurXEnd, 2, sizeof(*Window), Window),
  SFVAR(Window->CurLineWinAddr, 2, sizeof(*Window), Window),

  SFEND
 };

 // Calls to RegsWrite() should go before MDFNSS_StateAction(), and before memcpy() to VRAM and CRAM.
 if(load)
 {
  for(unsigned i = 0; i < 0x100; i++)
  {
   RegsWrite(i << 1, rr[i]);
  }
 }

 MDFNSS_StateAction(sm, load, data_only, StateRegs, "VDP2REND");

 if(load)
 {
  memcpy(VRAM, vr, sizeof(VRAM));
  memcpy(CRAM, cr, sizeof(CRAM));

  RecalcColorCache();
 }
}

};

static_assert(std::is_trivially_copyable<LineRenderer>::value && std::is_standard_layout<LineRenderer>::value, "See CopyState().");

void (LineRenderer::*const LineRenderer::WideRowInitTab[OutScaleMax - 1])(const uint16*, const uint32*, unsigned, bool) =
{
 &LineRenderer::WideRowInit<2>, &LineRenderer::WideRowInit<3>, &LineRenderer::WideRowInit<4>, &LineRenderer::WideRowInit<5>, &LineRenderer::WideRowInit<6>, &LineRenderer::WideRowInit<7>, &LineRenderer::WideRowInit<8>
};

unsigned (LineRenderer::*const LineRenderer::WideGatherTab[OutScaleMax - 1][2])(const uint16*, const uint16*, const uint32*, unsigned) =
{
 { &LineRenderer::WideGather<2, false>, &LineRenderer::WideGather<2, true> },
 { &LineRenderer::WideGather<3, false>, &LineRenderer::WideGather<3, true> },
 { &LineRenderer::WideGather<4, false>, &LineRenderer::WideGather<4, true> },
 { &LineRenderer::WideGather<5, false>, &LineRenderer::WideGather<5, true> },
 { &LineRenderer::WideGather<6, false>, &LineRenderer::WideGather<6, true> },
 { &LineRenderer::WideGather<7, false>, &LineRenderer::WideGather<7, true> },
 { &LineRenderer::WideGather<8, false>, &LineRenderer::WideGather<8, true> },
};

void (LineRenderer::*const LineRenderer::DrawNBG[2 /*bitmap enable*/][5/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(const unsigned n, uint64* bgbuf, const unsigned w, const uint32 pix_base_or) =
{
 {
  {  {  { &LineRenderer::T_DrawNBG<0, 4, 0, 0, 0, 0>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 0, 1>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 0, 2>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 4, 0, 0, 1, 0>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 1, 1>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 1, 2>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 4, 0, 0, 2, 0>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 2, 1>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 2, 2>, &LineRenderer::T_DrawNBG<0, 4, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<0, 4, 0, 1, 0, 0>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 0, 1>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 0, 2>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 4, 0, 1, 1, 0>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 1, 1>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 1, 2>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 4, 0, 1, 2, 0>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 2, 1>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 2, 2>, &LineRenderer::T_DrawNBG<0, 4, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<0, 8, 0, 0, 0, 0>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 0, 1>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 0, 2>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 8, 0, 0, 1, 0>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 1, 1>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 1, 2>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 8, 0, 0, 2, 0>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 2, 1>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 2, 2>, &LineRenderer::T_DrawNBG<0, 8, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<0, 8, 0, 1, 0, 0>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 0, 1>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 0, 2>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 8, 0, 1, 1, 0>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 1, 1>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 1, 2>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 8, 0, 1, 2, 0>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 2, 1>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 2, 2>, &LineRenderer::T_DrawNBG<0, 8, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<0, 16, 0, 0, 0, 0>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 0, 1>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 0, 2>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 0, 0, 1, 0>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 1, 1>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 1, 2>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 0, 0, 2, 0>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 2, 1>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 2, 2>, &LineRenderer::T_DrawNBG<0, 16, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<0, 16, 0, 1, 0, 0>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 0, 1>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 0, 2>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 0, 1, 1, 0>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 1, 1>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 1, 2>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 0, 1, 2, 0>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 2, 1>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 2, 2>, &LineRenderer::T_DrawNBG<0, 16, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<0, 16, 1, 0, 0, 0>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 0, 1>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 0, 2>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 1, 0, 1, 0>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 1, 1>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 1, 2>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 1, 0, 2, 0>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 2, 1>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 2, 2>, &LineRenderer::T_DrawNBG<0, 16, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<0, 16, 1, 1, 0, 0>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 0, 1>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 0, 2>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 1, 1, 1, 0>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 1, 1>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 1, 2>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 16, 1, 1, 2, 0>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 2, 1>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 2, 2>, &LineRenderer::T_DrawNBG<0, 16, 1, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<0, 32, 1, 0, 0, 0>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 0, 1>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 0, 2>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 32, 1, 0, 1, 0>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 1, 1>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 1, 2>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 32, 1, 0, 2, 0>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 2, 1>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 2, 2>, &LineRenderer::T_DrawNBG<0, 32, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<0, 32, 1, 1, 0, 0>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 0, 1>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 0, 2>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<0, 32, 1, 1, 1, 0>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 1, 1>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 1, 2>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<0, 32, 1, 1, 2, 0>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 2, 1>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 2, 2>, &LineRenderer::T_DrawNBG<0, 32, 1, 1, 2, 3>,  },  },  },
 },
 {
  {  {  { &LineRenderer::T_DrawNBG<1, 4, 0, 0, 0, 0>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 0, 1>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 0, 2>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 4, 0, 0, 1, 0>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 1, 1>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 1, 2>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 4, 0, 0, 2, 0>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 2, 1>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 2, 2>, &LineRenderer::T_DrawNBG<1, 4, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<1, 4, 0, 1, 0, 0>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 0, 1>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 0, 2>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 4, 0, 1, 1, 0>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 1, 1>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 1, 2>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 4, 0, 1, 2, 0>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 2, 1>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 2, 2>, &LineRenderer::T_DrawNBG<1, 4, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<1, 8, 0, 0, 0, 0>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 0, 1>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 0, 2>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 8, 0, 0, 1, 0>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 1, 1>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 1, 2>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 8, 0, 0, 2, 0>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 2, 1>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 2, 2>, &LineRenderer::T_DrawNBG<1, 8, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<1, 8, 0, 1, 0, 0>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 0, 1>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 0, 2>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 8, 0, 1, 1, 0>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 1, 1>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 1, 2>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 8, 0, 1, 2, 0>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 2, 1>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 2, 2>, &LineRenderer::T_DrawNBG<1, 8, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<1, 16, 0, 0, 0, 0>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 0, 1>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 0, 2>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 0, 0, 1, 0>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 1, 1>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 1, 2>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 0, 0, 2, 0>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 2, 1>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 2, 2>, &LineRenderer::T_DrawNBG<1, 16, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<1, 16, 0, 1, 0, 0>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 0, 1>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 0, 2>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 0, 1, 1, 0>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 1, 1>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 1, 2>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 0, 1, 2, 0>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 2, 1>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 2, 2>, &LineRenderer::T_DrawNBG<1, 16, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<1, 16, 1, 0, 0, 0>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 0, 1>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 0, 2>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 1, 0, 1, 0>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 1, 1>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 1, 2>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 1, 0, 2, 0>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 2, 1>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 2, 2>, &LineRenderer::T_DrawNBG<1, 16, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<1, 16, 1, 1, 0, 0>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 0, 1>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 0, 2>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 1, 1, 1, 0>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 1, 1>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 1, 2>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 16, 1, 1, 2, 0>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 2, 1>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 2, 2>, &LineRenderer::T_DrawNBG<1, 16, 1, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawNBG<1, 32, 1, 0, 0, 0>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 0, 1>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 0, 2>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 32, 1, 0, 1, 0>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 1, 1>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 1, 2>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 32, 1, 0, 2, 0>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 2, 1>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 2, 2>, &LineRenderer::T_DrawNBG<1, 32, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawNBG<1, 32, 1, 1, 0, 0>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 0, 1>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 0, 2>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawNBG<1, 32, 1, 1, 1, 0>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 1, 1>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 1, 2>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawNBG<1, 32, 1, 1, 2, 0>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 2, 1>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 2, 2>, &LineRenderer::T_DrawNBG<1, 32, 1, 1, 2, 3>,  },  },  },
 }
};

void (LineRenderer::*const LineRenderer::DrawNBG23[2/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(const unsigned n, uint64* bgbuf, const unsigned w, const uint32 pix_base_or) =
{
 {
  {    { &LineRenderer::T_DrawNBG23<4, 0, 0, 0>, &LineRenderer::T_DrawNBG23<4, 0, 0, 1>, &LineRenderer::T_DrawNBG23<4, 0, 0, 2>, &LineRenderer::T_DrawNBG23<4, 0, 0, 3>, },    { &LineRenderer::T_DrawNBG23<4, 0, 1, 0>, &LineRenderer::T_DrawNBG23<4, 0, 1, 1>, &LineRenderer::T_DrawNBG23<4, 0, 1, 2>, &LineRenderer::T_DrawNBG23<4, 0, 1, 3>, },    { &LineRenderer::T_DrawNBG23<4, 0, 2, 0>, &LineRenderer::T_DrawNBG23<4, 0, 2, 1>, &LineRenderer::T_DrawNBG23<4, 0, 2, 2>, &LineRenderer::T_DrawNBG23<4, 0, 2, 3>, }, },
  {    { &LineRenderer::T_DrawNBG23<4, 1, 0, 0>, &LineRenderer::T_DrawNBG23<4, 1, 0, 1>, &LineRenderer::T_DrawNBG23<4, 1, 0, 2>, &LineRenderer::T_DrawNBG23<4, 1, 0, 3>, },    { &LineRenderer::T_DrawNBG23<4, 1, 1, 0>, &LineRenderer::T_DrawNBG23<4, 1, 1, 1>, &LineRenderer::T_DrawNBG23<4, 1, 1, 2>, &LineRenderer::T_DrawNBG23<4, 1, 1, 3>, },    { &LineRenderer::T_DrawNBG23<4, 1, 2, 0>, &LineRenderer::T_DrawNBG23<4, 1, 2, 1>, &LineRenderer::T_DrawNBG23<4, 1, 2, 2>, &LineRenderer::T_DrawNBG23<4, 1, 2, 3>, }, },
 },
 {
  {    { &LineRenderer::T_DrawNBG23<8, 0, 0, 0>, &LineRenderer::T_DrawNBG23<8, 0, 0, 1>, &LineRenderer::T_DrawNBG23<8, 0, 0, 2>, &LineRenderer::T_DrawNBG23<8, 0, 0, 3>, },    { &LineRenderer::T_DrawNBG23<8, 0, 1, 0>, &LineRenderer::T_DrawNBG23<8, 0, 1, 1>, &LineRenderer::T_DrawNBG23<8, 0, 1, 2>, &LineRenderer::T_DrawNBG23<8, 0, 1, 3>, },    { &LineRenderer::T_DrawNBG23<8, 0, 2, 0>, &LineRenderer::T_DrawNBG23<8, 0, 2, 1>, &LineRenderer::T_DrawNBG23<8, 0, 2, 2>, &LineRenderer::T_DrawNBG23<8, 0, 2, 3>, }, },
  {    { &LineRenderer::T_DrawNBG23<8, 1, 0, 0>, &LineRenderer::T_DrawNBG23<8, 1, 0, 1>, &LineRenderer::T_DrawNBG23<8, 1, 0, 2>, &LineRenderer::T_DrawNBG23<8, 1, 0, 3>, },    { &LineRenderer::T_DrawNBG23<8, 1, 1, 0>, &LineRenderer::T_DrawNBG23<8, 1, 1, 1>, &LineRenderer::T_DrawNBG23<8, 1, 1, 2>, &LineRenderer::T_DrawNBG23<8, 1, 1, 3>, },    { &LineRenderer::T_DrawNBG23<8, 1, 2, 0>, &LineRenderer::T_DrawNBG23<8, 1, 2, 1>, &LineRenderer::T_DrawNBG23<8, 1, 2, 2>, &LineRenderer::T_DrawNBG23<8, 1, 2, 3>, }, },
 },
};

void (LineRenderer::*const LineRenderer::DrawRBG[2 /*bitmap enable*/][5/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(const bool rn, uint64* bgbuf, const unsigned w, const uint32 pix_base_or) =
{
 {
  {  {  { &LineRenderer::T_DrawRBG<0, 4, 0, 0, 0, 0>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 0, 1>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 0, 2>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 4, 0, 0, 1, 0>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 1, 1>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 1, 2>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 4, 0, 0, 2, 0>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 2, 1>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 2, 2>, &LineRenderer::T_DrawRBG<0, 4, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<0, 4, 0, 1, 0, 0>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 0, 1>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 0, 2>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 4, 0, 1, 1, 0>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 1, 1>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 1, 2>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 4, 0, 1, 2, 0>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 2, 1>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 2, 2>, &LineRenderer::T_DrawRBG<0, 4, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<0, 8, 0, 0, 0, 0>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 0, 1>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 0, 2>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 8, 0, 0, 1, 0>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 1, 1>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 1, 2>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 8, 0, 0, 2, 0>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 2, 1>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 2, 2>, &LineRenderer::T_DrawRBG<0, 8, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<0, 8, 0, 1, 0, 0>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 0, 1>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 0, 2>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 8, 0, 1, 1, 0>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 1, 1>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 1, 2>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 8, 0, 1, 2, 0>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 2, 1>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 2, 2>, &LineRenderer::T_DrawRBG<0, 8, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<0, 16, 0, 0, 0, 0>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 0, 1>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 0, 2>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 0, 0, 1, 0>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 1, 1>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 1, 2>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 0, 0, 2, 0>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 2, 1>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 2, 2>, &LineRenderer::T_DrawRBG<0, 16, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<0, 16, 0, 1, 0, 0>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 0, 1>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 0, 2>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 0, 1, 1, 0>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 1, 1>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 1, 2>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 0, 1, 2, 0>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 2, 1>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 2, 2>, &LineRenderer::T_DrawRBG<0, 16, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<0, 16, 1, 0, 0, 0>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 0, 1>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 0, 2>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 1, 0, 1, 0>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 1, 1>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 1, 2>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 1, 0, 2, 0>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 2, 1>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 2, 2>, &LineRenderer::T_DrawRBG<0, 16, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<0, 16, 1, 1, 0, 0>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 0, 1>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 0, 2>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 1, 1, 1, 0>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 1, 1>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 1, 2>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 16, 1, 1, 2, 0>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 2, 1>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 2, 2>, &LineRenderer::T_DrawRBG<0, 16, 1, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<0, 32, 1, 0, 0, 0>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 0, 1>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 0, 2>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 32, 1, 0, 1, 0>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 1, 1>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 1, 2>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 32, 1, 0, 2, 0>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 2, 1>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 2, 2>, &LineRenderer::T_DrawRBG<0, 32, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<0, 32, 1, 1, 0, 0>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 0, 1>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 0, 2>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<0, 32, 1, 1, 1, 0>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 1, 1>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 1, 2>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<0, 32, 1, 1, 2, 0>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 2, 1>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 2, 2>, &LineRenderer::T_DrawRBG<0, 32, 1, 1, 2, 3>,  },  },  },
 },
 {
  {  {  { &LineRenderer::T_DrawRBG<1, 4, 0, 0, 0, 0>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 0, 1>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 0, 2>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 4, 0, 0, 1, 0>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 1, 1>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 1, 2>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 4, 0, 0, 2, 0>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 2, 1>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 2, 2>, &LineRenderer::T_DrawRBG<1, 4, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<1, 4, 0, 1, 0, 0>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 0, 1>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 0, 2>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 4, 0, 1, 1, 0>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 1, 1>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 1, 2>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 4, 0, 1, 2, 0>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 2, 1>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 2, 2>, &LineRenderer::T_DrawRBG<1, 4, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<1, 8, 0, 0, 0, 0>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 0, 1>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 0, 2>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 8, 0, 0, 1, 0>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 1, 1>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 1, 2>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 8, 0, 0, 2, 0>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 2, 1>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 2, 2>, &LineRenderer::T_DrawRBG<1, 8, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<1, 8, 0, 1, 0, 0>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 0, 1>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 0, 2>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 8, 0, 1, 1, 0>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 1, 1>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 1, 2>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 8, 0, 1, 2, 0>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 2, 1>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 2, 2>, &LineRenderer::T_DrawRBG<1, 8, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<1, 16, 0, 0, 0, 0>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 0, 1>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 0, 2>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 0, 0, 1, 0>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 1, 1>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 1, 2>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 0, 0, 2, 0>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 2, 1>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 2, 2>, &LineRenderer::T_DrawRBG<1, 16, 0, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<1, 16, 0, 1, 0, 0>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 0, 1>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 0, 2>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 0, 1, 1, 0>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 1, 1>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 1, 2>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 0, 1, 2, 0>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 2, 1>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 2, 2>, &LineRenderer::T_DrawRBG<1, 16, 0, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<1, 16, 1, 0, 0, 0>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 0, 1>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 0, 2>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 1, 0, 1, 0>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 1, 1>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 1, 2>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 1, 0, 2, 0>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 2, 1>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 2, 2>, &LineRenderer::T_DrawRBG<1, 16, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<1, 16, 1, 1, 0, 0>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 0, 1>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 0, 2>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 1, 1, 1, 0>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 1, 1>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 1, 2>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 16, 1, 1, 2, 0>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 2, 1>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 2, 2>, &LineRenderer::T_DrawRBG<1, 16, 1, 1, 2, 3>,  },  },  },
  {  {  { &LineRenderer::T_DrawRBG<1, 32, 1, 0, 0, 0>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 0, 1>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 0, 2>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 32, 1, 0, 1, 0>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 1, 1>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 1, 2>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 32, 1, 0, 2, 0>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 2, 1>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 2, 2>, &LineRenderer::T_DrawRBG<1, 32, 1, 0, 2, 3>,  },  },  {  { &LineRenderer::T_DrawRBG<1, 32, 1, 1, 0, 0>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 0, 1>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 0, 2>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 0, 3>,  },  { &LineRenderer::T_DrawRBG<1, 32, 1, 1, 1, 0>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 1, 1>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 1, 2>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 1, 3>,  },  { &LineRenderer::T_DrawRBG<1, 32, 1, 1, 2, 0>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 2, 1>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 2, 2>, &LineRenderer::T_DrawRBG<1, 32, 1, 1, 2, 3>,  },  },  },
 }
};

#define WRT_CC(bm, bpp, rgb, igntp, prio) { &LineRenderer::T_DrawWideRBG<bm, bpp, rgb, igntp, prio, 0>, &LineRenderer::T_DrawWideRBG<bm, bpp, rgb, igntp, prio, 1>, &LineRenderer::T_DrawWideRBG<bm, bpp, rgb, igntp, prio, 2>, &LineRenderer::T_DrawWideRBG<bm, bpp, rgb, igntp, prio, 3> }
#define WRT_PRIO(bm, bpp, rgb, igntp) { WRT_CC(bm, bpp, rgb, igntp, 0), WRT_CC(bm, bpp, rgb, igntp, 1), WRT_CC(bm, bpp, rgb, igntp, 2) }
#define WRT_COL(bm, bpp, rgb) { WRT_PRIO(bm, bpp, rgb, 0), WRT_PRIO(bm, bpp, rgb, 1) }
#define WRT_BM(bm) { WRT_COL(bm, 4, 0), WRT_COL(bm, 8, 0), WRT_COL(bm, 16, 0), WRT_COL(bm, 16, 1), WRT_COL(bm, 32, 1) }

void (LineRenderer::*const LineRenderer::DrawWideRBG[2 /*bitmap enable*/][5/*col mode*/][2/*igntp*/][3/*priomode*/][4/*ccmode*/])(WideRotLayer* wl) =
{
 WRT_BM(0),
 WRT_BM(1)
};

#undef WRT_BM
#undef WRT_COL
#undef WRT_PRIO
#undef WRT_CC

void (LineRenderer::*const LineRenderer::DrawSpriteData[2][2][0x40])(const uint16* vdp1sb, const bool vdp1_hires8, unsigned w) =
{
 {
  { &LineRenderer::T_DrawSpriteData<0, 0, 0x00>, &LineRenderer::T_DrawSpriteData<0, 0, 0x01>, &LineRenderer::T_DrawSpriteData<0, 0, 0x02>, &LineRenderer::T_DrawSpriteData<0, 0, 0x03>, &LineRenderer::T_DrawSpriteData<0, 0, 0x04>, &LineRenderer::T_DrawSpriteData<0, 0, 0x05>, &LineRenderer::T_DrawSpriteData<0, 0, 0x06>, &LineRenderer::T_DrawSpriteData<0, 0, 0x07>, &LineRenderer::T_DrawSpriteData<0, 0, 0x08>, &LineRenderer::T_DrawSpriteData<0, 0, 0x09>, &LineRenderer::T_DrawSpriteData<0, 0, 0x0a>, &LineRenderer::T_DrawSpriteData<0, 0, 0x0b>, &LineRenderer::T_DrawSpriteData<0, 0, 0x0c>, &LineRenderer::T_DrawSpriteData<0, 0, 0x0d>, &LineRenderer::T_DrawSpriteData<0, 0, 0x0e>, &LineRenderer::T_DrawSpriteData<0, 0, 0x0f>, &LineRenderer::T_DrawSpriteData<0, 0, 0x10>, &LineRenderer::T_DrawSpriteData<0, 0, 0x11>, &LineRenderer::T_DrawSpriteData<0, 0, 0x12>, &LineRenderer::T_DrawSpriteData<0, 0, 0x13>, &LineRenderer::T_DrawSpriteData<0, 0, 0x14>, &LineRenderer::T_DrawSpriteData<0, 0, 0x15>, &LineRenderer::T_DrawSpriteData<0, 0, 0x16>, &LineRenderer::T_DrawSpriteData<0, 0, 0x17>, &LineRenderer::T_DrawSpriteData<0, 0, 0x18>, &LineRenderer::T_DrawSpriteData<0, 0, 0x19>, &LineRenderer::T_DrawSpriteData<0, 0, 0x1a>, &LineRenderer::T_DrawSpriteData<0, 0, 0x1b>, &LineRenderer::T_DrawSpriteData<0, 0, 0x1c>, &LineRenderer::T_DrawSpriteData<0, 0, 0x1d>, &LineRenderer::T_DrawSpriteData<0, 0, 0x1e>, &LineRenderer::T_DrawSpriteData<0, 0, 0x1f>, &LineRenderer::T_DrawSpriteData<0, 0, 0x20>, &LineRenderer::T_DrawSpriteData<0, 0, 0x21>, &LineRenderer::T_DrawSpriteData<0, 0, 0x22>, &LineRenderer::T_DrawSpriteData<0, 0, 0x23>, &LineRenderer::T_DrawSpriteData<0, 0, 0x24>, &LineRenderer::T_DrawSpriteData<0, 0, 0x25>, &LineRenderer::T_DrawSpriteData<0, 0, 0x26>, &LineRenderer::T_DrawSpriteData<0, 0, 0x27>, &LineRenderer::T_DrawSpriteData<0, 0, 0x28>, &LineRenderer::T_DrawSpriteData<0, 0, 0x29>, &LineRenderer::T_DrawSpriteData<0, 0, 0x2a>, &LineRenderer::T_DrawSpriteData<0, 0, 0x2b>, &LineRenderer::T_DrawSpriteData<0, 0, 0x2c>, &LineRenderer::T_DrawSpriteData<0, 0, 0x2d>, &LineRenderer::T_DrawSpriteData<0, 0, 0x2e>, &LineRenderer::T_DrawSpriteData<0, 0, 0x2f>, &LineRenderer::T_DrawSpriteData<0, 0, 0x30>, &LineRenderer::T_DrawSpriteData<0, 0, 0x31>, &LineRenderer::T_DrawSpriteData<0, 0, 0x32>, &LineRenderer::T_DrawSpriteData<0, 0, 0x33>, &LineRenderer::T_DrawSpriteData<0, 0, 0x34>, &LineRenderer::T_DrawSpriteData<0, 0, 0x35>, &LineRenderer::T_DrawSpriteData<0, 0, 0x36>, &LineRenderer::T_DrawSpriteData<0, 0, 0x37>, &LineRenderer::T_DrawSpriteData<0, 0, 0x38>, &LineRenderer::T_DrawSpriteData<0, 0, 0x39>, &LineRenderer::T_DrawSpriteData<0, 0, 0x3a>, &LineRenderer::T_DrawSpriteData<0, 0, 0x3b>, &LineRenderer::T_DrawSpriteData<0, 0, 0x3c>, &LineRenderer::T_DrawSpriteData<0, 0, 0x3d>, &LineRenderer::T_DrawSpriteData<0, 0, 0x3e>, &LineRenderer::T_DrawSpriteData<0, 0, 0x3f> },
  { &LineRenderer::T_DrawSpriteData<0, 1, 0x00>, &LineRenderer::T_DrawSpriteData<0, 1, 0x01>, &LineRenderer::T_DrawSpriteData<0, 1, 0x02>, &LineRenderer::T_DrawSpriteData<0, 1, 0x03>, &LineRenderer::T_DrawSpriteData<0, 1, 0x04>, &LineRenderer::T_DrawSpriteData<0, 1, 0x05>, &LineRenderer::T_DrawSpriteData<0, 1, 0x06>, &LineRenderer::T_DrawSpriteData<0, 1, 0x07>, &LineRenderer::T_DrawSpriteData<0, 1, 0x08>, &LineRenderer::T_DrawSpriteData<0, 1, 0x09>, &LineRenderer::T_DrawSpriteData<0, 1, 0x0a>, &LineRenderer::T_DrawSpriteData<0, 1, 0x0b>, &LineRenderer::T_DrawSpriteData<0, 1, 0x0c>, &LineRenderer::T_DrawSpriteData<0, 1, 0x0d>, &LineRenderer::T_DrawSpriteData<0, 1, 0x0e>, &LineRenderer::T_DrawSpriteData<0, 1, 0x0f>, &LineRenderer::T_DrawSpriteData<0, 1, 0x10>, &LineRenderer::T_DrawSpriteData<0, 1, 0x11>, &LineRenderer::T_DrawSpriteData<0, 1, 0x12>, &LineRenderer::T_DrawSpriteData<0, 1, 0x13>, &LineRenderer::T_DrawSpriteData<0, 1, 0x14>, &LineRenderer::T_DrawSpriteData<0, 1, 0x15>, &LineRenderer::T_DrawSpriteData<0, 1, 0x16>, &LineRenderer::T_DrawSpriteData<0, 1, 0x17>, &LineRenderer::T_DrawSpriteData<0, 1, 0x18>, &LineRenderer::T_DrawSpriteData<0, 1, 0x19>, &LineRenderer::T_DrawSpriteData<0, 1, 0x1a>, &LineRenderer::T_DrawSpriteData<0, 1, 0x1b>, &LineRenderer::T_DrawSpriteData<0, 1, 0x1c>, &LineRenderer::T_DrawSpriteData<0, 1, 0x1d>, &LineRenderer::T_DrawSpriteData<0, 1, 0x1e>, &LineRenderer::T_DrawSpriteData<0, 1, 0x1f>, &LineRenderer::T_DrawSpriteData<0, 1, 0x20>, &LineRenderer::T_DrawSpriteData<0, 1, 0x21>, &LineRenderer::T_DrawSpriteData<0, 1, 0x22>, &LineRenderer::T_DrawSpriteData<0, 1, 0x23>, &LineRenderer::T_DrawSpriteData<0, 1, 0x24>, &LineRenderer::T_DrawSpriteData<0, 1, 0x25>, &LineRenderer::T_DrawSpriteData<0, 1, 0x26>, &LineRenderer::T_DrawSpriteData<0, 1, 0x27>, &LineRenderer::T_DrawSpriteData<0, 1, 0x28>, &LineRenderer::T_DrawSpriteData<0, 1, 0x29>, &LineRenderer::T_DrawSpriteData<0, 1, 0x2a>, &LineRenderer::T_DrawSpriteData<0, 1, 0x2b>, &LineRenderer::T_DrawSpriteData<0, 1, 0x2c>, &LineRenderer::T_DrawSpriteData<0, 1, 0x2d>, &LineRenderer::T_DrawSpriteData<0, 1, 0x2e>, &LineRenderer::T_DrawSpriteData<0, 1, 0x2f>, &LineRenderer::T_DrawSpriteData<0, 1, 0x30>, &LineRenderer::T_DrawSpriteData<0, 1, 0x31>, &LineRenderer::T_DrawSpriteData<0, 1, 0x32>, &LineRenderer::T_DrawSpriteData<0, 1, 0x33>, &LineRenderer::T_DrawSpriteData<0, 1, 0x34>, &LineRenderer::T_DrawSpriteData<0, 1, 0x35>, &LineRenderer::T_DrawSpriteData<0, 1, 0x36>, &LineRenderer::T_DrawSpriteData<0, 1, 0x37>, &LineRenderer::T_DrawSpriteData<0, 1, 0x38>, &LineRenderer::T_DrawSpriteData<0, 1, 0x39>, &LineRenderer::T_DrawSpriteData<0, 1, 0x3a>, &LineRenderer::T_DrawSpriteData<0, 1, 0x3b>, &LineRenderer::T_DrawSpriteData<0, 1, 0x3c>, &LineRenderer::T_DrawSpriteData<0, 1, 0x3d>, &LineRenderer::T_DrawSpriteData<0, 1, 0x3e>, &LineRenderer::T_DrawSpriteData<0, 1, 0x3f> },
 },
 {
  { &LineRenderer::T_DrawSpriteData<1, 0, 0x00>, &LineRenderer::T_DrawSpriteData<1, 0, 0x01>, &LineRenderer::T_DrawSpriteData<1, 0, 0x02>, &LineRenderer::T_DrawSpriteData<1, 0, 0x03>, &LineRenderer::T_DrawSpriteData<1, 0, 0x04>, &LineRenderer::T_DrawSpriteData<1, 0, 0x05>, &LineRenderer::T_DrawSpriteData<1, 0, 0x06>, &LineRenderer::T_DrawSpriteData<1, 0, 0x07>, &LineRenderer::T_DrawSpriteData<1, 0, 0x08>, &LineRenderer::T_DrawSpriteData<1, 0, 0x09>, &LineRenderer::T_DrawSpriteData<1, 0, 0x0a>, &LineRenderer::T_DrawSpriteData<1, 0, 0x0b>, &LineRenderer::T_DrawSpriteData<1, 0, 0x0c>, &LineRenderer::T_DrawSpriteData<1, 0, 0x0d>, &LineRenderer::T_DrawSpriteData<1, 0, 0x0e>, &LineRenderer::T_DrawSpriteData<1, 0, 0x0f>, &LineRenderer::T_DrawSpriteData<1, 0, 0x10>, &LineRenderer::T_DrawSpriteData<1, 0, 0x11>, &LineRenderer::T_DrawSpriteData<1, 0, 0x12>, &LineRenderer::T_DrawSpriteData<1, 0, 0x13>, &LineRenderer::T_DrawSpriteData<1, 0, 0x14>, &LineRenderer::T_DrawSpriteData<1, 0, 0x15>, &LineRenderer::T_DrawSpriteData<1, 0, 0x16>, &LineRenderer::T_DrawSpriteData<1, 0, 0x17>, &LineRenderer::T_DrawSpriteData<1, 0, 0x18>, &LineRenderer::T_DrawSpriteData<1, 0, 0x19>, &LineRenderer::T_DrawSpriteData<1, 0, 0x1a>, &LineRenderer::T_DrawSpriteData<1, 0, 0x1b>, &LineRenderer::T_DrawSpriteData<1, 0, 0x1c>, &LineRenderer::T_DrawSpriteData<1, 0, 0x1d>, &LineRenderer::T_DrawSpriteData<1, 0, 0x1e>, &LineRenderer::T_DrawSpriteData<1, 0, 0x1f>, &LineRenderer::T_DrawSpriteData<1, 0, 0x20>, &LineRenderer::T_DrawSpriteData<1, 0, 0x21>, &LineRenderer::T_DrawSpriteData<1, 0, 0x22>, &LineRenderer::T_DrawSpriteData<1, 0, 0x23>, &LineRenderer::T_DrawSpriteData<1, 0, 0x24>, &LineRenderer::T_DrawSpriteData<1, 0, 0x25>, &LineRenderer::T_DrawSpriteData<1, 0, 0x26>, &LineRenderer::T_DrawSpriteData<1, 0, 0x27>, &LineRenderer::T_DrawSpriteData<1, 0, 0x28>, &LineRenderer::T_DrawSpriteData<1, 0, 0x29>, &LineRenderer::T_DrawSpriteData<1, 0, 0x2a>, &LineRenderer::T_DrawSpriteData<1, 0, 0x2b>, &LineRenderer::T_DrawSpriteData<1, 0, 0x2c>, &LineRenderer::T_DrawSpriteData<1, 0, 0x2d>, &LineRenderer::T_DrawSpriteData<1, 0, 0x2e>, &LineRenderer::T_DrawSpriteData<1, 0, 0x2f>, &LineRenderer::T_DrawSpriteData<1, 0, 0x30>, &LineRenderer::T_DrawSpriteData<1, 0, 0x31>, &LineRenderer::T_DrawSpriteData<1, 0, 0x32>, &LineRenderer::T_DrawSpriteData<1, 0, 0x33>, &LineRenderer::T_DrawSpriteData<1, 0, 0x34>, &LineRenderer::T_DrawSpriteData<1, 0, 0x35>, &LineRenderer::T_DrawSpriteData<1, 0, 0x36>, &LineRenderer::T_DrawSpriteData<1, 0, 0x37>, &LineRenderer::T_DrawSpriteData<1, 0, 0x38>, &LineRenderer::T_DrawSpriteData<1, 0, 0x39>, &LineRenderer::T_DrawSpriteData<1, 0, 0x3a>, &LineRenderer::T_DrawSpriteData<1, 0, 0x3b>, &LineRenderer::T_DrawSpriteData<1, 0, 0x3c>, &LineRenderer::T_DrawSpriteData<1, 0, 0x3d>, &LineRenderer::T_DrawSpriteData<1, 0, 0x3e>, &LineRenderer::T_DrawSpriteData<1, 0, 0x3f> },
  { &LineRenderer::T_DrawSpriteData<1, 1, 0x00>, &LineRenderer::T_DrawSpriteData<1, 1, 0x01>, &LineRenderer::T_DrawSpriteData<1, 1, 0x02>, &LineRenderer::T_DrawSpriteData<1, 1, 0x03>, &LineRenderer::T_DrawSpriteData<1, 1, 0x04>, &LineRenderer::T_DrawSpriteData<1, 1, 0x05>, &LineRenderer::T_DrawSpriteData<1, 1, 0x06>, &LineRenderer::T_DrawSpriteData<1, 1, 0x07>, &LineRenderer::T_DrawSpriteData<1, 1, 0x08>, &LineRenderer::T_DrawSpriteData<1, 1, 0x09>, &LineRenderer::T_DrawSpriteData<1, 1, 0x0a>, &LineRenderer::T_DrawSpriteData<1, 1, 0x0b>, &LineRenderer::T_DrawSpriteData<1, 1, 0x0c>, &LineRenderer::T_DrawSpriteData<1, 1, 0x0d>, &LineRenderer::T_DrawSpriteData<1, 1, 0x0e>, &LineRenderer::T_DrawSpriteData<1, 1, 0x0f>, &LineRenderer::T_DrawSpriteData<1, 1, 0x10>, &LineRenderer::T_DrawSpriteData<1, 1, 0x11>, &LineRenderer::T_DrawSpriteData<1, 1, 0x12>, &LineRenderer::T_DrawSpriteData<1, 1, 0x13>, &LineRenderer::T_DrawSpriteData<1, 1, 0x14>, &LineRenderer::T_DrawSpriteData<1, 1, 0x15>, &LineRenderer::T_DrawSpriteData<1, 1, 0x16>, &LineRenderer::T_DrawSpriteData<1, 1, 0x17>, &LineRenderer::T_DrawSpriteData<1, 1, 0x18>, &LineRenderer::T_DrawSpriteData<1, 1, 0x19>, &LineRenderer::T_DrawSpriteData<1, 1, 0x1a>, &LineRenderer::T_DrawSpriteData<1, 1, 0x1b>, &LineRenderer::T_DrawSpriteData<1, 1, 0x1c>, &LineRenderer::T_DrawSpriteData<1, 1, 0x1d>, &LineRenderer::T_DrawSpriteData<1, 1, 0x1e>, &LineRenderer::T_DrawSpriteData<1, 1, 0x1f>, &LineRenderer::T_DrawSpriteData<1, 1, 0x20>, &LineRenderer::T_DrawSpriteData<1, 1, 0x21>, &LineRenderer::T_DrawSpriteData<1, 1, 0x22>, &LineRenderer::T_DrawSpriteData<1, 1, 0x23>, &LineRenderer::T_DrawSpriteData<1, 1, 0x24>, &LineRenderer::T_DrawSpriteData<1, 1, 0x25>, &LineRenderer::T_DrawSpriteData<1, 1, 0x26>, &LineRenderer::T_DrawSpriteData<1, 1, 0x27>, &LineRenderer::T_DrawSpriteData<1, 1, 0x28>, &LineRenderer::T_DrawSpriteData<1, 1, 0x29>, &LineRenderer::T_DrawSpriteData<1, 1, 0x2a>, &LineRenderer::T_DrawSpriteData<1, 1, 0x2b>, &LineRenderer::T_DrawSpriteData<1, 1, 0x2c>, &LineRenderer::T_DrawSpriteData<1, 1, 0x2d>, &LineRenderer::T_DrawSpriteData<1, 1, 0x2e>, &LineRenderer::T_DrawSpriteData<1, 1, 0x2f>, &LineRenderer::T_DrawSpriteData<1, 1, 0x30>, &LineRenderer::T_DrawSpriteData<1, 1, 0x31>, &LineRenderer::T_DrawSpriteData<1, 1, 0x32>, &LineRenderer::T_DrawSpriteData<1, 1, 0x33>, &LineRenderer::T_DrawSpriteData<1, 1, 0x34>, &LineRenderer::T_DrawSpriteData<1, 1, 0x35>, &LineRenderer::T_DrawSpriteData<1, 1, 0x36>, &LineRenderer::T_DrawSpriteData<1, 1, 0x37>, &LineRenderer::T_DrawSpriteData<1, 1, 0x38>, &LineRenderer::T_DrawSpriteData<1, 1, 0x39>, &LineRenderer::T_DrawSpriteData<1, 1, 0x3a>, &LineRenderer::T_DrawSpriteData<1, 1, 0x3b>, &LineRenderer::T_DrawSpriteData<1, 1, 0x3c>, &LineRenderer::T_DrawSpriteData<1, 1, 0x3d>, &LineRenderer::T_DrawSpriteData<1, 1, 0x3e>, &LineRenderer::T_DrawSpriteData<1, 1, 0x3f> },
 }
};

unsigned (LineRenderer::*const LineRenderer::WideRotGatherTab[OutScaleMax - 1][2][2])(const uint16*, const uint16*, const uint16*, const uint32*, const unsigned, const unsigned, const unsigned) =
{
 { { &LineRenderer::WideRotGather<2, false, false>, &LineRenderer::WideRotGather<2, false, true> }, { &LineRenderer::WideRotGather<2, true, false>, &LineRenderer::WideRotGather<2, true, true> } },
 { { &LineRenderer::WideRotGather<3, false, false>, &LineRenderer::WideRotGather<3, false, true> }, { &LineRenderer::WideRotGather<3, true, false>, &LineRenderer::WideRotGather<3, true, true> } },
 { { &LineRenderer::WideRotGather<4, false, false>, &LineRenderer::WideRotGather<4, false, true> }, { &LineRenderer::WideRotGather<4, true, false>, &LineRenderer::WideRotGather<4, true, true> } },
 { { &LineRenderer::WideRotGather<5, false, false>, &LineRenderer::WideRotGather<5, false, true> }, { &LineRenderer::WideRotGather<5, true, false>, &LineRenderer::WideRotGather<5, true, true> } },
 { { &LineRenderer::WideRotGather<6, false, false>, &LineRenderer::WideRotGather<6, false, true> }, { &LineRenderer::WideRotGather<6, true, false>, &LineRenderer::WideRotGather<6, true, true> } },
 { { &LineRenderer::WideRotGather<7, false, false>, &LineRenderer::WideRotGather<7, false, true> }, { &LineRenderer::WideRotGather<7, true, false>, &LineRenderer::WideRotGather<7, true, true> } },
 { { &LineRenderer::WideRotGather<8, false, false>, &LineRenderer::WideRotGather<8, false, true> }, { &LineRenderer::WideRotGather<8, true, false>, &LineRenderer::WideRotGather<8, true, true> } },
};

void (LineRenderer::*const LineRenderer::MixIt[2][7][2][2])(uint32* target, const unsigned vdp2_line, const unsigned w, const uint32 back_rgb24, const uint64* blursrc) =
{
 {  {  { &LineRenderer::T_MixIt<0, 0, 0, 0>, &LineRenderer::T_MixIt<0, 0, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 0, 1, 0>, &LineRenderer::T_MixIt<0, 0, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<0, 1, 0, 0>, &LineRenderer::T_MixIt<0, 1, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 1, 1, 0>, &LineRenderer::T_MixIt<0, 1, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<0, 2, 0, 0>, &LineRenderer::T_MixIt<0, 2, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 2, 1, 0>, &LineRenderer::T_MixIt<0, 2, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<0, 3, 0, 0>, &LineRenderer::T_MixIt<0, 3, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 3, 1, 0>, &LineRenderer::T_MixIt<0, 3, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<0, 4, 0, 0>, &LineRenderer::T_MixIt<0, 4, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 4, 1, 0>, &LineRenderer::T_MixIt<0, 4, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<0, 5, 0, 0>, &LineRenderer::T_MixIt<0, 5, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 5, 1, 0>, &LineRenderer::T_MixIt<0, 5, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<0, 6, 0, 0>, &LineRenderer::T_MixIt<0, 6, 0, 1>,  },  { &LineRenderer::T_MixIt<0, 6, 1, 0>, &LineRenderer::T_MixIt<0, 6, 1, 1>,  },  },  },
 {  {  { &LineRenderer::T_MixIt<1, 0, 0, 0>, &LineRenderer::T_MixIt<1, 0, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 0, 1, 0>, &LineRenderer::T_MixIt<1, 0, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<1, 1, 0, 0>, &LineRenderer::T_MixIt<1, 1, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 1, 1, 0>, &LineRenderer::T_MixIt<1, 1, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<1, 2, 0, 0>, &LineRenderer::T_MixIt<1, 2, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 2, 1, 0>, &LineRenderer::T_MixIt<1, 2, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<1, 3, 0, 0>, &LineRenderer::T_MixIt<1, 3, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 3, 1, 0>, &LineRenderer::T_MixIt<1, 3, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<1, 4, 0, 0>, &LineRenderer::T_MixIt<1, 4, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 4, 1, 0>, &LineRenderer::T_MixIt<1, 4, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<1, 5, 0, 0>, &LineRenderer::T_MixIt<1, 5, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 5, 1, 0>, &LineRenderer::T_MixIt<1, 5, 1, 1>,  },  },  {  { &LineRenderer::T_MixIt<1, 6, 0, 0>, &LineRenderer::T_MixIt<1, 6, 0, 1>,  },  { &LineRenderer::T_MixIt<1, 6, 1, 0>, &LineRenderer::T_MixIt<1, 6, 1, 1>,  },  },  },
};

//
//
//
// Rendering threads.
//
// The emulation thread puts everything that's written to the VDP2, and the lines to draw, into a queue.  Each rendering thread goes
// through all of the queue, in order, and does the writes to its own LineRenderer.  So it has the state that the VDP2 had at any
// line, whatever has been written since.  The thread that gets to a line first draws it, and the others only work out what
// carries over to later lines.  The picture is the same with any number of threads.
//
// Only the first thread is used unless the output is enlarged.
//
enum : unsigned { RThreadsMax = 8 };

static LineRenderer Renderers[RThreadsMax];

static struct RThreadInfo
{
 MThreading::Thread* Thread;
 MThreading::Sem* WakeupSem;
 uint32 LineCounter;	// Lines come across in the queue so far, drawn by this thread or not.
 //
 // Shared with the emulation thread.
 //
 alignas(64) std::atomic_uint_least32_t ReadPos;	// How far it has got in the queue; goes up forever, and wraps.
 std::atomic_bool Asleep;
} RThreads[RThreadsMax];

static unsigned RThreadCount;
static uint64 RThreadAffinity;

enum
{
 COMMAND_WRITE8 = 0,
 COMMAND_WRITE16,

 COMMAND_DRAW_LINE,

 COMMAND_SET_LEM,

 COMMAND_SET_BUSYWAIT,

 COMMAND_RESET,
 COMMAND_EXIT	// Arg32: number of the first thread it's for; those after it exit too.
};

struct WQ_Entry
{
 uint16 Command;
 uint16 Arg16;
 uint32 Arg32;
};

static std::array<WQ_Entry, 0x80000> WQ;
alignas(64) static std::atomic_uint_least32_t WQ_WritePos;	// Same units as RThreadInfo::ReadPos.
alignas(64) static uint32 WQ_ReadPosMin;	// Emulation thread's idea of where the slowest rendering thread is; may be behind.
static bool DoWakeupIfNecessary;
alignas(64) static std::atomic_int_least32_t DrawCounter;	// Lines in the queue that haven't been drawn yet.

// For the last lines that threads have started to draw: their numbers(as RThreadInfo::LineCounter), at index number % size.
static std::array<std::atomic_uint_least32_t, 1024> LineTaken;

static void WQ_UpdateReadPosMin(void)
{
 const uint32 wp = WQ_WritePos.load(std::memory_order_relaxed);
 uint32 most = 0;

 for(unsigned i = 0; i < RThreadCount; i++)
  most = std::max<uint32>(most, wp - RThreads[i].ReadPos.load(std::memory_order_acquire));

 WQ_ReadPosMin = wp - most;
}

static NO_INLINE void WQ_WaitForSpace(void)
{
 WQ_UpdateReadPosMin();

 while((WQ_WritePos.load(std::memory_order_relaxed) - WQ_ReadPosMin) >= WQ.size())
 {
  Time::SleepMS(1);
  WQ_UpdateReadPosMin();
 }
}

static INLINE void WWQ(uint16 command, uint32 arg32 = 0, uint16 arg16 = 0)
{
 const uint32 wp = WQ_WritePos.load(std::memory_order_relaxed);

 if(MDFN_UNLIKELY((wp - WQ_ReadPosMin) >= WQ.size()))
  WQ_WaitForSpace();

 WQ_Entry* wqe = &WQ[wp % WQ.size()];

 wqe->Command = command;
 wqe->Arg16 = arg16;
 wqe->Arg32 = arg32;

 WQ_WritePos.store(wp + 1, std::memory_order_release);
}

// Waits until all threads have done everything that's in the queue; what they have written is safe to look at then.
static void WQ_Drain(void)
{
 for(WQ_UpdateReadPosMin(); WQ_ReadPosMin != WQ_WritePos.load(std::memory_order_relaxed); WQ_UpdateReadPosMin())
  Time::SleepMS(1);
}

static void WakeSleeping(void)
{
 for(unsigned i = 0; i < RThreadCount; i++)
 {
  if(RThreads[i].Asleep.load(std::memory_order_relaxed) && RThreads[i].Asleep.exchange(false, std::memory_order_relaxed))
   MThreading::Sem_Post(RThreads[i].WakeupSem);
 }
}

static INLINE bool TakeLine(const unsigned thread, const uint32 number, const uint16 vdp2_line)
{
 if(RThreadCount == 1)
  return true;

 if(MDFN_UNLIKELY(Renderers[thread].LineNeedsLast(vdp2_line)) && thread)
  return false;

 auto& lt = LineTaken[number % LineTaken.size()];
 uint_least32_t last = lt.load(std::memory_order_relaxed);

 return (int32)(number - last) > 0 && lt.compare_exchange_strong(last, number, std::memory_order_relaxed);
}

static int RThreadEntry(void* data)
{
 const unsigned thread = (RThreadInfo*)data - RThreads;
 RThreadInfo& rt = RThreads[thread];
 LineRenderer& lr = Renderers[thread];
 uint32 rp = rt.ReadPos.load(std::memory_order_relaxed);
 bool DoBusyWait = false;
 bool Running = true;

 while(MDFN_LIKELY(Running))
 {
  while(MDFN_UNLIKELY(WQ_WritePos.load(std::memory_order_acquire) == rp))
  {
   if(!DoBusyWait)
   {
    rt.Asleep.store(true, std::memory_order_relaxed);
    MThreading::Sem_TimedWait(rt.WakeupSem, 1);
    rt.Asleep.store(false, std::memory_order_relaxed);
   }
   else
   {
#ifdef MDFN_SS_BUSYWAIT_PAUSE
    asm volatile("pause\n\tpause\n\tpause\n\tpause\n\tpause\n\tpause\n\tpause\n\t");
#else
    for(int i = 1000; i; i--)
    {
     #ifdef _MSC_VER
     __nop();
     #else
     asm volatile("nop\n\t");
     #endif
    }
#endif
   }
  }
  //
  //
  //
  const WQ_Entry* wqe = &WQ[rp % WQ.size()];

  switch(wqe->Command)
  {
   case COMMAND_WRITE8:
	lr.MemW<uint8>(wqe->Arg32, wqe->Arg16);
	break;

   case COMMAND_WRITE16:
	lr.MemW<uint16>(wqe->Arg32, wqe->Arg16);
	break;

   case COMMAND_DRAW_LINE:
	if(TakeLine(thread, ++rt.LineCounter, wqe->Arg32 >> 16))
	{
	 if(MDFN_UNLIKELY(PerfReport))
	 {
	  const int64 dt0 = Time::MonoUS();

	  lr.DrawLine((uint16)wqe->Arg32, wqe->Arg32 >> 16, wqe->Arg16);
	  lr.WideT[0] += Time::MonoUS() - dt0;
	  lr.WideLines[0]++;
	 }
	 else
	  lr.DrawLine((uint16)wqe->Arg32, wqe->Arg32 >> 16, wqe->Arg16);
	 //
	 DrawCounter.fetch_sub(1, std::memory_order_release);
	}
	else
	 lr.SkipLine(wqe->Arg32 >> 16, wqe->Arg16);
	break;

   case COMMAND_RESET:
	lr.Reset(wqe->Arg32);
	break;

   case COMMAND_SET_LEM:
	lr.UserLayerEnableMask = wqe->Arg32;
	break;

   case COMMAND_SET_BUSYWAIT:
	DoBusyWait = wqe->Arg32 && !thread;	// The others are only needed when there's a lot to do, and are woken up then.
	break;

   case COMMAND_EXIT:
	Running = (thread < wqe->Arg32);
	break;
  }
  //
  //
  //
  rp++;
  rt.ReadPos.store(rp, std::memory_order_release);
 }

 return 0;
}

//
// Changes the number of rendering threads.  There's always the first one.
//
static void SetThreadCount(const unsigned count)
{
 if(count == RThreadCount)
  return;

 WWQ(COMMAND_EXIT, 1);
 WQ_Drain();	// The first thread looks at the number of threads as long as there are lines left.

 for(unsigned i = 1; i < RThreadCount; i++)
 {
  MThreading::Thread_Wait(RThreads[i].Thread, NULL);
  RThreads[i].Thread = NULL;
 }
 RThreadCount = 1;

 for(unsigned i = 1; i < count; i++)
 {
  RThreadInfo& rt = RThreads[i];

  Renderers[i].CopyState(Renderers[0]);
  memset(Renderers[i].WideT, 0, sizeof(Renderers[i].WideT));
  memset(Renderers[i].WideLines, 0, sizeof(Renderers[i].WideLines));
  memset(Renderers[i].WidePix, 0, sizeof(Renderers[i].WidePix));

  rt.LineCounter = RThreads[0].LineCounter;
  rt.ReadPos.store(WQ_WritePos.load(std::memory_order_relaxed), std::memory_order_relaxed);
  rt.Asleep.store(false, std::memory_order_relaxed);

  try
  {
   if(!rt.WakeupSem)
    rt.WakeupSem = MThreading::Sem_Create();

   rt.Thread = MThreading::Thread_Create(RThreadEntry, &rt, "MDFN VDP2 Render");
  }
  catch(...)
  {
   break;	// The ones there are will do.
  }
  RThreadCount = i + 1;

  if(RThreadAffinity)
   MThreading::Thread_SetAffinity(rt.Thread, RThreadAffinity);
 }

 // Lines have been drawn without marking them if there was only one thread.
 for(auto& lt : LineTaken)
  lt.store(RThreads[0].LineCounter, std::memory_order_relaxed);
}

//
//
//
//
//
void VDP2REND_Init(const bool IsPAL, const uint64 affinity)
{
 PAL = IsPAL;
 VisibleLines = PAL ? 288 : 240;
 //
 Renderers[0].UserLayerEnableMask = ~0U;
 Clock28M = false;
 //
 WQ_WritePos.store(0, std::memory_order_release);
 WQ_ReadPosMin = 0;
 DrawCounter.store(0, std::memory_order_release);

 RThreadInfo& rt = RThreads[0];

 rt.LineCounter = 0;
 rt.ReadPos.store(0, std::memory_order_release);
 rt.Asleep.store(false, std::memory_order_release);
 rt.WakeupSem = MThreading::Sem_Create();
 rt.Thread = MThreading::Thread_Create(RThreadEntry, &rt, "MDFN VDP2 Render");
 RThreadCount = 1;
 RThreadAffinity = affinity;

 if(affinity)
  MThreading::Thread_SetAffinity(rt.Thread, affinity);
}

// Needed for ss.correct_aspect == 0
void VDP2REND_GetGunXTranslation(const bool clock28m, float* scale, float* offs)
{
 *scale = 1.0;
 *offs = 0.0;

 if(!CorrectAspect && !clock28m)
 {
  *scale = 65.0 / 61.0;
  *offs = -(21472 - (21472.0 / 65 * 61)) * 0.5;
 }
}

//
// The emulation, the VDP1 hardware renderer and the video driver need processor time, too, and two threads on one processor core don't do twice the
// work of one.
//
static unsigned GetAutoThreadCount(void)
{
 unsigned cpus = MThreading::CPU_Count();

 if(RThreadAffinity)
 {
  unsigned ac = 0;

  for(unsigned i = 0; i < 64; i++)
   ac += (RThreadAffinity >> i) & 1;

  cpus = std::min<unsigned>(cpus, ac * 2);
 }

 return std::min<unsigned>(4, std::max<unsigned>(1, cpus / 2));
}

void VDP2REND_SetGetVideoParams(MDFNGI* gi, const bool caspect, const int sls, const int sle, const bool show_h_overscan, const bool dohblend, const unsigned out_scale, const bool rotation_hires, const unsigned threads)
{
 OutScale = std::min<unsigned>(OutScaleMax, std::max<unsigned>(1, out_scale));
 RotHires = rotation_hires && OutScale > 1;
 OutScaleSplit = (getenv("MDFN_SS_VDP2_SPLIT") != nullptr);
 PerfReport = (getenv("MDFN_SS_PERF") != nullptr);
 CorrectAspect = caspect;
 ShowHOverscan = show_h_overscan;
 DoHBlend = dohblend;
 LineVisFirst = sls;
 LineVisLast = sle;
 //
 //
 //
 gi->fb_width = 704;

 if(PAL)
 {
  gi->nominal_width = (ShowHOverscan ? 365 : 354);
  gi->fb_height = 576;
 }
 else
 {
  gi->nominal_width = (ShowHOverscan ? 302 : 292);
  gi->fb_height = 480;
 }
 gi->nominal_height = LineVisLast + 1 - LineVisFirst;

 gi->lcm_width = (ShowHOverscan? 10560 : 10240);
 gi->lcm_height = (LineVisLast + 1 - LineVisFirst) * 2;

 gi->mouse_scale_x = (float)(ShowHOverscan? 21472 : 20821);
 gi->mouse_offs_x = (float)(ShowHOverscan? 0 : 651) / 2;
 gi->mouse_scale_y = gi->nominal_height;
 gi->mouse_offs_y = LineVisFirst;

 if(OutScale > 1)
 {
  gi->fb_width *= OutScale;
  gi->fb_height *= OutScale;
 }

 SetThreadCount((OutScale > 1) ? std::min<unsigned>(RThreadsMax, threads ? threads : GetAutoThreadCount()) : 1);
 //
 //
 //
 if(!CorrectAspect)
 {
  gi->nominal_width = (ShowHOverscan ? 352 : 341);
  gi->lcm_width = gi->nominal_width * 2;

  gi->mouse_scale_x = (float)(ShowHOverscan? 21472 : 20821);
  gi->mouse_offs_x = (float)(ShowHOverscan? 0 : 651) / 2;
 }
}

// Timing of the enlarged output; the numbers are read without synchronization, which is good enough for what they're for.
static void WideReport(void)
{
 int64 T[8] = { 0 };
 uint64 Lines[2] = { 0 };
 uint64 Pix[2] = { 0 };

 for(unsigned i = 0; i < RThreadCount; i++)
 {
  for(unsigned n = 0; n < 8; n++)
   T[n] += Renderers[i].WideT[n];

  for(unsigned n = 0; n < 2; n++)
  {
   Lines[n] += Renderers[i].WideLines[n];
   Pix[n] += Renderers[i].WidePix[n];
  }
 }

 if(Lines[0])
 {
  const double fr = Lines[0] / 240.0;

  MDFN_printf("[VDP2] output scale %u, %u threads: %llu lines, %llu with enlarged sprite rows; per 240 lines, all threads together: all %.2f ms, of which waiting for rows %.2f ms, widening %.2f ms, sprite data and window %.2f ms, mixing %.2f ms\n", OutScale, RThreadCount,
	(unsigned long long)Lines[0], (unsigned long long)Lines[1], T[0] / 1000.0 / fr, T[1] / 1000.0 / fr, T[2] / 1000.0 / fr, T[3] / 1000.0 / fr, T[4] / 1000.0 / fr);

  if(Pix[0])
   MDFN_printf("[VDP2]  output pixels mixed again: %.1f%%(the rest copied from the 1x line); per 240 lines: comparing %.2f ms, sprite data of the rest %.2f ms\n", 100.0 * Pix[1] / Pix[0], T[5] / 1000.0 / fr, T[6] / 1000.0 / fr);

  if(RotHires)
   MDFN_printf("[VDP2]  of comparing, drawing the rotation layer: %.2f ms per 240 lines\n", T[7] / 1000.0 / fr);
 }
}

void VDP2REND_Kill(void)
{
 if(RThreads[0].Thread != NULL)
 {
  WWQ(COMMAND_EXIT, 0);

  for(unsigned i = 0; i < RThreadCount; i++)
  {
   MThreading::Thread_Wait(RThreads[i].Thread, NULL);
   RThreads[i].Thread = NULL;
  }

  WideReport();
  RThreadCount = 0;
 }

 for(unsigned i = 0; i < RThreadsMax; i++)
 {
  if(RThreads[i].WakeupSem != NULL)
  {
   MThreading::Sem_Destroy(RThreads[i].WakeupSem);
   RThreads[i].WakeupSem = NULL;
  }
 }
}

void VDP2REND_StartFrame(EmulateSpecStruct* espec_arg, const bool clock28m, const int SurfInterlaceField)
{
 NextOutLine = 0;
 Clock28M = clock28m;

 espec = espec_arg;

 if(SurfInterlaceField >= 0)
 {
  espec->LineWidths[0] = 0;
  espec->InterlaceOn = true;
  espec->InterlaceField = SurfInterlaceField;
 }
 else
  espec->InterlaceOn = false;

 espec->DisplayRect.x = (ShowHOverscan ? 0 : 10);
 espec->DisplayRect.y = LineVisFirst << espec->InterlaceOn;
 espec->DisplayRect.w = 0;
 espec->DisplayRect.h = (LineVisLast + 1 - LineVisFirst) << espec->InterlaceOn;

 if(MDFN_UNLIKELY(OutScale > 1))
 {
  espec->DisplayRect.x *= OutScale;
  espec->DisplayRect.y *= OutScale;
  espec->DisplayRect.h *= OutScale;
 }
 // Each line is OutScale rows; tell the deinterlacer.
 espec->InterlaceLineRows = (espec->InterlaceOn ? OutScale : 1);
}

void VDP2REND_EndFrame(void)
{
 const int64 ef_t0 = MDFN_UNLIKELY(PerfReport) ? Time::MonoUS() : 0;

 if(MDFN_UNLIKELY(PerfReport))
 {
  static unsigned frames;

  if(++frames >= 600)
  {
   frames = 0;
   WideReport();

   static int64 last_t;
   const int64 now = Time::MonoUS();

   if(last_t)
   {
    MDFN_printf("[PERF] 600 frames in %.2f s = %.1f fps; emulation thread per frame: waiting for VDP2 lines %.2f ms, in GPU renderer hooks %.2f ms of which waiting for the render thread's queue %.2f ms\n",
	(now - last_t) / 1000000.0, 600 * 1000000.0 / (now - last_t), PerfEndWaitUS / 600.0 / 1000.0, VDP1::HWR_EmuHookUS / 600.0 / 1000.0, VDP1::HWR_EmuWaitUS / 600.0 / 1000.0);
   }
   last_t = now;
   PerfEndWaitUS = 0;
   VDP1::HWR_EmuHookUS = 0;
   VDP1::HWR_EmuWaitUS = 0;

   for(unsigned i = 0; i < RThreadCount; i++)
   {
    memset(Renderers[i].WideT, 0, sizeof(Renderers[i].WideT));
    memset(Renderers[i].WideLines, 0, sizeof(Renderers[i].WideLines));
    memset(Renderers[i].WidePix, 0, sizeof(Renderers[i].WidePix));
   }
  }
 }

 if(RThreadCount > 1 && DrawCounter.load(std::memory_order_relaxed) > 1)
  WakeSleeping();

 while(MDFN_UNLIKELY(DrawCounter.load(std::memory_order_acquire) != 0))
 {
  //fprintf(stderr, "SLEEEEP\n");
  //Time::SleepMS(1);
 }

 if(MDFN_UNLIKELY(PerfReport))
  PerfEndWaitUS += Time::MonoUS() - ef_t0;

 WWQ(COMMAND_SET_BUSYWAIT, false);

 if(NextOutLine < VisibleLines)
 {
  //printf("OutLineCounter(%d) < VisibleLines(%d)\n", OutLineCounter, VisibleLines);
  do
  {
   uint16 out_line = NextOutLine;
   uint32* target;

   if(espec->InterlaceOn)
    out_line = (out_line << 1) | espec->InterlaceField;

   for(unsigned r = 0; r < OutScale; r++)
   {
    const size_t row = (size_t)out_line * OutScale + r;

    target = espec->surface->pixels + row * espec->surface->pitchinpix;
    target[0] = target[1] = target[2] = target[3] = espec->surface->MakeColor(0, 0, 0);
    espec->LineWidths[row] = 4;
   }
  } while(++NextOutLine < VisibleLines);
 }

 espec = NULL;
}

VDP2Rend_LIB* VDP2REND_GetLIB(unsigned line)
{
 assert(line < (PAL ? 256 : 240)); // NO: VisibleLines);

 return &LIB[line];
}

void VDP2REND_DrawLine(const int vdp2_line, const uint32 crt_line, const bool field)
{
 const unsigned bwthresh = VisibleLines - 48;

 if(MDFN_LIKELY(crt_line < VisibleLines))
 {
  uint16 out_line = crt_line;

  if(espec->InterlaceOn)
   out_line = (out_line << 1) | espec->InterlaceField;

  auto wdcq = DrawCounter.fetch_add(1, std::memory_order_release);
  WWQ(COMMAND_DRAW_LINE, ((uint16)vdp2_line << 16) | out_line, field);
  //
  //
  if(crt_line == bwthresh)
  {
   WWQ(COMMAND_SET_BUSYWAIT, true);
   MThreading::Sem_Post(RThreads[0].WakeupSem);
  }
  else if(crt_line < bwthresh)
  {
   if(wdcq == 0)
    DoWakeupIfNecessary = true;
   else if((wdcq + 1) >= 64 && DoWakeupIfNecessary)
   {
    //printf("Post Wakeup: %3d --- crt_line=%3d\n", wdcq + 1, crt_line);
    MThreading::Sem_Post(RThreads[0].WakeupSem);
    DoWakeupIfNecessary = false;
   }
  }

  // More to do than one thread is keeping up with?
  if(RThreadCount > 1 && wdcq >= 8)
   WakeSleeping();

  NextOutLine = crt_line + 1;
 }
}

void VDP2REND_Reset(bool powering_up)
{
 WWQ(COMMAND_RESET, powering_up);
}

void VDP2REND_SetLayerEnableMask(uint64 mask)
{
 WWQ(COMMAND_SET_LEM, mask);
}

void VDP2REND_Write8_DB(uint32 A, uint16 DB)
{
 //if(DrawCounter.load(std::memory_order_acquire) != 0)
  WWQ(COMMAND_WRITE8, A, DB);
 //else
 // MemW<uint8>(A, DB);
}

void VDP2REND_Write16_DB(uint32 A, uint16 DB)
{
 //if(DrawCounter.load(std::memory_order_acquire) != 0)
  WWQ(COMMAND_WRITE16, A, DB);
 //else
 // MemW<uint16>(A, DB);
}

void VDP2REND_StateAction(StateMem* sm, const unsigned load, const bool data_only, uint16 (&rr)[0x100], uint16 (&cr)[2048], uint16 (&vr)[262144])
{
 WQ_Drain();
 //
 // The threads all have the same state now.
 //
 Renderers[0].StateAction(sm, load, data_only, rr, cr, vr);

 if(load)
 {
  for(unsigned i = 1; i < RThreadCount; i++)
   Renderers[i].CopyState(Renderers[0]);
 }
}

}
