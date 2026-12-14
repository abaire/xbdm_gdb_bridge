#include "gdb_registers.h"

#include <cassert>
#include <cstring>

#include "rdcp/types/thread_context.h"

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

// x87 tag values, as used in the full tag word.
constexpr uint32_t kTagValid = 0;
constexpr uint32_t kTagZero = 1;
constexpr uint32_t kTagSpecial = 2;
constexpr uint32_t kTagEmpty = 3;

void AppendBytes(std::string& output, const uint8_t* bytes, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    output += kHexDigits[bytes[i] >> 4];
    output += kHexDigits[bytes[i] & 0x0F];
  }
}

std::optional<uint8_t> HexDigitValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return std::nullopt;
}

//! Decodes exactly `size` bytes from `hex`, in the order given. `bytes` is
//! left unchanged on failure.
bool DecodeBytes(std::string_view hex, uint8_t* bytes, size_t size) {
  uint8_t decoded[16];
  assert(size <= sizeof(decoded));
  if (hex.size() != size * 2) {
    return false;
  }
  for (size_t i = 0; i < size; ++i) {
    auto high = HexDigitValue(hex[i * 2]);
    auto low = HexDigitValue(hex[i * 2 + 1]);
    if (!high || !low) {
      return false;
    }
    decoded[i] = static_cast<uint8_t>((*high << 4) | *low);
  }
  memcpy(bytes, decoded, size);
  return true;
}

std::optional<int32_t> ThreadContext::* GeneralRegisterField(
    uint32_t gdb_index) {
  switch (gdb_index) {
    case 0:
      return &ThreadContext::eax;
    case 1:
      return &ThreadContext::ecx;
    case 2:
      return &ThreadContext::edx;
    case 3:
      return &ThreadContext::ebx;
    case 4:
      return &ThreadContext::esp;
    case 5:
      return &ThreadContext::ebp;
    case 6:
      return &ThreadContext::esi;
    case 7:
      return &ThreadContext::edi;
    case 8:
      return &ThreadContext::eip;
    case 9:
      return &ThreadContext::eflags;
    default:
      // XBDM does not provide the segment registers.
      return nullptr;
  }
}

//! Describes where an FPU/SSE control register lives in the FXSAVE image.
struct FloatControlField {
  size_t offset;
  size_t size;
  uint32_t mask;
};

std::optional<FloatControlField> FloatControlRegisterField(uint32_t gdb_index) {
  using FC = ThreadFloatContext;
  switch (gdb_index) {
    case kGDBRegisterFctrl:
      return FloatControlField{FC::kControlWordOffset, 2, 0xFFFF};
    case kGDBRegisterFstat:
      return FloatControlField{FC::kStatusWordOffset, 2, 0xFFFF};
    case kGDBRegisterFiseg:
      return FloatControlField{FC::kInstructionSelectorOffset, 2, 0xFFFF};
    case kGDBRegisterFioff:
      return FloatControlField{FC::kInstructionOffsetOffset, 4, 0xFFFFFFFF};
    case kGDBRegisterFoseg:
      return FloatControlField{FC::kOperandSelectorOffset, 2, 0xFFFF};
    case kGDBRegisterFooff:
      return FloatControlField{FC::kOperandOffsetOffset, 4, 0xFFFFFFFF};
    case kGDBRegisterFop:
      // Only the low 11 bits of the opcode are saved.
      return FloatControlField{FC::kOpcodeOffset, 2, 0x07FF};
    case kGDBRegisterMxcsr:
      return FloatControlField{FC::kMxcsrOffset, 4, 0xFFFFFFFF};
    default:
      return std::nullopt;
  }
}

//! Classifies an 80-bit register for the full tag word, as GDB does.
uint32_t ClassifyStRegister(const uint8_t* raw) {
  uint32_t exponent = ((raw[9] & 0x7F) << 8) | raw[8];
  bool integer_bit = (raw[7] & 0x80) != 0;

  if (exponent == 0x7FFF) {
    return kTagSpecial;
  }
  if (exponent == 0) {
    for (int i = 0; i < 8; ++i) {
      if (raw[i]) {
        return kTagSpecial;
      }
    }
    return kTagZero;
  }
  return integer_bit ? kTagValid : kTagSpecial;
}

}  // namespace

std::string EncodeRegisterValue(uint32_t value) {
  uint8_t bytes[4];
  for (int i = 0; i < 4; ++i) {
    bytes[i] = static_cast<uint8_t>(value >> (i * 8));
  }
  std::string ret;
  AppendBytes(ret, bytes, sizeof(bytes));
  return ret;
}

std::optional<uint32_t> DecodeRegisterValue(std::string_view hex) {
  uint8_t bytes[4];
  if (!DecodeBytes(hex, bytes, sizeof(bytes))) {
    return std::nullopt;
  }
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<uint32_t>(bytes[i]) << (i * 8);
  }
  return value;
}

