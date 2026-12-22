/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* subpix.h - Recovery of the vertex coordinate fractions that games round away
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

#ifndef __MDFN_SS_SUBPIX_H
#define __MDFN_SS_SUBPIX_H

//
// See subpix.inc for how it works.  Nothing in here may alter emulated state; the only consumer is the VDP1 hardware
// renderer, when drawing larger than the original.
//
namespace MDFN_IEN_SS
{

// Whether the SH-2s are being followed("ss.vdp1.subpixel").  Only changes when a game is loaded or closed.
MDFN_HIDE extern bool SUBPIX_Active;

// Fractions are passed on in units of 1/SUBPIX_ONE pixel.
enum : int { SUBPIX_ONE = 4096 };

// The furthest a vertex can be moved, in pixels.
enum : int { SUBPIX_MAX = 7 };

// In place of a fraction: not known.
enum : int16 { SUBPIX_UNKNOWN = -0x8000 };

//
// Looks up the fractions of 'count' coordinates in VDP1 VRAM, starting at word address 'addr'.  'words' are the
// coordinates as the VDP1 fetched them; the fraction of one that isn't what was last seen being written there is
// unknown.
//
void SUBPIX_GetVRAM(const uint32 addr, const uint16* words, const unsigned count, int16* out);

//
// The VDP1 starts to draw; helps to tell the game's calculations for one frame from those for the next.
//
void SUBPIX_DrawStart(void);

//
// The rest is for the SH-2 and SCU code; only to be called when SUBPIX_Active is true.
//

// The slave SH-2 is about to execute an instruction(when it's run by RunSlaveUntil()).
void SUBPIX_FollowSlave(void);

// DMA has copied 'size' bytes(1, 2, or 4) from 'src' to 'dst', both physical addresses.
void SUBPIX_DMACopy(const uint32 src, const uint32 dst, const unsigned size);

}

#endif
