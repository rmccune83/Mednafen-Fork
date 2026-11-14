/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* Deinterlacer_Adaptive.cpp - motion-adaptive deinterlacer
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
// Each output frame has the current field's lines, and lines in between that come from the previous field(as with
// weave).  For each pixel of those, with P the previous field's pixel, A and B the current field's pixels above and
// below it:
//
//  * If P is what that field had there the time before(two fields earlier), and A or B is what the current field's
//    parity had the time before, nothing is moving there: P as it is.  Static pictures(menus, text, HUDs) come out
//    exactly as with weave: full vertical detail, and nothing alternates between fields(which is what makes bob
//    flicker).
//
//  * Otherwise, each color component of P is limited to the range between A's and B's.  Where P fits in with its
//    neighbors it stays, and where something moved between the fields(combing) it's brought in line with the current
//    field.
//
// The motion found is widened by a pixel to each side.  Emulated video has no noise, so pixels are compared exactly.
// Whether a field differs from the one two before it is worked out once, when it's the current field, and kept with it
// for when it's the previous field.  Where that isn't known(the first fields after a resolution change, for instance),
// everything counts as moving; for the very first field, the lines in between are the current field's line above(bob).
//

#include "video-common.h"
#include "Deinterlacer.h"
#include "Deinterlacer_Adaptive.h"

#ifdef HAVE_SSE2_INTRINSICS
#include <emmintrin.h>
#endif

