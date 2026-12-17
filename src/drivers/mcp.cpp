/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* mcp.cpp - Model Context Protocol (MCP) debug server.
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

/*
 Overview

 - A listener thread accepts connections on 127.0.0.1:<mcp.port>.  Each connection is served by its own
   short-lived thread: one HTTP request, one response, then the connection is closed.

 - JSON-RPC methods that need no emulator state (initialize, tools/list, ping) are answered on that thread.
   tools/call is turned into a Job and queued; the connection thread waits for it.

 - The game thread runs queued jobs in MCP_GT_Service(), which MDFND_Update() calls once per frame while the
   game runs, and every ~10ms while the CPU is stopped in the debugger's stepping loop.

 - Jobs that have to wait for the emulator (pause, step, run-to, run_frames, wait_for_break) are parked in a
   pending list and completed from MCP_GT_OnStop() (the debugger's stepping loop) or MCP_GT_FrameEnd().

 - Breakpoints and stepping go through debugger.cpp, so the overlay (Alt+D) and MCP clients share one set of
   breakpoints and one stepping state.
*/

#include "main.h"

#ifdef _WIN32
 #include <winsock2.h>
 #include <ws2tcpip.h>
#else
 #include <sys/types.h>
 #include <sys/socket.h>
 #include <netinet/in.h>
 #include <netinet/tcp.h>
 #include <arpa/inet.h>
 #include <unistd.h>
 #include <poll.h>
 #include <errno.h>
#endif
#include "debugger.h"
#include "input.h"
#include "mcp.h"
#include "mcp_json.h"

#include <mednafen/general.h>
#include <mednafen/state-driver.h>
#include <mednafen/FileStream.h>
#include <trio/trio.h>

#include <zlib.h>
#include <iconv.h>

#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <deque>
#include <map>
#include <chrono>
#include <algorithm>

using MCPJSON::Value;

namespace
{

#ifdef _WIN32
typedef SOCKET sock_t;
static const sock_t BAD_SOCK = INVALID_SOCKET;
static void CloseSock(sock_t s) { closesocket(s); }
#else
typedef int sock_t;
static const sock_t BAD_SOCK = -1;
static void CloseSock(sock_t s) { close(s); }
#endif

//
// Errors thrown by tool handlers; turned into an MCP tool result with isError set.
//
struct ToolError
{
 std::string msg;
 explicit ToolError(const std::string& m) : msg(m) { }
};

static std::string StrPrintf(const char* fmt, ...) MDFN_FORMATSTR(gnu_printf, 1, 2);
static std::string StrPrintf(const char* fmt, ...)
{
 char buf[1024];
 va_list ap;

 va_start(ap, fmt);
 trio_vsnprintf(buf, sizeof(buf), fmt, ap);
 va_end(ap);

 return buf;
}

//
// A queued tool call.
//
enum WaitKind
{
 WAIT_NONE = 0,
 WAIT_STOP,	// Complete at the next stop in the debugger.
 WAIT_STEPS,	// Step 'steps_left' more instructions, then complete.
 WAIT_FRAMES,	// Run until frame_counter reaches target_frame, then pause, then WAIT_STOP.
 WAIT_INPUT	// Play an input sequence (press_buttons) over the following frames, then complete or pause.
};

struct Job
{
 std::string tool;
 Value args;

 // Result:
 bool done = false;
 bool is_error = false;
 std::string text;
 std::string png;	// Raw PNG bytes for an image result.

 // Deferred completion, game thread only:
 WaitKind wait = WAIT_NONE;
 uint64 steps_left = 0;
 uint64 target_frame = 0;
 std::string prefix;	// Text placed before the stop report.

 // WAIT_STEPS counts only stops where the CPU has moved on (see ProgressSignature()), since the debugger is
 // called once per CPU cycle step, and a step where the CPU is halted (bus held by DMA, waiting) executes nothing.
 bool have_sig = false;
 uint64 last_sig = 0;
 uint64 idle_steps = 0;
 bool settle = false;	// A pause: runs until the reported PC is current (see ProgressSignature()); not a real step.

 // ResumeThen(): after the step, leave stepping mode and wait as then_wait says (WAIT_NONE: complete).
 bool resume_first = false;
 WaitKind then_wait = WAIT_NONE;

