// Instantiates the semantics generated from AArch64Semantics.td and the
// opcode-indexed dispatch table (opcode numbers come from the linked LLVM;
// the generated code only knows names).
#include "kraftwerk/Target/AArch64/SemBuilder.h"

#include <mutex>
#include <vector>

using namespace kraftwerk::a64;
using mlir::Value;
using FlagKind = kraftwerk::a64::Flag;
using FlagOp = kraftwerk::mach::FlagOp;

#include "AArch64Semantics.inc"

bool kraftwerk::a64::liftSemantics(SemBuilder &sb, Decoder &dec,
                                   unsigned opcode) {
  using Fn = bool (*)(SemBuilder &);
  static std::vector<Fn> table;
  static std::once_flag once;
  std::call_once(once, [&] {
    table.assign(dec.numOpcodes(), nullptr);
    for (const Entry &e : kEntries)
      if (auto opc = dec.opcodeNamed(e.name))
        table[*opc] = e.fn;
  });
  return opcode < table.size() && table[opcode] && table[opcode](sb);
}
