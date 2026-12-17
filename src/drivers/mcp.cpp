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

//
// load_game / close_game: carried out by the main thread (see mcp.h).  Guarded by QMutex; one at a time.
//
struct GameRequest
{
 bool active = false;	// A connection thread made it (and may be waiting for it).
 bool abandoned = false;	// The connection thread stopped waiting; whoever finishes it clears 'active'.
 std::string path;	// Empty: close the game only.
 std::string module;
 bool done = false;
 bool ok = false;
 std::string text;
};

static GameRequest GReq;
static std::atomic<bool> GReqPending(false);	// Made, but not yet taken by the main thread.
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

// Encodes 8-bit RGB pixels, row by row, as a PNG.
static std::string EncodeRGBPNG(const uint8* rgb, unsigned w, unsigned h)
{
 std::vector<uint8> raw((size_t)(w * 3 + 1) * h);
 uint8* p = &raw[0];

 for(unsigned y = 0; y < h; y++)
 {
  *p++ = 0;	// Filter: none
  memcpy(p, rgb + (size_t)y * w * 3, w * 3);
  p += w * 3;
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

 return png;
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
 std::vector<uint8> rgb((size_t)w * 3 * h);
 uint8* p = &rgb[0];

 for(unsigned oy = 0; oy < h; oy++)
 {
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

 *out_w = w;
 *out_h = h;

 return EncodeRGBPNG(&rgb[0], w, h);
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
  { "vdp2regs", 0x05F80000 },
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

static std::string SpeedLine(void)
{
 if(MCPUnthrottled)
  return "Speed: max (fast_forward; unthrottled, sound muted).\n";

 const double sp = Input_MCP_GetSpeed();

 if(sp == 1)
  return "Speed: normal.\n";

 return StrPrintf("Speed: %gx (fast_forward).\n", sp);
}

static std::string Tool_GetStatus(const JobPtr& job, const Value& args)
{
 std::string out;

 out += StrPrintf("System: %s (%s)\n", CurGame->fullname, CurGame->shortname);
 out += "Game: " + CurGame->name + "\n";
 out += StrPrintf("Frame: %llu\n", (unsigned long long)FrameCounter);
 out += SpeedLine();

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

static std::string Tool_FastForward(const JobPtr& job, const Value& args)
{
 const bool enabled = ArgBool(args, "enabled", true);
 bool max = false;
 double speed = 1;

 if(enabled)
 {
  const Value* v = args.Find("speed");

  if(!v || v->IsNull() || (v->IsString() && ToLower(v->AsString()) == "max"))
   max = true;
  else if(v->IsNumber())
  {
   speed = v->AsNumber();

   if(!(speed >= 0.25 && speed <= 15))
    throw ToolError("\"speed\" must be from 0.25 to 15, or \"max\".");
  }
  else
   throw ToolError("\"speed\" must be a number from 0.25 to 15, or \"max\".");
 }

 MCPUnthrottled = max;
 Input_MCP_SetSpeed(max ? 1 : speed);

 std::string out = SpeedLine();

 if(IsPaused())
  out += "The emulator is paused: it runs at this speed after resume, run_frames or press_buttons.\n";

 return out;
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

static std::string ArgAbsPath(const Value& args, const char* key)
{
 const std::string path = ArgStr(args, key, true);

 if(!NVFS.is_absolute_path(path))
  throw ToolError(StrPrintf("\"%s\" must be an absolute path, e.g. \"C:/work/wram.bin\".", key));

 return path;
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

//
// "path" and "return_image" for the tools that make an image (ToolDef::saves_image): RunJob checks
// them before the tool runs and writes the PNG after.
//
static std::string ImagePathArg(const Value& args)
{
 if(!HasArg(args, "path"))
 {
  if(HasArg(args, "return_image"))
   throw ToolError("\"return_image\" only applies with \"path\"; without a path the image is always returned.");

  return std::string();
 }

 return ArgAbsPath(args, "path");
}

static std::string SaveJobImage(const JobPtr& job, const std::string& path)
{
 if(job->png.empty())
  return "\nNo image was made, so nothing was saved to " + path + ".";

 FileStream fp(path, FileStream::MODE_WRITE);

 fp.write(job->png.data(), job->png.size());
 fp.close();

 const std::string out = StrPrintf("\nSaved the image as PNG to %s (%u bytes).", path.c_str(), (unsigned)job->png.size());

 if(!ArgBool(job->args, "return_image", false))
  job->png.clear();

 return out;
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
// Graphics views: tiles in memory (view_tiles), the VDP2 layers and their maps (vdp2_layers), and the VDP1 command
// table (vdp1_sprites).  Colours come from VDP2 color RAM as the VDP2 would use it.
//
static const uint64 MaxImagePixels = 4 << 20;
static const uint32 TransparentRGB = 0x283850;	// Shown for transparent pixels (a dark blue-grey no game palette is likely to give exactly).
static const uint32 GridRGB = 0x808080;

struct RGBImage
{
 unsigned w = 0, h = 0;
 std::vector<uint8> px;

 void Init(uint64 nw, uint64 nh, uint32 fill)
 {
  if(!nw || !nh)
   throw ToolError("There is nothing to draw.");

  if(nw * nh > MaxImagePixels || nw > 16384 || nh > 16384)
   throw ToolError(StrPrintf("The image would be %llux%llu pixels, more than the limit of 4 megapixels: show fewer tiles, fewer columns or a smaller scale.", (unsigned long long)nw, (unsigned long long)nh));

  w = nw;
  h = nh;
  px.resize((size_t)w * h * 3);

  for(size_t i = 0; i < (size_t)w * h; i++)
  {
   px[i * 3 + 0] = fill >> 16;
   px[i * 3 + 1] = fill >> 8;
   px[i * 3 + 2] = fill >> 0;
  }
 }

 // A source pixel drawn as a scale x scale block.
 void Block(uint64 x, uint64 y, unsigned scale, uint32 rgb)
 {
  for(unsigned dy = 0; dy < scale; dy++)
  {
   for(unsigned dx = 0; dx < scale; dx++)
   {
    const uint64 xx = x + dx, yy = y + dy;

    if(xx < w && yy < h)
    {
     uint8* p = &px[((size_t)yy * w + xx) * 3];

     p[0] = rgb >> 16;
     p[1] = rgb >> 8;
     p[2] = rgb >> 0;
    }
   }
  }
 }

 std::string PNG(void) const { return EncodeRGBPNG(&px[0], w, h); }
};

static uint32 RGB15ToRGB(uint32 v)
{
 uint32 r = (v & 0x1F) << 3, g = ((v >> 5) & 0x1F) << 3, b = ((v >> 10) & 0x1F) << 3;

 r |= r >> 5;
 g |= g >> 5;
 b |= b >> 5;

 return (r << 16) | (g << 8) | b;
}

static unsigned ArgRange(const Value& args, const char* key, unsigned def, unsigned lo, unsigned hi)
{
 const uint32 v = ArgU32(args, key, false, def);

 if(v < lo || v > hi)
  throw ToolError(StrPrintf("\"%s\" must be from %u to %u.", key, lo, hi));

 return v;
}

// An address in a space, also accepted as the CPU address of that space on the Saturn (e.g. 0x05E01000 for
// vdp2vram offset 0x1000).
static uint32 SpaceAddr(AddressSpaceType* as, uint32 a)
{
 uint32 base;

 if(SaturnCPUBase(as->name, &base) && as->size)
 {
  const uint32 m = a & 0x07FFFFFF;

  if(m >= base && (m - base) < as->size)
   return m - base;
 }

 return a;
}

//
// Saturn VDP2 state, read through the debugger's memory spaces.
//
struct SSVideoState
{
 uint16 regs[0x100];
 uint8 cram[0x1000];
 unsigned cram_mode;	// RAMCTL CRMD: 0 RGB555 x 1024, 1 RGB555 x 2048, 2 RGB888 x 1024.

 uint16 R(unsigned a) const { return regs[(a & 0x1FF) >> 1]; }

 uint32 CRAMColor(unsigned idx) const
 {
  if(cram_mode & 2)
  {
   const uint8* c = &cram[(idx & 0x3FF) << 2];

   return (c[3] << 16) | (c[2] << 8) | c[1];
  }

  idx &= (cram_mode == 1) ? 0x7FF : 0x3FF;

  return RGB15ToRGB((cram[idx * 2] << 8) | cram[idx * 2 + 1]);
 }

 // The colour of a VDP1 framebuffer value, as the VDP2 shows it (sprite type, sprite color mode, color RAM offset).
 uint32 SpriteColor(uint32 s) const
 {
  static const uint16 dc_mask[16] = { 0x7FF, 0x7FF, 0x7FF, 0x7FF, 0x3FF, 0x7FF, 0x3FF, 0x1FF, 0x7F, 0x3F, 0x3F, 0x3F, 0xFF, 0xFF, 0xFF, 0xFF };
  const unsigned spctl = R(0xE0);
  const unsigned type = spctl & 0xF;

  if((spctl & 0x20) && (s & 0x8000))
   return RGB15ToRGB(s);

  if(type & 0x8)
   s &= 0xFF;

  return CRAMColor(((((R(0xE6) >> 4) & 0x7) << 8) + (s & dc_mask[type])) & 0x7FF);
 }

 void ScreenSize(unsigned* w, unsigned* h) const
 {
  static const unsigned hres[4] = { 320, 352, 640, 704 };
  const unsigned tvmd = R(0x00);
  const unsigned vreso = (tvmd >> 4) & 0x3;

  *w = hres[tvmd & 0x3];
  *h = (vreso == 0) ? 224 : ((vreso == 1) ? 240 : 256);

  if(((tvmd >> 6) & 0x3) == 3)	// Double-density interlace
   *h *= 2;
 }
};

static void LoadSSVideo(SSVideoState* v)
{
 uint8 tmp[0x200];

 ReadSpace(FindASpace("vdp2regs"), 0, sizeof(tmp), tmp);
 for(unsigned i = 0; i < 0x100; i++)
  v->regs[i] = (tmp[i * 2] << 8) | tmp[i * 2 + 1];

 ReadSpace(FindASpace("vdp2cram"), 0, sizeof(v->cram), v->cram);
 v->cram_mode = (v->R(0x0E) >> 12) & 0x3;
}

static const char* CRAMModeName(unsigned m)
{
 static const char* names[4] = { "RGB555, 1024 colours", "RGB555, 2048 colours", "RGB888, 1024 colours", "RGB888, 1024 colours (mode 3, not valid)" };

 return names[m & 3];
}

//
// Pixel formats.
//
enum
{
 PF_1BPP = 0,
 PF_2BPP,
 PF_4BPP,
 PF_8BPP,
 PF_11BPP,	// 2048-colour palette, 16 bits a pixel (VDP2).
 PF_RGB15,	// 16 bits: MSB set, then 5 bits each of B, G, R (VDP2: MSB clear is transparent).
 PF_RGB24,	// 32 bits: MSB set, then 8 bits each of B, G, R (VDP2: MSB clear is transparent).
 PF_COUNT
};

static const struct { const char* name; unsigned bits; const char* desc; } PixFormats[PF_COUNT] =
{
 { "1bpp", 1, "1 bit a pixel" },
 { "2bpp", 2, "2 bits a pixel" },
 { "4bpp", 4, "16 colours, 4 bits a pixel" },
 { "8bpp", 8, "256 colours, 8 bits a pixel" },
 { "11bpp", 16, "2048 colours, 16 bits a pixel" },
 { "rgb15", 16, "RGB 32768 colours, 16 bits a pixel" },
 { "rgb24", 32, "RGB 16M colours, 32 bits a pixel" },
};

static unsigned ParseFormat(const std::string& s_in)
{
 const std::string s = ToLower(s_in);

 for(unsigned i = 0; i < PF_COUNT; i++)
  if(s == PixFormats[i].name)
   return i;

 if(s == "4") return PF_4BPP;
 if(s == "8") return PF_8BPP;
 if(s == "16") return PF_RGB15;

 throw ToolError("Unknown \"format\" \"" + s_in + "\".  Formats: 1bpp, 2bpp, 4bpp, 8bpp, 11bpp, rgb15, rgb24.");
}

static bool IsPaletteFormat(unsigned fmt) { return fmt <= PF_11BPP; }

// A pixel of 'bits' bits (1, 2, 4, 8, 16 or 32) at a bit offset, big-endian with the leftmost pixel in the high
// bits, as the VDP1 and VDP2 store them.  Outside the buffer reads as 0.
static uint32 GetPix(const std::vector<uint8>& buf, uint64 bitpos, unsigned bits)
{
 const uint64 byte = bitpos >> 3;

 if(bits < 8)
 {
  if(byte >= buf.size())
   return 0;

  return (buf[byte] >> (8 - bits - (bitpos & 7))) & ((1U << bits) - 1);
 }

 if(byte + (bits >> 3) > buf.size())
  return 0;

 if(bits == 8)
  return buf[byte];

 if(bits == 16)
  return (buf[byte] << 8) | buf[byte + 1];

 return MDFN_de32msb(&buf[byte]);
}

struct PixColorCtx
{
 const SSVideoState* vs = nullptr;	// nullptr: gray only.
 unsigned fmt = PF_4BPP;
 unsigned base = 0;	// Color RAM index of pixel value 0.
 bool gray = false;
 bool mark_transparent = true;
};

static uint32 PixColor(const PixColorCtx& c, uint32 p)
{
 if(c.fmt == PF_RGB15)
 {
  if(c.mark_transparent && !(p & 0x8000))
   return TransparentRGB;
  return RGB15ToRGB(p);
 }

 if(c.fmt == PF_RGB24)
 {
  if(c.mark_transparent && !(p & 0x80000000))
   return TransparentRGB;
  return ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
 }

 const uint32 mask = (c.fmt == PF_11BPP) ? 0x7FF : ((1U << PixFormats[c.fmt].bits) - 1);

 p &= mask;

 if(c.mark_transparent && !p)
  return TransparentRGB;

 if(c.gray || !c.vs)
  return (p * 255 / mask) * 0x010101;

 return c.vs->CRAMColor(c.base + p);
}

// Color RAM index of pixel value 0 for a VDP2 palette number (in units of 16 colours, as pattern name data gives it)
// and a color RAM offset, masked as the VDP2 does for 256 and 2048 colours.
static unsigned VDP2ColorBase(unsigned fmt, unsigned palno, unsigned cra_offs)
{
 const unsigned bits = PixFormats[fmt].bits;

 return ((palno << 4) & ~((1U << std::min<unsigned>(bits, 16)) - 1)) + cra_offs;
}

//
// VDP2 normal scroll screens (NBG0-NBG3).
//
struct NBGInfo
{
 unsigned n = 0;
 bool on = false;
 bool tp_off = false;	// Transparency disabled: pixel value 0 is drawn.
 bool bitmap = false;
 unsigned chcn = 0;
 unsigned fmt = PF_4BPP;
 unsigned char_size = 1;	// 1: 1x1 cell (8x8), 2: 2x2 cells (16x16).
 bool pnd_1word = false;
 bool aux = false;
 unsigned supp = 0;
 unsigned plane_size = 0;	// PLSZ: bit 0, 2 pages wide; bit 1, 2 pages high.
 uint32 page_bytes = 0;
 uint32 map_addr[4] = { 0, 0, 0, 0 };	// VRAM byte addresses of planes A-D.
 uint32 bm_addr = 0;
 unsigned bm_w = 0, bm_h = 0, bm_pal = 0;
 unsigned cra_offs = 0;
 unsigned scx = 0, scy = 0;
 unsigned zx = 0x100, zy = 0x100;	// Coordinate increments, 8.8.
 unsigned scrctl = 0;
 unsigned prio = 0;

 unsigned CellPx(void) const { return 8 * char_size; }
};

static NBGInfo GetNBGInfo(const SSVideoState& v, unsigned n)
{
 static const unsigned chcn_fmt[8] = { PF_4BPP, PF_8BPP, PF_11BPP, PF_RGB15, PF_RGB24, PF_RGB24, PF_RGB24, PF_RGB24 };
 static const unsigned scx_reg[4] = { 0x70, 0x80, 0x90, 0x94 };
 static const unsigned scy_reg[4] = { 0x74, 0x84, 0x92, 0x96 };
 NBGInfo li;
 const unsigned bgon = v.R(0x20);

 li.n = n;
 li.on = (bgon >> n) & 1;
 li.tp_off = (bgon >> (8 + n)) & 1;

 if(n < 2)
 {
  const unsigned c = (v.R(0x28) >> (n * 8)) & 0xFF;
  const unsigned bmsz = (c >> 2) & 0x3;

  li.char_size = (c & 1) ? 2 : 1;
  li.bitmap = (c >> 1) & 1;
  li.bm_w = (bmsz & 2) ? 1024 : 512;
  li.bm_h = (bmsz & 1) ? 512 : 256;
  li.bm_pal = (v.R(0x2C) >> (n * 8)) & 0x7;
  li.chcn = (c >> 4) & (n ? 0x3 : 0x7);
  li.zx = ((v.R(0x78 + n * 0x10) & 0x7) << 8) | (v.R(0x7A + n * 0x10) >> 8);
  li.zy = ((v.R(0x7C + n * 0x10) & 0x7) << 8) | (v.R(0x7E + n * 0x10) >> 8);
  li.scrctl = (v.R(0x9A) >> (n * 8)) & 0x3F;
 }
 else
 {
  const unsigned c = (v.R(0x2A) >> ((n & 1) * 4)) & 0xF;

  li.char_size = (c & 1) ? 2 : 1;
  li.chcn = (c >> 1) & 1;
 }

 li.fmt = chcn_fmt[li.chcn];

 const unsigned pncn = v.R(0x30 + n * 2);

 li.pnd_1word = (pncn >> 15) & 1;
 li.aux = (pncn >> 14) & 1;
 li.supp = pncn & 0x3FF;
 li.plane_size = (v.R(0x3A) >> (n * 2)) & 0x3;

 const unsigned map_offset = (v.R(0x3C) >> (n * 4)) & 0x7;
 const unsigned psshift = 13 - li.pnd_1word - ((li.char_size == 2) << 1);	// Page size in 16-bit words, log2.
 const unsigned ab = v.R(0x40 + n * 4), cd = v.R(0x42 + n * 4);
 const unsigned mr[4] = { ab & 0x3F, (ab >> 8) & 0x3F, cd & 0x3F, (cd >> 8) & 0x3F };

 li.page_bytes = 2U << psshift;
 for(unsigned i = 0; i < 4; i++)
  li.map_addr[i] = ((((map_offset << 6) + (mr[i] & ~li.plane_size)) << psshift) << 1) & 0x7FFFF;

 li.bm_addr = (map_offset << 17) & 0x7FFFF;
 li.cra_offs = ((v.R(0xE4) >> (n * 4)) & 0x7) << 8;
 li.scx = v.R(scx_reg[n]) & 0x7FF;
 li.scy = v.R(scy_reg[n]) & 0x7FF;
 li.prio = (v.R((n < 2) ? 0xF8 : 0xFA) >> ((n & 1) * 8)) & 0x7;

 return li;
}

struct PNEntry
{
 uint32 raw = 0;
 unsigned charno = 0;	// In 0x20-byte units of VRAM.
 unsigned palno = 0;	// In units of 16 colours.
 bool hflip = false, vflip = false;
};

static uint16 BE16(const std::vector<uint8>& b, uint32 a)
{
 return (b[a & 0x7FFFF] << 8) | b[(a + 1) & 0x7FFFF];
}

// VRAM byte address of the pattern name of character (cx, cy) of the map, in characters (8 or 16 pixels).
static uint32 PNAddr(const NBGInfo& li, uint32 cx, uint32 cy)
{
 const unsigned cs = (li.char_size == 2);
 const uint32 ix = cx << (3 + cs), iy = cy << (3 + cs);
 const unsigned ps = li.plane_size;
 const unsigned mapidx = ((ix >> (9 + (ps & 1))) & 1) | ((iy >> (9 + ((ps >> 1) & 1) - 1)) & 2);
 const unsigned planeidx = ((ix >> 9) & ps & 1) | ((iy >> 8) & ps & 2);
 const uint32 pageoffs = ((((ix >> 3) & 0x3F) >> cs) + ((((iy >> 3) & 0x3F) >> cs) << (6 - cs))) << (1 - li.pnd_1word);

 return (li.map_addr[mapidx] + planeidx * li.page_bytes + pageoffs * 2) & 0x7FFFF;
}

static PNEntry DecodePN(const NBGInfo& li, const std::vector<uint8>& vram, uint32 addr)
{
 PNEntry e;
 const bool cs2 = (li.char_size == 2);

 if(!li.pnd_1word)
 {
  const uint16 a = BE16(vram, addr), b = BE16(vram, addr + 2);

  e.raw = (a << 16) | b;
  e.palno = a & 0x7F;
  e.vflip = (a >> 15) & 1;
  e.hflip = (a >> 14) & 1;
  e.charno = b & 0x7FFF;
 }
 else
 {
  const uint16 t = BE16(vram, addr);
  const unsigned supp = li.supp;

  e.raw = t;

  if(PixFormats[li.fmt].bits >= 8)
   e.palno = ((t >> 12) & 0x7) << 4;
  else
   e.palno = ((t >> 12) & 0xF) | (((supp >> 5) & 0x7) << 4);

  if(!li.aux)
  {
   e.vflip = (t >> 11) & 1;
   e.hflip = (t >> 10) & 1;
   e.charno = cs2 ? (((t & 0x3FF) << 2) + ((supp & 0x1C) << 10) + (supp & 0x3)) : ((t & 0x3FF) + ((supp & 0x1F) << 10));
  }
  else
   e.charno = cs2 ? (((t & 0xFFF) << 2) + ((supp & 0x10) << 10) + (supp & 0x3)) : ((t & 0xFFF) + ((supp & 0x1C) << 10));

  e.charno &= 0x7FFF;
 }

 return e;
}

// Pixel (x, y) of a character in VDP2 cell layout: 8x8 cells, and a 2x2-cell character's cells in the order upper
// left, upper right, lower left, lower right.
static uint64 CellPixBit(uint64 char_bitpos, unsigned bits, unsigned char_size, unsigned x, unsigned y)
{
 const unsigned cell = (x >> 3) + (y >> 3) * char_size;

 return char_bitpos + (uint64)cell * 64 * bits + (y & 7) * 8 * bits + (x & 7) * bits;
}

static std::string NBGName(unsigned n)
{
 return StrPrintf("NBG%u", n);
}

static std::string DescribeNBG(const NBGInfo& li)
{
 std::string s = NBGName(li.n) + ": " + (li.on ? StrPrintf("on (priority %u)", li.prio) : std::string("off"));

 s += StrPrintf(", %s mode, %s", li.bitmap ? "bitmap" : "cell", PixFormats[li.fmt].desc);

 if(li.n == 0 && li.chcn > 4)
  s += StrPrintf(" (colour count %u, not valid)", li.chcn);

 if(li.bitmap)
 {
  s += StrPrintf(", %ux%u bitmap at VRAM 0x%05X, bitmap palette %u", li.bm_w, li.bm_h, li.bm_addr, li.bm_pal);
 }
 else
 {
  s += StrPrintf(", %s characters", (li.char_size == 2) ? "2x2-cell (16x16)" : "1x1-cell (8x8)");

  if(!li.pnd_1word)
   s += ", 2-word pattern names (15-bit character numbers, palette, flip)";
  else
   s += StrPrintf(", 1-word pattern names (supplement 0x%03X, %s)", li.supp, li.aux ? "12-bit character numbers, no flip bits" : "10-bit character numbers with flip bits");

  static const char* plsz[4] = { "1x1", "2x1", "1x2 (not valid)", "2x2" };

  s += StrPrintf(", planes of %s pages of 0x%X bytes, planes A-D at VRAM 0x%05X, 0x%05X, 0x%05X, 0x%05X", plsz[li.plane_size], li.page_bytes, li.map_addr[0], li.map_addr[1], li.map_addr[2], li.map_addr[3]);
 }

 s += StrPrintf(", scroll (%u,%u)", li.scx, li.scy);

 if(li.zx != 0x100 || li.zy != 0x100)
  s += StrPrintf(", zoom (coordinate step) %.3f x %.3f", li.zx / 256.0, li.zy / 256.0);

 if(li.scrctl & 0xF)
 {
  s += ",";
  if(li.scrctl & 0x1) s += " vertical cell scroll";
  if(li.scrctl & 0x2) s += " line scroll X";
  if(li.scrctl & 0x4) s += " line scroll Y";
  if(li.scrctl & 0x8) s += " line zoom";
  s += " on";
 }

 s += StrPrintf(", colour RAM offset 0x%03X", li.cra_offs);

 if(li.tp_off)
  s += ", transparency off (pixel value 0 is drawn)";

 return s + ".";
}

// The most common palette in a map window among entries other than the most common one (likely the blank
// character); used as the default palette when viewing a layer's characters.
static unsigned CommonPalette(const NBGInfo& li, const std::vector<uint8>& vram, unsigned cx0, unsigned cy0, unsigned cols, unsigned rows)
{
 std::map<uint32, unsigned> raw_count;
 std::map<unsigned, unsigned> pal_count;
 std::vector<PNEntry> ents;

 for(unsigned r = 0; r < rows; r++)
  for(unsigned c = 0; c < cols; c++)
  {
   ents.push_back(DecodePN(li, vram, PNAddr(li, cx0 + c, cy0 + r)));
   raw_count[ents.back().raw]++;
  }

 uint32 blank = 0;
 unsigned best = 0;

 for(auto const& rc : raw_count)
  if(rc.second > best)
  {
   best = rc.second;
   blank = rc.first;
  }

 for(auto const& e : ents)
  if(e.raw != blank || raw_count.size() == 1)
   pal_count[e.palno]++;

 unsigned pal = 0;

 best = 0;
 for(auto const& pc : pal_count)
  if(pc.second > best)
  {
   best = pc.second;
   pal = pc.first;
  }

 return pal;
}

static unsigned ParseLayer(const std::string& s_in)
{
 const std::string s = ToLower(s_in);

 if(s.size() == 4 && s.compare(0, 3, "nbg") == 0 && s[3] >= '0' && s[3] <= '3')
  return s[3] - '0';

 throw ToolError("\"layer\" must be nbg0, nbg1, nbg2 or nbg3.");
}

static bool ArgColorsGray(const Value& args, bool def_gray, const SSVideoState* vs)
{
 const std::string c = ToLower(ArgStr(args, "colors", false, def_gray ? "gray" : "cram"));

 if(c == "gray" || c == "grey")
  return true;

 if(c != "cram")
  throw ToolError("\"colors\" must be cram or gray.");

 if(!vs)
  throw ToolError("Colour RAM colours are only available on the Saturn; use colors=gray.");

 return false;
}

static std::string Tool_ViewTiles(const JobPtr& job, const Value& args)
{
 const bool saturn = IsSaturn();
 SSVideoState vs;

 if(saturn)
  LoadSSVideo(&vs);

 AddressSpaceType* as = FindASpace(ArgStr(args, "space", false, saturn ? "vdp2vram" : ""));
 const bool vdp2vram = (as->name == "vdp2vram");
 unsigned fmt = PF_4BPP;
 unsigned char_size = 1;
 unsigned cra_offs = 0;
 unsigned palette = 0;
 std::string layer_note;

 if(HasArg(args, "layer"))
 {
  if(!saturn || !vdp2vram)
   throw ToolError("\"layer\" is for the Saturn's VDP2 VRAM (space vdp2vram).");

  const NBGInfo li = GetNBGInfo(vs, ParseLayer(ArgStr(args, "layer", true)));

  if(li.bitmap)
   throw ToolError(NBGName(li.n) + " is in bitmap mode; use vdp2_layers with image=true to see it.");

  fmt = li.fmt;
  char_size = li.char_size;
  cra_offs = li.cra_offs;

  if(!HasArg(args, "palette"))
  {
   std::vector<uint8> vram(0x80000);
   unsigned sw, sh;

   ReadSpace(as, 0, vram.size(), &vram[0]);
   vs.ScreenSize(&sw, &sh);
   palette = CommonPalette(li, vram, li.scx / li.CellPx(), li.scy / li.CellPx(), sw / li.CellPx() + 1, sh / li.CellPx() + 1);
  }

  if(!IsPaletteFormat(fmt))
   layer_note = StrPrintf("Format and character size from %s's settings.  ", NBGName(li.n).c_str());
  else
   layer_note = StrPrintf("Format, character size, colour RAM offset%s from %s's settings.  ", HasArg(args, "palette") ? "" : " and palette (the most common one on screen)", NBGName(li.n).c_str());
 }

 if(HasArg(args, "format"))
  fmt = ParseFormat(ArgStr(args, "format", true));

 const unsigned bits = PixFormats[fmt].bits;
 const std::string layout = ToLower(ArgStr(args, "layout", false, vdp2vram ? "cell" : "linear"));
 const bool cell = (layout == "cell");

 if(!cell && layout != "linear")
  throw ToolError("\"layout\" must be cell or linear.");

 char_size = ArgRange(args, "char_size", char_size, 1, 2);
 palette = ArgRange(args, "palette", palette, 0, 127);
 cra_offs = ArgRange(args, "color_offset", cra_offs, 0, 0x7FF);

 unsigned tw, th;
 uint32 row_bytes = 0;

 if(cell)
 {
  if(HasArg(args, "tile_width") || HasArg(args, "tile_height") || HasArg(args, "row_bytes"))
   throw ToolError("tile_width, tile_height and row_bytes are for layout=linear; cell layout uses char_size.");

  tw = th = 8 * char_size;
 }
 else
 {
  if(HasArg(args, "char_size"))
   throw ToolError("char_size is for layout=cell; linear layout uses tile_width and tile_height.");

  tw = ArgRange(args, "tile_width", 16, 1, 512);
  th = ArgRange(args, "tile_height", tw, 1, 512);
  row_bytes = ArgRange(args, "row_bytes", (tw * bits + 7) / 8, 1, 0x10000);
 }

 const uint32 natural_bytes = cell ? (64 * bits / 8) * char_size * char_size : row_bytes * th;
 const uint32 tile_bytes = ArgRange(args, "stride", natural_bytes, 1, 0x100000);
 const unsigned columns = ArgRange(args, "columns", (tw <= 8) ? 32 : 16, 1, 256);
 const unsigned scale = ArgRange(args, "scale", (tw <= 32) ? 2 : 1, 1, 8);
 const bool grid = ArgBool(args, "grid", true);
 const uint32 addr = SpaceAddr(as, ArgU32(args, "address", false, 0));
 uint32 count = ArgRange(args, "count", columns * 16, 1, 65536);
 bool truncated = false;

 if(as->size)
 {
  if(addr >= as->size)
   throw ToolError(StrPrintf("Address 0x%X is outside \"%s\", which is 0x%llX bytes.", addr, as->name.c_str(), (unsigned long long)as->size));

  const uint64 avail = std::max<uint64>(1, (as->size - addr + tile_bytes - 1) / tile_bytes);

  if(count > avail)
  {
   count = avail;
   truncated = HasArg(args, "count");
  }
 }

 const uint64 data_len = (uint64)(count - 1) * tile_bytes + natural_bytes;

 if(data_len > (16 << 20))
  throw ToolError("That would read more than 16 MiB: show fewer tiles.");

 std::vector<uint8> data(data_len, 0);

 if(as->size)
  ReadSpace(as, addr, (uint32)std::min<uint64>(data_len, as->size - addr), &data[0]);
 else
  ReadSpace(as, addr, (uint32)data_len, &data[0]);

 PixColorCtx cc;

 cc.vs = saturn ? &vs : nullptr;
 cc.fmt = fmt;
 cc.base = VDP2ColorBase(fmt, palette, cra_offs);
 cc.gray = ArgColorsGray(args, fmt <= PF_2BPP || !saturn, cc.vs);
 cc.mark_transparent = ArgBool(args, "mark_transparent", true);

 const unsigned g = grid ? 1 : 0;
 const unsigned cols = std::min<uint32>(columns, count);
 const unsigned rows = (count + columns - 1) / columns;
 RGBImage img;

 img.Init((uint64)cols * (tw * scale + g) + g, (uint64)rows * (th * scale + g) + g, grid ? GridRGB : 0);

 for(uint32 t = 0; t < count; t++)
 {
  const uint64 ox = g + (uint64)(t % columns) * (tw * scale + g);
  const uint64 oy = g + (uint64)(t / columns) * (th * scale + g);
  const uint64 tbit = (uint64)t * tile_bytes * 8;

  for(unsigned y = 0; y < th; y++)
   for(unsigned x = 0; x < tw; x++)
   {
    const uint64 bp = cell ? CellPixBit(tbit, bits, char_size, x, y) : (tbit + (uint64)y * row_bytes * 8 + (uint64)x * bits);

    img.Block(ox + x * scale, oy + y * scale, scale, PixColor(cc, GetPix(data, bp, bits)));
   }
 }

 job->png = img.PNG();

 uint32 base;
 std::string out = layer_note;

 out += StrPrintf("%u tile(s) of %ux%u pixels, %s, %s layout%s, from %s 0x%X", count, tw, th, PixFormats[fmt].name, cell ? "VDP2 cell" : "linear", (cell && char_size == 2) ? " (2x2 cells: upper left, upper right, lower left, lower right)" : "", as->name.c_str(), addr);

 if(SaturnCPUBase(as->name, &base))
  out += StrPrintf(" (CPU 0x%08X)", base + addr);

 out += StrPrintf(".  Tile n starts at 0x%X + n*0x%X.  In the %ux%u image, tile n is at column n %% %u, row n / %u, from the top left%s.", addr, tile_bytes, img.w, img.h, columns, columns, grid ? ", with 1-pixel grey lines between tiles" : "");

 if(scale > 1)
  out += StrPrintf("  Each pixel is drawn %ux%u.", scale, scale);

 if(truncated)
  out += "  The count was cut short at the end of the space.";

 if(vdp2vram && cell)
  out += StrPrintf("\nVDP2 character number of tile n, as pattern name data gives it (VRAM address / 0x20): 0x%X + n*%u.", addr / 0x20, tile_bytes / 0x20);

 if(cc.gray)
  out += "\nColours: grey levels by pixel value.";
 else if(IsPaletteFormat(fmt))
  out += StrPrintf("\nColours: colour RAM from index 0x%03X (palette %u x 16 + colour offset 0x%03X%s); colour RAM mode %u (%s).", cc.base, palette, cra_offs, (bits >= 8) ? ", masked to the colour count" : "", vs.cram_mode, CRAMModeName(vs.cram_mode));

 if(cc.mark_transparent)
  out += StrPrintf("  Pixels of %s (transparent on the VDP2) are shown in dark blue-grey (#%06X).", IsPaletteFormat(fmt) ? "value 0" : "MSB clear", TransparentRGB);

 return out;
}

// Per screen row of a layer: X start and step and Y (24.8 fixed point), with scroll, zoom and (NBG0, NBG1) the line
// scroll table applied as Mednafen's VDP2 renderer does.  In double-density interlace, row = 2 * line + field.
struct LineCoord
{
 uint32 x, xinc, y;
};

// NBG0/NBG1 vertical cell scroll: the Y offset (24.8) added in each 8-pixel column of the screen, from the table at
// VCSTA.  The table is read in the VRAM access slots the cycle pattern registers give to it, as in Mednafen's
// FetchVCScroll() (without its one-column delays).  Empty when the layer doesn't use it.
static std::vector<uint32> NBGVCScroll(const SSVideoState& v, const std::vector<uint8>& vram, const NBGInfo& li, unsigned sw)
{
 std::vector<uint32> ret;
 const unsigned bgon = v.R(0x20), mzctl = v.R(0x22);
 bool vcon[2];

 for(unsigned m = 0; m < 2; m++)
  vcon[m] = ((v.R(0x9A) >> (m * 8)) & 1) && ((bgon >> m) & 1) && !((mzctl >> m) & 1);

 if(li.n >= 2 || !vcon[li.n])
  return ret;

 const unsigned vram_mode = (v.R(0x0E) >> 8) & 0x3;
 const unsigned max_cyc = (v.R(0x00) & 0x6) ? 4 : 8;
 auto code = [&](unsigned bank, unsigned cyc) -> unsigned
 {
  const unsigned esb = bank & (2 | ((vram_mode >> (bank >> 1)) & 1));
  const unsigned w = v.R(0x10 + esb * 4 + ((cyc >> 2) << 1));

  return (w >> (12 - ((cyc & 3) << 2))) & 0xF;
 };
 unsigned slots = 0;
 int pos = -1;

 for(unsigned cyc = 0; cyc < max_cyc; cyc++)
 {
  bool inc = false, mine = false;

  for(unsigned bank = 0; bank < 4; bank++)
  {
   const unsigned c = code(bank, cyc);

   inc |= (vcon[0] && c == 0xC) || (vcon[1] && c == 0xD);
   mine |= (c == 0xC + li.n);
  }

  if(mine && pos < 0)
   pos = slots;

  slots += inc;
 }

 if(pos < 0)
  return ret;

 const uint32 base = ((v.R(0x9C) & 0x7) << 16) | (v.R(0x9E) & 0xFFFE);	// Words.

 for(unsigned tile = 0; tile < (sw >> 3) + 2; tile++)
 {
  const uint32 wa = base + (tile * slots + pos) * 2;

  ret.push_back((BE16(vram, (wa & 0x3FFFF) << 1) << 8) | (BE16(vram, ((wa + 1) & 0x3FFFF) << 1) >> 8));
 }

 return ret;
}

static std::vector<LineCoord> NBGLineCoords(const SSVideoState& v, const std::vector<uint8>& vram, const NBGInfo& li, unsigned rows)
{
 const bool dbl = (((v.R(0x00) >> 6) & 0x3) == 3);
 const unsigned n = li.n;
 std::vector<LineCoord> lc(rows);

 if(n >= 2)
 {
  for(unsigned r = 0; r < rows; r++)
  {
   lc[r].x = li.scx << 8;
   lc[r].xinc = 0x100;
   lc[r].y = (li.scy + r) << 8;
  }

  return lc;
 }

 const uint32 scroll_x = (li.scx << 8) | (v.R(0x72 + n * 0x10) >> 8);
 const uint32 scroll_y = (li.scy << 8) | (v.R(0x76 + n * 0x10) >> 8);
 const unsigned sc = li.scrctl;
 const unsigned lss = (sc >> 4) & 0x3;
 const unsigned nent = ((bool)(sc & 0x2) + (bool)(sc & 0x4) + (bool)(sc & 0x8)) << 1;	// Words a line.
 const uint32 lsa_base = (((v.R(0xA0 + n * 4) & 0x7) << 16) | (v.R(0xA2 + n * 4) & 0xFFFE));	// Words.
 auto word = [&](uint32 wa) -> uint32 { return BE16(vram, (wa & 0x3FFFF) << 1); };

 for(unsigned field = 0; field < (dbl ? 2U : 1U); field++)
 {
  uint32 lsa = lsa_base + ((dbl && field && !lss) ? nent : 0);
  uint32 accum = (dbl && field) ? li.zy : 0;
  uint32 xs = scroll_x, ys = scroll_y, xinc = li.zx;

  for(unsigned line = 0; ; line++)
  {
   const unsigned row = dbl ? (line * 2 + field) : line;

   if(row >= rows)
    break;

   if(((line << dbl) & ((1U << lss) - 1)) == 0)
   {
    if(sc & 0x2)
    {
     xs = (((word(lsa) & 0x7FF) << 8) | (word(lsa + 1) >> 8)) + scroll_x;
     lsa += 2;
    }

    if(sc & 0x4)
    {
     accum = 0;
     ys = (((word(lsa) & 0x7FF) << 8) | (word(lsa + 1) >> 8)) + scroll_y;
     lsa += 2;
    }

    if(sc & 0x8)
    {
     xinc = ((word(lsa) & 0x7) << 8) | (word(lsa + 1) >> 8);
     lsa += 2;
    }

    if(dbl && !lss)
     lsa += nent;
   }

   lc[row].x = xs;
   lc[row].xinc = xinc;
   lc[row].y = ys + accum;
   accum += li.zy << dbl;
  }
 }

 return lc;
}

// Colour of layer pixel (ix, iy), as the VDP2 fetches it (the map wraps; bitmaps wrap at their edges).
static uint32 NBGPixel(const NBGInfo& li, const std::vector<uint8>& vram, PixColorCtx& cc, uint32 ix, uint32 iy)
{
 const unsigned bits = PixFormats[li.fmt].bits;

 if(li.bitmap)
 {
  const uint32 bx = ix & (li.bm_w - 1), by = iy & (li.bm_h - 1);
  const uint64 bp = ((uint64)((li.bm_addr + (((uint64)by * li.bm_w + bx) * bits >> 3)) & 0x7FFFF) << 3) + ((bx * bits) & 7);

  cc.base = VDP2ColorBase(li.fmt, li.bm_pal << 4, li.cra_offs);

  return PixColor(cc, GetPix(vram, bp, bits));
 }

 const unsigned cpx = li.CellPx();
 const unsigned cs = (li.char_size == 2);
 const PNEntry e = DecodePN(li, vram, PNAddr(li, ix >> (3 + cs), iy >> (3 + cs)));
 const unsigned x = ix & (cpx - 1), y = iy & (cpx - 1);
 const unsigned sx = e.hflip ? (cpx - 1 - x) : x;
 const unsigned sy = e.vflip ? (cpx - 1 - y) : y;
 const uint64 bp = CellPixBit((uint64)(e.charno * 0x20) * 8, bits, li.char_size, sx, sy) & ((uint64)0x80000 * 8 - 1);

 cc.base = VDP2ColorBase(li.fmt, e.palno, li.cra_offs);

 return PixColor(cc, GetPix(vram, bp, bits));
}

// The layer as it is on screen: sw x sh pixels.
static void DrawNBGScreen(RGBImage* img, const SSVideoState& v, const std::vector<uint8>& vram, const NBGInfo& li, PixColorCtx& cc, unsigned sw, unsigned sh, unsigned scale)
{
 const std::vector<LineCoord> lc = NBGLineCoords(v, vram, li, sh);
 const std::vector<uint32> vcs = NBGVCScroll(v, vram, li, sw);

 img->Init((uint64)sw * scale, (uint64)sh * scale, 0);

 for(unsigned y = 0; y < sh; y++)
 {
  uint32 xc = lc[y].x;
  uint32 iy = lc[y].y >> 8;
  uint32 prev_cell = ~0U;

  for(unsigned x = 0; x < sw; x++, xc += lc[y].xinc)
  {
   // As the VDP2: the Y of a column of 8 layer pixels is taken when the X coordinate enters it.
   if(!vcs.empty() && ((xc >> 11) != prev_cell))
   {
    prev_cell = xc >> 11;
    iy = (lc[y].y + vcs[std::min<size_t>((x + 7) >> 3, vcs.size() - 1)]) >> 8;
   }

   img->Block((uint64)x * scale, (uint64)y * scale, scale, NBGPixel(li, vram, cc, xc >> 8, iy));
  }
 }
}

static const char* ScreenImageNote(const NBGInfo& li)
{
 return "with scroll, zoom, line scroll and vertical cell scroll applied, but not windows, mosaic or colour calculation";
}

static std::string Tool_VDP2Layers(const JobPtr& job, const Value& args)
{
 if(!IsSaturn())
  throw ToolError("vdp2_layers is for the Saturn.");

 SSVideoState vs;
 unsigned sw, sh;

 LoadSSVideo(&vs);
 vs.ScreenSize(&sw, &sh);

 const unsigned tvmd = vs.R(0x00);
 const unsigned bgon = vs.R(0x20);
 const unsigned spctl = vs.R(0xE0);
 std::string out;

 out += StrPrintf("Screen %ux%u, display %s (TVMD 0x%04X).  Colour RAM mode %u (%s); RAMCTL 0x%04X.\n", sw, sh, (tvmd & 0x8000) ? "on" : "off", tvmd, vs.cram_mode, CRAMModeName(vs.cram_mode), vs.R(0x0E));

 if(!HasArg(args, "layer"))
 {
  for(unsigned n = 0; n < 4; n++)
   out += DescribeNBG(GetNBGInfo(vs, n)) + "\n";

  {
   const unsigned c = vs.R(0x2A) >> 8;
   static const char* rcol[8] = { "16 colours", "256 colours", "2048 colours", "RGB 32768 colours", "RGB 16M colours", "?", "?", "?" };

   out += StrPrintf("RBG0: %s, %s mode, %s (rotation layer; its map isn't decoded here).\n", (bgon & 0x10) ? StrPrintf("on (priority %u)", vs.R(0xFC) & 0x7).c_str() : "off", (c & 0x2) ? "bitmap" : "cell", rcol[(c >> 4) & 0x7]);
  }

  out += StrPrintf("Sprites (VDP1): sprite type %u, %s, colour RAM offset 0x%03X; priorities PRISA-PRISD 0x%04X 0x%04X 0x%04X 0x%04X.\n", spctl & 0xF, (spctl & 0x20) ? "palette and RGB data" : "palette data only", ((vs.R(0xE6) >> 4) & 0x7) << 8, vs.R(0xF0), vs.R(0xF2), vs.R(0xF4), vs.R(0xF6));
  out += "Give layer (nbg0-nbg3) for a layer's map as character numbers and an image of it.  These are the register values last written, which may change during a frame.";

  return out;
 }

 const NBGInfo li = GetNBGInfo(vs, ParseLayer(ArgStr(args, "layer", true)));
 AddressSpaceType* as = FindASpace("vdp2vram");
 std::vector<uint8> vram(0x80000);

 ReadSpace(as, 0, vram.size(), &vram[0]);
 out += DescribeNBG(li) + "\n";

 const bool want_grid = ArgBool(args, "grid", true);
 const bool want_image = ArgBool(args, "image", true);
 const bool raw = ArgBool(args, "raw", false);
 const unsigned scale = ArgRange(args, "scale", 1, 1, 8);
 PixColorCtx cc;

 cc.vs = &vs;
 cc.fmt = li.fmt;
 cc.gray = ArgColorsGray(args, false, &vs);
 cc.mark_transparent = ArgBool(args, "mark_transparent", !li.tp_off);

 if(li.bitmap)
 {
  if(!want_image)
   return out + "Bitmap mode: there is no map.";

  RGBImage img;

  if(!HasArg(args, "x") && !HasArg(args, "y") && !HasArg(args, "width") && !HasArg(args, "height"))
  {
   DrawNBGScreen(&img, vs, vram, li, cc, sw, sh, scale);
   job->png = img.PNG();

   return out + StrPrintf("Image: the layer as on the %ux%u screen, %s%s.  Give x, y, width and height for the bitmap itself.", sw, sh, ScreenImageNote(li), (scale > 1) ? StrPrintf(", each pixel drawn %ux%u", scale, scale).c_str() : "");
  }

  const unsigned x0 = ArgU32(args, "x", false, 0);
  const unsigned y0 = ArgU32(args, "y", false, 0);
  const unsigned w = ArgRange(args, "width", sw, 1, 1024);
  const unsigned h = ArgRange(args, "height", sh, 1, 1024);

  img.Init((uint64)w * scale, (uint64)h * scale, 0);

  for(unsigned y = 0; y < h; y++)
   for(unsigned x = 0; x < w; x++)
    img.Block((uint64)x * scale, (uint64)y * scale, scale, NBGPixel(li, vram, cc, x0 + x, y0 + y));

  job->png = img.PNG();

  return out + StrPrintf("Image: bitmap pixels (%u,%u)-(%u,%u), wrapping at the bitmap's edges%s.", x0, y0, x0 + w - 1, y0 + h - 1, (scale > 1) ? StrPrintf(", each drawn %ux%u", scale, scale).c_str() : "");
 }

 const unsigned cpx = li.CellPx();
 const unsigned cx0 = HasArg(args, "x") ? ArgU32(args, "x", true) : li.scx / cpx;
 const unsigned cy0 = HasArg(args, "y") ? ArgU32(args, "y", true) : li.scy / cpx;
 const unsigned cols = ArgRange(args, "columns", ((li.scx % cpx) + sw + cpx - 1) / cpx, 1, 128);
 const unsigned rows = ArgRange(args, "rows", ((li.scy % cpx) + sh + cpx - 1) / cpx, 1, 128);
 std::vector<PNEntry> ents;
 std::map<uint32, unsigned> raw_count;
 std::map<unsigned, unsigned> pal_count;
 unsigned flips = 0;

 for(unsigned r = 0; r < rows; r++)
  for(unsigned c = 0; c < cols; c++)
  {
   ents.push_back(DecodePN(li, vram, PNAddr(li, cx0 + c, cy0 + r)));
   raw_count[ents.back().raw]++;
   pal_count[ents.back().palno]++;
   flips += ents.back().hflip || ents.back().vflip;
  }

 uint32 blank = 0;
 unsigned best = 0;

 for(auto const& rc : raw_count)
  if(rc.second > best)
  {
   best = rc.second;
   blank = rc.first;
  }

 const PNEntry* blank_e = nullptr;

 for(auto const& e : ents)
  if(e.raw == blank)
  {
   blank_e = &e;
   break;
  }

 out += StrPrintf("Window: characters (%u,%u) to (%u,%u) of the map, %ux%u pixels each%s; the first pattern name is at VRAM 0x%05X.\n", cx0, cy0, cx0 + cols - 1, cy0 + rows - 1, cpx, cpx, (HasArg(args, "x") || HasArg(args, "y")) ? "" : ", the area on screen at the layer's scroll", PNAddr(li, cx0, cy0));

 if(want_grid)
 {
  unsigned maxv = 0;

  for(auto const& e : ents)
   maxv = std::max<unsigned>(maxv, raw ? e.raw : e.charno);

  unsigned wd = 3;

  while(wd < 8 && (maxv >> (wd * 4)))
   wd++;

  if(raw)
   out += StrPrintf("Map as raw pattern name data (hex); \".\" is the most common value, 0x%X (%u of %u entries), likely blank.\n", blank, best, cols * rows);
  else
   out += StrPrintf("Map as character numbers (hex; VRAM address = number x 0x20); \".\" is the most common entry (character 0x%X, palette %u, %u of %u entries), likely blank.\n", blank_e ? blank_e->charno : 0, blank_e ? blank_e->palno : 0, best, cols * rows);

  out += StrPrintf("%*s", 5, "");
  for(unsigned c = 0; c < cols; c++)
   out += StrPrintf("%*u ", wd, (cx0 + c) % 1000);
  out += "\n";

  for(unsigned r = 0; r < rows; r++)
  {
   unsigned blank_rows = 0;

   while(r + blank_rows < rows && std::all_of(ents.begin() + (r + blank_rows) * cols, ents.begin() + (r + blank_rows + 1) * cols, [&](const PNEntry& e) { return e.raw == blank; }))
    blank_rows++;

   if(blank_rows >= 2)
   {
    out += StrPrintf("%3u-%u: all \".\"\n", cy0 + r, cy0 + r + blank_rows - 1);
    r += blank_rows - 1;
    continue;
   }

   out += StrPrintf("%3u: ", (cy0 + r) % 1000);

   for(unsigned c = 0; c < cols; c++)
   {
    const PNEntry& e = ents[r * cols + c];

    if(e.raw == blank)
     out += StrPrintf("%*s ", wd, ".");
    else
     out += StrPrintf("%0*X ", wd, raw ? e.raw : e.charno);
   }

   while(!out.empty() && out.back() == ' ')
    out.pop_back();
   out += "\n";
  }

  out += "Palettes used (palette: entries):";
  for(auto const& pc : pal_count)
   out += StrPrintf(" %u: %u", pc.first, pc.second);
  out += StrPrintf(".  %u entries are flipped.\n", flips);
 }

 const bool map_window = HasArg(args, "x") || HasArg(args, "y") || HasArg(args, "columns") || HasArg(args, "rows");

 if(want_image && !map_window)
 {
  RGBImage img;

  DrawNBGScreen(&img, vs, vram, li, cc, sw, sh, scale);
  job->png = img.PNG();

  out += StrPrintf("Image: the layer alone as on the %ux%u screen, %s%s.", sw, sh, ScreenImageNote(li), cc.mark_transparent ? StrPrintf("; transparent pixels in dark blue-grey (#%06X)", TransparentRGB).c_str() : "");
 }
 else if(want_image)
 {
  const unsigned bits = PixFormats[li.fmt].bits;
  RGBImage img;

  img.Init((uint64)cols * cpx * scale, (uint64)rows * cpx * scale, 0);

  for(unsigned r = 0; r < rows; r++)
   for(unsigned c = 0; c < cols; c++)
   {
    const PNEntry& e = ents[r * cols + c];
    const uint64 cbit = (uint64)(e.charno * 0x20) * 8;

    cc.base = VDP2ColorBase(li.fmt, e.palno, li.cra_offs);

    for(unsigned y = 0; y < cpx; y++)
     for(unsigned x = 0; x < cpx; x++)
     {
      const unsigned sx = e.hflip ? (cpx - 1 - x) : x;
      const unsigned sy = e.vflip ? (cpx - 1 - y) : y;
      const uint64 bp = CellPixBit(cbit, bits, li.char_size, sx, sy) & ((uint64)0x80000 * 8 - 1);

      img.Block(((uint64)c * cpx + x) * scale, ((uint64)r * cpx + y) * scale, scale, PixColor(cc, GetPix(vram, bp, bits)));
     }
   }

  job->png = img.PNG();

  out += StrPrintf("Image: the window of the map above, %ux%u, whole characters as stored (no scroll, zoom or line scroll)%s.", img.w, img.h, cc.mark_transparent ? StrPrintf("; transparent pixels in dark blue-grey (#%06X)", TransparentRGB).c_str() : "");
 }

 return out;
}

//
// VDP1 command table.
//
static const char* VDP1CmdName(unsigned comm)
{
 static const char* names[16] =
 {
  "sprite", "scaled sprite", "distorted sprite", "distorted sprite",
  "polygon", "polyline", "line", "polyline",
  "user clip", "system clip", "local coords", "user clip",
  "invalid", "invalid", "invalid", "invalid"
 };

 return names[comm & 0xF];
}

static std::string Tool_VDP1Sprites(const JobPtr& job, const Value& args)
{
 if(!IsSaturn())
  throw ToolError("vdp1_sprites is for the Saturn.");

 SSVideoState vs;
 AddressSpaceType* as = FindASpace("vdp1vram");
 std::vector<uint8> vram(0x80000);

 LoadSSVideo(&vs);
 ReadSpace(as, 0, vram.size(), &vram[0]);

 const uint32 start = SpaceAddr(as, ArgU32(args, "address", false, 0)) & 0x7FFE0;
 const unsigned max_lines = ArgRange(args, "max", 300, 1, 5000);
 const bool have_region = HasArg(args, "x") || HasArg(args, "y") || HasArg(args, "width") || HasArg(args, "height");
 const int32 rx0 = (int32)ArgU32(args, "x", false, 0);
 const int32 ry0 = (int32)ArgU32(args, "y", false, 0);
 const int32 rx1 = rx0 + (int32)ArgRange(args, "width", 4096, 1, 4096) - 1;
 const int32 ry1 = ry0 + (int32)ArgRange(args, "height", 4096, 1, 4096) - 1;
 const bool want_image = ArgBool(args, "image", HasArg(args, "path"));
 const unsigned image_max = ArgRange(args, "image_max", 64, 1, 512);
 const unsigned scale = ArgRange(args, "scale", 2, 1, 8);
 const bool gray = ArgColorsGray(args, false, &vs);
 const bool mark_tp = ArgBool(args, "mark_transparent", true);

 struct Sheet { unsigned idx; uint32 addr; uint16 d[16]; };
 std::vector<Sheet> sheet;
 std::vector<std::string> lines;
 std::map<uint32, unsigned> seen;	// (addr | in_call) -> command index
 uint32 addr = start;
 int32 ret = -1;
 int32 lx = 0, ly = 0;
 unsigned idx = 0, drawn = 0, shown = 0, skipped_region = 0;
 std::string end_note = "the walk stopped after 20000 commands";

 for(; idx < 20000; idx++)
 {
  const uint32 key = addr | ((uint32)(ret >= 0) << 31);

  if(seen.count(key))
  {
   end_note = StrPrintf("the list loops back to #%u at 0x%05X, so the VDP1 would not finish it", seen[key], addr);
   break;
  }
  seen[key] = idx;

  uint16 d[16];

  for(unsigned i = 0; i < 16; i++)
   d[i] = BE16(vram, addr + i * 2);

  const unsigned ctrl = d[0];

  if(ctrl & 0x8000)
  {
   end_note = StrPrintf("end marker at #%u, 0x%05X", idx, addr);
   break;
  }

  const unsigned comm = ctrl & 0xF;
  const bool skip = (ctrl & 0x4000);

  if(!skip && comm >= 0xC)
  {
   end_note = StrPrintf("invalid command 0x%X at #%u, 0x%05X: the VDP1 stops drawing there", comm, idx, addr);
   break;
  }

  auto s13 = [&](unsigned i) -> int32 { return sign_x_to_s32(13, d[i]); };
  std::string line = StrPrintf("#%u 0x%05X %s", idx, addr, VDP1CmdName(comm));
  bool show = true;

  if(comm < 8)
  {
   int32 x[4], y[4];
   unsigned nv = 4;
   const unsigned pmod = d[2];
   const unsigned cm = (pmod >> 3) & 0x7;
   const unsigned w = ((d[5] >> 8) & 0x3F) << 3, h = d[5] & 0xFF;

   if(comm == 0)
   {
    x[0] = x[3] = s13(6) + lx;
    y[0] = y[1] = s13(7) + ly;
    x[1] = x[2] = x[0] + (int32)std::max<uint32>(w, 1) - 1;
    y[2] = y[3] = y[0] + (int32)std::max<uint32>(h, 1) - 1;
   }
   else if(comm == 1)
   {
    const unsigned zp = (ctrl >> 8) & 0xF;
    const int32 zx = s13(6), zy = s13(7), dw = s13(8), dh = s13(9), ax = s13(10), ay = s13(11);

    for(unsigned i = 0; i < 4; i++)
    {
     x[i] = zx;
     y[i] = zy;
    }

    switch(zp >> 2)
    {
     case 0: y[2] = y[3] = ay; break;
     case 1: y[2] += dh; y[3] += dh; break;
     case 2: y[0] -= dh >> 1; y[1] -= dh >> 1; y[2] += (dh + 1) >> 1; y[3] += (dh + 1) >> 1; break;
     case 3: y[0] -= dh; y[1] -= dh; break;
    }

    switch(zp & 3)
    {
     case 0: x[1] = x[2] = ax; break;
     case 1: x[1] += dw; x[2] += dw; break;
     case 2: x[0] -= dw >> 1; x[3] -= dw >> 1; x[1] += (dw + 1) >> 1; x[2] += (dw + 1) >> 1; break;
     case 3: x[0] -= dw; x[3] -= dw; break;
    }

    for(unsigned i = 0; i < 4; i++)
    {
     x[i] += lx;
     y[i] += ly;
    }
   }
   else
   {
    nv = (comm == 6) ? 2 : 4;

    for(unsigned i = 0; i < nv; i++)
    {
     x[i] = s13(6 + i * 2) + lx;
     y[i] = s13(7 + i * 2) + ly;
    }
   }

   int32 bx0 = x[0], by0 = y[0], bx1 = x[0], by1 = y[0];

   for(unsigned i = 1; i < nv; i++)
   {
    bx0 = std::min(bx0, x[i]);
    by0 = std::min(by0, y[i]);
    bx1 = std::max(bx1, x[i]);
    by1 = std::max(by1, y[i]);
   }

   if(!skip)
    drawn++;

   if(have_region && (bx1 < rx0 || bx0 > rx1 || by1 < ry0 || by0 > ry1))
   {
    show = false;
    skipped_region++;
   }

   if(comm == 0)
    line += StrPrintf(": (%d,%d) %ux%u", x[0], y[0], w, h);
   else if(comm == 1)
    line += StrPrintf(": (%d,%d)-(%d,%d) from %ux%u", bx0, by0, bx1, by1, w, h);
   else
   {
    line += ":";
    for(unsigned i = 0; i < nv; i++)
     line += StrPrintf(" (%d,%d)", x[i], y[i]);
   }

   if(comm < 4)
   {
    static const unsigned cm_bits[8] = { 4, 4, 8, 8, 8, 16, 16, 16 };

    line += StrPrintf(", char 0x%05X (0x%X bytes)", (d[4] << 3) & 0x7FFFF, w * h * cm_bits[cm] / 8);

    switch(cm)
    {
     case 0: line += StrPrintf(", 4bpp colour bank 0x%04X", d[3] & ~0xF); break;
     case 1: line += StrPrintf(", 4bpp lookup table at 0x%05X", ((d[3] & ~0x3) << 3) & 0x7FFFF); break;
     case 2: line += StrPrintf(", 8bpp 64-colour bank 0x%04X", d[3] & ~0x3F); break;
     case 3: line += StrPrintf(", 8bpp 128-colour bank 0x%04X", d[3] & ~0x7F); break;
     case 4: line += StrPrintf(", 8bpp 256-colour bank 0x%04X", d[3] & ~0xFF); break;
     case 5: line += ", 16bpp RGB"; break;
     default: line += StrPrintf(", colour mode %u (not valid)", cm); break;
    }

    if(ctrl & 0x10) line += ", h-flip";
    if(ctrl & 0x20) line += ", v-flip";
    if(pmod & 0x40) line += ", transparent pixels drawn";
    if(pmod & 0x80) line += ", end codes off";
   }
   else
   {
    line += StrPrintf(", colour 0x%04X", d[3]);

    if(d[3] & 0x8000)
    {
     const uint32 rgb = RGB15ToRGB(d[3]);

     line += StrPrintf(" (RGB #%06X)", rgb);
    }
   }

   static const char* ccm[8] = { nullptr, "shadow", "half-luminance", "half-transparent", "gouraud", "colour calculation 5 (not valid)", "gouraud + half-luminance", "gouraud + half-transparent" };

   if(ccm[pmod & 7])
    line += StrPrintf(", %s", ccm[pmod & 7]);
   if(pmod & 0x4)
    line += StrPrintf(" (gouraud table 0x%05X)", (d[14] << 3) & 0x7FFFF);
   if(pmod & 0x100) line += ", mesh";
   if(pmod & 0x8000) line += ", MSB on";
   if(pmod & 0x1000) line += ", high-speed shrink";
   if(pmod & 0x400) line += (pmod & 0x200) ? ", drawn outside the user clip" : ", drawn inside the user clip";
   if(pmod & 0x800) line += ", pre-clipping off";

   if(show && comm < 4 && w && h && want_image && sheet.size() < image_max && !skip)
   {
    Sheet s;

    s.idx = idx;
    s.addr = addr;
    memcpy(s.d, d, sizeof(d));
    sheet.push_back(s);
   }
  }
  else if(comm == 8 || comm == 0xB)
   line += StrPrintf(": (%u,%u)-(%u,%u)", d[6] & 0x1FFF, d[7] & 0x1FFF, d[10] & 0x1FFF, d[11] & 0x1FFF);
  else if(comm == 9)
   line += StrPrintf(": (0,0)-(%u,%u)", d[10] & 0x1FFF, d[11] & 0x1FFF);
  else if(comm == 0xA)
  {
   if(!skip)
   {
    lx = sign_x_to_s32(11, d[6] & 0x7FF);
    ly = sign_x_to_s32(11, d[7] & 0x7FF);
   }
   line += StrPrintf(": (%d,%d)", (int)sign_x_to_s32(11, d[6] & 0x7FF), (int)sign_x_to_s32(11, d[7] & 0x7FF));
  }

  if(skip)
   line += " [skipped]";

  uint32 next = (addr + 0x20) & 0x7FFFF;
  const uint32 link = ((uint32)d[1] << 3) & 0x7FFE0;

  switch((ctrl >> 12) & 0x3)
  {
   case 1:
	next = link;
	line += StrPrintf(", then jump to 0x%05X", link);
	break;

   case 2:
	if(ret < 0)
	 ret = next;
	next = link;
	line += StrPrintf(", then call 0x%05X", link);
	break;

   case 3:
	if(ret >= 0)
	{
	 next = ret;
	 ret = -1;
	}
	line += ", then return";
	break;
  }

  if(show)
  {
   shown++;
   lines.push_back(line);
  }

  addr = next;
 }

 unsigned sw, sh;

 vs.ScreenSize(&sw, &sh);

 std::string out = StrPrintf("VDP1 command table from VRAM 0x%05X (CPU 0x%08X): %u command(s), %u drawing, %u listed, until %s.  VDP2 screen %ux%u; coordinates are VDP1 framebuffer pixels and include local coordinates.  ", start, 0x05C00000 + start, idx, drawn, shown, end_note.c_str(), sw, sh);

 out += "The table in VRAM is what the VDP1 reads for its next frame; games often rebuild it every frame, so pause first for a steady view.\n";

 if(have_region)
  out += StrPrintf("Showing drawing commands whose bounds touch (%d,%d)-(%d,%d), and all non-drawing commands; %u drawing command(s) left out.\n", rx0, ry0, rx1, ry1, skipped_region);

 // Sheet layout: images left to right, wrapping at 1024 pixels.
 std::vector<std::pair<unsigned, unsigned>> pos;

 if(want_image && !sheet.empty())
 {
  const unsigned g = 2;
  const unsigned maxw = std::max<unsigned>(1024, ((sheet[0].d[5] >> 8) & 0x3F) * 8 * scale + 2 * g);
  unsigned cx = g, cy = g, row_h = 0, img_w = 0;

  for(auto const& s : sheet)
  {
   const unsigned w = (((s.d[5] >> 8) & 0x3F) << 3) * scale, h = (s.d[5] & 0xFF) * scale;

   if(cx + w + g > maxw && cx > g)
   {
    cx = g;
    cy += row_h + g;
    row_h = 0;
   }

   pos.push_back({ cx, cy });
   cx += w + g;
   row_h = std::max(row_h, h);
   img_w = std::max(img_w, cx);
  }

  RGBImage img;

  img.Init(img_w, cy + row_h + g, GridRGB);

  for(size_t si = 0; si < sheet.size(); si++)
  {
   const uint16* d = sheet[si].d;
   const unsigned w = ((d[5] >> 8) & 0x3F) << 3, h = d[5] & 0xFF;
   const unsigned pmod = d[2];
   const unsigned cm = (pmod >> 3) & 0x7;
   const bool spd = pmod & 0x40, ecd = pmod & 0x80;
   const uint32 base = (d[4] << 3) & 0x7FFFF;
   const unsigned colr = d[3];
   uint16 lut[16];

   for(unsigned i = 0; i < 16; i++)
    lut[i] = BE16(vram, ((colr & ~0x3) << 3) + i * 2);

   for(unsigned y = 0; y < h; y++)
    for(unsigned x = 0; x < w; x++)
    {
     const uint32 pi = y * w + x;
     uint32 rgb;

     if(cm <= 1)
     {
      const unsigned p = (vram[(base + (pi >> 1)) & 0x7FFFF] >> ((pi & 1) ? 0 : 4)) & 0xF;

      if(mark_tp && ((!spd && p == 0) || (!ecd && p == 0xF)))
       rgb = TransparentRGB;
      else if(gray)
       rgb = (p * 17) * 0x010101;
      else
       rgb = vs.SpriteColor(cm ? lut[p] : ((colr & ~0xF) | p));
     }
     else if(cm <= 4)
     {
      static const unsigned pmask[5] = { 0, 0, 0x3F, 0x7F, 0xFF };
      const unsigned p = vram[(base + pi) & 0x7FFFF];

      if(mark_tp && ((!spd && p == 0) || (!ecd && p == 0xFF)))
       rgb = TransparentRGB;
      else if(gray)
       rgb = ((p & pmask[cm]) * 255 / pmask[cm]) * 0x010101;
      else
       rgb = vs.SpriteColor((colr & ~pmask[cm]) | (p & pmask[cm]));
     }
     else
     {
      const unsigned p = BE16(vram, base + pi * 2);

      if(mark_tp && ((!spd && p < 0x4000) || (!ecd && (p & 0xC000) == 0x4000)))
       rgb = TransparentRGB;
      else
       rgb = vs.SpriteColor(p);
     }

     img.Block(pos[si].first + x * scale, pos[si].second + y * scale, scale, rgb);
    }
  }

  job->png = img.PNG();

  out += StrPrintf("Image (%ux%u): the character pattern of each sprite listed, as stored in VRAM (not flipped, scaled or distorted), in list order left to right and top to bottom; [sheet x,y] in a line is where its top left corner is%s.", img.w, img.h, (scale > 1) ? StrPrintf(", each pixel drawn %ux%u", scale, scale).c_str() : "");
  if(mark_tp)
   out += StrPrintf("  Transparent pixels and end codes are dark blue-grey (#%06X).", TransparentRGB);
  if(sheet.size() == image_max)
   out += StrPrintf("  Only the first %u sprites are drawn (image_max).", image_max);
  out += "\n";
 }

 size_t si = 0;
 unsigned n = 0;

 for(auto& l : lines)
 {
  if(n >= max_lines)
  {
   out += StrPrintf("... %u more line(s); raise max, or give x, y, width and height.\n", (unsigned)(lines.size() - n));
   break;
  }

  if(si < sheet.size())
  {
   const std::string tag = StrPrintf("#%u ", sheet[si].idx);

   if(l.compare(0, tag.size(), tag) == 0)
   {
    l += StrPrintf(" [sheet %u,%u]", pos[si].first, pos[si].second);
    si++;
   }
  }

  out += l + "\n";
  n++;
 }

 return out;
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
 bool saves_image;	// Takes "path" and "return_image" (IMAGE_PATH_PROPS); see SaveJobImage().
};

#define NOARGS "{\"type\":\"object\",\"properties\":{}}"
#define ADDR_PROP(desc) "{\"type\":[\"string\",\"integer\"],\"description\":\"" desc "\"}"
#define CPU_PROP "\"cpu\":{\"type\":\"string\",\"enum\":[\"master\",\"slave\"],\"description\":\"Saturn only: which SH-2.  Default: the one the debugger follows (see set_active_cpu).\"}"
#define IMAGE_PATH_PROPS "\"path\":{\"type\":\"string\",\"description\":\"Absolute path of a PNG file to save the image to (overwritten), e.g. \\\"C:/work/font.png\\\".  The image is then left out of the reply unless return_image is set.\"},\"return_image\":{\"type\":\"boolean\",\"description\":\"With path, also return the image (default false).\"}"
#define TIMEOUT_PROP "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"How long to wait, in milliseconds (default 10000, at most 120000).\"}"

static const ToolDef Tools[] =
{
 { "get_status",
   "Emulator status: system, game, frame number, speed, whether the CPU is running or stopped (with PC, the next instructions and the CPU registers when stopped), and the breakpoints.  Says so when no game is loaded.",
   NOARGS, Tool_GetStatus, 5000 },

 { "load_game",
   "Load and start a game (a .cue, .ccd, .toc, .m3u or a ROM file), closing the one running, if any.  Mednafen started with no game waits for this.  Returns the game's name and system, or the load errors.  Speed, breakpoints, logs and held buttons start afresh.  A .cue inside a .zip won't load: extract it first.",
   "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path of the game file, e.g. \\\"C:/ROMs/saturn/Game (Japan)/Game (Japan).cue\\\".\"},\"system\":{\"type\":\"string\",\"description\":\"Mednafen module to use, e.g. \\\"ss\\\" (Saturn), \\\"pce\\\", \\\"psx\\\".  Default: detected from the file.\"}},\"required\":[\"path\"]}",
   nullptr, 120000 },

 { "close_game",
   "Close the running game.  Mednafen keeps running with no game until load_game is called (or the user exits).",
   NOARGS, nullptr, 30000 },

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

 { "fast_forward",
   "Change the emulation speed: \"max\" (the default) runs as fast as the computer can, with sound muted and the window updated about 60 times a second; a number is a multiplier (0.25 to 15; 1 is normal).  enabled=false goes back to normal speed.  It applies whenever the game runs, including run_frames and press_buttons, whose last frame is always drawn for screenshots.  The user's own fast-forward key overrides it while held.",
   "{\"type\":\"object\",\"properties\":{\"enabled\":{\"type\":\"boolean\",\"description\":\"false: normal speed (default true).\"},\"speed\":{\"type\":[\"string\",\"number\"],\"description\":\"\\\"max\\\" (default) or a multiplier from 0.25 to 15.\"}}}",
   Tool_FastForward, 5000 },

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
   "Capture the emulated picture as a PNG (without the debugger overlay).  While paused, this is the last complete frame.  With the Saturn GPU renderer at scale 2 or more the picture is enlarged; downscale averages blocks of pixels to shrink it.  With path, the PNG is saved to that file instead of being returned (set return_image to get both).",
   "{\"type\":\"object\",\"properties\":{\"downscale\":{\"type\":\"integer\",\"description\":\"Shrink by this factor, 1 to 8 (default 1).\"}," IMAGE_PATH_PROPS "}}",
   Tool_Screenshot, 5000, true },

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

 { "view_tiles",
   "Draw memory as a sheet of tiles (PNG), to find a font and work out its glyph format.  Default (Saturn): VDP2 VRAM as 8x8 cells in 4bpp, coloured from VDP2 colour RAM.  layer (nbg0-nbg3) takes the format, character size, colour RAM offset and on-screen palette from that layer.  For a font elsewhere (work RAM, VDP1 VRAM, a raw file loaded into memory) give space and layout=linear with tile_width/tile_height, and try format 1bpp, 2bpp, 4bpp and 8bpp until glyphs appear; stride sets the bytes from one tile to the next.  The text gives each tile's address and, for VDP2 VRAM, its character number.",
   "{\"type\":\"object\",\"properties\":{\"space\":{\"type\":\"string\",\"description\":\"Memory space (default vdp2vram on the Saturn).\"},\"address\":" ADDR_PROP("Start, as an offset in the space or (Saturn) its CPU address, e.g. 0x05E10000.  Default 0.") ",\"count\":{\"type\":\"integer\",\"description\":\"Tiles (default columns x 16).\"},\"columns\":{\"type\":\"integer\",\"description\":\"Tiles a row (default 32 for 8-pixel tiles, else 16).\"},\"format\":{\"type\":\"string\",\"enum\":[\"1bpp\",\"2bpp\",\"4bpp\",\"8bpp\",\"11bpp\",\"rgb15\",\"rgb24\"],\"description\":\"Pixel format (default 4bpp).  Pixels are big-endian, leftmost in the high bits.\"},\"layout\":{\"type\":\"string\",\"enum\":[\"cell\",\"linear\"],\"description\":\"cell: VDP2 8x8 cells (default for vdp2vram).  linear: each tile row by row (default elsewhere; VDP1 sprites and most fonts in RAM).\"},\"char_size\":{\"type\":\"integer\",\"enum\":[1,2],\"description\":\"cell layout: 2 groups 2x2 cells into 16x16 characters.\"},\"tile_width\":{\"type\":\"integer\",\"description\":\"linear layout: pixels (default 16).\"},\"tile_height\":{\"type\":\"integer\",\"description\":\"linear layout: pixels (default tile_width).\"},\"row_bytes\":{\"type\":\"integer\",\"description\":\"linear layout: bytes from one row to the next (default: the width, rounded up to a byte).\"},\"stride\":{\"type\":\"integer\",\"description\":\"Bytes from one tile to the next (default: the tile's size).\"},\"palette\":{\"type\":\"integer\",\"description\":\"VDP2 palette number, in units of 16 colours as pattern name data gives it (0-127, default 0).\"},\"color_offset\":{\"type\":\"integer\",\"description\":\"Colour RAM index added (a layer's colour RAM offset; default 0).\"},\"layer\":{\"type\":\"string\",\"enum\":[\"nbg0\",\"nbg1\",\"nbg2\",\"nbg3\"]},\"colors\":{\"type\":\"string\",\"enum\":[\"cram\",\"gray\"],\"description\":\"cram: colour RAM (default, Saturn, 4bpp and up).  gray: grey levels by pixel value (default for 1bpp and 2bpp), for when the palette is unknown.\"},\"mark_transparent\":{\"type\":\"boolean\",\"description\":\"Show transparent pixels (value 0, or MSB clear for RGB) in dark blue-grey (default true).\"},\"scale\":{\"type\":\"integer\",\"description\":\"Draw each pixel scale x scale, 1-8 (default 2 for tiles up to 32 pixels wide).\"},\"grid\":{\"type\":\"boolean\",\"description\":\"Grey lines between tiles (default true).\"}," IMAGE_PATH_PROPS "}}",
   Tool_ViewTiles, 10000, true },

 { "vdp2_layers",
   "Saturn: the VDP2's background layers.  With no layer: screen mode, colour RAM mode, and each layer's settings (on/off, priority, cell or bitmap, colour count, character size, pattern name format, map addresses, scroll, colour RAM offset) and the sprite layer's.  With layer (nbg0-nbg3): its map in the area on screen as a grid of character numbers, blanks shown as \".\", which shows where text is drawn as tiles and which characters it uses, plus an image of that layer alone.  Text drawn as tiles shows as runs of character numbers; if the text on screen is in no layer, it is probably VDP1 sprites (see vdp1_sprites).",
   "{\"type\":\"object\",\"properties\":{\"layer\":{\"type\":\"string\",\"enum\":[\"nbg0\",\"nbg1\",\"nbg2\",\"nbg3\"]},\"x\":{\"type\":\"integer\",\"description\":\"First map column, in characters (bitmap: pixels).  Default: from the scroll.\"},\"y\":{\"type\":\"integer\",\"description\":\"First map row, in characters (bitmap: pixels).  Default: from the scroll.\"},\"columns\":{\"type\":\"integer\",\"description\":\"Characters across, up to 128 (default: the screen width).\"},\"rows\":{\"type\":\"integer\",\"description\":\"Characters down, up to 128 (default: the screen height).\"},\"width\":{\"type\":\"integer\",\"description\":\"Bitmap layers: pixels across (default the screen width).\"},\"height\":{\"type\":\"integer\",\"description\":\"Bitmap layers: pixels down.\"},\"grid\":{\"type\":\"boolean\",\"description\":\"The map as text (default true).\"},\"raw\":{\"type\":\"boolean\",\"description\":\"Grid of raw pattern name data instead of character numbers.\"},\"image\":{\"type\":\"boolean\",\"description\":\"An image of the layer alone (default true): as on screen, with scroll, zoom and line scroll; or, when x, y, columns or rows pick a window, that part of the map.\"},\"scale\":{\"type\":\"integer\",\"description\":\"Image pixel size, 1-8 (default 1).\"},\"colors\":{\"type\":\"string\",\"enum\":[\"cram\",\"gray\"]},\"mark_transparent\":{\"type\":\"boolean\",\"description\":\"Transparent pixels in dark blue-grey (default true unless the layer's transparency is off).\"}," IMAGE_PATH_PROPS "}}",
   Tool_VDP2Layers, 10000, true },

 { "vdp1_sprites",
   "Saturn: the VDP1 command table (the sprite list): each sprite, polygon, line, clip and local-coordinate command in drawing order, with its screen position, size, character pattern address, colour mode and colour bank or lookup table, flips and draw modes, following jumps and calls.  Shows whether text is drawn as sprites, and where each glyph's pattern is in VDP1 VRAM.  x, y, width, height pick the drawing commands that touch an area of the screen.  image=true adds a sheet of the listed sprites' patterns, coloured as the VDP2 shows them.  Pause first: games rewrite the table every frame.",
   "{\"type\":\"object\",\"properties\":{\"x\":{\"type\":\"integer\"},\"y\":{\"type\":\"integer\"},\"width\":{\"type\":\"integer\"},\"height\":{\"type\":\"integer\"},\"max\":{\"type\":\"integer\",\"description\":\"Lines to list (default 300, at most 5000).\"},\"address\":" ADDR_PROP("Where the table starts in VDP1 VRAM (default 0, where the VDP1 starts).") ",\"image\":{\"type\":\"boolean\",\"description\":\"Add a sheet of the listed sprites' character patterns (default false, or true when path is given).\"},\"image_max\":{\"type\":\"integer\",\"description\":\"Sprites on the sheet (default 64, at most 512).\"},\"scale\":{\"type\":\"integer\",\"description\":\"Sheet pixel size, 1-8 (default 2).\"},\"colors\":{\"type\":\"string\",\"enum\":[\"cram\",\"gray\"]},\"mark_transparent\":{\"type\":\"boolean\"}," IMAGE_PATH_PROPS "}}",
   Tool_VDP1Sprites, 10000, true },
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

  const std::string img_path = t->saves_image ? ImagePathArg(job->args) : std::string();
  std::string text = t->fn(job, job->args);

  if(!img_path.empty())
   text += SaveJobImage(job, img_path);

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

bool MCP_GT_FrameNeeded(void)
{
 for(auto const& job : Pending)
 {
  // A pause settles inside the next frame: that frame is the last one shown while paused, and the one a
  // run_frames from the pause finishes.
  if(job->wait == WAIT_STEPS && job->settle)
   return true;

  if(job->wait == WAIT_FRAMES && FrameCounter + 1 >= job->target_frame)
   return true;

  if(job->wait == WAIT_INPUT && job->input_pos + 1 >= job->input.size() && FrameCounter + 1 >= job->input_end)
   return true;
 }

 return false;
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
 MCPUnthrottled = false;
 Input_MCP_SetSpeed(1);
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
 "load_game starts a game from a path (Mednafen may be running with none: get_status says so), close_game closes it; fast_forward speeds the game up (e.g. through intros, with run_frames).  "
 "Typical use: pause, then step/step_over/run_to, disassemble, get_registers, read_memory; add_breakpoint (pc/read/write) then resume and wait_for_break; "
 "run_frames then screenshot to see the game; press_buttons (or hold_buttons/release_buttons) to play it, with button names from list_inputs.  Addresses are hex strings such as \"0x06004000\".  "
 "Saturn: two SH-2 CPUs (the debugger follows one; see set_active_cpu), text is usually Shift-JIS (read_memory format=text, search_memory text=...), "
 "high work RAM is at 0x06000000, low work RAM at 0x00200000, VDP2 VRAM at 0x05E00000.  To trace data from the disc: event_log_start (cd, dma) shows which disc file each CD transfer carried and where it went; access_log_start finds the code that reads or writes a buffer; dump_memory writes memory to files for scripts.  "
 "To find how text is drawn: vdp2_layers (tiles in background layers) and vdp1_sprites (sprites); view_tiles draws VRAM or any memory as tiles to find the font and its format.";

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

static Value TextToolResult(const std::string& msg, bool is_error)
{
 JobPtr job = std::make_shared<Job>();

 job->text = msg;
 job->is_error = is_error;

 return ToolResult(job);
}

// load_game and close_game: hand the request to the main thread and wait for the outcome.
static Value GameRequestCall(const std::string& name, const Value& args, unsigned timeout)
{
 std::string path, module;

 if(name == "load_game")
 {
  try
  {
   path = ArgStr(args, "path", true);
   module = ArgStr(args, "system", false);
  }
  catch(ToolError& e)
  {
   return ErrorToolResult(e.msg);
  }

  if(path.empty())
   return ErrorToolResult("\"path\" is empty.");

  if(path.find('\0') != std::string::npos || module.find('\0') != std::string::npos)
   return ErrorToolResult("Bad characters in the arguments.");
 }
 else if(!GameRunning.load())
  return TextToolResult("No game is loaded.", false);

 std::unique_lock<std::mutex> lock(QMutex);

 if(GReq.active)
  return ErrorToolResult("Another load_game or close_game call is still being carried out.");

 GReq = GameRequest();
 GReq.active = true;
 GReq.path = path;
 GReq.module = module;
 GReqPending.store(true);

 if(!QCond.wait_for(lock, std::chrono::milliseconds(timeout), []() { return GReq.done; }))
 {
  GReq.abandoned = true;
  return ErrorToolResult(StrPrintf("Not done after %u ms; the emulator is still working on it.  Check with get_status.", timeout));
 }

 const bool ok = GReq.ok;
 const std::string text = GReq.text;

 GReq.active = false;

 return TextToolResult(text, !ok);
}

static Value CallTool(const std::string& name, const Value& args)
{
 const ToolDef* t = FindTool(name);

 if(!t)
  return ErrorToolResult("Unknown tool \"" + name + "\".");

 if(!t->fn)
  return GameRequestCall(name, args, t->timeout_ms);

 if(!GameRunning.load())
 {
  if(name == "get_status")
  {
   std::lock_guard<std::mutex> lock(QMutex);

   if(GReq.active && !GReq.done)
    return TextToolResult(GReq.path.empty() ? "No game is loaded (closing)." : "Loading " + GReq.path + "...", false);
  }

  if(name == "get_status")
   return TextToolResult("No game is loaded.  Start one with load_game.", false);

  return ErrorToolResult("No game is running in the emulator.  Start one with load_game.");
 }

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

 // Checked again under the lock: MCP_GT_GameClosing() fails queued jobs under it, so none is left behind.
 if(!GameRunning.load())
  return ErrorToolResult("No game is running in the emulator.  Start one with load_game.");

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

bool MCP_MT_Running(void)
{
 return ServerRun.load();
}

bool MCP_MT_GameRequestPending(void)
{
 return GReqPending.load();
}

bool MCP_MT_TakeGameRequest(std::string* path, std::string* module)
{
 std::lock_guard<std::mutex> lock(QMutex);

 if(!GReqPending.load())
  return false;

 *path = GReq.path;
 *module = GReq.module;
 GReqPending.store(false);

 return true;
}

void MCP_MT_FinishGameRequest(bool ok, const std::string& text)
{
 std::lock_guard<std::mutex> lock(QMutex);

 if(!GReq.active || GReq.done)
  return;

 GReq.done = true;
 GReq.ok = ok;
 GReq.text = text;

 if(GReq.abandoned)
  GReq.active = false;

 QCond.notify_all();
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

  if(GReq.active && !GReq.done)
  {
   GReq.done = true;
   GReq.ok = false;
   GReq.text = "The emulator is exiting.";
  }
  GReqPending.store(false);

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
