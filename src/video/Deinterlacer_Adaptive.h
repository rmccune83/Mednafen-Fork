/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* Deinterlacer_Adaptive.h - motion-adaptive deinterlacer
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

#ifndef __MDFN_VIDEO_DEINTERLACER_ADAPTIVE_H
#define __MDFN_VIDEO_DEINTERLACER_ADAPTIVE_H

namespace Mednafen
{

//
// Motion-adaptive: weave where the picture hasn't changed over the last few fields(full vertical detail, and nothing
// that alternates from one field to the next), and where it has, each pixel of the previous field is kept within the
// range of the pixels above and below it in the current field(so moving things don't comb).
//
class Deinterlacer_Adaptive : public Deinterlacer
{
 public:

 Deinterlacer_Adaptive();
 virtual ~Deinterlacer_Adaptive() override;

 virtual void Process(MDFN_Surface *surface, MDFN_Rect &DisplayRect, int32 *LineWidths, const bool field) override;

 virtual void ClearState(void) override;

 private:

 template<typename T, bool simd>
 void InternalProcess(MDFN_Surface *surface, MDFN_Rect &DisplayRect, int32 *LineWidths, const bool field);

 struct Field
 {
  std::vector<uint32> pix;	// Lines of 'Stride' pixels, starting at DisplayRect.x.
  std::vector<int32> w;		// Width of each line.
  std::vector<uint8> chg;	// 0xFF where the pixel differs from the field two before(same parity), or that's unknown;
				// lines of 'MStride' bytes, the first pixel at 1.
  bool parity;
 };

 Field Hist[2];		// The previous field, and the one before it.
 unsigned HistCount;
 int32 Stride;
 int32 MStride;
 MDFN_Rect PrevDRect;
 uint64 PrevFormatTag;
 std::vector<uint8> LineMask;	// Pixels of the line being made that are moving; MStride bytes, the first pixel at 1.
};

}
#endif
