//===- Instruction.h - Dalvik opcodes and instruction decoding -*- C++ -*-===//
//
// The opcode table is generated from the `Dex_Insn` records in
// include/kraftwerk/Dialect/Dex/DexOps.td (kraftwerk-tblgen -gen-dex-opcodes).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DEX_INSTRUCTION_H
#define KRAFTWERK_DEX_INSTRUCTION_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>

namespace kraftwerk::dex {

/// Instruction formats of the Dalvik spec ("Dalvik bytecode format").
enum class Format : uint8_t {
  F10x, F12x, F11n, F11x, F10t, F20t, F22x, F21t, F21s, F21h, F21c, F23x,
  F22b, F22t, F22s, F22c, F32x, F30t, F31t, F31i, F31c, F35c, F3rc, F45cc,
  F4rcc, F51l,
};

enum class IndexKind : uint8_t {
  None, String, Type, Field, Method, Proto, MethodProto, CallSite, MethodHandle,
};

enum OpcodeFlags : uint16_t {
  Throw = 1 << 0,   ///< may throw
  Return = 1 << 1,  ///< return-*
  Goto = 1 << 2,    ///< unconditional branch
  If = 1 << 3,      ///< conditional branch (taken target, falls through)
  Switch = 1 << 4,  ///< packed/sparse switch (falls through on no match)
  Invoke = 1 << 5,  ///< invoke-*
  Payload = 1 << 6, ///< refers to a payload (switch table, array data)
};

struct OpcodeInfo {
  const char *name;   ///< "add-int/2addr"; nullptr for unused opcodes
  const char *opName; ///< MLIR op name without the dialect ("add_int_2addr")
  Format format;
  IndexKind index;
  uint16_t flags;
  uint8_t opcode;

  bool valid() const { return name != nullptr; }
  /// Execution cannot continue with the next instruction.
  bool endsFlow() const {
    return (flags & (Return | Goto)) || llvm::StringRef(name) == "throw";
  }
};

const OpcodeInfo &getOpcodeInfo(uint8_t opcode);

/// Width in 16-bit code units of an instruction of this format.
unsigned formatWidth(Format f);

/// Payload signatures (the first code unit of a payload pseudo-instruction).
enum : uint16_t {
  kPackedSwitchSignature = 0x0100,
  kSparseSwitchSignature = 0x0200,
  kArrayDataSignature = 0x0300,
};

/// One decoded instruction. Field names follow the spec's vA/vB/vC/vH.
struct Instruction {
  uint32_t pc = 0;    ///< in code units from the start of insns
  uint32_t width = 0; ///< in code units (payloads: their full size)
  uint8_t opcode = 0;
  /// Nonzero for a payload pseudo-instruction (a nop with a signature).
  uint16_t payload = 0;
  const OpcodeInfo *info = nullptr;
  uint32_t a = 0, b = 0, c = 0, h = 0; ///< raw fields (signed ones sign-extended)
  uint64_t wide = 0;                   ///< 51l literal
  uint32_t args[5] = {};               ///< 35c/45cc argument registers (count in a)

  /// The literal of a const/arith-literal instruction, with high16 shifts
  /// applied and sign extension as the opcode defines it.
  int64_t literal() const;
  /// Branch offset (relative to pc) of a branch or payload reference.
  int32_t branchOffset() const;
  /// The constant-pool index (and the proto index of 45cc/4rcc in `h`).
  uint32_t index() const;
};

/// Decodes the instruction at `pc` in `insns`. Fails (returns false) on an
/// unused opcode or a truncated instruction or payload.
bool decodeInstruction(llvm::ArrayRef<uint16_t> insns, uint32_t pc, Instruction &out);

} // namespace kraftwerk::dex

#endif
