/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* mcp.h - Model Context Protocol (MCP) debug server.
**  This program is free software; you can redistribute it and/or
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

#ifndef __MDFN_DRIVERS_MCP_H
#define __MDFN_DRIVERS_MCP_H

//
// The server listens on 127.0.0.1 (setting "mcp.port") when "mcp.enable" is 1, and speaks MCP's
// Streamable HTTP transport at /mcp.  Requests are parsed on the server's own thread; every tool
// that touches emulator state runs on the game thread, from MCP_GT_Service().
//
// _GT_ = call from the game thread.  _MT_ = call from the main thread.
//

struct MCP_Frame
{
 const MDFN_Surface* surface;
 const MDFN_Rect* rect;
 const int32* lw;
};

#ifdef WANT_DEBUGGER
void MCP_MT_Init(void);		// After settings are loaded.  Starts the listener if mcp.enable is set.
void MCP_MT_Kill(void);		// Before exit.

void MCP_GT_GameStarted(void);	// After Debugger_Init(), before the game thread starts.
void MCP_GT_GameClosing(void);	// Before Debugger_Kill(), after the game thread has stopped.

// Runs queued tool calls.  Called from MDFND_Update(), so once per frame while running,
// and every ~10ms while stopped in the debugger.
void MCP_GT_Service(const MCP_Frame& frame);

void MCP_GT_FrameEnd(void);	// After each MDFNI_Emulate().

// Called by the debugger each time the CPU stops in stepping mode (after a step, a pause or a breakpoint).
// Returns true to execute the next instruction straight away.
bool MCP_GT_OnStop(uint32 PC, bool bpoint);
#else
static INLINE void MCP_MT_Init(void) { }
static INLINE void MCP_MT_Kill(void) { }
static INLINE void MCP_GT_GameStarted(void) { }
static INLINE void MCP_GT_GameClosing(void) { }
static INLINE void MCP_GT_Service(const MCP_Frame& frame) { }
static INLINE void MCP_GT_FrameEnd(void) { }
static INLINE bool MCP_GT_OnStop(uint32 PC, bool bpoint) { return false; }
#endif

#endif
