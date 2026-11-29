//===- Disassembler.cpp - Instruction listing -----------------------------===//

#include "kraftwerk/Service/Disassembler.h"

#include "llvm/Support/FormatVariadic.h"

#include <algorithm>
#include <deque>

using namespace kraftwerk;
using namespace kraftwerk::service;

Disassembler::Disassembler() {
  ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
  ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
  ZydisFormatterSetProperty(&fmt, ZYDIS_FORMATTER_PROP_FORCE_SIZE, ZYAN_TRUE);
  ZydisFormatterSetProperty(&fmt, ZYDIS_FORMATTER_PROP_HEX_UPPERCASE,
                            ZYAN_FALSE);
  ZydisFormatterSetProperty(&fmt, ZYDIS_FORMATTER_PROP_ADDR_PADDING_ABSOLUTE,
                            ZYDIS_PADDING_DISABLED);
  ZydisFormatterSetProperty(&fmt, ZYDIS_FORMATTER_PROP_ADDR_PADDING_RELATIVE,
                            ZYDIS_PADDING_DISABLED);
}

Insn Disassembler::decode(const BinaryImage &image, uint64_t addr) const {
  Insn out;
  out.addr = addr;
  llvm::ArrayRef<uint8_t> bytes = image.bytesAt(addr);
  ZydisDecodedInstruction insn;
  ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
  if (bytes.empty() ||
      ZYAN_FAILED(ZydisDecoderDecodeFull(&dec, bytes.data(), bytes.size(),
                                         &insn, ops))) {
    out.kind = Insn::Kind::Invalid;
    out.length = 1;
    out.mnemonic = "db";
    if (!bytes.empty()) {
      out.bytes = {bytes[0]};
      out.text = llvm::formatv("db 0x{0:x-2}", bytes[0]).str();
    } else {
      out.text = "?? (unmapped)";
    }
    return out;
  }
  out.length = insn.length;
  out.bytes.assign(bytes.begin(), bytes.begin() + insn.length);
  out.mnemonic = ZydisMnemonicGetString(insn.mnemonic);
  char buf[256];
  if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(
          &fmt, &insn, ops, insn.operand_count_visible, buf, sizeof(buf),
          addr, nullptr)))
    out.text = buf;
  else
    out.text = out.mnemonic;

  bool direct = false;
  for (unsigned i = 0; i < insn.operand_count_visible; ++i) {
    const ZydisDecodedOperand &op = ops[i];
    if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && op.imm.is_relative) {
      ZyanU64 t;
      if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&insn, &op, addr, &t))) {
        out.target = t;
        direct = true;
      }
    } else if (op.type == ZYDIS_OPERAND_TYPE_MEMORY &&
               op.mem.base == ZYDIS_REGISTER_RIP) {
      ZyanU64 t;
      if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&insn, &op, addr, &t)))
        out.memRef = t;
    }
  }
  switch (insn.meta.category) {
  case ZYDIS_CATEGORY_UNCOND_BR:
    out.kind = direct ? Insn::Kind::Jump : Insn::Kind::IndirectJump;
    break;
  case ZYDIS_CATEGORY_COND_BR:
    out.kind = Insn::Kind::CondJump;
    break;
  case ZYDIS_CATEGORY_CALL:
    out.kind = direct ? Insn::Kind::Call : Insn::Kind::IndirectCall;
    break;
  case ZYDIS_CATEGORY_RET:
    out.kind = Insn::Kind::Ret;
    break;
  default:
    if (insn.mnemonic == ZYDIS_MNEMONIC_INT3 ||
        insn.mnemonic == ZYDIS_MNEMONIC_UD2 ||
        insn.mnemonic == ZYDIS_MNEMONIC_HLT)
      out.kind = Insn::Kind::Trap; // ends the path
    break;
  }
  return out;
}

std::vector<Insn> Disassembler::linear(const BinaryImage &image, uint64_t addr,
                                       unsigned count) const {
  std::vector<Insn> out;
  for (unsigned i = 0; i < count; ++i) {
    if (image.bytesAt(addr).empty())
      break;
    Insn in = decode(image, addr);
    addr += in.length;
    out.push_back(std::move(in));
  }
  return out;
}

FunctionExtent Disassembler::walk(const BinaryImage &image, uint64_t entry,
                                  unsigned maxInstructions) const {
  FunctionExtent ext;
  ext.entry = entry;
  ext.end = entry;
  std::deque<uint64_t> work{entry};
  while (!work.empty()) {
    uint64_t a = work.front();
    work.pop_front();
    while (!ext.instructions.count(a)) {
      if (!image.isExecutable(a))
        break;
      if (ext.instructions.size() >= maxInstructions) {
        ext.truncated = true;
        return ext;
      }
      Insn in = decode(image, a);
      ext.instructions.insert(a);
      ext.end = std::max(ext.end, a + in.length);
      if (in.kind == Insn::Kind::Call && in.target)
        ext.calls.insert(*in.target);
      if ((in.kind == Insn::Kind::Jump || in.kind == Insn::Kind::CondJump) &&
          in.target) {
        if (*in.target != entry &&
            std::binary_search(image.functions().begin(),
                               image.functions().end(), *in.target))
          ext.tailCalls.insert(*in.target);
        else
          work.push_back(*in.target);
      }
      if (in.endsFlow())
        break;
      a += in.length;
    }
  }
  return ext;
}
