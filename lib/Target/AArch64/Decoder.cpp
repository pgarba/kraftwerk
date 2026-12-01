//===- Decoder.cpp - AArch64 decoding through LLVM MC ---------------------===//

#include "kraftwerk/Target/AArch64/Decoder.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrAnalysis.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

#include <mutex>
#include <vector>

extern "C" void LLVMInitializeAArch64TargetInfo();
extern "C" void LLVMInitializeAArch64TargetMC();
extern "C" void LLVMInitializeAArch64Disassembler();

using namespace llvm;
using namespace kraftwerk::a64;

struct Decoder::Impl {
  Triple triple{"aarch64-unknown-linux-gnu"};
  const Target *target = nullptr;
  std::unique_ptr<MCRegisterInfo> mri;
  std::unique_ptr<MCAsmInfo> mai;
  std::unique_ptr<MCSubtargetInfo> sti;
  std::unique_ptr<MCInstrInfo> mii;
  std::unique_ptr<MCContext> ctx;
  std::unique_ptr<MCDisassembler> dis;
  std::unique_ptr<MCInstPrinter> printer;
  std::unique_ptr<MCInstrAnalysis> mia;
  std::vector<RegRef> regs;     // by MC register number
  StringMap<unsigned> opcodes;  // name -> opcode
};

static RegRef classify(StringRef name) {
  RegRef r;
  auto num = [&](StringRef s, unsigned &out) {
    return !s.empty() && !s.getAsInteger(10, out);
  };
  if (name == "SP" || name == "WSP") {
    r.kind = RegRef::SP;
    r.width = name == "SP" ? 64 : 32;
    return r;
  }
  if (name == "XZR" || name == "WZR") {
    r.kind = RegRef::ZR;
    r.width = name == "XZR" ? 64 : 32;
    return r;
  }
  if (name == "FP" || name == "LR") {
    r.kind = RegRef::X;
    r.idx = name == "FP" ? 29 : 30;
    r.width = 64;
    return r;
  }
  unsigned n;
  char c = name.empty() ? 0 : name.front();
  // Vector register tuples (ld1-ld4, st1-st4, tbl): "Q0_Q1", "D30_D31_D0".
  if ((c == 'Q' || c == 'D') && name.contains('_')) {
    llvm::SmallVector<StringRef, 4> parts;
    name.split(parts, '_');
    unsigned first = 0, prev = 0;
    for (unsigned k = 0; k < parts.size(); ++k) {
      RegRef p = classify(parts[k]);
      if (p.kind != RegRef::V || p.width != (c == 'Q' ? 128u : 64u))
        return r;
      if (k == 0)
        first = p.idx;
      else if (p.idx != (prev + 1) % 32)
        return r;
      prev = p.idx;
    }
    r.kind = RegRef::VTuple;
    r.idx = first;
    r.count = unsigned(parts.size());
    r.width = r.count * (c == 'Q' ? 128 : 64);
    return r;
  }
  // Consecutive pairs for casp: "X0_X1", "X28_FP", "FP_LR", "W30_WZR".
  if (name.contains('_')) {
    auto [a, b2] = name.split('_');
    RegRef lo = classify(a), hi = classify(b2);
    bool x = lo.kind == RegRef::X && (hi.kind == RegRef::X || hi.kind == RegRef::ZR) &&
             hi.width == 64;
    bool w = lo.kind == RegRef::W && (hi.kind == RegRef::W || hi.kind == RegRef::ZR) &&
             hi.width == 32;
    bool zr = hi.kind == RegRef::ZR;
    if ((x || w) && ((zr && lo.idx == 30) || (!zr && hi.idx == lo.idx + 1))) {
      r.kind = x ? RegRef::XPair : RegRef::WPair;
      r.idx = lo.idx;
      r.width = x ? 128 : 64;
      r.zrHigh = zr;
    }
    return r;
  }
  if ((c == 'X' || c == 'W') && num(name.drop_front(), n) && n <= 30) {
    r.kind = c == 'X' ? RegRef::X : RegRef::W;
    r.idx = n;
    r.width = c == 'X' ? 64 : 32;
    return r;
  }
  unsigned w = c == 'B' ? 8 : c == 'H' ? 16 : c == 'S' ? 32 : c == 'D' ? 64
               : c == 'Q' ? 128 : 0;
  if (w && num(name.drop_front(), n) && n <= 31) {
    r.kind = RegRef::V;
    r.idx = n;
    r.width = w;
  }
  return r;
}

