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

// Call from the thread that loads the game, after VDP1::Init().  If the hardware renderer can't be brought up,
// a warning is issued and HWR_Active stays false.
void HWR_Init(const unsigned renderer) MDFN_COLD;
void HWR_Kill(void) MDFN_COLD;

// Discards any capture in progress(reset, save state load).
void HWR_Invalidate(void);

// Drawing(a pass through the command table) is starting; the draw framebuffer is FBDrawWhichPtr.
void HWR_PassBegin(void);

// Called once for each drawing command, after the software renderer's setup for the command has run, and before
// any of its pixels are drawn.
void HWR_CmdBegin(const uint16* cmd_data);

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

}

}

#endif
