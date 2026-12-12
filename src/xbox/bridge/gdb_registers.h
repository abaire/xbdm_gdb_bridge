#ifndef XBDM_GDB_BRIDGE_GDB_REGISTERS_H
#define XBDM_GDB_BRIDGE_GDB_REGISTERS_H

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

struct ThreadContext;
struct ThreadFloatContext;

/**
 * GDB register numbers. These follow GDB's own i386 layout with SSE, so the
 * "g" reply is read correctly whether or not GDB uses kTargetXML.
 */
enum GDBRegister : uint32_t {
  kGDBRegisterEax = 0,
  kGDBRegisterEflags = 9,
  kGDBRegisterCs = 10,
  kGDBRegisterGs = 15,
  kGDBRegisterSt0 = 16,
  kGDBRegisterSt7 = 23,
  kGDBRegisterFctrl = 24,
  kGDBRegisterFstat = 25,
  kGDBRegisterFtag = 26,
  kGDBRegisterFiseg = 27,
  kGDBRegisterFioff = 28,
  kGDBRegisterFoseg = 29,
  kGDBRegisterFooff = 30,
  kGDBRegisterFop = 31,
  kGDBRegisterXmm0 = 32,
  kGDBRegisterXmm7 = 39,
  kGDBRegisterMxcsr = 40,
  kGDBRegisterCount = 41,
};

constexpr std::string_view kTargetXML =
    R"(<?xml version="1.0"?><!DOCTYPE target SYSTEM "gdb-target.dtd"><target>)"
    "<architecture>i386:intel</architecture>"
    R"(<feature name="org.gnu.gdb.i386.core">)"
    R"(<flags id="i386_eflags" size="4">)"
    R"(<field name="CF" start="0" end="0"/>)"
    R"(<field name="" start="1" end="1"/>)"
    R"(<field name="PF" start="2" end="2"/>)"
    R"(<field name="AF" start="4" end="4"/>)"
    R"(<field name="ZF" start="6" end="6"/>)"
    R"(<field name="SF" start="7" end="7"/>)"
    R"(<field name="TF" start="8" end="8"/>)"
    R"(<field name="IF" start="9" end="9"/>)"
    R"(<field name="DF" start="10" end="10"/>)"
    R"(<field name="OF" start="11" end="11"/>)"
    R"(<field name="NT" start="14" end="14"/>)"
    R"(<field name="RF" start="16" end="16"/>)"
    R"(<field name="VM" start="17" end="17"/>)"
    R"(<field name="AC" start="18" end="18"/>)"
    R"(<field name="VIF" start="19" end="19"/>)"
    R"(<field name="VIP" start="20" end="20"/>)"
    R"(<field name="ID" start="21" end="21"/>)"
    "</flags>"
    R"(<reg name="eax" bitsize="32" type="int32"/>)"
    R"(<reg name="ecx" bitsize="32" type="int32"/>)"
    R"(<reg name="edx" bitsize="32" type="int32"/>)"
    R"(<reg name="ebx" bitsize="32" type="int32"/>)"
    R"(<reg name="esp" bitsize="32" type="data_ptr"/>)"
    R"(<reg name="ebp" bitsize="32" type="data_ptr"/>)"
    R"(<reg name="esi" bitsize="32" type="int32"/>)"
    R"(<reg name="edi" bitsize="32" type="int32"/>)"
    R"(<reg name="eip" bitsize="32" type="code_ptr"/>)"
    R"(<reg name="eflags" bitsize="32" type="i386_eflags"/>)"
    R"(<reg name="cs" bitsize="32" type="int32"/>)"
    R"(<reg name="ss" bitsize="32" type="int32"/>)"
    R"(<reg name="ds" bitsize="32" type="int32"/>)"
    R"(<reg name="es" bitsize="32" type="int32"/>)"
    R"(<reg name="fs" bitsize="32" type="int32"/>)"
    R"(<reg name="gs" bitsize="32" type="int32"/>)"
    R"(<reg name="st0" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st1" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st2" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st3" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st4" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st5" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st6" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="st7" bitsize="80" type="i387_ext"/>)"
    R"(<reg name="fctrl" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="fstat" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="ftag" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="fiseg" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="fioff" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="foseg" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="fooff" bitsize="32" type="int" group="float"/>)"
    R"(<reg name="fop" bitsize="32" type="int" group="float"/>)"
    "</feature>"
    R"(<feature name="org.gnu.gdb.i386.sse">)"
    R"(<vector id="v4f" type="ieee_single" count="4"/>)"
    R"(<vector id="v2d" type="ieee_double" count="2"/>)"
    R"(<vector id="v16i8" type="int8" count="16"/>)"
    R"(<vector id="v8i16" type="int16" count="8"/>)"
    R"(<vector id="v4i32" type="int32" count="4"/>)"
    R"(<vector id="v2i64" type="int64" count="2"/>)"
    R"(<union id="vec128">)"
    R"(<field name="v4_float" type="v4f"/>)"
    R"(<field name="v2_double" type="v2d"/>)"
    R"(<field name="v16_int8" type="v16i8"/>)"
    R"(<field name="v8_int16" type="v8i16"/>)"
    R"(<field name="v4_int32" type="v4i32"/>)"
    R"(<field name="v2_int64" type="v2i64"/>)"
    R"(<field name="uint128" type="uint128"/>)"
    "</union>"
    R"(<flags id="i386_mxcsr" size="4">)"
    R"(<field name="IE" start="0" end="0"/>)"
    R"(<field name="DE" start="1" end="1"/>)"
    R"(<field name="ZE" start="2" end="2"/>)"
    R"(<field name="OE" start="3" end="3"/>)"
    R"(<field name="UE" start="4" end="4"/>)"
    R"(<field name="PE" start="5" end="5"/>)"
    R"(<field name="DAZ" start="6" end="6"/>)"
    R"(<field name="IM" start="7" end="7"/>)"
    R"(<field name="DM" start="8" end="8"/>)"
    R"(<field name="ZM" start="9" end="9"/>)"
    R"(<field name="OM" start="10" end="10"/>)"
    R"(<field name="UM" start="11" end="11"/>)"
    R"(<field name="PM" start="12" end="12"/>)"
    R"(<field name="FZ" start="15" end="15"/>)"
    "</flags>"
    R"(<reg name="xmm0" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm1" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm2" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm3" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm4" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm5" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm6" bitsize="128" type="vec128"/>)"
    R"(<reg name="xmm7" bitsize="128" type="vec128"/>)"
    R"(<reg name="mxcsr" bitsize="32" type="i386_mxcsr" group="vector"/>)"
    "</feature>"
    "</target>";

