//===- Passes.h - x86-specific passes on lifted code -----------*- C++ -*-===//
//
// Passes that need the x86 machine-state layout (see MachineState.h).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_X86_PASSES_H
#define KRAFTWERK_TARGET_X86_PASSES_H

#include "kraftwerk/Target/Common/Convention.h"

#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassManager.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/StringRef.h"

#include <functional>
#include <memory>
#include <optional>

namespace kraftwerk {
class BinaryImage;
}

namespace kraftwerk::x86 {

using common::Convention;
using common::ConventionInfo;
using common::conventionInfo;
/// none, sysv or win64 (the conventions of x86-64 code).
inline std::optional<Convention> parseConvention(llvm::StringRef s) {
  auto c = common::parseConvention(s);
  if (c && common::conventionArch(*c).value_or(common::Arch::X86_64) !=
               common::Arch::X86_64)
    return std::nullopt;
  return c;
}

struct PromoteStackOptions {
  Convention convention = Convention::None;
  /// Bytes of stack arguments a callee may read above its return address
  /// (after the Win64 home space). It may write only the home space. Only
  /// used with a convention.
  unsigned stackArgBytes = 64;
  /// Called once per function and run with the function's name, the
  /// outcome ("promoted" or why not) and the number of promoted slots
  /// (statistics for surveys).
  std::function<void(llvm::StringRef function, llvm::StringRef outcome,
                     unsigned slots)>
      onResult;
};

/// Promotes the private stack frame of lifted functions to SSA values: see
/// PromoteStack.cpp.
std::unique_ptr<mlir::Pass>
createPromoteStackPass(const PromoteStackOptions &options = {});

/// Replaces state a calling convention makes dead by mach.undef (returns,
/// call operands, tail calls) and forwards callee-saved registers across
/// calls: see PruneState.cpp.
std::unique_ptr<mlir::Pass> createPruneStatePass(Convention c);
void registerPruneStatePass();

/// Stack promotion plus state pruning under convention `options.convention`
/// (SysV or Win64), with canonicalize/CSE.
void addAbiPipeline(mlir::OpPassManager &pm,
                    const PromoteStackOptions &options);

/// Adds canonicalize/CSE and two rounds of x86-promote-stack to `pm`: the
/// second round sees the branches the first one made foldable (e.g. a stack
/// protector check whose failure call kept a store alive).
void addPromoteStackPipeline(mlir::OpPassManager &pm,
                             const PromoteStackOptions &options);

/// Replaces loads from constant addresses in read-only segments of `image`
/// by the bytes there (little endian). `image` must outlive the pass.
std::unique_ptr<mlir::Pass> createFoldImageLoadsPass(const BinaryImage &image);

void registerX86Passes();

} // namespace kraftwerk::x86

#endif
