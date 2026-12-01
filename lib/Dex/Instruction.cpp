//===- Instruction.cpp - Dalvik opcodes and instruction decoding ----------===//

#include "kraftwerk/Dex/Instruction.h"

using namespace kraftwerk::dex;

namespace {

struct Table {
  OpcodeInfo infos[256] = {};
  Table() {
#define KRAFTWERK_DEX_OPCODE(OPC, NAME, OPNAME, FORMAT, INDEX, FLAGS)          \
  infos[OPC] = OpcodeInfo{NAME, OPNAME, Format::FORMAT, IndexKind::INDEX, uint16_t(FLAGS), uint8_t(OPC)};
#include "kraftwerk/Dialect/Dex/DexOpcodes.inc"
#undef KRAFTWERK_DEX_OPCODE
  }
};

int32_t sext(uint32_t v, unsigned bits) {
  return int32_t(v << (32 - bits)) >> (32 - bits);
}

} // namespace

const OpcodeInfo &kraftwerk::dex::getOpcodeInfo(uint8_t opcode) {
  static const Table table;
  return table.infos[opcode];
}

unsigned kraftwerk::dex::formatWidth(Format f) {
  switch (f) {
  case Format::F10x: case Format::F12x: case Format::F11n: case Format::F11x:
  case Format::F10t:
    return 1;
  case Format::F20t: case Format::F22x: case Format::F21t: case Format::F21s:
  case Format::F21h: case Format::F21c: case Format::F23x: case Format::F22b:
  case Format::F22t: case Format::F22s: case Format::F22c:
    return 2;
  case Format::F32x: case Format::F30t: case Format::F31t: case Format::F31i:
  case Format::F31c: case Format::F35c: case Format::F3rc:
    return 3;
  case Format::F45cc: case Format::F4rcc:
    return 4;
  case Format::F51l:
    return 5;
  }
  return 1;
}

int64_t Instruction::literal() const {
  switch (info->format) {
  case Format::F11n: case Format::F21s: case Format::F31i:
    return int32_t(b);
  case Format::F21h:
    if (opcode == 0x15) // const/high16
      return int32_t(b << 16);
    return int64_t(uint64_t(b) << 48);
  case Format::F51l:
    return int64_t(wide);
  case Format::F22b: case Format::F22s:
    return int32_t(c);
  default:
    return 0;
  }
}

int32_t Instruction::branchOffset() const {
  switch (info->format) {
  case Format::F10t: case Format::F20t: case Format::F30t:
    return int32_t(a);
  case Format::F21t: case Format::F31t:
    return int32_t(b);
  case Format::F22t:
    return int32_t(c);
  default:
    return 0;
  }
}

uint32_t Instruction::index() const {
  switch (info->format) {
  case Format::F22c:
    return c;
  default:
    return b;
  }
}

bool kraftwerk::dex::decodeInstruction(llvm::ArrayRef<uint16_t> insns, uint32_t pc,
                                       Instruction &out) {
  if (pc >= insns.size())
    return false;
  out = Instruction();
  out.pc = pc;
  uint16_t i0 = insns[pc];
  out.opcode = i0 & 0xff;
  out.info = &getOpcodeInfo(out.opcode);
  size_t avail = insns.size() - pc;
  auto u = [&](unsigned k) -> uint32_t { return insns[pc + k]; };

  // Payload pseudo-instructions.
  if (out.opcode == 0 && (i0 == kPackedSwitchSignature || i0 == kSparseSwitchSignature ||
                          i0 == kArrayDataSignature)) {
    if (avail < 2)
      return false;
    uint64_t width;
    if (i0 == kPackedSwitchSignature)
      width = 4 + uint64_t(u(1)) * 2;
    else if (i0 == kSparseSwitchSignature)
      width = 2 + uint64_t(u(1)) * 4;
    else {
      if (avail < 4)
        return false;
      uint64_t count = u(2) | (uint64_t(u(3)) << 16);
      width = 4 + (count * u(1) + 1) / 2;
    }
    if (width > avail)
      return false;
    out.payload = i0;
    out.width = uint32_t(width);
    return true;
  }

  if (!out.info->valid())
    return false;
  out.width = formatWidth(out.info->format);
  if (out.width > avail)
    return false;
  uint32_t hi = i0 >> 8;
  switch (out.info->format) {
  case Format::F10x:
    break;
  case Format::F12x:
    out.a = hi & 0xf;
    out.b = hi >> 4;
    break;
  case Format::F11n:
    out.a = hi & 0xf;
    out.b = uint32_t(sext(hi >> 4, 4));
    break;
  case Format::F11x:
    out.a = hi;
    break;
  case Format::F10t:
    out.a = uint32_t(sext(hi, 8));
    break;
  case Format::F20t:
    out.a = uint32_t(sext(u(1), 16));
    break;
  case Format::F22x:
    out.a = hi;
    out.b = u(1);
    break;
  case Format::F21t: case Format::F21s:
    out.a = hi;
    out.b = uint32_t(sext(u(1), 16));
    break;
  case Format::F21h: case Format::F21c:
    out.a = hi;
    out.b = u(1);
    break;
  case Format::F23x:
    out.a = hi;
    out.b = u(1) & 0xff;
    out.c = u(1) >> 8;
    break;
  case Format::F22b:
    out.a = hi;
    out.b = u(1) & 0xff;
    out.c = uint32_t(sext(u(1) >> 8, 8));
    break;
  case Format::F22t: case Format::F22s:
    out.a = hi & 0xf;
    out.b = hi >> 4;
    out.c = uint32_t(sext(u(1), 16));
    break;
  case Format::F22c:
    out.a = hi & 0xf;
    out.b = hi >> 4;
    out.c = u(1);
    break;
  case Format::F32x:
    out.a = u(1);
    out.b = u(2);
    break;
  case Format::F30t:
    out.a = u(1) | (u(2) << 16);
    break;
  case Format::F31t: case Format::F31i: case Format::F31c:
    out.a = hi;
    out.b = u(1) | (u(2) << 16);
    break;
  case Format::F35c: case Format::F45cc: {
    out.a = hi >> 4;
    out.b = u(1);
    uint32_t regs = u(2);
    out.args[0] = regs & 0xf;
    out.args[1] = (regs >> 4) & 0xf;
    out.args[2] = (regs >> 8) & 0xf;
    out.args[3] = regs >> 12;
    out.args[4] = hi & 0xf;
    if (out.info->format == Format::F45cc)
      out.h = u(3);
    if (out.a > 5)
      return false;
    break;
  }
  case Format::F3rc: case Format::F4rcc:
    out.a = hi;
    out.b = u(1);
    out.c = u(2);
    if (out.info->format == Format::F4rcc)
      out.h = u(3);
    break;
  case Format::F51l:
    out.a = hi;
    out.wide = uint64_t(u(1)) | (uint64_t(u(2)) << 16) | (uint64_t(u(3)) << 32) |
               (uint64_t(u(4)) << 48);
    break;
  }
  return true;
}
