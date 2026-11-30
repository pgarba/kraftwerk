//===- PseudoC.h - Readable C from the C view's LLVM IR ----------*- C++ -*-===//
//
// See PseudoC.cpp (based on remill-ir2c).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_PSEUDOC_H
#define KRAFTWERK_SERVICE_PSEUDOC_H

#include "llvm/IR/Function.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kraftwerk::service {

struct PseudoC {
  std::string text;
  std::vector<uint64_t> lineAddrs; // per line: the instruction address (0: none)
  unsigned unsupported = 0;        // constructs printed as UNSUPPORTED(...)
};

/// `f` (an optimized C-view function) as C; `base` maps its debug lines to
/// addresses (line = address - base + 1).
PseudoC printPseudoC(llvm::Function &f, uint64_t base);

} // namespace kraftwerk::service

#endif