namespace Mednafen
{

Deinterlacer_Adaptive::Deinterlacer_Adaptive() : HistCount(0), Stride(0), MStride(0), PrevFormatTag(0)
{
 PrevDRect.x = PrevDRect.y = PrevDRect.w = PrevDRect.h = 0;
}

Deinterlacer_Adaptive::~Deinterlacer_Adaptive()
{

}

void Deinterlacer_Adaptive::ClearState(void)
{
 HistCount = 0;
}

template<typename T>
static INLINE T ClampToNeighbors(const T p, const T a, const T b, const unsigned (&shift)[3], const uint32 (&mask)[3])
{
 if(sizeof(T) == 1)	// Palette indices; no components to compare.
  return (p == a || p == b) ? p : a;

 T ret = p;

 for(unsigned c = 0; c < 3; c++)
 {
  const uint32 m = mask[c];
  const unsigned s = shift[c];
  const uint32 pc = (p >> s) & m;
  const uint32 ac = (a >> s) & m;
  const uint32 bc = (b >> s) & m;
  const uint32 lo = std::min<uint32>(ac, bc);
  const uint32 hi = std::max<uint32>(ac, bc);
  const uint32 nc = std::min<uint32>(std::max<uint32>(pc, lo), hi);

  ret = (ret & ~(T)(m << s)) | (T)(nc << s);
 }

 return ret;
}

static INLINE uint32 Load4(const uint8* p)
{
 uint32 ret;

 memcpy(&ret, p, 4);

 return ret;
}

#ifdef HAVE_SSE2_INTRINSICS
// 0xFF bytes for the set bits of the index.
static const uint32 MaskBytes[16] =
{
 0x00000000, 0x000000FF, 0x0000FF00, 0x0000FFFF, 0x00FF0000, 0x00FF00FF, 0x00FFFF00, 0x00FFFFFF,
 0xFF000000, 0xFF0000FF, 0xFF00FF00, 0xFF00FFFF, 0xFFFF0000, 0xFFFF00FF, 0xFFFFFF00, 0xFFFFFFFF
};
#endif

//
// 'simd': 32-bit pixels with 8-bit components at byte boundaries(the components are clamped a byte at a time, the unused
// byte included).
//
template<typename T, bool simd>
void Deinterlacer_Adaptive::InternalProcess(MDFN_Surface* surface, MDFN_Rect& dr, int32* LineWidths, const bool field)
{
 const bool lw_in_valid = (LineWidths[0] != ~0);
 const int32 fh = dr.h >> 1;
 const int32 pitch = surface->pitchinpix;
 T* const base = surface->pix<T>() + dr.y * pitch + dr.x;
 int32* const lw = LineWidths + dr.y;
 const MDFN_PixelFormat& fmt = surface->format;
 const unsigned shift[3] = { fmt.Rshift, fmt.Gshift, fmt.Bshift };
 const uint32 mask[3] = { (1U << fmt.Rprec) - 1, (1U << fmt.Gprec) - 1, (1U << fmt.Bprec) - 1 };
 //
 // History is usable only for fields laid out the same way, alternating.
 //
 if(dr.x != PrevDRect.x || dr.y != PrevDRect.y || dr.h != PrevDRect.h || fmt.tag != PrevFormatTag || Stride != (int32)surface->w || (HistCount && Hist[0].parity == field))
  HistCount = 0;

 if(!HistCount)
 {
  const size_t lines = std::max<int32>(fh, 1);

  Stride = surface->w;
  MStride = ((Stride + 2 + 15) & ~15) + 16;

  for(Field& f : Hist)
  {
   f.pix.assign(lines * Stride, 0);
   f.w.assign(lines, 0);
   f.chg.assign(lines * MStride, 0xFF);
  }

  LineMask.assign(MStride, 0);
 }

 PrevDRect = dr;
 PrevFormatTag = fmt.tag;

 auto cur_w = [&](int32 k) -> int32 { return std::min<int32>(lw_in_valid ? lw[(k << 1) + field] : dr.w, Stride); };
 auto cur_line = [&](int32 k) -> T* { return base + (size_t)((k << 1) + field) * pitch; };

 if(!lw_in_valid && surface->h)
 {
  // Lines can end up with different widths(from different fields), so make them all valid.
  LineWidths[0] = 0;

  for(int32 k = 0; k < fh; k++)
   lw[(k << 1) + field] = dr.w;
 }
 //
 // Compare the current field with the one two before it(same parity), and keep it in that one's place.
 //
 {
  Field& nf = Hist[1];
  const bool cmp_ok = (HistCount >= 2);

  for(int32 k = 0; k < fh; k++)
  {
   const T* const src = cur_line(k);
   const int32 w = cur_w(k);
   uint32* const dst = &nf.pix[(size_t)k * Stride];
   uint8* const ch = &nf.chg[(size_t)k * MStride + 1];
   int32 x = 0;

   if(cmp_ok && nf.w[k] == w)
   {
#ifdef HAVE_SSE2_INTRINSICS
    if(simd)
    {
     for(; x + 4 <= w; x += 4)
     {
      const __m128i a = _mm_loadu_si128((const __m128i*)(src + x));
      const __m128i b = _mm_loadu_si128((const __m128i*)(dst + x));
      const uint32 mb = MaskBytes[_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(a, b))) ^ 0xF];

      memcpy(ch + x, &mb, 4);
      _mm_storeu_si128((__m128i*)(dst + x), a);
     }
    }
#endif
    for(; x < w; x++)
    {
     ch[x] = ((T)dst[x] != src[x]) ? 0xFF : 0x00;
     dst[x] = src[x];
    }
   }
   else
   {
    for(; x < w; x++)
     dst[x] = src[x];

    memset(ch, 0xFF, w);
   }

   ch[-1] = 0;
   ch[w] = 0;
   nf.w[k] = w;
  }