 // WAIT_INPUT: buttons (INPUT_MCP_PRESS layer) held during each step, for a number of frames.
 struct InputStep
 {
  unsigned port = 0;
  std::vector<int> buttons;	// Input_MCP_FindButton() indexes.
  uint32 frames = 0;
 };
 std::vector<InputStep> input;
 size_t input_pos = 0;
 uint64 input_end = 0;	// FrameCounter value at which the current step ends.
 bool pause_after = false;
};

typedef std::shared_ptr<Job> JobPtr;

static std::mutex QMutex;
static std::condition_variable QCond;
static std::deque<JobPtr> Queue;

static std::atomic<bool> GameRunning(false);
static std::atomic<bool> ServerRun(false);
static std::atomic<int> ActiveConnections(0);
static std::thread ListenThread;
static sock_t ListenSock = BAD_SOCK;
static unsigned ServerPort = 0;

//
// Game-thread state.
//
static std::vector<JobPtr> Pending;
static uint64 FrameCounter = 0;
static MCP_Frame CurFrame = { nullptr, nullptr, nullptr };
static std::string LastStopReason;
static bool TempBPsSet = false;

static void CompleteJob(const JobPtr& job, const std::string& text, bool is_error = false)
{
 std::lock_guard<std::mutex> lock(QMutex);

 job->text = text;
 job->is_error = is_error;
 job->done = true;
 QCond.notify_all();
}

//
// Argument helpers.
//
static uint32 ParseU32String(const std::string& s, const char* what)
{
 std::string t = s;

 while(!t.empty() && (t.back() == ' ' || t.back() == '\t'))
  t.pop_back();
 size_t i = 0;
 while(i < t.size() && (t[i] == ' ' || t[i] == '\t'))
  i++;
 t = t.substr(i);

 int base = 10;

 if(t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X'))
 {
  t = t.substr(2);
  base = 16;
 }
 else if(t.size() > 1 && t[0] == '$')
 {
  t = t.substr(1);
  base = 16;
 }
 else
 {
  // Bare strings are taken as hex if they contain a hex letter or are 8 digits long (addresses), else decimal.
  for(char c : t)
   if((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))
    base = 16;
  if(t.size() == 8)
   base = 16;
 }

 if(t.empty())
  throw ToolError(StrPrintf("\"%s\": empty number.", what));

 char* ep = nullptr;
 const unsigned long long v = strtoull(t.c_str(), &ep, base);

 if(!ep || *ep || v > 0xFFFFFFFFULL)
  throw ToolError(StrPrintf("\"%s\": can't parse \"%s\" as a 32-bit number.", what, s.c_str()));

 return (uint32)v;
}

static bool HasArg(const Value& args, const char* key)
{
 const Value* v = args.Find(key);

 return v && !v->IsNull();
}

static uint32 ArgU32(const Value& args, const char* key, bool required, uint32 def = 0)
{
 const Value* v = args.Find(key);

 if(!v || v->IsNull())
 {
  if(required)
   throw ToolError(StrPrintf("Missing argument \"%s\".", key));
  return def;
 }

 if(v->IsNumber())
 {
  const double d = v->AsNumber();

  if(d < 0 || d > 4294967295.0 || d != (double)(uint64)d)
   throw ToolError(StrPrintf("\"%s\" must be a whole number from 0 to 0xFFFFFFFF.", key));

  return (uint32)d;
 }

 if(v->IsString())
  return ParseU32String(v->AsString(), key);

 throw ToolError(StrPrintf("\"%s\" must be a number or a string such as \"0x06004000\".", key));
}

static std::string ArgStr(const Value& args, const char* key, bool required, const std::string& def = "")
{
 const Value* v = args.Find(key);

 if(!v || v->IsNull())
 {
  if(required)
   throw ToolError(StrPrintf("Missing argument \"%s\".", key));
  return def;
 }

 if(!v->IsString())
  throw ToolError(StrPrintf("\"%s\" must be a string.", key));

 return v->AsString();
}

static bool ArgBool(const Value& args, const char* key, bool def)
{
 const Value* v = args.Find(key);

 if(!v || v->IsNull())
  return def;

 if(v->IsBool())
  return v->AsBool();

 if(v->IsNumber())
  return v->AsNumber() != 0;

 throw ToolError(StrPrintf("\"%s\" must be true or false.", key));
}

static std::string ToLower(std::string s)
{
 for(auto& c : s)
  if(c >= 'A' && c <= 'Z')
   c += 'a' - 'A';
 return s;
}

static std::vector<uint8> ParseHexBytes(const std::string& s, std::vector<bool>* wildcard)
{
 std::vector<uint8> ret;
 size_t i = 0;

 while(i < s.size())
 {
  const char c = s[i];

  if(c == ' ' || c == ',' || c == '\t' || c == '\n' || c == '\r')
  {
   i++;
   continue;
  }

  if(i + 1 >= s.size())
   throw ToolError("Hex data must have two digits per byte.");

  if(wildcard && c == '?' && s[i + 1] == '?')
  {
   ret.push_back(0);
   wildcard->push_back(true);
   i += 2;
   continue;
  }

  auto hv = [](char h) -> int
  {
   if(h >= '0' && h <= '9') return h - '0';
   if(h >= 'a' && h <= 'f') return h - 'a' + 10;
   if(h >= 'A' && h <= 'F') return h - 'A' + 10;
   return -1;
  };

  const int hi = hv(c);
  const int lo = hv(s[i + 1]);

  if(hi < 0 || lo < 0)
   throw ToolError(StrPrintf("Bad hex byte \"%c%c\".", c, s[i + 1]));

  ret.push_back((hi << 4) | lo);
  if(wildcard)
   wildcard->push_back(false);
  i += 2;
 }

 return ret;
}

//
// Text encoding (game text is Shift-JIS on the Saturn; DebuggerInfoStruct::DefaultCharEnc names it).
//
static const char* GameCharEnc(void)
{
 const char* enc = (CurGame && CurGame->Debugger && CurGame->Debugger->DefaultCharEnc) ? CurGame->Debugger->DefaultCharEnc : "ASCII";

 // CP932 is Microsoft's superset of Shift-JIS (NEC and IBM extensions), which is what most Japanese games use in practice.
 if(!MDFN_strazicmp(enc, "SJIS") || !MDFN_strazicmp(enc, "SHIFT_JIS") || !MDFN_strazicmp(enc, "SHIFT-JIS"))
  return "CP932";

 return enc;
}

static iconv_t OpenIconv(const char* to, const char* from)
{
 iconv_t ict = iconv_open(to, from);

 if(ict == (iconv_t)-1 && !strcmp(from, "CP932"))
  ict = iconv_open(to, "SHIFT_JIS");
 if(ict == (iconv_t)-1 && !strcmp(to, "CP932"))
  ict = iconv_open("SHIFT_JIS", from);

 if(ict == (iconv_t)-1)
  throw ToolError(StrPrintf("Can't convert between %s and %s on this build (iconv_open failed).", from, to));

 return ict;
}

static bool IsSJISLead(uint8 b)
{
 return (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC);
}

// Decodes game text to UTF-8.  Bytes that aren't printable text are shown as {XX}.
static std::string DecodeGameText(const uint8* data, size_t len)
{
 const char* enc = GameCharEnc();
 const bool sjis = !strcmp(enc, "CP932");
 iconv_t ict = OpenIconv("UTF-8", enc);
 std::string out;

 for(size_t i = 0; i < len;)
 {
  const uint8 b = data[i];
  size_t ulen = 1;

  if(b < 0x20 || b == 0x7F)
  {
   out += StrPrintf("{%02X}", b);
   i++;
   continue;
  }

  if(sjis && IsSJISLead(b) && (i + 1) < len)
   ulen = 2;

  char inb[2] = { (char)data[i], (char)((ulen > 1) ? data[i + 1] : 0) };
  char outb[16];
  char* inp = inb;
  char* outp = outb;
  size_t ibl = ulen, obl = sizeof(outb);

  iconv(ict, NULL, NULL, NULL, NULL);
  if(iconv(ict, (ICONV_CONST char **)&inp, &ibl, &outp, &obl) == (size_t)-1 || ibl)
  {
   out += StrPrintf("{%02X}", b);
   i++;
   continue;
  }

  out.append(outb, outp - outb);
  i += ulen;
 }

 iconv_close(ict);

 return out;
}

static std::vector<uint8> EncodeGameText(const std::string& utf8)
{
 iconv_t ict = OpenIconv(GameCharEnc(), "UTF-8");
 std::vector<uint8> out(utf8.size() * 4 + 16);
 char* inp = (char*)utf8.data();
 char* outp = (char*)&out[0];
 size_t ibl = utf8.size(), obl = out.size();

 iconv(ict, NULL, NULL, NULL, NULL);
 const size_t r = iconv(ict, (ICONV_CONST char **)&inp, &ibl, &outp, &obl);
 iconv_close(ict);

 if(r == (size_t)-1 || ibl)
  throw ToolError(StrPrintf("Text can't be encoded as %s.", GameCharEnc()));

 out.resize(outp - (char*)&out[0]);

 return out;
}

//
// Base64 and PNG.
//
static std::string Base64(const std::string& in)
{
 static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
 std::string out;
 size_t i = 0;

 out.reserve((in.size() + 2) / 3 * 4);

 for(; i + 2 < in.size(); i += 3)
 {
  const uint32 v = ((uint8)in[i] << 16) | ((uint8)in[i + 1] << 8) | (uint8)in[i + 2];
  out.push_back(tab[(v >> 18) & 63]);
  out.push_back(tab[(v >> 12) & 63]);
  out.push_back(tab[(v >> 6) & 63]);
  out.push_back(tab[v & 63]);
 }

 if(i + 1 == in.size())
 {
  const uint32 v = ((uint8)in[i] << 16);
  out.push_back(tab[(v >> 18) & 63]);
  out.push_back(tab[(v >> 12) & 63]);
  out += "==";
 }
 else if(i + 2 == in.size())
 {
  const uint32 v = ((uint8)in[i] << 16) | ((uint8)in[i + 1] << 8);
  out.push_back(tab[(v >> 18) & 63]);
  out.push_back(tab[(v >> 12) & 63]);
  out.push_back(tab[(v >> 6) & 63]);
  out.push_back('=');
 }

 return out;
}

static void PNGChunk(std::string& out, const char* type, const uint8* data, uint32 len)
{
 uint8 tmp[4];

 MDFN_en32msb(tmp, len);
 out.append((const char*)tmp, 4);
 out.append(type, 4);
 if(len)
  out.append((const char*)data, len);

 uLong crc = crc32(0, (const Bytef*)type, 4);
 if(len)
  crc = crc32(crc, data, len);

 MDFN_en32msb(tmp, crc);
 out.append((const char*)tmp, 4);
}

// Encodes the frame as an RGB PNG, averaging 'down' x 'down' blocks of pixels.
static std::string EncodeFramePNG(const MCP_Frame& f, unsigned down, unsigned* out_w, unsigned* out_h)
{
 const MDFN_Surface* s = f.surface;
 const MDFN_Rect& r = *f.rect;
 const bool multi_lw = (f.lw && f.lw[0] != ~0);
 int src_w = 0;

 if(multi_lw)
 {
  for(int y = 0; y < r.h; y++)
   src_w = std::max<int>(src_w, f.lw[r.y + y]);
 }
 else
  src_w = r.w;

 if(src_w <= 0 || r.h <= 0)
  throw ToolError("There is no frame to capture yet.");

 if(s->format.opp != 4 && s->format.opp != 2)
  throw ToolError("Unsupported surface format.");

 const unsigned w = std::max<unsigned>(1, src_w / down);
 const unsigned h = std::max<unsigned>(1, r.h / down);
 std::vector<uint8> raw((w * 3 + 1) * h);
 uint8* p = &raw[0];

 for(unsigned oy = 0; oy < h; oy++)
 {
  *p++ = 0;	// Filter: none

  for(unsigned ox = 0; ox < w; ox++)
  {
   unsigned sr = 0, sg = 0, sb = 0, n = 0;

   for(unsigned dy = 0; dy < down; dy++)
   {
    const int y = r.y + oy * down + dy;
    const int lw = multi_lw ? f.lw[y] : r.w;

    for(unsigned dx = 0; dx < down; dx++)
    {
     const int x = ox * down + dx;
     int cr = 0, cg = 0, cb = 0;

     if(x < lw)
     {
      if(s->format.opp == 4)
       s->format.DecodeColor(s->pixels[y * s->pitchinpix + r.x + x], cr, cg, cb);
      else
       s->format.DecodeColor(s->pixels16[y * s->pitchinpix + r.x + x], cr, cg, cb);
     }
     sr += cr;
     sg += cg;
     sb += cb;
     n++;
    }
   }

   *p++ = sr / n;
   *p++ = sg / n;
   *p++ = sb / n;
  }
 }

 uLongf clen = compressBound(raw.size());
 std::vector<uint8> comp(clen);

 if(compress2(&comp[0], &clen, &raw[0], raw.size(), 6) != Z_OK)
  throw ToolError("zlib compression failed.");

 std::string png("\x89PNG\r\n\x1a\n", 8);
 uint8 ihdr[13];

 MDFN_en32msb(&ihdr[0], w);
 MDFN_en32msb(&ihdr[4], h);
 ihdr[8] = 8;	// Bit depth
 ihdr[9] = 2;	// RGB
 ihdr[10] = 0;
 ihdr[11] = 0;
 ihdr[12] = 0;

 PNGChunk(png, "IHDR", ihdr, 13);
 PNGChunk(png, "IDAT", &comp[0], clen);
 PNGChunk(png, "IEND", nullptr, 0);

 *out_w = w;
 *out_h = h;

 return png;
}

//
// Emulator helpers, game thread.
//
static DebuggerInfoStruct* Dbg(void)
{
 if(!CurGame || !CurGame->Debugger)
  throw ToolError("This system has no debugger support in Mednafen.");

 return CurGame->Debugger;
}

static bool IsSaturn(void)
{
 return CurGame && CurGame->shortname && !strcmp(CurGame->shortname, "ss");
}

static bool IsPaused(void)
{
 return Debugger_GT_IsInSteppingMode();
}

static void RequirePaused(void)
{
 if(!IsPaused())
  throw ToolError("The emulator is running.  Call \"pause\" first.");
}

static unsigned ActiveCPU(void)
{
 return Debugger_GT_MCP_SyntaxToggleCount() & 1;
}

static unsigned ParseCPU(const Value& args)
{
 const std::string c = ToLower(ArgStr(args, "cpu", false, ""));

 if(c.empty())
  return ActiveCPU();

 if(!IsSaturn())
  throw ToolError("\"cpu\" is only used on the Saturn.");

 if(c == "master" || c == "m" || c == "0")
  return 0;
 if(c == "slave" || c == "s" || c == "1")
  return 1;

 throw ToolError("\"cpu\" must be \"master\" or \"slave\".");
}

// Runs fn with the debugger following the given SH-2, then switches back.
template<typename T>
static void WithCPU(unsigned cpu, T fn)
{
 const bool sw = IsSaturn() && cpu != ActiveCPU();

 if(sw)
  Debugger_GT_MCP_ToggleSyntax();

 try
 {
  fn();
 }
 catch(...)
 {
  if(sw)
   Debugger_GT_MCP_ToggleSyntax();
  throw;
 }

 if(sw)
  Debugger_GT_MCP_ToggleSyntax();
}

static uint32 GetPC(void)
{
 const RegGroupType* rg = (*Dbg()->RegGroups)[0];

 return rg->GetRegister(rg->Regs[0].id, NULL, 0);
}

// Identifies where the followed CPU's pipeline is: the PC of the instruction being decoded, plus (where the system has
// one, like the Saturn's "RPC") the fetch PC.  It changes whenever an instruction moves through the pipeline.
//
// The Saturn's decode PC is only kept up to date while the CPU runs its debug loop, which starts at a frame boundary,
// so on the first stop after a pause it can be stale.  It is current after two instructions of progress (the fetch
// stage refreshes PC_IF, then the decode stage copies it to PC_ID), so a pause runs two instructions before reporting.
static uint64 ProgressSignature(void)
{
 const RegGroupType* rg = (*Dbg()->RegGroups)[0];
 uint64 sig = rg->GetRegister(rg->Regs[0].id, NULL, 0);

 for(unsigned i = 0; rg->Regs[i].bsize; i++)
 {
  if(rg->Regs[i].bsize != 0xFFFF && !strcmp(rg->Regs[i].name, "RPC"))
  {
   sig |= (uint64)rg->GetRegister(rg->Regs[i].id, NULL, 0) << 32;
   break;
  }
 }

 return sig;
}

static void StartSteps(const JobPtr& job, uint64 count, bool settle)
{
 job->wait = WAIT_STEPS;
 job->steps_left = count;
 job->settle = settle;
 job->idle_steps = 0;
 job->have_sig = !settle;

 if(job->have_sig)
  job->last_sig = ProgressSignature();
}

static std::string Disasm1(uint32 A, uint32* next)
{
 char buf[256 + 64];

 buf[0] = 0;
 Dbg()->Disassemble(A, A, buf);

 if(next)
  *next = A;

 return buf;
}

static std::string FormatRegValue(const RegType& rt, uint32 v)
{
 const unsigned digits = (rt.bsize & 0x100) ? (((rt.bsize & 0xFF) + 3) / 4) : (rt.bsize * 2);

 return StrPrintf("%0*X", digits, v);
}

static std::string FormatRegGroup(const RegGroupType* rg)
{
 std::string out;
 unsigned on_line = 0;

 for(unsigned i = 0; rg->Regs[i].bsize; i++)
 {
  const RegType& rt = rg->Regs[i];

  if(rt.bsize == 0xFFFF)
  {
   // Separator; some carry a heading such as "--DMACH0:--".
   if(on_line)
    out += "\n";
   on_line = 0;

   std::string head = rt.name;
   head.erase(std::remove(head.begin(), head.end(), '-'), head.end());
   if(!head.empty())
    out += "[" + head + "]\n";
   continue;
  }

  if(on_line)
   out += "  ";
  out += rt.name;
  out += "=";
  out += FormatRegValue(rt, rg->GetRegister(rt.id, NULL, 0));

  if(++on_line == 6)
  {
   out += "\n";
   on_line = 0;
  }
 }

 if(on_line)
  out += "\n";

 return out;
}

static const char* SaturnGroupName(unsigned i)
{
 static const char* names[] = { "sh2", "sh2_periph_scsp", "scu_cdb_vdp1", "vdp2" };

 return (i < 4) ? names[i] : nullptr;
}

static std::string GroupName(unsigned i)
{
 const RegGroupType* rg = (*Dbg()->RegGroups)[i];

 if(rg->name)
  return ToLower(rg->name);

 if(IsSaturn() && SaturnGroupName(i))
  return SaturnGroupName(i);

 return StrPrintf("%u", i);
}

static std::string StopReport(void)
{
 const uint32 PC = GetPC();
 std::string out;

 if(IsSaturn())
  out += StrPrintf("Stopped on the %s SH-2 at PC=%08X", ActiveCPU() ? "slave" : "master", PC);
 else
  out += StrPrintf("Stopped at PC=%08X", PC);

 if(!LastStopReason.empty())
  out += " (" + LastStopReason + ")";
 out += StrPrintf(", frame %llu.\n", (unsigned long long)FrameCounter);

 uint32 A = PC;

 for(unsigned i = 0; i < 4; i++)
 {
  const uint32 cur = A;
  const std::string dis = Disasm1(A, &A);

  out += StrPrintf("%s %08X: %s\n", i ? "  " : "=>", cur, dis.c_str());
 }

 out += FormatRegGroup((*Dbg()->RegGroups)[0]);

 return out;
}

//
// Address spaces.
//
static AddressSpaceType* FindASpace(const std::string& name_in)
{
 std::string name = ToLower(name_in);
 auto* as = Dbg()->AddressSpaces;

 if(name.empty())
 {
  // Default: the CPU's view ("physical" on the Saturn), else the first.
  for(auto& a : *as)
   if(a.name == "physical" || a.name == "cpu" || a.name == "logical")
    return &a;

  if(as->empty())
   throw ToolError("This system has no memory spaces.");
  return &(*as)[0];
 }

 if(name == "cpu")
 {
  for(auto& a : *as)
   if(a.name == "physical" || a.name == "cpu" || a.name == "logical")
    return &a;
 }

 for(auto& a : *as)
  if(a.name == name)
   return &a;

 std::string names;
 for(auto& a : *as)
  names += (names.empty() ? "" : ", ") + a.name;

 throw ToolError("Unknown memory space \"" + name_in + "\".  Spaces: " + names + ".");
}

// CPU address of offset 0 in a Saturn address space, so results can be given as CPU addresses too.
static bool SaturnCPUBase(const std::string& name, uint32* base)
{
 static const struct { const char* name; uint32 base; } tab[] =
 {
  { "workraml", 0x00200000 },
  { "workramh", 0x06000000 },
  { "scspram",  0x05A00000 },
  { "vdp1vram", 0x05C00000 },
  { "vdp2vram", 0x05E00000 },
  { "vdp2cram", 0x05F00000 },
 };

 if(!IsSaturn())
  return false;

 for(auto const& t : tab)
 {
  if(name == t.name)
  {
   *base = t.base;
   return true;
  }
 }

 return false;
}

static void ReadSpace(AddressSpaceType* as, uint32 addr, uint32 len, uint8* buf)
{
 as->GetAddressSpaceBytes(as->name.c_str(), addr, len, buf);
}

static void CheckRange(AddressSpaceType* as, uint32 addr, uint32 len)
{
 if(as->size && ((uint64)addr + len) > as->size)
  throw ToolError(StrPrintf("Range %08X-%08X is outside \"%s\", which is 0x%llX bytes.", addr, (uint32)(addr + len - 1), as->name.c_str(), (unsigned long long)as->size));
}

//
// Breakpoints.
//
static int ParseBPType(const std::string& t_in)
{
 const std::string t = ToLower(t_in);

 if(t == "pc" || t == "exec" || t == "execute")
  return BPOINT_PC;
 if(t == "read" || t == "r")
  return BPOINT_READ;
 if(t == "write" || t == "w")
  return BPOINT_WRITE;

 throw ToolError("Breakpoint \"type\" must be \"pc\", \"read\" or \"write\".");
}

static const char* BPTypeName(int type)
{
 return (type == BPOINT_PC) ? "pc" : ((type == BPOINT_READ) ? "read" : "write");
}

// On the Saturn, 0x0xxxxxxx and 0x2xxxxxxx are the cached and cache-through views of the same memory.
static bool SaturnMirror(uint32 A, uint32* M)
{
 if(!IsSaturn())
  return false;

 if(A < 0x08000000)
 {
  *M = A | 0x20000000;
  return true;
 }

 if(A >= 0x20000000 && A < 0x28000000)
 {
  *M = A & ~0x20000000U;
  return true;
 }

 return false;
}

static std::string FormatBPList(void)
{
 std::string out;

 for(int type : { BPOINT_PC, BPOINT_READ, BPOINT_WRITE })
 {
  auto bps = Debugger_GT_MCP_GetBreakpoints(type);

  out += BPTypeName(type);
  out += ":";

  if(bps.empty())
   out += " none";

  for(auto const& bp : bps)
  {
   if(bp.first == bp.second)
    out += StrPrintf(" %08X", bp.first);
   else
    out += StrPrintf(" %08X-%08X", bp.first, bp.second);
  }
  out += "\n";
 }

 if(IsSaturn())
  out += StrPrintf("Breakpoints are checked on the %s SH-2 only (see set_active_cpu).\n", ActiveCPU() ? "slave" : "master");

 return out;
}

//
// Tools.  Each runs on the game thread.  Returning normally completes the job with the returned text,
// unless the handler deferred it (job->wait != WAIT_NONE).
//
typedef std::string (*ToolFn)(const JobPtr& job, const Value& args);

static void DeferUntilStop(const JobPtr& job, const std::string& prefix = "")
{
 job->wait = WAIT_STOP;
 job->prefix = prefix;
}

static std::string DescribeHeld(void);

static std::string Tool_GetStatus(const JobPtr& job, const Value& args)
{
 std::string out;

 out += StrPrintf("System: %s (%s)\n", CurGame->fullname, CurGame->shortname);
 out += "Game: " + CurGame->name + "\n";
 out += StrPrintf("Frame: %llu\n", (unsigned long long)FrameCounter);

 if(IsPaused())
  out += StopReport();
 else
 {
  out += "State: running.";
  if(IsSaturn())
   out += StrPrintf("  The debugger follows the %s SH-2.", ActiveCPU() ? "slave" : "master");
  out += "\n";
 }

 out += "Breakpoints:\n" + FormatBPList();

 const std::string held = DescribeHeld();

 if(!held.empty())
  out += "Buttons held by MCP:\n" + held;

 return out;
}

static std::string Tool_Pause(const JobPtr& job, const Value& args)
{
 Dbg();

 if(IsPaused())
  return "Already paused.\n" + StopReport();

 LastStopReason = "paused";
 Debugger_GT_MCP_Pause();
 StartSteps(job, 2, true);

 return "";
}

// Lets the CPU run, then waits as 'then' says.  The debugger is called once per CPU cycle step, and a step where the
// CPU is stalled executes nothing and reports the same instruction; with a breakpoint on it, leaving stepping mode
// directly could stop there again at once.  So it first steps until the CPU has moved on (ignoring a breakpoint at
// the same instruction), then leaves stepping mode.  See MCP_GT_OnStop().
static void ResumeThen(const JobPtr& job, WaitKind then)
{
 if(!IsPaused())
 {
  job->wait = then;
  return;
 }

 StartSteps(job, 1, false);
 job->resume_first = true;
 job->then_wait = then;
 Debugger_GT_MCP_Step();
}

static std::string Tool_Resume(const JobPtr& job, const Value& args)
{
 Dbg();

 if(!IsPaused())
  return "Already running.";

 ResumeThen(job, WAIT_NONE);

 return "Running.";
}

static std::string Tool_Step(const JobPtr& job, const Value& args)
{
 RequirePaused();

 const uint32 count = ArgU32(args, "count", false, 1);

 if(count < 1 || count > 1000000)
  throw ToolError("\"count\" must be from 1 to 1000000.");

 LastStopReason = "step";
 StartSteps(job, count, false);
 Debugger_GT_MCP_Step();

 return "";
}

static void StartRunTo(const JobPtr& job, uint32 target)
{
 std::vector<uint32> addrs = { target };
 uint32 M;

 if(SaturnMirror(target, &M))
  addrs.push_back(M);

 Debugger_GT_MCP_SetTempBreakpoints(addrs);
 TempBPsSet = true;
 LastStopReason = "";

 ResumeThen(job, WAIT_STOP);
}

static std::string Tool_RunTo(const JobPtr& job, const Value& args)
{
 Dbg();

 StartRunTo(job, ArgU32(args, "address", true));

 return "";
}

static std::string Tool_StepOver(const JobPtr& job, const Value& args)
{
 RequirePaused();

 const uint32 PC = GetPC();
 const std::string dis = ToLower(Disasm1(PC, nullptr));

 if(IsSaturn() && (!dis.compare(0, 3, "bsr") || !dis.compare(0, 3, "jsr")))
 {
  // Subroutine calls have a delay slot, so the call returns to PC+4.
  StartRunTo(job, PC + 4);
  return "";
 }

 LastStopReason = "step";
 StartSteps(job, 1, false);
 Debugger_GT_MCP_Step();

 return "";
}

static std::string Tool_WaitForBreak(const JobPtr& job, const Value& args)
{
 Dbg();

 if(IsPaused())
  return StopReport();

 DeferUntilStop(job);

 return "";
}

static std::string Tool_RunFrames(const JobPtr& job, const Value& args)
{
 Dbg();

 const uint32 count = ArgU32(args, "count", false, 1);

 if(count < 1 || count > 36000)
  throw ToolError("\"count\" must be from 1 to 36000.");

 job->target_frame = FrameCounter + count;
 job->prefix = StrPrintf("Ran %u frame(s).\n", count);
 ResumeThen(job, WAIT_FRAMES);

 return "";
}

static std::string Tool_SetActiveCPU(const JobPtr& job, const Value& args)
{
 Dbg();

 if(!IsSaturn())
  throw ToolError("Only the Saturn has more than one CPU to choose from.");

 if(!HasArg(args, "cpu"))
  throw ToolError("Missing argument \"cpu\".");

 const unsigned cpu = ParseCPU(args);

 if(cpu != ActiveCPU())
  Debugger_GT_MCP_ToggleSyntax();

 return StrPrintf("The debugger now follows the %s SH-2: stepping, breakpoints, registers and disassembly use it.", cpu ? "slave" : "master");
}

static std::string Tool_AddBreakpoint(const JobPtr& job, const Value& args)
{
 Dbg();

 const int type = ParseBPType(ArgStr(args, "type", false, "pc"));
 const uint32 A1 = ArgU32(args, "address", true);
 uint32 A2 = ArgU32(args, "end_address", false, A1);
 const bool mirror = ArgBool(args, "mirror", true);

 if(A2 < A1)
  throw ToolError("\"end_address\" is below \"address\".");

 if(type == BPOINT_PC && A2 != A1)
  throw ToolError("PC breakpoints take a single address.");

 auto bps = Debugger_GT_MCP_GetBreakpoints(type);
 std::vector<std::pair<uint32, uint32>> add = { { A1, A2 } };
 uint32 M1, M2;

 if(mirror && SaturnMirror(A1, &M1) && SaturnMirror(A2, &M2))
  add.push_back({ M1, M2 });

 for(auto const& a : add)
  if(std::find(bps.begin(), bps.end(), a) == bps.end())
   bps.push_back(a);

 Debugger_GT_MCP_SetBreakpoints(type, bps);

 return "Added.\n" + FormatBPList();
}

static std::string Tool_RemoveBreakpoint(const JobPtr& job, const Value& args)
{
 Dbg();

 const int type = ParseBPType(ArgStr(args, "type", false, "pc"));
 const uint32 A1 = ArgU32(args, "address", true);
 const bool mirror = ArgBool(args, "mirror", true);
 std::vector<uint32> starts = { A1 };
 uint32 M;

 if(mirror && SaturnMirror(A1, &M))
  starts.push_back(M);

 auto bps = Debugger_GT_MCP_GetBreakpoints(type);
 const size_t before = bps.size();

 bps.erase(std::remove_if(bps.begin(), bps.end(), [&](const std::pair<uint32, uint32>& bp) { return std::find(starts.begin(), starts.end(), bp.first) != starts.end(); }), bps.end());

 if(bps.size() == before)
  throw ToolError(StrPrintf("No %s breakpoint starts at %08X.\n", BPTypeName(type), A1) + FormatBPList());

 Debugger_GT_MCP_SetBreakpoints(type, bps);

 return "Removed.\n" + FormatBPList();
}

static std::string Tool_ListBreakpoints(const JobPtr& job, const Value& args)
{
 Dbg();

 return FormatBPList();
}

static std::string Tool_ClearBreakpoints(const JobPtr& job, const Value& args)
{
 Dbg();

 const std::string t = ToLower(ArgStr(args, "type", false, "all"));

 if(t == "all")
 {
  for(int type : { BPOINT_PC, BPOINT_READ, BPOINT_WRITE })
   Debugger_GT_MCP_SetBreakpoints(type, {});
 }
 else
  Debugger_GT_MCP_SetBreakpoints(ParseBPType(t), {});

 return "Cleared.\n" + FormatBPList();
}

static std::string Tool_GetRegisters(const JobPtr& job, const Value& args)
{
 auto* rgs = Dbg()->RegGroups;
 const std::string g = ToLower(ArgStr(args, "group", false, ""));
 const unsigned cpu = ParseCPU(args);
 std::string out;

 WithCPU(cpu, [&]()
 {
  bool found = false;

  for(unsigned i = 0; i < rgs->size(); i++)
  {
   const std::string name = GroupName(i);

   if(g == "all" || (g.empty() && i == 0) || g == name || g == StrPrintf("%u", i))
   {
    out += "== " + name + " ==\n";
    out += FormatRegGroup((*rgs)[i]);
    found = true;
   }
  }

  if(!found)
  {
   std::string names;
   for(unsigned i = 0; i < rgs->size(); i++)
    names += (i ? ", " : "") + GroupName(i);

   throw ToolError("Unknown register group \"" + g + "\".  Groups: " + names + ", all.");
  }
 });

 if(IsSaturn())
  out = StrPrintf("(%s SH-2)\n", cpu ? "slave" : "master") + out;

 if(!IsPaused())
  out = "Note: the emulator is running, so these values were sampled between frames.\n" + out;

 return out;
}

static std::string Tool_SetRegister(const JobPtr& job, const Value& args)
{
 auto* rgs = Dbg()->RegGroups;
 const std::string rname = ToLower(ArgStr(args, "name", true));
 const uint32 value = ArgU32(args, "value", true);
 const std::string g = ToLower(ArgStr(args, "group", false, ""));
 const unsigned cpu = ParseCPU(args);
 std::string out;

 WithCPU(cpu, [&]()
 {
  for(unsigned i = 0; i < rgs->size(); i++)
  {
   if(!g.empty() && g != GroupName(i) && g != StrPrintf("%u", i))
    continue;

   const RegGroupType* rg = (*rgs)[i];

   for(unsigned j = 0; rg->Regs[j].bsize; j++)
   {
    const RegType& rt = rg->Regs[j];

    if(rt.bsize == 0xFFFF || ToLower(rt.name) != rname)
     continue;

    rg->SetRegister(rt.id, value);
    out = StrPrintf("%s (group %s) = %s", rt.name, GroupName(i).c_str(), FormatRegValue(rt, rg->GetRegister(rt.id, NULL, 0)).c_str());
    return;
   }
  }

  throw ToolError("No register named \"" + rname + "\"" + (g.empty() ? std::string("") : " in group \"" + g + "\"") + ".");
 });

 if(IsPaused())
  Debugger_GT_SyncDisToPC();

 return out;
}

static std::string Tool_ListMemorySpaces(const JobPtr& job, const Value& args)
{
 std::string out;

 for(auto const& a : *Dbg()->AddressSpaces)
 {
  uint32 base;

  out += StrPrintf("%-10s size=0x%08llX  %s", a.name.c_str(), (unsigned long long)a.size, a.long_name.c_str());

  if(SaturnCPUBase(a.name, &base))
   out += StrPrintf("  (CPU address %08X)", base);

  out += "\n";
 }

 if(IsSaturn())
  out += "\"physical\" (also called \"cpu\") is the SH-2 bus: 0x00000000 BIOS, 0x00200000 low work RAM, 0x05A00000 sound RAM, 0x05C00000 VDP1 VRAM, 0x05E00000 VDP2 VRAM, 0x05F00000 VDP2 color RAM, 0x06000000 high work RAM, and cartridge areas.  Registers and unmapped areas read as 0.  The top 3 bits are ignored, so 0x26004000 reads the same as 0x06004000.\n";

 return out;
}

static std::string Tool_ReadMemory(const JobPtr& job, const Value& args)
{
 AddressSpaceType* as = FindASpace(ArgStr(args, "space", false, ""));
 const uint32 addr = ArgU32(args, "address", true);
 const uint32 len = ArgU32(args, "length", false, 256);
 const std::string fmt = ToLower(ArgStr(args, "format", false, "hex"));

 if(len < 1 || len > 0x10000)
  throw ToolError("\"length\" must be from 1 to 65536.");

 // The Saturn's "physical" space takes full CPU addresses (it ignores the top bits), so it isn't range-checked.
 if(as->name != "physical")
  CheckRange(as, addr, len);

 std::vector<uint8> buf(len);
 ReadSpace(as, addr, len, &buf[0]);

 std::string out = StrPrintf("%s %08X-%08X:\n", as->name.c_str(), addr, (uint32)(addr + len - 1));

 if(fmt == "hex")
 {
  for(uint32 i = 0; i < len; i += 16)
  {
   out += StrPrintf("%08X: ", addr + i);

   for(uint32 j = 0; j < 16; j++)
   {
    if(i + j < len)
     out += StrPrintf("%02X ", buf[i + j]);
    else
     out += "   ";
   }

   out += "|";
   for(uint32 j = 0; j < 16 && i + j < len; j++)
   {
    const uint8 c = buf[i + j];
    out.push_back((c >= 0x20 && c < 0x7F) ? c : '.');
   }
   out += "|\n";
  }
 }
 else if(fmt == "text" || fmt == "sjis")
 {
  out += StrPrintf("(decoded as %s; bytes that aren't text are shown as {XX})\n", GameCharEnc());
  out += DecodeGameText(&buf[0], len);
  out += "\n";
 }
 else if(fmt == "raw")
 {
  for(uint32 i = 0; i < len; i++)
   out += StrPrintf("%02X", buf[i]);
  out += "\n";
 }
 else
  throw ToolError("\"format\" must be \"hex\", \"text\" or \"raw\".");

 return out;
}

static std::string Tool_WriteMemory(const JobPtr& job, const Value& args)
{
 AddressSpaceType* as = FindASpace(ArgStr(args, "space", false, ""));
 const uint32 addr = ArgU32(args, "address", true);
 std::vector<uint8> data;

 if(HasArg(args, "data") == HasArg(args, "text"))
  throw ToolError("Give exactly one of \"data\" (hex bytes) or \"text\".");

 if(HasArg(args, "data"))
  data = ParseHexBytes(ArgStr(args, "data", true), nullptr);
 else
  data = EncodeGameText(ArgStr(args, "text", true));

 if(data.empty())
  throw ToolError("Nothing to write.");

 if(data.size() > 0x10000)
  throw ToolError("At most 65536 bytes can be written at once.");

 if(as->name != "physical")
  CheckRange(as, addr, data.size());

 as->PutAddressSpaceBytes(as->name.c_str(), addr, data.size(), 1, false, &data[0]);

 // Read back, since some areas (ROM, unmapped, registers) ignore writes.
 std::vector<uint8> check(data.size());
 ReadSpace(as, addr, data.size(), &check[0]);

 std::string out = StrPrintf("Wrote %u byte(s) to %s %08X.", (unsigned)data.size(), as->name.c_str(), addr);

 if(check != data)
  out += "  Reading back does not match everywhere: this area may be read-only, unmapped or not plain memory.";

 return out;
}

static std::string Tool_SearchMemory(const JobPtr& job, const Value& args)
{
 AddressSpaceType* as = FindASpace(ArgStr(args, "space", false, ""));
 std::vector<uint8> pat;
 std::vector<bool> wild;

 if(HasArg(args, "hex") == HasArg(args, "text"))
  throw ToolError("Give exactly one of \"hex\" (bytes, ?? for any byte) or \"text\".");

 if(HasArg(args, "hex"))
  pat = ParseHexBytes(ArgStr(args, "hex", true), &wild);
 else
 {
  pat = EncodeGameText(ArgStr(args, "text", true));
  wild.assign(pat.size(), false);
 }

 if(pat.empty())
  throw ToolError("Empty search pattern.");

 const uint64 space_size = as->size ? as->size : 0x100000000ULL;
 const uint32 start = ArgU32(args, "start", false, 0);
 const uint64 end = HasArg(args, "end") ? (uint64)ArgU32(args, "end", true) + 1 : space_size;
 const uint32 max_results = ArgU32(args, "max_results", false, 64);

 if(end > space_size || start >= end)
  throw ToolError(StrPrintf("Bad range; \"%s\" is 0x%llX bytes.", as->name.c_str(), (unsigned long long)space_size));

 if((end - start) > 0x2000000)
  throw ToolError("At most 32 MiB can be searched at once; narrow the range with \"start\" and \"end\", or search a smaller space such as workramh.");

 std::vector<uint32> hits;
 const uint32 chunk = 0x10000;
 std::vector<uint8> buf(chunk + pat.size());
 bool truncated = false;

 for(uint64 base = start; base < end && !truncated; base += chunk)
 {
  const uint32 n = (uint32)std::min<uint64>(chunk + pat.size() - 1, end - base);

  if(n < pat.size())
   break;

  ReadSpace(as, (uint32)base, n, &buf[0]);

  for(uint32 i = 0; i + pat.size() <= n && i < chunk; i++)
  {
   bool match = true;

   for(size_t j = 0; j < pat.size(); j++)
   {
    if(!wild[j] && buf[i + j] != pat[j])
    {
     match = false;
     break;
    }
   }

   if(match)
   {
    if(hits.size() >= max_results)
    {
     truncated = true;
     break;
    }
    hits.push_back((uint32)base + i);
   }
  }
 }

 uint32 cpu_base = 0;
 const bool have_base = SaturnCPUBase(as->name, &cpu_base);
 std::string out = StrPrintf("%u match(es) in %s %08X-%08X%s:\n", (unsigned)hits.size(), as->name.c_str(), start, (uint32)(end - 1), truncated ? " (stopped at max_results)" : "");

 for(uint32 h : hits)
 {
  out += StrPrintf("%08X", h);
  if(have_base)
   out += StrPrintf("  (CPU %08X)", cpu_base + h);
  out += "\n";
 }

 return out;
}

static std::string Tool_Disassemble(const JobPtr& job, const Value& args)
{
 Dbg();

 const unsigned cpu = ParseCPU(args);
 const uint32 count = ArgU32(args, "count", false, 24);
 std::string out;

 if(count < 1 || count > 1000)
  throw ToolError("\"count\" must be from 1 to 1000.");

 WithCPU(cpu, [&]()
 {
  const uint32 PC = GetPC();
  uint32 A = HasArg(args, "address") ? ArgU32(args, "address", true) : PC;
  auto bps = Debugger_GT_MCP_GetBreakpoints(BPOINT_PC);

  if(IsSaturn())
   out += StrPrintf("(%s SH-2, PC=%08X)\n", cpu ? "slave" : "master", PC);

  for(uint32 i = 0; i < count; i++)
  {
   const uint32 cur = A;
   const std::string dis = Disasm1(A, &A);
   bool bp = false;

   for(auto const& b : bps)
    if(b.first == cur)
     bp = true;

   out += StrPrintf("%s%s%08X: %s\n", (cur == PC) ? "=>" : "  ", bp ? "*" : " ", cur, dis.c_str());
  }
 });

 return out;
}

static std::string Tool_Screenshot(const JobPtr& job, const Value& args)
{
 if(!CurFrame.surface || !CurFrame.rect)
  throw ToolError("There is no frame to capture yet.");

 const uint32 down = ArgU32(args, "downscale", false, 1);

 if(down < 1 || down > 8)
  throw ToolError("\"downscale\" must be from 1 to 8.");

 unsigned w, h;

 job->png = EncodeFramePNG(CurFrame, down, &w, &h);

 return StrPrintf("%ux%u frame, %s.", w, h, IsPaused() ? "last complete frame before the CPU stopped" : "current frame");
}

static std::string StatePath(const Value& args, bool* is_slot, uint32* slot)
{
 if(HasArg(args, "path") && HasArg(args, "slot"))
  throw ToolError("Give \"slot\" or \"path\", not both.");

 if(HasArg(args, "path"))
 {
  *is_slot = false;
  return ArgStr(args, "path", true);
 }

 *slot = ArgU32(args, "slot", false, 0);

 if(*slot > 9)
  throw ToolError("\"slot\" must be from 0 to 9.");

 *is_slot = true;

 return MDFN_MakeFName(MDFNMKF_STATE, *slot, NULL);
}

static std::string Tool_SaveState(const JobPtr& job, const Value& args)
{
 bool is_slot;
 uint32 slot = 0;
 const std::string path = StatePath(args, &is_slot, &slot);

 if(!MDFNI_SaveState(path.c_str(), NULL, CurFrame.surface, CurFrame.rect, CurFrame.lw))
  throw ToolError("Saving the state failed; the emulator shows the reason on screen and in stdout.txt.");

 return (is_slot ? StrPrintf("Saved to slot %u: ", slot) : std::string("Saved: ")) + path;
}

static std::string Tool_LoadState(const JobPtr& job, const Value& args)
{
 bool is_slot;
 uint32 slot = 0;
 const std::string path = StatePath(args, &is_slot, &slot);

 if(!MDFNI_LoadState(path.c_str(), NULL))
  throw ToolError("Loading the state failed (no such file, or the emulator shows the reason on screen and in stdout.txt): " + path);

 Debugger_GT_SyncDisToPC();

 std::string out = (is_slot ? StrPrintf("Loaded slot %u: ", slot) : std::string("Loaded: ")) + path + "\n";

 if(IsPaused())
  out += "The emulator is still paused; the screen updates after it runs again.\n" + StopReport();

 return out;
}

static std::string Tool_Reset(const JobPtr& job, const Value& args)
{
 Dbg();

 const bool hard = ArgBool(args, "hard", false);

 if(hard)
  MDFNI_Power();
 else
  MDFNI_Reset();

 Debugger_GT_ForceStepIfStepping();

 return hard ? "Power cycled." : "Reset.";
}

//
// Controller input.  Ports are numbered from 1 for the user, as in Mednafen's settings.
//
static unsigned ArgPort(const Value& args)
{
 const uint32 port = ArgU32(args, "port", false, 1);

 if(port < 1 || port > Input_MCP_NumPorts())
  throw ToolError(StrPrintf("\"port\" must be from 1 to %u.", Input_MCP_NumPorts()));

 return port - 1;
}

static std::string DescribeHeld(void)
{
 std::string out;

 for(unsigned p = 0; p < Input_MCP_NumPorts(); p++)
 {
  std::string pname, dname;
  std::vector<std::pair<std::string, std::string>> buttons;
  std::vector<std::string> held;

  if(!Input_MCP_PortInfo(p, &pname, &dname, &buttons, &held) || held.empty())
   continue;

  out += StrPrintf("port %u:", p + 1);
  for(auto const& h : held)
   out += " " + h;
  out += "\n";
 }

 return out;
}

// Resolves a "buttons" value (an array of names, or one name; "" or [] for none) on a port.
static std::vector<int> ParseButtons(unsigned port, const Value* v)
{
 std::vector<std::string> names;
 std::vector<int> ret;

 if(!v || v->IsNull())
  return ret;

 if(v->IsString())
 {
  if(!v->AsString().empty())
   names.push_back(v->AsString());
 }
 else if(v->IsArray())
 {
  for(size_t i = 0; i < v->Size(); i++)
  {
   if(!(*v)[i].IsString())
    throw ToolError("\"buttons\" must be button names, e.g. [\"start\"] or [\"down\", \"a\"].");
   names.push_back((*v)[i].AsString());
  }
 }
 else
  throw ToolError("\"buttons\" must be button names, e.g. [\"start\"] or [\"down\", \"a\"].");

 for(auto const& n : names)
 {
  const int idx = Input_MCP_FindButton(port, n);

  if(idx < 0)
  {
   std::string pname, dname, list;
   std::vector<std::pair<std::string, std::string>> buttons;
   std::vector<std::string> held;

   if(!Input_MCP_PortInfo(port, &pname, &dname, &buttons, &held))
    throw ToolError(StrPrintf("Port %u has no controller connected.", port + 1));

   for(auto const& b : buttons)
    list += (list.empty() ? "" : ", ") + b.first;

   throw ToolError(StrPrintf("Port %u (%s) has no button \"%s\".  Buttons: %s.", port + 1, dname.c_str(), n.c_str(), list.c_str()));
  }

  if(std::find(ret.begin(), ret.end(), idx) == ret.end())
   ret.push_back(idx);
 }

 return ret;
}

static std::string Tool_ListInputs(const JobPtr& job, const Value& args)
{
 std::string out;

 for(unsigned p = 0; p < Input_MCP_NumPorts(); p++)
 {
  std::string pname, dname;
  std::vector<std::pair<std::string, std::string>> buttons;
  std::vector<std::string> held;

  if(!Input_MCP_PortInfo(p, &pname, &dname, &buttons, &held) || buttons.empty())
   continue;

  out += StrPrintf("port %u (%s): %s\n  buttons:", p + 1, pname.c_str(), dname.c_str());
  for(auto const& b : buttons)
   out += " " + b.first;
  out += "\n";

  if(!held.empty())
  {
   out += "  held by MCP:";
   for(auto const& h : held)
    out += " " + h;
   out += "\n";
  }
 }

 if(out.empty())
  out = "No controllers with buttons are connected.\n";
 else
 {
  out += "Ports without a controller with buttons are not listed.  Change controllers in Mednafen's settings (e.g. ss.input.port1).\n";

  if(IsSaturn())
   out += "Saturn: without multitaps, virtual ports 1 and 2 are the console's two controller ports; the others are used only behind a multitap (ss.input.sport1.multitap, ss.input.sport2.multitap).\n";
 }

 return out;
}

static void ApplyInputStep(const Job::InputStep& st, bool pressed)
{
 for(int idx : st.buttons)
  Input_MCP_SetButton(st.port, idx, INPUT_MCP_PRESS, pressed);
}

static std::string Tool_PressButtons(const JobPtr& job, const Value& args)
{
 Dbg();

 const bool was_paused = IsPaused();

 if(HasArg(args, "sequence"))
 {
  const Value* seq = args.Find("sequence");

  if(!seq->IsArray() || !seq->Size())
   throw ToolError("\"sequence\" must be a non-empty array of steps such as {\"buttons\": [\"a\"], \"frames\": 6}.");

  if(HasArg(args, "buttons") || HasArg(args, "frames") || HasArg(args, "wait_frames"))
   throw ToolError("Give either \"sequence\", or \"buttons\" with \"frames\" and \"wait_frames\", not both.");

  for(size_t i = 0; i < seq->Size(); i++)
  {
   const Value& sv = (*seq)[i];

   if(!sv.IsObject())
    throw ToolError("Each step of \"sequence\" must be an object such as {\"buttons\": [\"a\"], \"frames\": 6}.");

   Job::InputStep st;

   st.port = HasArg(sv, "port") ? ArgPort(sv) : ArgPort(args);
   st.buttons = ParseButtons(st.port, sv.Find("buttons"));
   st.frames = ArgU32(sv, "frames", false, 6);

   if(st.frames < 1 || st.frames > 36000)
    throw ToolError("Each step's \"frames\" must be from 1 to 36000.");

   job->input.push_back(st);
  }
 }
 else
 {
  Job::InputStep st;

  st.port = ArgPort(args);
  st.buttons = ParseButtons(st.port, args.Find("buttons"));
  st.frames = ArgU32(args, "frames", false, 6);

  if(st.buttons.empty())
   throw ToolError("Give \"buttons\", e.g. [\"start\"], or a \"sequence\".");

  if(st.frames < 1 || st.frames > 36000)
   throw ToolError("\"frames\" must be from 1 to 36000.");

  job->input.push_back(st);

  const uint32 wait = ArgU32(args, "wait_frames", false, 0);

  if(wait > 36000)
   throw ToolError("\"wait_frames\" must be from 0 to 36000.");

  if(wait)
  {
   Job::InputStep ws;

   ws.port = st.port;
   ws.frames = wait;
   job->input.push_back(ws);
  }
 }

 uint64 total = 0;

 for(auto const& st : job->input)
  total += st.frames;

 if(total > 36000)
  throw ToolError("At most 36000 frames in all.");

 job->pause_after = ArgBool(args, "pause_after", was_paused);
 job->input_pos = 0;
 job->input_end = FrameCounter + job->input[0].frames;
 job->prefix = StrPrintf("Played %u input step(s), %llu frame(s).\n", (unsigned)job->input.size(), (unsigned long long)total);

 ApplyInputStep(job->input[0], true);
 ResumeThen(job, WAIT_INPUT);

 return "";
}

static std::string Tool_HoldButtons(const JobPtr& job, const Value& args)
{
 Dbg();

 const unsigned port = ArgPort(args);
 const std::vector<int> buttons = ParseButtons(port, args.Find("buttons"));

 if(buttons.empty())
  throw ToolError("Give \"buttons\", e.g. [\"right\"].");

 for(int idx : buttons)
  Input_MCP_SetButton(port, idx, INPUT_MCP_HOLD, true);

 return "Held until release_buttons.  Buttons held by MCP now:\n" + DescribeHeld() + (IsPaused() ? "The emulator is paused, so the game sees them once it runs.\n" : "");
}

static std::string Tool_ReleaseButtons(const JobPtr& job, const Value& args)
{
 Dbg();

 if(!HasArg(args, "buttons"))
 {
  if(HasArg(args, "port"))
  {
   const unsigned port = ArgPort(args);
   std::string pname, dname;
   std::vector<std::pair<std::string, std::string>> buttons;
   std::vector<std::string> held;

   if(Input_MCP_PortInfo(port, &pname, &dname, &buttons, &held))
    for(auto const& h : held)
     Input_MCP_SetButton(port, Input_MCP_FindButton(port, h), INPUT_MCP_HOLD, false);
  }
  else
   Input_MCP_ClearLayer(INPUT_MCP_HOLD);
 }
 else
 {
  const unsigned port = ArgPort(args);

  for(int idx : ParseButtons(port, args.Find("buttons")))
   Input_MCP_SetButton(port, idx, INPUT_MCP_HOLD, false);
 }

 const std::string held = DescribeHeld();

 return "Released.  " + (held.empty() ? std::string("No buttons are held by MCP.\n") : "Still held:\n" + held);
}

//
// Memory dumps to and from files.
//
static std::string ArgAbsPath(const Value& args, const char* key)
{
 const std::string path = ArgStr(args, key, true);

 if(!NVFS.is_absolute_path(path))
  throw ToolError(StrPrintf("\"%s\" must be an absolute path, e.g. \"C:/work/wram.bin\".", key));

 return path;
}

static std::string Tool_DumpMemory(const JobPtr& job, const Value& args)
{
 AddressSpaceType* as = FindASpace(ArgStr(args, "space", false, ""));
 const std::string path = ArgAbsPath(args, "path");
 const uint32 addr = ArgU32(args, "address", false, 0);
 const bool physical = (as->name == "physical");

 if(!HasArg(args, "length") && physical)
  throw ToolError("Give \"length\" when dumping the CPU bus, or dump a space such as workramh or vdp2vram, whose whole size is the default.");

 const uint64 len = HasArg(args, "length") ? ArgU32(args, "length", true) : (as->size - std::min<uint64>(addr, as->size));

 if(len < 1 || len > (64 << 20))
  throw ToolError("\"length\" must be from 1 to 64 MiB.");

 if(!physical)
  CheckRange(as, addr, len);

 FileStream fp(path, FileStream::MODE_WRITE);
 std::vector<uint8> buf(0x10000);

 for(uint64 done = 0; done < len;)
 {
  const uint32 n = (uint32)std::min<uint64>(buf.size(), len - done);

  ReadSpace(as, (uint32)(addr + done), n, &buf[0]);
  fp.write(&buf[0], n);
  done += n;
 }

 fp.close();

 uint32 base;
 std::string out = StrPrintf("Wrote 0x%llX bytes of %s %08X-%08X to %s", (unsigned long long)len, as->name.c_str(), addr, (uint32)(addr + len - 1), path.c_str());

 if(SaturnCPUBase(as->name, &base))
  out += StrPrintf("\nFile offset 0 is CPU address %08X.", base + addr);

 return out;
}

static std::string Tool_LoadMemory(const JobPtr& job, const Value& args)
{
 AddressSpaceType* as = FindASpace(ArgStr(args, "space", false, ""));
 const std::string path = ArgAbsPath(args, "path");
 const uint32 addr = ArgU32(args, "address", true);
 const uint32 offset = ArgU32(args, "file_offset", false, 0);

 FileStream fp(path, FileStream::MODE_READ);
 const uint64 fsize = fp.size();

 if(offset >= fsize)
  throw ToolError(StrPrintf("\"file_offset\" 0x%X is past the end of the file (0x%llX bytes).", offset, (unsigned long long)fsize));

 const uint64 len = HasArg(args, "length") ? ArgU32(args, "length", true) : (fsize - offset);

 if(len < 1 || len > (16 << 20) || offset + len > fsize)
  throw ToolError(StrPrintf("Bad \"length\": the file has 0x%llX bytes from file_offset, and at most 16 MiB can be loaded.", (unsigned long long)(fsize - offset)));

 if(as->name != "physical")
  CheckRange(as, addr, len);

 std::vector<uint8> data(len);

 fp.seek(offset, SEEK_SET);
 fp.read(&data[0], len);
 fp.close();

 as->PutAddressSpaceBytes(as->name.c_str(), addr, len, 1, false, &data[0]);

 std::vector<uint8> check(len);
 uint64 mismatches = 0;

 ReadSpace(as, addr, len, &check[0]);
 for(uint64 i = 0; i < len; i++)
  mismatches += (check[i] != data[i]);

 std::string out = StrPrintf("Loaded 0x%llX bytes from %s (file offset 0x%X) to %s %08X-%08X.", (unsigned long long)len, path.c_str(), offset, as->name.c_str(), addr, (uint32)(addr + len - 1));

 if(mismatches)
  out += StrPrintf("  %llu byte(s) read back differently: part of the range may be read-only, unmapped or not plain memory.", (unsigned long long)mismatches);

 return out;
}

//
// Event log (CD block and DMA events from the system's debugger) and access log.  Filled from callbacks on the game
// thread, and read by tools on the game thread.
//
static const size_t EvLogMax = 20000;
static std::deque<std::string> EvLog;
static uint64 EvLogDropped = 0;
static unsigned EvLogCategories = 0;

static void EvLogCallback(unsigned category, const char* text)
{
 if(EvLog.size() >= EvLogMax)
 {
  EvLog.pop_front();
  EvLogDropped++;
 }

 EvLog.push_back(StrPrintf("[frame %llu] %s: ", (unsigned long long)FrameCounter, (category & DBGEV_CD) ? "CD" : "DMA") + text);
}

struct AccessEntry
{
 uint64 frame;
 uint32 pc;
 uint32 addr;
 uint32 value;
 uint8 cpu;
 uint8 size;
 bool write;
};

struct AccessAgg
{
 uint64 count = 0;
 uint64 first_frame = 0;
 uint64 last_frame = 0;
 uint32 min_addr = 0xFFFFFFFF;
 uint32 max_addr = 0;
 uint32 last_value = 0;
 uint8 size = 0;
 uint64 order = 0;	// When first seen.
};

static const size_t AccessLogMax = 100000;
static std::deque<AccessEntry> AccessLog;
static uint64 AccessLogDropped = 0;
static std::map<uint64, AccessAgg> AccessAggs;	// Key: write << 40 | cpu << 32 | pc
static uint64 AccessTotal = 0;
static bool AccessLogOn = false;
static std::vector<DebugAccessRange> AccessRangesSet;

static void AccessLogCallback(unsigned cpu, uint32 pc, bool write, uint32 addr, unsigned size, uint32 value)
{
 if(AccessLog.size() >= AccessLogMax)
 {
  AccessLog.pop_front();
  AccessLogDropped++;
 }

 AccessLog.push_back({ FrameCounter, pc, addr, value, (uint8)cpu, (uint8)size, write });
 AccessTotal++;

 AccessAgg& a = AccessAggs[((uint64)write << 40) | ((uint64)cpu << 32) | pc];

 if(!a.count)
 {
  a.first_frame = FrameCounter;
  a.order = AccessTotal;
 }

 a.count++;
 a.last_frame = FrameCounter;
 a.min_addr = std::min<uint32>(a.min_addr, addr);
 a.max_addr = std::max<uint32>(a.max_addr, addr + size - 1);
 a.last_value = value;
 a.size = size;
}

static unsigned ParseCategories(const Value& args)
{
 const Value* v = args.Find("categories");
 unsigned ret = 0;

 if(!v || v->IsNull())
  return DBGEV_CD | DBGEV_DMA;

 if(!v->IsArray())
  throw ToolError("\"categories\" must be an array such as [\"cd\", \"dma\"].");

 for(size_t i = 0; i < v->Size(); i++)
 {
  const std::string c = (*v)[i].IsString() ? ToLower((*v)[i].AsString()) : "";

  if(c == "cd")
   ret |= DBGEV_CD;
  else if(c == "dma")
   ret |= DBGEV_DMA;
  else
   throw ToolError("Event categories are \"cd\" and \"dma\".");
 }

 return ret;
}

static DebuggerInfoStruct* DbgWithLogs(bool access)
{
 DebuggerInfoStruct* d = Dbg();

 if(access ? !d->SetAccessLog : !d->SetEventLog)
  throw ToolError(StrPrintf("This system doesn't have the %s log (only the Saturn does).", access ? "access" : "event"));

 return d;
}

static std::string Tool_EventLogStart(const JobPtr& job, const Value& args)
{
 DebuggerInfoStruct* d = DbgWithLogs(false);

 EvLogCategories = ParseCategories(args);

 if(!EvLogCategories)
  throw ToolError("No categories given.");

 if(ArgBool(args, "clear", true))
 {
  EvLog.clear();
  EvLogDropped = 0;
 }

 d->SetEventLog(EvLogCallback, EvLogCategories);

 return StrPrintf("Logging %s events.  Let the game run (resume, run_frames, press_buttons), then call event_log_read.  The log keeps the newest %u lines.", (EvLogCategories == (DBGEV_CD | DBGEV_DMA)) ? "CD and DMA" : ((EvLogCategories & DBGEV_CD) ? "CD" : "DMA"), (unsigned)EvLogMax);
}

static std::string Tool_EventLogRead(const JobPtr& job, const Value& args)
{
 DebuggerInfoStruct* d = Dbg();

 // Setting the log again makes the system write out events it holds back for merging.
 if(EvLogCategories && d->SetEventLog)
  d->SetEventLog(EvLogCallback, EvLogCategories);

 const uint32 max = ArgU32(args, "max", false, 200);
 const std::string filter = ToLower(ArgStr(args, "filter", false, ""));
 const bool keep = ArgBool(args, "keep", false);

 if(max < 1 || max > 5000)
  throw ToolError("\"max\" must be from 1 to 5000.");

 std::string out;
 size_t shown = 0, matched = 0, i = 0;

 for(; i < EvLog.size(); i++)
 {
  if(!filter.empty() && ToLower(EvLog[i]).find(filter) == std::string::npos)
   continue;

  matched++;

  if(shown < max)
  {
   out += EvLog[i] + "\n";
   shown++;

   if(shown == max)
   {
    i++;
    break;
   }
  }
 }

 // Lines up to i have been looked at; unless keep, they are removed (filtered-out ones too).
 const size_t remaining = EvLog.size() - i;

 if(!keep)
  EvLog.erase(EvLog.begin(), EvLog.begin() + i);

 std::string head = StrPrintf("%u line(s)%s", (unsigned)shown, filter.empty() ? "" : StrPrintf(" matching \"%s\"", filter.c_str()).c_str());

 if(remaining)
  head += StrPrintf("; %u more line(s) waiting", (unsigned)remaining);

 if(EvLogDropped)
  head += StrPrintf("; %llu older line(s) were dropped because the log was full", (unsigned long long)EvLogDropped);

 head += EvLogCategories ? "; logging is on.\n" : "; logging is off.\n";

 if(!shown)
  out = "(nothing logged yet; the game has to run for events to happen)\n";

 if(!keep)
  EvLogDropped = 0;

 return head + out;
}

static std::string Tool_EventLogStop(const JobPtr& job, const Value& args)
{
 DebuggerInfoStruct* d = DbgWithLogs(false);

 d->SetEventLog(nullptr, 0);
 EvLogCategories = 0;

 return StrPrintf("Event logging stopped; %u line(s) are still in the log for event_log_read.", (unsigned)EvLog.size());
}

static std::string Tool_AccessLogStart(const JobPtr& job, const Value& args)
{
 DebuggerInfoStruct* d = DbgWithLogs(true);
 const bool mirror = ArgBool(args, "mirror", true);
 std::vector<DebugAccessRange> ranges;
 std::vector<Value> specs;

 if(HasArg(args, "ranges"))
 {
  const Value* rv = args.Find("ranges");

  if(!rv->IsArray() || !rv->Size())
   throw ToolError("\"ranges\" must be a non-empty array of {\"address\", \"end_address\", \"type\"}.");

  for(size_t i = 0; i < rv->Size(); i++)
   specs.push_back((*rv)[i]);
 }
 else
  specs.push_back(args);

 for(auto const& sv : specs)
 {
  if(!sv.IsObject())
   throw ToolError("Each range must be an object such as {\"address\": \"0x06050000\", \"end_address\": \"0x06050FFF\", \"type\": \"read\"}.");

  DebugAccessRange r;
  const std::string type = ToLower(ArgStr(sv, "type", false, "both"));

  r.start = ArgU32(sv, "address", true);
  r.end = ArgU32(sv, "end_address", false, r.start);
  r.read = (type == "read" || type == "both");
  r.write = (type == "write" || type == "both");

  if(!r.read && !r.write)
   throw ToolError("\"type\" must be \"read\", \"write\" or \"both\".");

  if(r.end < r.start)
   throw ToolError("\"end_address\" is below \"address\".");

  ranges.push_back(r);

  uint32 m0, m1;

  if(mirror && SaturnMirror(r.start, &m0) && SaturnMirror(r.end, &m1))
  {
   DebugAccessRange m = r;

   m.start = m0;
   m.end = m1;
   ranges.push_back(m);
  }
 }

 if(ArgBool(args, "clear", true))
 {
  AccessLog.clear();
  AccessAggs.clear();
  AccessLogDropped = 0;
  AccessTotal = 0;
 }

 AccessRangesSet = ranges;
 AccessLogOn = true;
 d->SetAccessLog(AccessLogCallback, ranges);

 std::string out = "Logging accesses to:";

 for(auto const& r : ranges)
  out += StrPrintf(" %08X-%08X(%s%s)", r.start, r.end, r.read ? "r" : "", r.write ? "w" : "");

 out += "\nBoth SH-2s are watched, from the next frame on.  Emulation is slower while this is on.  Let the game run, then call access_log_read.";

 return out;
}

static std::string Tool_AccessLogRead(const JobPtr& job, const Value& args)
{
 Dbg();

 const std::string mode = ToLower(ArgStr(args, "mode", false, "summary"));
 const uint32 max = ArgU32(args, "max", false, 100);
 const bool keep = ArgBool(args, "keep", false);
 std::string out;

 if(max < 1 || max > 5000)
  throw ToolError("\"max\" must be from 1 to 5000.");

 if(mode == "summary")
 {
  std::vector<std::pair<uint64, const AccessAgg*>> v;

  for(auto const& kv : AccessAggs)
   v.push_back({ kv.first, &kv.second });

  std::sort(v.begin(), v.end(), [](const std::pair<uint64, const AccessAgg*>& a, const std::pair<uint64, const AccessAgg*>& b) { return a.second->order < b.second->order; });

  out += StrPrintf("%llu access(es) by %u instruction(s), in order of first access:\n", (unsigned long long)AccessTotal, (unsigned)v.size());

  for(size_t i = 0; i < v.size() && i < max; i++)
  {
   const uint64 key = v[i].first;
   const AccessAgg& a = *v[i].second;
   const bool write = (key >> 40) & 1;
   const unsigned cpu = (key >> 32) & 0xFF;
   const uint32 pc = (uint32)key;

   out += StrPrintf("%s %08X %-5s x%-6llu addr %08X", cpu ? "S" : "M", pc, write ? "write" : "read", (unsigned long long)a.count, a.min_addr);

   if(a.max_addr != a.min_addr + a.size - 1)
    out += StrPrintf("-%08X", a.max_addr);

   out += StrPrintf("  %u-byte, last value %0*X, frames %llu-%llu", a.size, a.size * 2, a.last_value, (unsigned long long)a.first_frame, (unsigned long long)a.last_frame);

   try
   {
    std::string dis;

    WithCPU(cpu, [&]() { dis = Disasm1(pc, nullptr); });
    out += "  | " + dis;
   }
   catch(ToolError&)
   {
   }

   out += "\n";
  }

  if(v.size() > max)
   out += StrPrintf("(%u more instruction(s); raise max to see them)\n", (unsigned)(v.size() - max));

  out += "M/S: master/slave SH-2.  PC is the accessing instruction.\n";

  if(!keep)
  {
   AccessAggs.clear();
   AccessLog.clear();
   AccessLogDropped = 0;
   AccessTotal = 0;
  }
 }
 else if(mode == "entries")
 {
  size_t n = 0;

  out += StrPrintf("Oldest %u of %u logged access(es)%s:\n", (unsigned)std::min<size_t>(max, AccessLog.size()), (unsigned)AccessLog.size(), AccessLogDropped ? StrPrintf(" (%llu older ones dropped)", (unsigned long long)AccessLogDropped).c_str() : "");

  for(; n < AccessLog.size() && n < max; n++)
  {
   const AccessEntry& e = AccessLog[n];

   out += StrPrintf("[frame %llu] %s PC=%08X %s %08X = %0*X\n", (unsigned long long)e.frame, e.cpu ? "S" : "M", e.pc, e.write ? "write" : "read ", e.addr, e.size * 2, e.value);
  }

  if(!keep)
  {
   AccessLog.erase(AccessLog.begin(), AccessLog.begin() + n);
   AccessLogDropped = 0;
  }
 }
 else
  throw ToolError("\"mode\" must be \"summary\" or \"entries\".");

 out += AccessLogOn ? "Access logging is on.\n" : "Access logging is off.\n";

 return out;
}

static std::string Tool_AccessLogStop(const JobPtr& job, const Value& args)
{
 DebuggerInfoStruct* d = DbgWithLogs(true);

 d->SetAccessLog(nullptr, {});
 AccessLogOn = false;
 AccessRangesSet.clear();

 return StrPrintf("Access logging stopped; %llu access(es) are still in the log for access_log_read.", (unsigned long long)AccessTotal);
}

//
// Tool table.
//
struct ToolDef
{
 const char* name;
 const char* description;
 const char* schema;	// JSON Schema for the arguments.
 ToolFn fn;
 unsigned timeout_ms;	// 0: taken from the "timeout_ms" argument.
};

#define NOARGS "{\"type\":\"object\",\"properties\":{}}"
#define ADDR_PROP(desc) "{\"type\":[\"string\",\"integer\"],\"description\":\"" desc "\"}"
#define CPU_PROP "\"cpu\":{\"type\":\"string\",\"enum\":[\"master\",\"slave\"],\"description\":\"Saturn only: which SH-2.  Default: the one the debugger follows (see set_active_cpu).\"}"
#define TIMEOUT_PROP "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"How long to wait, in milliseconds (default 10000, at most 120000).\"}"

static const ToolDef Tools[] =
{
 { "get_status",
   "Emulator status: system, game, frame number, whether the CPU is running or stopped (with PC, the next instructions and the CPU registers when stopped), and the breakpoints.",
   NOARGS, Tool_GetStatus, 5000 },

 { "pause",
   "Stop the CPU at the next instruction and enter the debugger's stepping mode.  Returns PC, the next instructions and the registers.  While paused, the picture and sound stop.",
   NOARGS, Tool_Pause, 5000 },

 { "resume",
   "Leave stepping mode and let the game run.",
   NOARGS, Tool_Resume, 5000 },

 { "step",
   "Execute instructions on the CPU the debugger follows, then report PC and registers.  The emulator must be paused.  Stops early at a breakpoint.",
   "{\"type\":\"object\",\"properties\":{\"count\":{\"type\":\"integer\",\"description\":\"Instructions to execute (default 1, at most 1000000).\"}}}",
   Tool_Step, 60000 },

 { "step_over",
   "Like step, but a subroutine call (bsr, bsrf, jsr) is run to completion: execution stops at the instruction after the call's delay slot.  The emulator must be paused.",
   "{\"type\":\"object\",\"properties\":{" TIMEOUT_PROP "}}",
   Tool_StepOver, 0 },

 { "run_to",
   "Run until the CPU reaches an address (a one-shot breakpoint, which also covers the Saturn's cache-through mirror), then stop and report.  Works whether paused or running.  If the address isn't reached within the timeout, the game keeps running and the one-shot breakpoint stays set until the next stop; call wait_for_break to keep waiting.",
   "{\"type\":\"object\",\"properties\":{\"address\":" ADDR_PROP("Code address, e.g. \\\"0x06004000\\\".") "," TIMEOUT_PROP "},\"required\":[\"address\"]}",
   Tool_RunTo, 0 },

 { "wait_for_break",
   "Wait until the CPU stops (a breakpoint is hit, or run_to's target is reached), then report.  Returns straight away if it's already stopped.",
   "{\"type\":\"object\",\"properties\":{" TIMEOUT_PROP "}}",
   Tool_WaitForBreak, 0 },

 { "run_frames",
   "Let the game run for a number of video frames (60 a second NTSC, 50 PAL), then pause.  Use it to advance the game, e.g. before a screenshot.",
   "{\"type\":\"object\",\"properties\":{\"count\":{\"type\":\"integer\",\"description\":\"Frames to run (default 1, at most 36000).\"}}}",
   Tool_RunFrames, 0 },

 { "set_active_cpu",
   "Saturn only: choose which SH-2 (master or slave) the debugger follows.  Stepping, breakpoints, pause, registers and disassembly all use that CPU.  Most game logic and text handling runs on the master.",
   "{\"type\":\"object\",\"properties\":{" CPU_PROP "},\"required\":[\"cpu\"]}",
   Tool_SetActiveCPU, 5000 },

 { "add_breakpoint",
   "Add a breakpoint.  pc: stop when that instruction is about to execute.  read/write: stop when an instruction of the followed CPU reads or writes any byte in address..end_address (CPU addresses).  Accesses by DMA (SCU DMA, CD block transfers) are not caught.  On the Saturn, the cache-through mirror (address +/- 0x20000000) is added too unless mirror is false.  These are the same breakpoints the debugger overlay (Alt+D) shows.",
   "{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\",\"enum\":[\"pc\",\"read\",\"write\"],\"description\":\"Default pc.\"},\"address\":" ADDR_PROP("Address, e.g. \\\"0x06004000\\\".") ",\"end_address\":" ADDR_PROP("Last address of a read/write range (inclusive).  Default: address.") ",\"mirror\":{\"type\":\"boolean\",\"description\":\"Also cover the Saturn cache-through mirror (default true).\"}},\"required\":[\"address\"]}",
   Tool_AddBreakpoint, 5000 },

 { "remove_breakpoint",
   "Remove the breakpoint(s) of a type that start at an address (and its Saturn mirror unless mirror is false).",
   "{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\",\"enum\":[\"pc\",\"read\",\"write\"],\"description\":\"Default pc.\"},\"address\":" ADDR_PROP("Start address of the breakpoint.") ",\"mirror\":{\"type\":\"boolean\"}},\"required\":[\"address\"]}",
   Tool_RemoveBreakpoint, 5000 },

 { "list_breakpoints",
   "List the pc, read and write breakpoints.",
   NOARGS, Tool_ListBreakpoints, 5000 },

 { "clear_breakpoints",
   "Remove all breakpoints, or all of one type.",
   "{\"type\":\"object\",\"properties\":{\"type\":{\"type\":\"string\",\"enum\":[\"pc\",\"read\",\"write\",\"all\"],\"description\":\"Default all.\"}}}",
   Tool_ClearBreakpoints, 5000 },

 { "get_registers",
   "Read registers.  Saturn groups: sh2 (R0-R15, PC, SR, GBR, VBR, MACH/MACL, PR and interrupt registers; the default), sh2_periph_scsp (SH-2 DMA, timers, cache control, and SCSP sound registers), scu_cdb_vdp1 (SCU interrupts, DMA, timers and DSP, CD block registers, VDP1 registers), vdp2 (VDP2 screen registers), or all.  Values are hex.",
   "{\"type\":\"object\",\"properties\":{\"group\":{\"type\":\"string\",\"description\":\"Register group name, index, or all.  Default: the CPU group.\"}," CPU_PROP "}}",
   Tool_GetRegisters, 5000 },

 { "set_register",
   "Set a register by name (as get_registers shows it), e.g. R0, PC, SR.  If a name occurs in more than one group, give the group.",
   "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"value\":" ADDR_PROP("New value.") ",\"group\":{\"type\":\"string\"}," CPU_PROP "},\"required\":[\"name\",\"value\"]}",
   Tool_SetRegister, 5000 },

 { "list_memory_spaces",
   "List the memory spaces that read_memory, write_memory and search_memory accept, with sizes and (Saturn) the CPU address each one appears at.",
   NOARGS, Tool_ListMemorySpaces, 5000 },

 { "read_memory",
   "Read memory without side effects.  format hex: a hex dump with ASCII; text: decoded as the system's text encoding (Shift-JIS/CP932 on the Saturn), with non-text bytes as {XX}; raw: one hex string.  The default space is the CPU's address bus (\"physical\" on the Saturn).",
   "{\"type\":\"object\",\"properties\":{\"address\":" ADDR_PROP("Start address, e.g. \\\"0x06004000\\\".") ",\"length\":{\"type\":\"integer\",\"description\":\"Bytes to read (default 256, at most 65536).\"},\"space\":{\"type\":\"string\",\"description\":\"Memory space name (see list_memory_spaces).\"},\"format\":{\"type\":\"string\",\"enum\":[\"hex\",\"text\",\"raw\"]}},\"required\":[\"address\"]}",
   Tool_ReadMemory, 5000 },

 { "write_memory",
   "Write bytes to memory: data as hex (\"48 65 6C\"), or text, which is encoded in the system's text encoding (Shift-JIS/CP932 on the Saturn).  ROM and registers can't be written this way.",
   "{\"type\":\"object\",\"properties\":{\"address\":" ADDR_PROP("Start address.") ",\"data\":{\"type\":\"string\",\"description\":\"Hex bytes, spaces allowed.\"},\"text\":{\"type\":\"string\",\"description\":\"Text to encode and write (no terminator is added).\"},\"space\":{\"type\":\"string\"}},\"required\":[\"address\"]}",
   Tool_WriteMemory, 5000 },

 { "search_memory",
   "Search memory for bytes (hex, with ?? matching any byte) or for text (encoded as Shift-JIS/CP932 on the Saturn).  At most 32 MiB per search: on the Saturn, search workramh, workraml, vdp1vram or vdp2vram, or give start/end.  Results are offsets in the space, with CPU addresses on the Saturn.",
   "{\"type\":\"object\",\"properties\":{\"hex\":{\"type\":\"string\"},\"text\":{\"type\":\"string\"},\"space\":{\"type\":\"string\"},\"start\":" ADDR_PROP("First address (default 0).") ",\"end\":" ADDR_PROP("Last address (inclusive; default the end of the space).") ",\"max_results\":{\"type\":\"integer\",\"description\":\"Default 64.\"}}}",
   Tool_SearchMemory, 30000 },

 { "disassemble",
   "Disassemble instructions.  => marks PC and * marks PC breakpoints.",
   "{\"type\":\"object\",\"properties\":{\"address\":" ADDR_PROP("Start address (default PC).") ",\"count\":{\"type\":\"integer\",\"description\":\"Instructions (default 24, at most 1000).\"}," CPU_PROP "}}",
   Tool_Disassemble, 5000 },

 { "screenshot",
   "Capture the emulated picture as a PNG (without the debugger overlay).  While paused, this is the last complete frame.  With the Saturn GPU renderer at scale 2 or more the picture is enlarged; downscale averages blocks of pixels to shrink it.",
   "{\"type\":\"object\",\"properties\":{\"downscale\":{\"type\":\"integer\",\"description\":\"Shrink by this factor, 1 to 8 (default 1).\"}}}",
   Tool_Screenshot, 5000 },

 { "save_state",
   "Save a state to a slot (0-9, the same slots as the emulator's state keys) or to a file path.",
   "{\"type\":\"object\",\"properties\":{\"slot\":{\"type\":\"integer\"},\"path\":{\"type\":\"string\"}}}",
   Tool_SaveState, 10000 },

 { "load_state",
   "Load a state from a slot (0-9, the same slots as the emulator's state keys) or from a file path.",
   "{\"type\":\"object\",\"properties\":{\"slot\":{\"type\":\"integer\"},\"path\":{\"type\":\"string\"}}}",
   Tool_LoadState, 10000 },

 { "reset",
   "Reset the system (like the reset button), or power-cycle it with hard=true.",
   "{\"type\":\"object\",\"properties\":{\"hard\":{\"type\":\"boolean\"}}}",
   Tool_Reset, 5000 },

 { "list_inputs",
   "List the controller ports, the controller on each and its button names (e.g. up, down, left, right, a, b, c, x, y, z, start, ls, rs on the Saturn pad), and buttons held by MCP.",
   NOARGS, Tool_ListInputs, 5000 },

 { "press_buttons",
   "Press controller buttons for some frames (60 a second NTSC, 50 PAL), then release them, e.g. to advance text or move through menus.  Works without window focus and with no window.  Simple form: buttons, frames (default 6) and wait_frames (frames to keep running after the release, default 0).  Or a sequence of steps, each held for its frames; a step with no buttons just waits, e.g. [{\"buttons\":[\"down\"],\"frames\":6},{\"frames\":10},{\"buttons\":[\"a\"],\"frames\":6}].  Pressing the same button in two steps in a row is seen as one long press: put a step without buttons between them.  If the emulator is paused it runs for the sequence and pauses again afterwards (pause_after), reporting PC; a breakpoint hit during the sequence stops it early and releases its buttons.",
   "{\"type\":\"object\",\"properties\":{\"buttons\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Button names, as list_inputs shows them.\"},\"frames\":{\"type\":\"integer\",\"description\":\"Frames to hold the buttons (default 6).\"},\"wait_frames\":{\"type\":\"integer\",\"description\":\"Frames to keep running after releasing (default 0).\"},\"sequence\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{\"buttons\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"frames\":{\"type\":\"integer\"},\"port\":{\"type\":\"integer\"}}},\"description\":\"Steps instead of buttons/frames/wait_frames.\"},\"port\":{\"type\":\"integer\",\"description\":\"Controller port, from 1 (default 1).\"},\"pause_after\":{\"type\":\"boolean\",\"description\":\"Pause when done.  Default: true if the emulator was paused, false if it was running.\"}}}",
   Tool_PressButtons, 0 },

 { "hold_buttons",
   "Hold controller buttons down until release_buttons, e.g. to walk.  Doesn't change whether the emulator is paused or running.",
   "{\"type\":\"object\",\"properties\":{\"buttons\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"port\":{\"type\":\"integer\",\"description\":\"Controller port, from 1 (default 1).\"}},\"required\":[\"buttons\"]}",
   Tool_HoldButtons, 5000 },

 { "release_buttons",
   "Release buttons held with hold_buttons: the given buttons, all on a port, or (with no arguments) all.",
   "{\"type\":\"object\",\"properties\":{\"buttons\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"port\":{\"type\":\"integer\"}}}",
   Tool_ReleaseButtons, 5000 },

 { "dump_memory",
   "Write memory to a file, for analysis with scripts (relative search for custom text encodings, comparing dumps, finding pointer tables) without passing it through the conversation.  Default: the whole space, e.g. space workramh (1 MiB high work RAM) or vdp2vram.  Up to 64 MiB.",
   "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path of the file to write (overwritten).\"},\"space\":{\"type\":\"string\",\"description\":\"Memory space (see list_memory_spaces).  Default: the CPU bus, which needs length.\"},\"address\":" ADDR_PROP("Start address in the space (default 0).") ",\"length\":{\"type\":\"integer\",\"description\":\"Bytes (default: to the end of the space).\"}},\"required\":[\"path\"]}",
   Tool_DumpMemory, 60000 },

 { "load_memory",
   "Write a file's bytes into memory, e.g. to test a translated script block or patched font without rebuilding the disc.  Up to 16 MiB.  Reads back and reports bytes that didn't take (ROM, unmapped, registers).",
   "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path of the file to read.\"},\"address\":" ADDR_PROP("Where to write it.") ",\"space\":{\"type\":\"string\"},\"file_offset\":{\"type\":\"integer\",\"description\":\"Start in the file (default 0).\"},\"length\":{\"type\":\"integer\",\"description\":\"Bytes (default: the rest of the file).\"}},\"required\":[\"path\",\"address\"]}",
   Tool_LoadMemory, 60000 },

 { "event_log_start",
   "Saturn: start logging CD and/or DMA events, timestamped by frame.  cd: CD block commands (play, seek, read file, get sector data...) and, for each transfer to the host, the disc sectors it carried (FAD = LBA + 150) with the ISO9660 file and offset they belong to, the bytes read, and what read them (SCU DMA level and destination, SH-2 DMA channel and destination, or a CPU's copy loop).  dma: every SCU DMA and SH-2 DMA transfer, with source, destination and length.  This is how to trace data from the disc into RAM, including transfers breakpoints can't see.",
   "{\"type\":\"object\",\"properties\":{\"categories\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"enum\":[\"cd\",\"dma\"]},\"description\":\"Default both.\"},\"clear\":{\"type\":\"boolean\",\"description\":\"Empty the log first (default true).\"}}}",
   Tool_EventLogStart, 5000 },

 { "event_log_read",
   "Read the event log, oldest first.  Lines read, and lines a filter skipped before the last one shown, are removed unless keep is true.  DMA logging can produce several lines a frame: use filter (case-insensitive text, e.g. \"CD\", \"0x0605\", \"source: CD\") to pick out lines.",
   "{\"type\":\"object\",\"properties\":{\"max\":{\"type\":\"integer\",\"description\":\"Lines to return (default 200, at most 5000).\"},\"filter\":{\"type\":\"string\"},\"keep\":{\"type\":\"boolean\"}}}",
   Tool_EventLogRead, 5000 },

 { "event_log_stop",
   "Stop event logging.  What was logged stays readable.",
   NOARGS, Tool_EventLogStop, 5000 },

 { "access_log_start",
   "Saturn: log every read and/or write, by an instruction of either SH-2, to address ranges, without stopping, e.g. to find all the code that reads a text buffer, or what writes a pointer.  Values read or written are recorded.  DMA accesses are not seen (use event_log_start with dma).  The cache-through mirror (address +/- 0x20000000) is covered unless mirror is false.  Emulation is slower while it is on.",
   "{\"type\":\"object\",\"properties\":{\"address\":" ADDR_PROP("Start of a single range.") ",\"end_address\":" ADDR_PROP("End of a single range (inclusive, default address).") ",\"type\":{\"type\":\"string\",\"enum\":[\"read\",\"write\",\"both\"],\"description\":\"Default both.\"},\"ranges\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{\"address\":{\"type\":[\"string\",\"integer\"]},\"end_address\":{\"type\":[\"string\",\"integer\"]},\"type\":{\"type\":\"string\",\"enum\":[\"read\",\"write\",\"both\"]}}},\"description\":\"Several ranges, instead of address/end_address/type.\"},\"mirror\":{\"type\":\"boolean\"},\"clear\":{\"type\":\"boolean\",\"description\":\"Empty the log first (default true).\"}}}",
   Tool_AccessLogStart, 5000 },

 { "access_log_read",
   "Read the access log.  summary (default): one line per accessing instruction (CPU, PC, read/write, count, address range, last value, frames, disassembly), in order of first access.  entries: individual accesses, oldest first.  The log is emptied unless keep is true.",
   "{\"type\":\"object\",\"properties\":{\"mode\":{\"type\":\"string\",\"enum\":[\"summary\",\"entries\"]},\"max\":{\"type\":\"integer\",\"description\":\"Lines (default 100, at most 5000).\"},\"keep\":{\"type\":\"boolean\"}}}",
   Tool_AccessLogRead, 10000 },

 { "access_log_stop",
   "Stop access logging.  What was logged stays readable.",
   NOARGS, Tool_AccessLogStop, 5000 },
};

static const ToolDef* FindTool(const std::string& name)
{
 for(auto const& t : Tools)
  if(name == t.name)
   return &t;

 return nullptr;
}

//
// Game-thread job execution.
//
static void RunJob(const JobPtr& job)
{
 const ToolDef* t = FindTool(job->tool);

 try
 {
  if(!CurGame)
   throw ToolError("No game is loaded.");

  const std::string text = t->fn(job, job->args);

  if(job->wait == WAIT_NONE)
   CompleteJob(job, text);
  else
   Pending.push_back(job);
 }
 catch(ToolError& e)
 {
  CompleteJob(job, e.msg, true);
 }
 catch(std::exception& e)
 {
  CompleteJob(job, std::string("Error: ") + e.what(), true);
 }
}

}	// anonymous namespace

void MCP_GT_Service(const MCP_Frame& frame)
{
 if(!ServerRun.load(std::memory_order_relaxed))
  return;

 CurFrame = frame;

 std::deque<JobPtr> jobs;
 {
  std::lock_guard<std::mutex> lock(QMutex);
  jobs.swap(Queue);
 }

 for(auto& job : jobs)
  RunJob(job);
}

void MCP_GT_FrameEnd(void)
{
 FrameCounter++;

 if(Pending.empty())
  return;

 std::vector<JobPtr> still;

 for(auto& job : Pending)
 {
  if(job->wait == WAIT_FRAMES && FrameCounter >= job->target_frame)
  {
   LastStopReason = "run_frames done";
   Debugger_GT_MCP_Pause();
   StartSteps(job, 2, true);
  }
  else if(job->wait == WAIT_INPUT && FrameCounter >= job->input_end)
  {
   // The current step is over: release its buttons and start the next step, if any.  Changes made here are seen
   // from the next emulated frame on (Input_Update() runs between this and the next frame).
   ApplyInputStep(job->input[job->input_pos], false);

   if(++job->input_pos < job->input.size())
   {
    ApplyInputStep(job->input[job->input_pos], true);
    job->input_end = FrameCounter + job->input[job->input_pos].frames;
   }
   else if(job->pause_after)
   {
    LastStopReason = "press_buttons done";
    Debugger_GT_MCP_Pause();
    StartSteps(job, 2, true);
   }
   else
   {
    CompleteJob(job, job->prefix + "The game is running.");
    continue;
   }
  }

  still.push_back(job);
 }

 Pending.swap(still);
}

bool MCP_GT_OnStop(uint32 PC, bool bpoint)
{
 bool step_again = false;
 const bool temp_hit = bpoint && Debugger_GT_MCP_IsTempBreakpoint(PC);

 if(temp_hit)
  LastStopReason = "run_to target reached";
 else if(bpoint)
  LastStopReason = "breakpoint";

 if(Pending.empty())
  return false;

 // Pass 1: jobs that are stepping.  If one keeps stepping, or finishes a resume's first step, this stop is
 // transient: the CPU goes on, so jobs waiting for a stop (pass 2) keep waiting.
 std::vector<JobPtr> still;
 std::vector<JobPtr> stop_waiters;
 bool transient = false;
 bool resuming = false;

 for(auto& job : Pending)
 {
  bool complete = false;

  if(job->wait != WAIT_STEPS)
  {
   stop_waiters.push_back(job);
   continue;
  }

  {
   static const uint64 MaxIdleSteps = 2000000;
   bool progress = false;

   try
   {
    const uint64 sig = ProgressSignature();

    if(!job->have_sig)
    {
     // First stop after a pause; its PC may be stale (see ProgressSignature()).
     job->have_sig = true;
     job->last_sig = sig;
    }
    else if(sig != job->last_sig)
    {
     job->last_sig = sig;
     progress = true;
    }
   }
   catch(ToolError&)
   {
    progress = true;
   }

   if(progress)
   {
    job->idle_steps = 0;
    if(job->steps_left)
     job->steps_left--;
   }
   else
    job->idle_steps++;

   // A breakpoint ends the steps, except one reported again for the same instruction while the CPU is halted.
   if(bpoint && (progress || job->settle))
   {
    if(job->steps_left && !job->settle)
     job->prefix = StrPrintf("Stopped at a breakpoint with %llu step(s) left.\n", (unsigned long long)job->steps_left);
    complete = true;
   }
   else if(job->idle_steps > MaxIdleSteps)
   {
    job->prefix = StrPrintf("The CPU executed nothing for %llu cycle steps (it may be halted, or waiting for an interrupt or DMA); %s\n", (unsigned long long)MaxIdleSteps, job->settle ? "the PC below may be out of date." : StrPrintf("%llu step(s) left.", (unsigned long long)job->steps_left).c_str());
    complete = true;
   }
   else if(job->steps_left)
   {
    step_again = true;
    transient = true;
    still.push_back(job);
    continue;
   }
   else if(job->resume_first)
   {
    // The CPU has moved off the stopped instruction: now let it run.
    job->resume_first = false;
    transient = true;
    resuming = true;

    if(job->then_wait == WAIT_NONE)
     CompleteJob(job, "Running.");
    else
    {
     job->wait = job->then_wait;
     still.push_back(job);
    }
    continue;
   }
   else
    complete = true;
  }

  if(complete)
  {
   try
   {
    CompleteJob(job, job->prefix + StopReport());
   }
   catch(ToolError& e)
   {
    CompleteJob(job, e.msg, true);
   }
  }
 }

 // Pass 2: jobs waiting for the CPU to stop.
 for(auto& job : stop_waiters)
 {
  if(transient)
  {
   still.push_back(job);
   continue;
  }

  if(job->wait == WAIT_FRAMES)
  {
   // Stopped (a breakpoint, or a pause from the overlay) before the frames ran out.
   job->prefix = StrPrintf("Stopped with %llu frame(s) still to run.\n", (unsigned long long)(job->target_frame - FrameCounter));
  }
  else if(job->wait == WAIT_INPUT)
  {
   // Stopped in the middle of an input sequence: let go of its buttons.
   ApplyInputStep(job->input[job->input_pos], false);
   job->prefix = StrPrintf("Stopped during input step %u of %u (its buttons were released).\n", (unsigned)job->input_pos + 1, (unsigned)job->input.size());
  }

  try
  {
   CompleteJob(job, job->prefix + StopReport());
  }
  catch(ToolError& e)
  {
   CompleteJob(job, e.msg, true);
  }
 }

 Pending.swap(still);

 if(resuming)
  Debugger_GT_MCP_Resume();

 // One-shot run-to breakpoints end at any real stop.
 if(!transient && TempBPsSet)
 {
  Debugger_GT_MCP_SetTempBreakpoints({});
  TempBPsSet = false;
 }

 return step_again;
}

void MCP_GT_GameStarted(void)
{
 FrameCounter = 0;
 Pending.clear();
 LastStopReason.clear();
 TempBPsSet = false;
 EvLog.clear();
 EvLogDropped = 0;
 EvLogCategories = 0;
 AccessLog.clear();
 AccessAggs.clear();
 AccessLogDropped = 0;
 AccessTotal = 0;
 AccessLogOn = false;
 CurFrame = MCP_Frame{ nullptr, nullptr, nullptr };
 GameRunning.store(true);
}

void MCP_GT_GameClosing(void)
{
 GameRunning.store(false);

 // The system stops its logs when the game closes (its debugger is torn down).
 EvLogCategories = 0;
 AccessLogOn = false;

 std::lock_guard<std::mutex> lock(QMutex);

 for(auto& job : Pending)
 {
  job->text = "The game was closed.";
  job->is_error = true;
  job->done = true;
 }
 Pending.clear();

 for(auto& job : Queue)
 {
  job->text = "The game was closed.";
  job->is_error = true;
  job->done = true;
 }
 Queue.clear();

 CurFrame = MCP_Frame{ nullptr, nullptr, nullptr };
 QCond.notify_all();
}

//
// HTTP and JSON-RPC, on the server threads.
//
namespace
{

static const char* const ServerInstructions =
 "Mednafen emulator debugger.  The emulator runs the game live; tools that inspect or change emulator state run between frames, or immediately when the CPU is paused.  "
 "Typical use: pause, then step/step_over/run_to, disassemble, get_registers, read_memory; add_breakpoint (pc/read/write) then resume and wait_for_break; "
 "run_frames then screenshot to see the game; press_buttons (or hold_buttons/release_buttons) to play it, with button names from list_inputs.  Addresses are hex strings such as \"0x06004000\".  "
 "Saturn: two SH-2 CPUs (the debugger follows one; see set_active_cpu), text is usually Shift-JIS (read_memory format=text, search_memory text=...), "
 "high work RAM is at 0x06000000, low work RAM at 0x00200000, VDP2 VRAM at 0x05E00000.  To trace data from the disc: event_log_start (cd, dma) shows which disc file each CD transfer carried and where it went; access_log_start finds the code that reads or writes a buffer; dump_memory writes memory to files for scripts.";

static Value ToolResult(const JobPtr& job)
{
 Value res = Value::Object();
 Value content = Value::Array();

 if(!job->png.empty())
 {
  Value img = Value::Object();
  img.Set("type", "image");
  img.Set("data", Base64(job->png));
  img.Set("mimeType", "image/png");
  content.Push(img);
 }

 if(!job->text.empty() || job->png.empty())
 {
  Value txt = Value::Object();
  txt.Set("type", "text");
  txt.Set("text", job->text);
  content.Push(txt);
 }

 res.Set("content", content);
 res.Set("isError", job->is_error);

 return res;
}

static Value ErrorToolResult(const std::string& msg)
{
 JobPtr job = std::make_shared<Job>();

 job->text = msg;
 job->is_error = true;

 return ToolResult(job);
}

static Value CallTool(const std::string& name, const Value& args)
{
 const ToolDef* t = FindTool(name);

 if(!t)
  return ErrorToolResult("Unknown tool \"" + name + "\".");

 if(!GameRunning.load())
  return ErrorToolResult("No game is running in the emulator.");

 unsigned timeout = t->timeout_ms;

 if(!timeout)
 {
  timeout = 10000;

  if(const Value* v = args.Find("timeout_ms"))
   if(v->IsNumber() && v->AsNumber() >= 0)
    timeout = (unsigned)std::min<double>(v->AsNumber(), 120000);
 }

 if(name == "run_frames")
 {
  uint32 count = 1;

  if(const Value* v = args.Find("count"))
   if(v->IsNumber() && v->AsNumber() > 0)
    count = (uint32)std::min<double>(v->AsNumber(), 36000);

  timeout = 10000 + count * 50;
 }

 if(name == "press_buttons")
 {
  // Frames the sequence takes; the game thread checks the arguments properly.
  auto frames_of = [](const Value& o, double def) -> double
  {
   const Value* v = o.Find("frames");
   return (v && v->IsNumber() && v->AsNumber() > 0) ? std::min<double>(v->AsNumber(), 36000) : def;
  };
  double total = 0;

  if(const Value* seq = args.Find("sequence"))
  {
   if(seq->IsArray())
    for(size_t i = 0; i < seq->Size(); i++)
     if((*seq)[i].IsObject())
      total += frames_of((*seq)[i], 6);
  }
  else
  {
   total = frames_of(args, 6);

   if(const Value* w = args.Find("wait_frames"))
    if(w->IsNumber() && w->AsNumber() > 0)
     total += std::min<double>(w->AsNumber(), 36000);
  }

  timeout = 10000 + (unsigned)std::min<double>(total, 72000) * 50;
 }

 JobPtr job = std::make_shared<Job>();

 job->tool = name;
 job->args = args.IsObject() ? args : Value::Object();

 std::unique_lock<std::mutex> lock(QMutex);

 Queue.push_back(job);

 if(!QCond.wait_for(lock, std::chrono::milliseconds(timeout), [&]() { return job->done; }))
 {
  // The job may still be queued (the game thread isn't servicing, e.g. during a video mode change) or parked
  // waiting for a stop.  Drop it from the queue if it hasn't started; a parked job completes harmlessly later.
  auto it = std::find(Queue.begin(), Queue.end(), job);

  if(it != Queue.end())
  {
   Queue.erase(it);
   return ErrorToolResult("Timed out waiting for the emulator to run the request.");
  }

  if(name == "run_to" || name == "wait_for_break" || name == "step_over")
   return ErrorToolResult(StrPrintf("Not stopped after %u ms; the game is still running.  Call wait_for_break to keep waiting, or pause.", timeout));

  return ErrorToolResult(StrPrintf("Timed out after %u ms.", timeout));
 }

 return ToolResult(job);
}

static Value ToolsList(void)
{
 Value tools = Value::Array();

 for(auto const& t : Tools)
 {
  Value tv = Value::Object();

  tv.Set("name", t.name);
  tv.Set("description", t.description);
  tv.Set("inputSchema", Value::Parse(t.schema));

  tools.Push(tv);
 }

 Value res = Value::Object();
 res.Set("tools", tools);

 return res;
}

static Value RPCError(const Value& id, int code, const std::string& msg)
{
 Value r = Value::Object();
 Value e = Value::Object();

 e.Set("code", code);
 e.Set("message", msg);

 r.Set("jsonrpc", "2.0");
 r.Set("id", id);
 r.Set("error", e);

 return r;
}

// Returns a null Value for notifications.
static Value HandleRPC(const Value& msg)
{
 if(!msg.IsObject())
  return RPCError(Value(), -32600, "Invalid request");

 const Value* idp = msg.Find("id");
 const Value* mp = msg.Find("method");

 if(!mp || !mp->IsString())
 {
  // A response from the client (we never send requests), or junk.
  return Value();
 }

 const std::string method = mp->AsString();

 if(!idp)	// Notification
  return Value();

 const Value id = *idp;
 const Value* pp = msg.Find("params");
 const Value params = (pp && pp->IsObject()) ? *pp : Value::Object();
 Value result;

 try
 {
  if(method == "initialize")
  {
   static const char* versions[] = { "2025-06-18", "2025-03-26", "2024-11-05" };
   std::string ver = versions[0];

   if(const Value* pv = params.Find("protocolVersion"))
    if(pv->IsString())
     for(auto v : versions)
      if(pv->AsString() == v)
       ver = v;

   result = Value::Object();
   result.Set("protocolVersion", ver);

   Value caps = Value::Object();
   Value toolcaps = Value::Object();
   toolcaps.Set("listChanged", false);
   caps.Set("tools", toolcaps);
   result.Set("capabilities", caps);

   Value info = Value::Object();
   info.Set("name", "mednafen");
   info.Set("version", MEDNAFEN_VERSION);
   result.Set("serverInfo", info);
   result.Set("instructions", ServerInstructions);
  }
  else if(method == "ping")
   result = Value::Object();
  else if(method == "tools/list")
   result = ToolsList();
  else if(method == "tools/call")
  {
   const Value* np = params.Find("name");

   if(!np || !np->IsString())
    return RPCError(id, -32602, "tools/call needs a \"name\".");

   const Value* ap = params.Find("arguments");

   result = CallTool(np->AsString(), (ap && ap->IsObject()) ? *ap : Value::Object());
  }
  else
   return RPCError(id, -32601, "Method not found: " + method);
 }
 catch(std::exception& e)
 {
  return RPCError(id, -32603, e.what());
 }

 Value r = Value::Object();
 r.Set("jsonrpc", "2.0");
 r.Set("id", id);
 r.Set("result", result);

 return r;
}

//
// HTTP.
//
static bool SendAll(sock_t s, const std::string& data)
{
 size_t off = 0;

 while(off < data.size())
 {
#ifdef _WIN32
  const int n = send(s, data.data() + off, (int)std::min<size_t>(data.size() - off, 1 << 20), 0);
#else
  const ssize_t n = send(s, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#endif
  if(n <= 0)
   return false;

  off += n;
 }

 return true;
}

static void SendResponse(sock_t s, int code, const char* status, const std::string& ctype, const std::string& body, const std::string& extra_headers = "")
{
 std::string r = StrPrintf("HTTP/1.1 %d %s\r\n", code, status);

 if(!ctype.empty())
  r += "Content-Type: " + ctype + "\r\n";
 r += StrPrintf("Content-Length: %u\r\n", (unsigned)body.size());
 r += "Connection: close\r\n";
 r += "Cache-Control: no-store\r\n";
 r += extra_headers;
 r += "\r\n";
 r += body;

 SendAll(s, r);
}

static bool WaitReadable(sock_t s, int timeout_ms)
{
#ifdef _WIN32
 fd_set fds;
 FD_ZERO(&fds);
 FD_SET(s, &fds);
 timeval tv;
 tv.tv_sec = timeout_ms / 1000;
 tv.tv_usec = (timeout_ms % 1000) * 1000;

 return select(0, &fds, NULL, NULL, &tv) > 0;
#else
 pollfd pfd;
 pfd.fd = s;
 pfd.events = POLLIN;
 pfd.revents = 0;

 return poll(&pfd, 1, timeout_ms) > 0;
#endif
}

static bool HostIsLocal(const std::string& h_in)
{
 std::string h = ToLower(h_in);

 // Strip a port.
 if(!h.empty() && h[0] == '[')
 {
  const size_t e = h.find(']');
  h = (e == std::string::npos) ? h : h.substr(0, e + 1);
 }
 else
 {
  const size_t c = h.find(':');
  if(c != std::string::npos)
   h = h.substr(0, c);
 }

 return h == "127.0.0.1" || h == "localhost" || h == "[::1]";
}

static void ServeConnection(sock_t s)
{
 std::string req;
 size_t hdr_end = std::string::npos;
 char buf[16384];

 // Headers
 while(hdr_end == std::string::npos)
 {
  if(!ServerRun.load() || !WaitReadable(s, 10000))
   return;

  const int n = recv(s, buf, sizeof(buf), 0);

  if(n <= 0)
   return;

  req.append(buf, n);
  hdr_end = req.find("\r\n\r\n");

  if(req.size() > 65536 && hdr_end == std::string::npos)
  {
   SendResponse(s, 431, "Request Header Fields Too Large", "text/plain", "Headers too large.\n");
   return;
  }
 }

 std::string head = req.substr(0, hdr_end);
 std::string body = req.substr(hdr_end + 4);

 // Request line
 const size_t le = head.find("\r\n");
 const std::string reqline = head.substr(0, le);
 const size_t sp1 = reqline.find(' ');
 const size_t sp2 = reqline.find(' ', sp1 + 1);

 if(sp1 == std::string::npos || sp2 == std::string::npos)
 {
  SendResponse(s, 400, "Bad Request", "text/plain", "Bad request line.\n");
  return;
 }

 const std::string method = reqline.substr(0, sp1);
 std::string path = reqline.substr(sp1 + 1, sp2 - sp1 - 1);

 if(path.find('?') != std::string::npos)
  path = path.substr(0, path.find('?'));

 // Headers
 std::string host, origin;
 size_t content_length = 0;
 bool have_cl = false;
 size_t pos = (le == std::string::npos) ? head.size() : le + 2;

 while(pos < head.size())
 {
  size_t e = head.find("\r\n", pos);
  if(e == std::string::npos)
   e = head.size();

  const std::string line = head.substr(pos, e - pos);
  pos = e + 2;

  const size_t colon = line.find(':');
  if(colon == std::string::npos)
   continue;

  const std::string key = ToLower(line.substr(0, colon));
  std::string val = line.substr(colon + 1);
  while(!val.empty() && (val[0] == ' ' || val[0] == '\t'))
   val.erase(0, 1);

  if(key == "host")
   host = val;
  else if(key == "origin")
   origin = val;
  else if(key == "content-length")
  {
   content_length = strtoul(val.c_str(), nullptr, 10);
   have_cl = true;
  }
 }

 // Guard against DNS rebinding and cross-site requests from browsers.
 if(!host.empty() && !HostIsLocal(host))
 {
  SendResponse(s, 403, "Forbidden", "text/plain", "Host not allowed.\n");
  return;
 }

 if(!origin.empty() && origin != "null")
 {
  const size_t ss = origin.find("://");
  const std::string ohost = (ss == std::string::npos) ? origin : origin.substr(ss + 3);

  if(!HostIsLocal(ohost))
  {
   SendResponse(s, 403, "Forbidden", "text/plain", "Origin not allowed.\n");
   return;
  }
 }

 if(path != "/mcp" && path != "/mcp/" && path != "/")
 {
  SendResponse(s, 404, "Not Found", "text/plain", "The MCP endpoint is /mcp.\n");
  return;
 }

 if(method == "GET" || method == "DELETE")
 {
  // No server-initiated stream and no sessions.
  SendResponse(s, 405, "Method Not Allowed", "text/plain", "Use POST.\n", "Allow: POST\r\n");
  return;
 }

 if(method != "POST")
 {
  SendResponse(s, 405, "Method Not Allowed", "text/plain", "Use POST.\n", "Allow: POST\r\n");
  return;
 }

 if(!have_cl)
 {
  SendResponse(s, 411, "Length Required", "text/plain", "Content-Length required.\n");
  return;
 }

 if(content_length > (8 << 20))
 {
  SendResponse(s, 413, "Payload Too Large", "text/plain", "Request too large.\n");
  return;
 }

 while(body.size() < content_length)
 {
  if(!ServerRun.load() || !WaitReadable(s, 10000))
   return;

  const int n = recv(s, buf, sizeof(buf), 0);

  if(n <= 0)
   return;

  body.append(buf, n);
 }
 body.resize(content_length);

 Value msg;

 try
 {
  msg = Value::Parse(body);
 }
 catch(std::exception& e)
 {
  SendResponse(s, 400, "Bad Request", "application/json", RPCError(Value(), -32700, e.what()).Serialize());
  return;
 }

 if(msg.IsArray())
 {
  Value out = Value::Array();

  for(size_t i = 0; i < msg.Size(); i++)
  {
   Value r = HandleRPC(msg[i]);

   if(!r.IsNull())
    out.Push(r);
  }

  if(out.Size())
   SendResponse(s, 200, "OK", "application/json", out.Serialize());
  else
   SendResponse(s, 202, "Accepted", "", "");
 }
 else
 {
  Value r = HandleRPC(msg);

  if(r.IsNull())
   SendResponse(s, 202, "Accepted", "", "");
  else
   SendResponse(s, 200, "OK", "application/json", r.Serialize());
 }
}

static void ConnectionThread(sock_t s)
{
 try
 {
  ServeConnection(s);
 }
 catch(...)
 {
 }

#ifdef _WIN32
 shutdown(s, SD_SEND);
#else
 shutdown(s, SHUT_WR);
#endif
 CloseSock(s);
 ActiveConnections--;
}

static void ListenLoop(void)
{
 while(ServerRun.load())
 {
  if(!WaitReadable(ListenSock, 200))
   continue;

  sock_t c = accept(ListenSock, NULL, NULL);

  if(c == BAD_SOCK)
   continue;

  if(ActiveConnections.load() >= 16)
  {
   CloseSock(c);
   continue;
  }

  {
   int one = 1;
   setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));
  }

  ActiveConnections++;

  try
  {
   std::thread(ConnectionThread, c).detach();
  }
  catch(...)
  {
   ActiveConnections--;
   CloseSock(c);
  }
 }
}

}	// anonymous namespace