std::optional<uint32_t> RegisterSize(uint32_t gdb_index) {
  if (gdb_index < kGDBRegisterSt0) {
    return 4;
  }
  if (gdb_index <= kGDBRegisterSt7) {
    return ThreadFloatContext::kStRegisterSize;
  }
  if (gdb_index <= kGDBRegisterFop) {
    return 4;
  }
  if (gdb_index <= kGDBRegisterXmm7) {
    return ThreadFloatContext::kXmmRegisterSize;
  }
  if (gdb_index == kGDBRegisterMxcsr) {
    return 4;
  }
  return std::nullopt;
}

bool IsFloatContextRegister(uint32_t gdb_index) {
  return gdb_index >= kGDBRegisterSt0 && gdb_index < kGDBRegisterCount;
}

uint16_t FullTagWord(const ThreadFloatContext& float_context) {
  auto abridged =
      float_context.Read(ThreadFloatContext::kAbridgedTagWordOffset, 1);
  auto top =
      (float_context.Read(ThreadFloatContext::kStatusWordOffset, 2) >> 11) & 7;

  uint32_t tag_word = 0;
  for (uint32_t physical = 0; physical < 8; ++physical) {
    uint32_t tag = kTagEmpty;
    if (abridged & (1 << physical)) {
      // FXSAVE stores the registers in stack order, ST(0) first.
      tag = ClassifyStRegister(float_context.St((physical - top) & 7));
    }
    tag_word |= tag << (physical * 2);
  }
  return static_cast<uint16_t>(tag_word);
}

uint8_t AbridgedTagWord(uint32_t full_tag_word) {
  uint8_t abridged = 0;
  for (uint32_t physical = 0; physical < 8; ++physical) {
    if (((full_tag_word >> (physical * 2)) & 3) != kTagEmpty) {
      abridged |= 1 << physical;
    }
  }
  return abridged;
}

std::optional<std::string> EncodeRegister(
    uint32_t gdb_index, const std::optional<ThreadContext>& context,
    const std::optional<ThreadFloatContext>& float_context) {
  auto size = RegisterSize(gdb_index);
  if (!size) {
    return std::nullopt;
  }
  std::string unavailable(*size * 2, 'x');

  if (!IsFloatContextRegister(gdb_index)) {
    auto field = GeneralRegisterField(gdb_index);
    if (!field || !context || !((*context).*field).has_value()) {
      return unavailable;
    }
    return EncodeRegisterValue(static_cast<uint32_t>(*((*context).*field)));
  }

  if (!float_context) {
    return unavailable;
  }

  std::string ret;
  if (gdb_index <= kGDBRegisterSt7) {
    AppendBytes(ret, float_context->St(gdb_index - kGDBRegisterSt0),
                ThreadFloatContext::kStRegisterSize);
  } else if (gdb_index >= kGDBRegisterXmm0 && gdb_index <= kGDBRegisterXmm7) {
    AppendBytes(ret, float_context->Xmm(gdb_index - kGDBRegisterXmm0),
                ThreadFloatContext::kXmmRegisterSize);
  } else if (gdb_index == kGDBRegisterFtag) {
    ret = EncodeRegisterValue(FullTagWord(*float_context));
  } else {
    auto field = FloatControlRegisterField(gdb_index);
    ret = EncodeRegisterValue(float_context->Read(field->offset, field->size) &
                              field->mask);
  }
  return ret;
}

bool SetRegister(uint32_t gdb_index, std::string_view hex,
                 std::optional<ThreadContext>& context,
                 std::optional<ThreadFloatContext>& float_context) {
  if (!RegisterSize(gdb_index)) {
    return false;
  }

  if (!IsFloatContextRegister(gdb_index)) {
    auto field = GeneralRegisterField(gdb_index);
    auto value = DecodeRegisterValue(hex);
    if (!field || !context || !value) {
      return false;
    }
    (*context).*field = static_cast<int32_t>(*value);
    return true;
  }

  if (!float_context) {
    return false;
  }

  if (gdb_index <= kGDBRegisterSt7) {
    return DecodeBytes(hex, float_context->St(gdb_index - kGDBRegisterSt0),
                       ThreadFloatContext::kStRegisterSize);
  }
  if (gdb_index >= kGDBRegisterXmm0 && gdb_index <= kGDBRegisterXmm7) {
    return DecodeBytes(hex, float_context->Xmm(gdb_index - kGDBRegisterXmm0),
                       ThreadFloatContext::kXmmRegisterSize);
  }

  auto value = DecodeRegisterValue(hex);
  if (!value) {
    return false;
  }
  if (gdb_index == kGDBRegisterFtag) {
    float_context->Write(ThreadFloatContext::kAbridgedTagWordOffset, 1,
                         AbridgedTagWord(*value));
    return true;
  }

  auto field = FloatControlRegisterField(gdb_index);
  auto preserved =
      float_context->Read(field->offset, field->size) & ~field->mask;
  float_context->Write(field->offset, field->size,
                       preserved | (*value & field->mask));
  return true;
}

std::string SerializeRegisters(
    const std::optional<ThreadContext>& context,
    const std::optional<ThreadFloatContext>& float_context) {
  std::string ret;
  for (uint32_t i = 0; i < kGDBRegisterCount; ++i) {
    ret += *EncodeRegister(i, context, float_context);
  }
  return ret;
}