  nf.parity = field;
 }
 //
 // The lines in between, from the previous field.
 //
 {
  const Field& pf = Hist[0];
  const Field& nf = Hist[1];
  uint8* const lm = &LineMask[1];

  for(int32 k = 0; k < fh; k++)
  {
   const int32 m = (k << 1) + (field ^ 1);
   const int32 ka = field ? std::max<int32>(k - 1, 0) : k;	// Current field's lines above and below it.
   const int32 kb = field ? k : std::min<int32>(k + 1, fh - 1);
   const int32 wa = cur_w(ka);
   const int32 wb = cur_w(kb);
   T* const out = base + (size_t)m * pitch;
   int32 w_out;

   if(m >= dr.h)
    continue;

   if(HistCount >= 1 && pf.w[k] > 0)
   {
    const uint32* const P = &pf.pix[(size_t)k * Stride];
    const int32 w = pf.w[k];

    if(w == wa && w == wb)
    {
     const T* const A = cur_line(ka);
     const T* const B = cur_line(kb);
     const uint8* const cp = &pf.chg[(size_t)k * MStride + 1];
     const uint8* const ca = &nf.chg[(size_t)ka * MStride + 1];
     const uint8* const cb = &nf.chg[(size_t)kb * MStride + 1];
     int32 x = 0;

#ifdef HAVE_SSE2_INTRINSICS
     for(; x + 16 <= w; x += 16)
     {
      const __m128i vp = _mm_loadu_si128((const __m128i*)(cp + x));
      const __m128i va = _mm_loadu_si128((const __m128i*)(ca + x));
      const __m128i vb = _mm_loadu_si128((const __m128i*)(cb + x));

      _mm_storeu_si128((__m128i*)(lm + x), _mm_or_si128(vp, _mm_and_si128(va, vb)));
     }
#endif
     for(; x < w; x++)
      lm[x] = cp[x] | (ca[x] & cb[x]);

     lm[-1] = 0;
     lm[w] = 0;

     x = 0;
#ifdef HAVE_SSE2_INTRINSICS
     if(simd)
     {
      for(; x + 4 <= w; x += 4)
      {
       const uint32 d = Load4(lm + x - 1) | Load4(lm + x) | Load4(lm + x + 1);
       const __m128i p = _mm_loadu_si128((const __m128i*)(P + x));

       if(!d)
       {
        _mm_storeu_si128((__m128i*)(out + x), p);
        continue;
       }

       const __m128i a = _mm_loadu_si128((const __m128i*)(A + x));
       const __m128i b = _mm_loadu_si128((const __m128i*)(B + x));
       const __m128i c = _mm_min_epu8(_mm_max_epu8(p, _mm_min_epu8(a, b)), _mm_max_epu8(a, b));
       __m128i mm = _mm_cvtsi32_si128(d);

       mm = _mm_unpacklo_epi8(mm, mm);
       mm = _mm_unpacklo_epi16(mm, mm);
       _mm_storeu_si128((__m128i*)(out + x), _mm_or_si128(_mm_and_si128(mm, c), _mm_andnot_si128(mm, p)));
      }
     }
#endif
     for(; x < w; x++)
      out[x] = (lm[x - 1] | lm[x] | lm[x + 1]) ? ClampToNeighbors<T>((T)P[x], A[x], B[x], shift, mask) : (T)P[x];
    }
    else
    {
     for(int32 x = 0; x < w; x++)
      out[x] = (T)P[x];
    }

    w_out = w;
   }
   else
   {
    memcpy(out, cur_line(ka), wa * sizeof(T));
    w_out = wa;
   }

   lw[m] = w_out;
  }
 }

 std::swap(Hist[0], Hist[1]);
 HistCount = std::min<unsigned>(HistCount + 1, 2);
}

void Deinterlacer_Adaptive::Process(MDFN_Surface* surface, MDFN_Rect& DisplayRect, int32* LineWidths, const bool field)
{
 const MDFN_PixelFormat& fmt = surface->format;

 switch(fmt.opp)
 {
  case 1:
	InternalProcess<uint8, false>(surface, DisplayRect, LineWidths, field);
	break;

  case 2:
	InternalProcess<uint16, false>(surface, DisplayRect, LineWidths, field);
	break;

  case 4:
#ifdef HAVE_SSE2_INTRINSICS
	if(fmt.Rprec == 8 && fmt.Gprec == 8 && fmt.Bprec == 8 && !(fmt.Rshift & 7) && !(fmt.Gshift & 7) && !(fmt.Bshift & 7))
	{
	 InternalProcess<uint32, true>(surface, DisplayRect, LineWidths, field);
	 break;
	}
#endif
	InternalProcess<uint32, false>(surface, DisplayRect, LineWidths, field);
	break;
 }
}

}