void MCP_MT_Init(void)
{
 if(!MDFN_GetSettingB("mcp.enable"))
  return;

 ServerPort = MDFN_GetSettingUI("mcp.port");

#ifdef _WIN32
 WSADATA wsa;

 if(WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
 {
  MDFN_Notify(MDFN_NOTICE_ERROR, _("MCP server: WSAStartup() failed."));
  return;
 }
#endif

 ListenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

 if(ListenSock == BAD_SOCK)
 {
  MDFN_Notify(MDFN_NOTICE_ERROR, _("MCP server: socket() failed."));
  return;
 }

#ifdef _WIN32
 {
  BOOL excl = TRUE;
  setsockopt(ListenSock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&excl, sizeof(excl));
 }
#else
 {
  int one = 1;
  setsockopt(ListenSock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
 }
#endif

 sockaddr_in sa;
 memset(&sa, 0, sizeof(sa));
 sa.sin_family = AF_INET;
 sa.sin_port = htons(ServerPort);
 sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);	// Local connections only.

 if(bind(ListenSock, (sockaddr*)&sa, sizeof(sa)) != 0 || listen(ListenSock, 8) != 0)
 {
  MDFN_Notify(MDFN_NOTICE_ERROR, _("MCP server: can't listen on 127.0.0.1:%u (is another program using the port?  Change mcp.port)."), ServerPort);
  CloseSock(ListenSock);
  ListenSock = BAD_SOCK;
  return;
 }

 ServerRun.store(true);
 ListenThread = std::thread(ListenLoop);

 MDFN_printf(_("MCP server listening on http://127.0.0.1:%u/mcp\n"), ServerPort);
}

void MCP_MT_Kill(void)
{
 if(!ServerRun.load())
  return;

 ServerRun.store(false);

 {
  // Wake any connection threads waiting on jobs.
  std::lock_guard<std::mutex> lock(QMutex);
  for(auto& job : Queue)
  {
   job->text = "The emulator is exiting.";
   job->is_error = true;
   job->done = true;
  }
  Queue.clear();
  QCond.notify_all();
 }

 if(ListenThread.joinable())
  ListenThread.join();

 CloseSock(ListenSock);
 ListenSock = BAD_SOCK;

 // Give connection threads a moment to finish.
 for(unsigned i = 0; i < 100 && ActiveConnections.load() > 0; i++)
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

#ifdef _WIN32
 WSACleanup();
#endif
}
