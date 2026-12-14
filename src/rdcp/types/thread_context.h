#ifndef XBDM_GDB_BRIDGE_THREAD_CONTEXT_H
#define XBDM_GDB_BRIDGE_THREAD_CONTEXT_H

#include <array>
#include <cassert>
#include <cinttypes>
#include <cstring>
#include <iomanip>
#include <optional>
#include <ostream>
#include <vector>

#include "rdcp/rdcp_response_processors.h"
#include "util/optional.h"

struct ThreadContext {
  std::optional<int32_t> ebp;
  std::optional<int32_t> esp;
  std::optional<int32_t> eip;
  std::optional<int32_t> eflags;
  std::optional<int32_t> eax;
  std::optional<int32_t> ebx;
  std::optional<int32_t> ecx;
  std::optional<int32_t> edx;
  std::optional<int32_t> edi;
  std::optional<int32_t> esi;
  std::optional<int32_t> cr0_npx_state;

  void Reset() {
    ebp.reset();
    esp.reset();
    eip.reset();
    eflags.reset();
    eax.reset();
    ebx.reset();
    ecx.reset();
    edx.reset();
    edi.reset();
    esi.reset();
    cr0_npx_state.reset();
  }

  void Parse(const RDCPMapResponse& parsed) {
    ebp = parsed.GetOptionalDWORD("Ebp");
    esp = parsed.GetOptionalDWORD("Esp");
    eip = parsed.GetOptionalDWORD("Eip");
    eflags = parsed.GetOptionalDWORD("EFlags");
    eax = parsed.GetOptionalDWORD("Eax");
    ebx = parsed.GetOptionalDWORD("Ebx");
    ecx = parsed.GetOptionalDWORD("Ecx");
    edx = parsed.GetOptionalDWORD("Edx");
    edi = parsed.GetOptionalDWORD("Edi");
    esi = parsed.GetOptionalDWORD("Esi");
    cr0_npx_state = parsed.GetOptionalDWORD("Cr0NpxState");
  }

  [[nodiscard]] std::string Serialize() const {
    std::string ret;

    char buf[64] = {0};
    if (ebp.has_value()) {
      snprintf(buf, 63, " Ebp=0x%x", ebp.value());
      ret += buf;
    }
    if (esp.has_value()) {
      snprintf(buf, 63, " Esp=0x%x", esp.value());
      ret += buf;
    }
    if (eip.has_value()) {
      snprintf(buf, 63, " Eip=0x%x", eip.value());
      ret += buf;
    }
    if (eflags.has_value()) {
      snprintf(buf, 63, " EFlags=0x%x", eflags.value());
      ret += buf;
    }
    if (eax.has_value()) {
      snprintf(buf, 63, " Eax=0x%x", eax.value());
      ret += buf;
    }
    if (ebx.has_value()) {
      snprintf(buf, 63, " Ebx=0x%x", ebx.value());
      ret += buf;
    }
    if (ecx.has_value()) {
      snprintf(buf, 63, " Ecx=0x%x", ecx.value());
      ret += buf;
    }
    if (edx.has_value()) {
      snprintf(buf, 63, " Edx=0x%x", edx.value());
      ret += buf;
    }
    if (edi.has_value()) {
      snprintf(buf, 63, " Edi=0x%x", edi.value());
      ret += buf;
    }
    if (esi.has_value()) {
      snprintf(buf, 63, " Esi=0x%x", esi.value());
      ret += buf;
    }
    if (cr0_npx_state.has_value()) {
      snprintf(buf, 63, " Cr0NpxState=0x%x", cr0_npx_state.value());
      ret += buf;
    }

    return std::move(ret);
  }

  friend std::ostream& operator<<(std::ostream& os,
                                  const ThreadContext& context) {
    os << std::hex << "";
#define PRINTREG(name, prefix)                                        \
  do {                                                                \
    char buffer[16] = "<N/A>";                                        \
    if (context.name.has_value()) {                                   \
      snprintf(buffer, sizeof(buffer), "0x%X", context.name.value()); \
    }                                                                 \
    os << prefix << #name ": " << buffer;                             \
  } while (0)

    PRINTREG(ebp, "");
    PRINTREG(esp, " ");
    PRINTREG(eip, " ");
    PRINTREG(eflags, " ");
    PRINTREG(eax, " ");
    PRINTREG(ebx, " ");
    PRINTREG(ecx, " ");
    PRINTREG(edx, " ");
    PRINTREG(edi, " ");
    PRINTREG(esi, " ");
    PRINTREG(cr0_npx_state, " ");

#undef PRINTREG
    return os << std::dec;
  }
};

/**
 * Extended (x87 FPU and SSE) thread state, exchanged with XBDM through
 * "getextcontext" and "setcontext ext=" as the 512-byte FXSAVE image.
 *
 * The raw image is kept so that writing it back preserves every field,
 * including those that are not otherwise interpreted.
 */