Decoder::Decoder() : impl(std::make_unique<Impl>()) {
  static std::once_flag once;
  std::call_once(once, [] {
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64Disassembler();
  });
  Impl &m = *impl;
  std::string err;
  m.target = TargetRegistry::lookupTarget(m.triple, err);
  if (!m.target)
    report_fatal_error(Twine("AArch64 target not available: ") + err);
  MCTargetOptions opts;
  m.mri.reset(m.target->createMCRegInfo(m.triple));
  m.mai.reset(m.target->createMCAsmInfo(*m.mri, m.triple, opts));
  m.sti.reset(m.target->createMCSubtargetInfo(m.triple, "generic", "+all"));
  m.mii.reset(m.target->createMCInstrInfo());
  m.ctx = std::make_unique<MCContext>(m.triple, *m.mai, *m.mri,
                                      *m.sti);
  m.dis.reset(m.target->createMCDisassembler(*m.sti, *m.ctx));
  m.printer.reset(m.target->createMCInstPrinter(m.triple, 0, *m.mai, *m.mii,
                                                *m.mri));
  m.printer->setPrintBranchImmAsAddress(true);
  m.mia.reset(m.target->createMCInstrAnalysis(m.mii.get()));
  m.regs.resize(m.mri->getNumRegs());
  for (unsigned r = 1; r < m.mri->getNumRegs(); ++r)
    m.regs[r] = classify(m.mri->getName(r));
  for (unsigned o = 0; o < m.mii->getNumOpcodes(); ++o)
    m.opcodes[m.mii->getName(o)] = o;
}

Decoder::~Decoder() = default;

Decoder &Decoder::get() {
  thread_local Decoder d;
  return d;
}

bool Decoder::decode(ArrayRef<uint8_t> bytes, uint64_t addr, MCInst &inst) {
  if (bytes.size() < 4)
    return false;
  uint64_t size = 0;
  inst.clear();
  auto st = impl->dis->getInstruction(inst, size, bytes.take_front(4), addr,
                                      nulls());
  return st == MCDisassembler::Success && size == 4;
}

std::string Decoder::print(const MCInst &inst, uint64_t addr) {
  std::string s;
  raw_string_ostream os(s);
  impl->printer->printInst(&inst, addr, "", *impl->sti, os);
  StringRef t = StringRef(s).trim();
  std::string out;
  // "\tadd\tx0, x1" -> "add x0, x1"
  bool space = false;
  for (char c : t) {
    if (c == '\t') {
      space = true;
      continue;
    }
    if (space && !out.empty())
      out += ' ';
    space = false;
    out += c;
  }
  return out;
}

StringRef Decoder::opcodeName(unsigned opcode) const {
  return impl->mii->getName(opcode);
}

std::optional<unsigned> Decoder::opcodeNamed(StringRef name) const {
  auto it = impl->opcodes.find(name);
  if (it == impl->opcodes.end())
    return std::nullopt;
  return it->second;
}

unsigned Decoder::numOpcodes() const { return impl->mii->getNumOpcodes(); }

const MCInstrDesc &Decoder::desc(unsigned opcode) const {
  return impl->mii->get(opcode);
}

std::optional<uint64_t> Decoder::branchTarget(const MCInst &inst,
                                              uint64_t addr) const {
  uint64_t t;
  if (impl->mia->evaluateBranch(inst, addr, 4, t))
    return t;
  return std::nullopt;
}

std::optional<uint64_t> Decoder::pcRelativeRef(const MCInst &inst,
                                               uint64_t addr) const {
  StringRef n = opcodeName(inst.getOpcode());
  auto immAt = [&](unsigned i) -> std::optional<int64_t> {
    if (i < inst.getNumOperands() && inst.getOperand(i).isImm())
      return inst.getOperand(i).getImm();
    return std::nullopt;
  };
  if (n == "ADRP")
    if (auto v = immAt(1))
      return (addr & ~0xfffull) + uint64_t(*v) * 4096;
  if (n == "ADR")
    if (auto v = immAt(1))
      return addr + uint64_t(*v);
  // ldr literal: LDRXl, LDRWl, LDRSWl, LDRQl, ..., PRFMl.
  if (n.starts_with("LDR") && n.ends_with("l"))
    if (auto v = immAt(1))
      return addr + uint64_t(*v * 4);
  return std::nullopt;
}

RegRef Decoder::reg(unsigned mcReg) const {
  if (mcReg >= impl->regs.size())
    return {};
  return impl->regs[mcReg];
}

StringRef Decoder::regName(unsigned mcReg) const {
  return impl->mri->getName(mcReg);
}
