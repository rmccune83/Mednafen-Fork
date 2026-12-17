/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* mcp_json.h - Minimal JSON value, parser and serializer for the MCP server.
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

#ifndef __MDFN_DRIVERS_MCP_JSON_H
#define __MDFN_DRIVERS_MCP_JSON_H

#include <string>
#include <vector>
#include <utility>
#include <memory>
#include <stdexcept>
#include <stdint.h>

namespace MCPJSON
{

class Value
{
 public:
 enum Type { T_NULL = 0, T_BOOL, T_NUMBER, T_STRING, T_ARRAY, T_OBJECT };

 Value() : type(T_NULL), b(false), n(0) { }
 Value(std::nullptr_t) : Value() { }
 Value(bool v) : type(T_BOOL), b(v), n(0) { }
 Value(int v) : type(T_NUMBER), b(false), n(v) { }
 Value(unsigned v) : type(T_NUMBER), b(false), n(v) { }
 Value(int64_t v) : type(T_NUMBER), b(false), n((double)v) { }
 Value(uint64_t v) : type(T_NUMBER), b(false), n((double)v) { }
 Value(double v) : type(T_NUMBER), b(false), n(v) { }
 Value(const char* v) : type(T_STRING), b(false), n(0), s(v) { }
 Value(const std::string& v) : type(T_STRING), b(false), n(0), s(v) { }
 Value(std::string&& v) : type(T_STRING), b(false), n(0), s(std::move(v)) { }

 static Value Array(void) { Value r; r.type = T_ARRAY; return r; }
 static Value Object(void) { Value r; r.type = T_OBJECT; return r; }

 Type GetType(void) const { return type; }
 bool IsNull(void) const { return type == T_NULL; }
 bool IsBool(void) const { return type == T_BOOL; }
 bool IsNumber(void) const { return type == T_NUMBER; }
 bool IsString(void) const { return type == T_STRING; }
 bool IsArray(void) const { return type == T_ARRAY; }
 bool IsObject(void) const { return type == T_OBJECT; }

 bool AsBool(void) const { return b; }
 double AsNumber(void) const { return n; }
 const std::string& AsString(void) const { return s; }

 // Arrays
 size_t Size(void) const { return (type == T_ARRAY) ? arr.size() : ((type == T_OBJECT) ? obj.size() : 0); }
 const Value& operator[](size_t i) const { return arr[i]; }
 Value& Push(Value v) { if(type != T_ARRAY) { *this = Array(); } arr.push_back(std::move(v)); return arr.back(); }

 // Objects
 const Value* Find(const std::string& key) const;
 Value& Set(const std::string& key, Value v);	// Replaces or appends; keeps insertion order.
 const std::vector<std::pair<std::string, Value>>& Members(void) const { return obj; }

 std::string Serialize(void) const;

 static Value Parse(const std::string& text);	// Throws std::runtime_error

 private:
 void SerializeTo(std::string& out) const;

 Type type;
 bool b;
 double n;
 std::string s;
 std::vector<Value> arr;
 std::vector<std::pair<std::string, Value>> obj;
};

void EscapeStringTo(std::string& out, const std::string& s);

}

#endif