struct ThreadFloatContext {
  static constexpr size_t kSize = 512;

  // Offsets of fields within the FXSAVE image.
  static constexpr size_t kControlWordOffset = 0;           // u16
  static constexpr size_t kStatusWordOffset = 2;            // u16
  static constexpr size_t kAbridgedTagWordOffset = 4;       // u8
  static constexpr size_t kOpcodeOffset = 6;                // u16
  static constexpr size_t kInstructionOffsetOffset = 8;     // u32
  static constexpr size_t kInstructionSelectorOffset = 12;  // u16
  static constexpr size_t kOperandOffsetOffset = 16;        // u32
  static constexpr size_t kOperandSelectorOffset = 20;      // u16
  static constexpr size_t kMxcsrOffset = 24;                // u32
  static constexpr size_t kMxcsrMaskOffset = 28;            // u32
  static constexpr size_t kStRegistersOffset = 32;
  static constexpr size_t kStRegisterStride = 16;
  static constexpr size_t kStRegisterSize = 10;
  static constexpr size_t kXmmRegistersOffset = 160;
  static constexpr size_t kXmmRegisterSize = 16;
  static constexpr uint32_t kNumStRegisters = 8;
  static constexpr uint32_t kNumXmmRegisters = 8;

  std::array<uint8_t, kSize> data{};

  //! Loads the FXSAVE image. Returns false if `buffer` is too short.
  bool Parse(const std::vector<char>& buffer) {
    if (buffer.size() < kSize) {
      return false;
    }
    memcpy(data.data(), buffer.data(), kSize);
    return true;
  }

  [[nodiscard]] std::vector<uint8_t> Serialize() const {
    return {data.begin(), data.end()};
  }

  //! Reads a little-endian value of `size` bytes (at most 4) at `offset`.
  [[nodiscard]] uint32_t Read(size_t offset, size_t size) const {
    assert(size <= 4 && offset + size <= kSize);
    uint32_t value = 0;
    for (size_t i = 0; i < size; ++i) {
      value |= static_cast<uint32_t>(data[offset + i]) << (i * 8);
    }
    return value;
  }

  //! Writes the low `size` bytes (at most 4) of `value` at `offset`,
  //! little-endian.
  void Write(size_t offset, size_t size, uint32_t value) {
    assert(size <= 4 && offset + size <= kSize);
    for (size_t i = 0; i < size; ++i) {
      data[offset + i] = static_cast<uint8_t>(value >> (i * 8));
    }
  }

  //! Returns the 10 bytes of ST(index), little-endian.
  [[nodiscard]] const uint8_t* St(uint32_t index) const {
    assert(index < kNumStRegisters);
    return data.data() + kStRegistersOffset + index * kStRegisterStride;
  }
  uint8_t* St(uint32_t index) {
    assert(index < kNumStRegisters);
    return data.data() + kStRegistersOffset + index * kStRegisterStride;
  }

  //! Returns the 16 bytes of XMM<index>, little-endian.
  [[nodiscard]] const uint8_t* Xmm(uint32_t index) const {
    assert(index < kNumXmmRegisters);
    return data.data() + kXmmRegistersOffset + index * kXmmRegisterSize;
  }
  uint8_t* Xmm(uint32_t index) {
    assert(index < kNumXmmRegisters);
    return data.data() + kXmmRegistersOffset + index * kXmmRegisterSize;
  }

  friend std::ostream& operator<<(std::ostream& os,
                                  const ThreadFloatContext& context) {
    auto print_bytes = [&os](const uint8_t* bytes, size_t size) {
      // Most significant byte first.
      for (size_t i = size; i > 0; --i) {
        os << std::setw(2) << std::setfill('0')
           << static_cast<uint32_t>(bytes[i - 1]);
      }
    };

    os << std::hex << "control: " << context.Read(kControlWordOffset, 2)
       << " status: " << context.Read(kStatusWordOffset, 2)
       << " abridged_tag: " << context.Read(kAbridgedTagWordOffset, 1)
       << " opcode: " << context.Read(kOpcodeOffset, 2)
       << " instruction: " << context.Read(kInstructionSelectorOffset, 2) << ":"
       << context.Read(kInstructionOffsetOffset, 4)
       << " operand: " << context.Read(kOperandSelectorOffset, 2) << ":"
       << context.Read(kOperandOffsetOffset, 4)
       << " mxcsr: " << context.Read(kMxcsrOffset, 4);
    for (uint32_t i = 0; i < kNumStRegisters; ++i) {
      os << " st" << i << ": ";
      print_bytes(context.St(i), kStRegisterSize);
    }
    for (uint32_t i = 0; i < kNumXmmRegisters; ++i) {
      os << " xmm" << i << ": ";
      print_bytes(context.Xmm(i), kXmmRegisterSize);
    }
    return os << std::dec << std::setfill(' ');
  }
};

#endif  // XBDM_GDB_BRIDGE_THREAD_CONTEXT_H
