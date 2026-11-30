//===- LLVMMBA.h - Simplify MBAs in LLVM IR by fitting and proving --*- C++ -*-===//
//
// See LLVMMBA.cpp. Needs a build with SiMBA (for Z3); otherwise a no-op.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_LLVMMBA_H
#define KRAFTWERK_SERVICE_LLVMMBA_H

#include "llvm/IR/Module.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace kraftwerk::service {

/// Replaces integer expression cones (one or two inputs) by a simpler form
/// that fits sampled values and is proven equal by Z3. Returns how many
/// were replaced; `examples` collects descriptions.
/// `smallOnly`: only cones whose inputs total at most 16 bits, proven by
/// evaluating every input (exact, no Z3; the always-on readability pass).
unsigned simplifyLLVMMBA(llvm::Module &m,
                         std::vector<std::string> *examples = nullptr,
                         bool smallOnly = false);

/// Exact rewrites for readability: truncated arithmetic narrowed
/// (trunc(x op y) -> trunc x op trunc y for +, -, *, &, |, ^, shl), and a
/// split sign extension (zext(x) + (x < 0 ? -2^w : 0)) made a sext.
unsigned readableCleanups(llvm::Module &m);

/// Branch/select conditions over one input of at most 16 bits (past an
/// extension) that are a single comparison in disguise, found by
/// evaluating every input: x == c, x != c, x < 0, x >= 0.
unsigned simplifySmallConditions(llvm::Module &m);

/// Opaque predicates: 1-bit conditions of branches and selects whose cone
/// (up to eight inputs) gives the same value on all samples and is proven
/// constant by Z3 become that constant. `base` turns debug lines back into
/// addresses for the descriptions. Returns how many were replaced.
unsigned proveConstantConditions(llvm::Module &m,
                                 std::vector<std::string> *examples = nullptr,
                                 uint64_t base = 0);

/// Turns inttoptr(ptrtoint(alloca) + offset) into a getelementptr on the
/// alloca, so LLVM can promote stack slots that are only reached that way
/// (the C view's own stack). Where the alloca's address escapes elsewhere,
/// LLVM still treats it as captured. Returns the number of rewrites.
unsigned fixStackProvenance(llvm::Module &m);

/// SiMBA is not reentrant: every caller (the mach pass, the LLVM-level
/// route, the simplify_mba tool) holds this lock.
std::mutex &simbaMutex();

} // namespace kraftwerk::service

#endif
