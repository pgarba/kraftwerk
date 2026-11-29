//===- LLVMMBA.h - Simplify MBAs in LLVM IR by fitting and proving --*- C++ -*-===//
//
// See LLVMMBA.cpp. Needs a build with SiMBA (for Z3); otherwise a no-op.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_LLVMMBA_H
#define KRAFTWERK_SERVICE_LLVMMBA_H

#include "llvm/IR/Module.h"

#include <string>
#include <vector>

namespace kraftwerk::service {

/// Replaces integer expression cones (one or two inputs) by a simpler form
/// that fits sampled values and is proven equal by Z3. Returns how many
/// were replaced; `examples` collects descriptions.
unsigned simplifyLLVMMBA(llvm::Module &m,
                         std::vector<std::string> *examples = nullptr);

/// Turns inttoptr(ptrtoint(alloca) + offset) into a getelementptr on the
/// alloca, so LLVM can promote stack slots that are only reached that way
/// (the C view's own stack). Where the alloca's address escapes elsewhere,
/// LLVM still treats it as captured. Returns the number of rewrites.
unsigned fixStackProvenance(llvm::Module &m);

} // namespace kraftwerk::service

#endif