//! Encodes a 32-bit register value as GDB expects it: 8 hex digits giving the
//! bytes in target (little-endian) order.
std::string EncodeRegisterValue(uint32_t value);

//! Decodes a 32-bit register value sent by GDB in target (little-endian) byte
//! order. The text must be exactly 8 hex digits.
std::optional<uint32_t> DecodeRegisterValue(std::string_view hex);

//! Returns the size in bytes of the given GDB register, or an empty optional
//! if the register does not exist.
std::optional<uint32_t> RegisterSize(uint32_t gdb_index);

//! Returns true if the register is held in the extended (FXSAVE) context.
bool IsFloatContextRegister(uint32_t gdb_index);

//! Encodes a register as it appears in the "g" reply: hex bytes in target
//! order, or "x" digits if the value is unavailable. Returns an empty optional
//! if the register does not exist.
std::optional<std::string> EncodeRegister(
    uint32_t gdb_index, const std::optional<ThreadContext>& context,
    const std::optional<ThreadFloatContext>& float_context);

//! Sets a register from the hex value of a "P" packet. Returns false if the
//! register does not exist or cannot be set, the value is not exactly the
//! register's size, or the context holding the register is unavailable.
bool SetRegister(uint32_t gdb_index, std::string_view hex,
                 std::optional<ThreadContext>& context,
                 std::optional<ThreadFloatContext>& float_context);

//! Builds GDB's full x87 tag word (two bits per physical register) from the
//! abridged FXSAVE tag byte and the register contents.
uint16_t FullTagWord(const ThreadFloatContext& float_context);

//! Converts GDB's full x87 tag word to the abridged FXSAVE tag byte.
uint8_t AbridgedTagWord(uint32_t full_tag_word);

std::string SerializeRegisters(
    const std::optional<ThreadContext>& context,
    const std::optional<ThreadFloatContext>& float_context);

#endif  // XBDM_GDB_BRIDGE_GDB_REGISTERS_H
