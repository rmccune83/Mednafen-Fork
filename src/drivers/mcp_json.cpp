/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* mcp_json.cpp - Minimal JSON value, parser and serializer for the MCP server.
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

#include "mcp_json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace MCPJSON
{

const Value* Value::Find(const std::string& key) const
{
 if(type != T_OBJECT)
  return nullptr;

 for(auto const& m : obj)
  if(m.first == key)
   return &m.second;

 return nullptr;
}

Value& Value::Set(const std::string& key, Value v)
{
 if(type != T_OBJECT)
  *this = Object();

 for(auto& m : obj)
 {
  if(m.first == key)
  {
   m.second = std::move(v);
   return m.second;
  }
 }

 obj.emplace_back(key, std::move(v));
 return obj.back().second;
}

void EscapeStringTo(std::string& out, const std::string& s)
{
 static const char hex[] = "0123456789abcdef";

 out.push_back('"');
 for(size_t i = 0; i < s.size(); i++)
 {
  const unsigned char c = s[i];

  switch(c)
  {
   case '"': out += "\\\""; break;
   case '\\': out += "\\\\"; break;
   case '\b': out += "\\b"; break;
   case '\f': out += "\\f"; break;
   case '\n': out += "\\n"; break;
   case '\r': out += "\\r"; break;
   case '\t': out += "\\t"; break;
   default:
	if(c < 0x20)
	{
	 out += "\\u00";
	 out.push_back(hex[c >> 4]);
	 out.push_back(hex[c & 0xF]);
	}
	else
	 out.push_back(c);
	break;
  }
 }
 out.push_back('"');
}

void Value::SerializeTo(std::string& out) const
{
 switch(type)
 {
  case T_NULL:
	out += "null";
	break;

  case T_BOOL:
	out += b ? "true" : "false";
	break;

  case T_NUMBER:
	{
	 char buf[64];

	 if(!isfinite(n))
	  out += "null";
	 else if(n == floor(n) && fabs(n) < 9007199254740992.0)
	 {
	  snprintf(buf, sizeof(buf), "%lld", (long long)n);
	  out += buf;
	 }
	 else
	 {
	  snprintf(buf, sizeof(buf), "%.17g", n);
	  out += buf;
	 }
	}
	break;

  case T_STRING:
	EscapeStringTo(out, s);
	break;

  case T_ARRAY:
	out.push_back('[');
	for(size_t i = 0; i < arr.size(); i++)
	{
	 if(i)
	  out.push_back(',');
	 arr[i].SerializeTo(out);
	}
	out.push_back(']');
	break;

  case T_OBJECT:
	out.push_back('{');
	for(size_t i = 0; i < obj.size(); i++)
	{
	 if(i)
	  out.push_back(',');
	 EscapeStringTo(out, obj[i].first);
	 out.push_back(':');
	 obj[i].second.SerializeTo(out);
	}
	out.push_back('}');
	break;
 }
}

std::string Value::Serialize(void) const
{
 std::string ret;

 SerializeTo(ret);

 return ret;
}

//
// Parser
//
namespace
{
struct Parser
{
 const char* p;
 const char* end;
 unsigned depth;

 [[noreturn]] void Fail(const char* what)
 {
  throw std::runtime_error(std::string("JSON parse error: ") + what);
 }

 void SkipWS(void)
 {
  while(p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
   p++;
 }

 bool Match(const char* lit)
 {
  const size_t len = strlen(lit);

  if((size_t)(end - p) >= len && !memcmp(p, lit, len))
  {
   p += len;
   return true;
  }
  return false;
 }

 static void AppendUTF8(std::string& out, uint32_t cp)
 {
  if(cp < 0x80)
   out.push_back(cp);
  else if(cp < 0x800)
  {
   out.push_back(0xC0 | (cp >> 6));
   out.push_back(0x80 | (cp & 0x3F));
  }
  else if(cp < 0x10000)
  {
   out.push_back(0xE0 | (cp >> 12));
   out.push_back(0x80 | ((cp >> 6) & 0x3F));
   out.push_back(0x80 | (cp & 0x3F));
  }
  else
  {
   out.push_back(0xF0 | (cp >> 18));
   out.push_back(0x80 | ((cp >> 12) & 0x3F));
   out.push_back(0x80 | ((cp >> 6) & 0x3F));
   out.push_back(0x80 | (cp & 0x3F));
  }
 }

 uint32_t ParseHex4(void)
 {
  uint32_t v = 0;

  if(end - p < 4)
   Fail("truncated \\u escape");

  for(unsigned i = 0; i < 4; i++)
  {
   const char c = *p++;
   v <<= 4;
   if(c >= '0' && c <= '9') v |= c - '0';
   else if(c >= 'a' && c <= 'f') v |= c - 'a' + 10;
   else if(c >= 'A' && c <= 'F') v |= c - 'A' + 10;
   else Fail("bad \\u escape");
  }
  return v;
 }

 std::string ParseString(void)
 {
  std::string out;

  if(p >= end || *p != '"')
   Fail("expected string");
  p++;

  while(true)
  {
   if(p >= end)
    Fail("unterminated string");

   const char c = *p++;

   if(c == '"')
    break;
   else if(c == '\\')
   {
    if(p >= end)
     Fail("unterminated escape");

    const char e = *p++;

    switch(e)
    {
     case '"': out.push_back('"'); break;
     case '\\': out.push_back('\\'); break;
     case '/': out.push_back('/'); break;
     case 'b': out.push_back('\b'); break;
     case 'f': out.push_back('\f'); break;
     case 'n': out.push_back('\n'); break;
     case 'r': out.push_back('\r'); break;
     case 't': out.push_back('\t'); break;
     case 'u':
	{
	 uint32_t cp = ParseHex4();

	 if(cp >= 0xD800 && cp <= 0xDBFF)
	 {
	  if(end - p >= 6 && p[0] == '\\' && p[1] == 'u')
	  {
	   p += 2;
	   const uint32_t lo = ParseHex4();

	   if(lo >= 0xDC00 && lo <= 0xDFFF)
	    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
	   else
	    cp = 0xFFFD;
	  }
	  else
	   cp = 0xFFFD;
	 }
	 else if(cp >= 0xDC00 && cp <= 0xDFFF)
	  cp = 0xFFFD;

	 AppendUTF8(out, cp);
	}
	break;

     default:
	Fail("bad escape");
    }
   }
   else
    out.push_back(c);
  }

  return out;
 }

 Value ParseValue(void)
 {
  if(++depth > 64)
   Fail("nesting too deep");

  SkipWS();

  if(p >= end)
   Fail("unexpected end of input");

  Value ret;

  switch(*p)
  {
   case '{':
	{
	 p++;
	 ret = Value::Object();
	 SkipWS();
	 if(p < end && *p == '}')
	 {
	  p++;
	  break;
	 }

	 while(true)
	 {
	  SkipWS();
	  std::string key = ParseString();
	  SkipWS();
	  if(p >= end || *p != ':')
	   Fail("expected ':'");
	  p++;
	  ret.Set(key, ParseValue());
	  SkipWS();
	  if(p < end && *p == ',')
	  {
	   p++;
	   continue;
	  }
	  if(p < end && *p == '}')
	  {
	   p++;
	   break;
	  }
	  Fail("expected ',' or '}'");
	 }
	}
	break;

   case '[':
	{
	 p++;
	 ret = Value::Array();
	 SkipWS();
	 if(p < end && *p == ']')
	 {
	  p++;
	  break;
	 }

	 while(true)
	 {
	  ret.Push(ParseValue());
	  SkipWS();
	  if(p < end && *p == ',')
	  {
	   p++;
	   continue;
	  }
	  if(p < end && *p == ']')
	  {
	   p++;
	   break;
	  }
	  Fail("expected ',' or ']'");
	 }
	}
	break;

   case '"':
	ret = Value(ParseString());
	break;

   case 't':
	if(!Match("true")) Fail("bad literal");
	ret = Value(true);
	break;

   case 'f':
	if(!Match("false")) Fail("bad literal");
	ret = Value(false);
	break;

   case 'n':
	if(!Match("null")) Fail("bad literal");
	break;

   default:
	{
	 const char* start = p;

	 if(p < end && *p == '-')
	  p++;

	 while(p < end && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-'))
	  p++;

	 if(p == start)
	  Fail("unexpected character");

	 std::string num(start, p - start);
	 char* ep = nullptr;
	 const double v = strtod(num.c_str(), &ep);

	 if(!ep || *ep)
	  Fail("bad number");

	 ret = Value(v);
	}
	break;
  }

  depth--;

  return ret;
 }
};
}

Value Value::Parse(const std::string& text)
{
 Parser ps;

 ps.p = text.data();
 ps.end = text.data() + text.size();
 ps.depth = 0;

 Value ret = ps.ParseValue();

 ps.SkipWS();
 if(ps.p != ps.end)
  ps.Fail("trailing characters");

 return ret;
}

}
