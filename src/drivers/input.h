#ifndef __MDFN_DRIVERS_INPUT_H
#define __MDFN_DRIVERS_INPUT_H

enum : uint8
{
 BUTTC_NONE 	= 0,	// Must be zero.
 BUTTC_KEYBOARD,
 BUTTC_JOYSTICK,
 BUTTC_MOUSE
};

enum : uint8
{
 BUTTC_FLAG_09XDEVID = 0x01,
};

struct ButtConfig
{
 INLINE constexpr ButtConfig() : DeviceType(BUTTC_NONE), DeviceNum(0), ANDGroupCont(false), Flags(0), ButtonNum(0), Scale(0), DeviceID({0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}) { }
 uint8 DeviceType;
 uint8 DeviceNum;
 int8 ANDGroupCont;
 uint8 Flags;
 uint16 ButtonNum;
 uint16 Scale;
 std::array<uint8, 16> DeviceID;
};

enum
{
 INPUTGRAB_STRAT_AUTO = 0,
 INPUTGRAB_STRAT_KB_AUTO,
 INPUTGRAB_STRAT_MOUSE_AUTO,
 INPUTGRAB_STRAT_FULL,
};

void Input_SetFocus(bool have);

void Input_Event(const SDL_Event* event);

void Input_GameLoaded(MDFNGI* gi) MDFN_COLD;
void Input_GameClosed(void) MDFN_COLD;

void Input_Update(bool VirtualDevicesOnly = false, bool UpdateRapidFire = true);

void Input_MakeSettings(void);

void Input_NetplayLPMChanged(void);

//
// MCP server support (see mcp.cpp).  Buttons the MCP server holds down, added to the physical input in Input_Update(),
// so they work without window focus and with no window at all.  Two independent layers, so a timed press doesn't
// release a button that is held with hold_buttons.  Call from the game thread.
//
enum : unsigned
{
 INPUT_MCP_HOLD  = 0x1,
 INPUT_MCP_PRESS = 0x2,
};

unsigned Input_MCP_NumPorts(void);
// Port and device names, and the buttons the device has (setting names, e.g. "start"); false if the port has no device.
bool Input_MCP_PortInfo(unsigned port, std::string* port_name, std::string* device_name, std::vector<std::pair<std::string, std::string>>* buttons, std::vector<std::string>* held);
int Input_MCP_FindButton(unsigned port, const std::string& name);	// Index for Input_MCP_SetButton(), or -1.
void Input_MCP_SetButton(unsigned port, int index, unsigned layer, bool pressed);
void Input_MCP_ClearLayer(unsigned layer);
void Input_MCP_SetSpeed(double speed);	// Emulation speed multiplier when the fast-forward and slow-forward keys aren't active (1 = normal).
double Input_MCP_GetSpeed(void);

MDFN_HIDE extern bool DNeedRewind; // Only read/write in game thread(or before creating game thread).
MDFN_HIDE extern bool RewindState; // " " " "

#endif
