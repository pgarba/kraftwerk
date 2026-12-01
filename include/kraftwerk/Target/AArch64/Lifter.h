//===- Lifter.h - AArch64 function lifter ----------------------*- C++ -*-===//

#ifndef KRAFTWERK_TARGET_AARCH64_LIFTER_H
#define KRAFTWERK_TARGET_AARCH64_LIFTER_H

#include "kraftwerk/Support/BinaryImage.h"
#include "kraftwerk/Target/Common/Lifter.h"

#include <memory>

namespace kraftwerk::a64 {

using common::LiftOptions;

/// The AArch64 front end for common::liftFunction.
std::unique_ptr<common::FrontEnd> createFrontEnd(const BinaryImage &image);

/// Lifts the AArch64 function at `entry` into `module` as `func.func @name`.
/// The signature is (MachineState) -> (MachineState); see MachineState.h.
mlir::FailureOr<mlir::func::FuncOp>
liftFunction(mlir::ModuleOp module, const BinaryImage &image, uint64_t entry,
             llvm::StringRef name, const LiftOptions &options = {});

/// MC opcode names in the semantics that the linked LLVM does not know
/// (spelling mistakes in AArch64Semantics.td).
std::vector<std::string> unknownSemanticOpcodes();

} // namespace kraftwerk::a64

#endif
