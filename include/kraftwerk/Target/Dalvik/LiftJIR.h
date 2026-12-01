//===- LiftJIR.h - `dex` dialect to `jir` -----------------------*- C++ -*-===//

#ifndef KRAFTWERK_TARGET_DALVIK_LIFTJIR_H
#define KRAFTWERK_TARGET_DALVIK_LIFTJIR_H

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

#include <string>
#include <vector>

namespace kraftwerk::dex {

class ClassOp;
class MethodOp;

/// Splits "(IJLa/B;[I)V" into parameter descriptors and the return type.
bool parseProto(llvm::StringRef proto, std::vector<std::string> &params, std::string &ret);
/// The jir type of a descriptor (V gives a null type).
mlir::Type jirTypeFor(mlir::MLIRContext *ctx, llvm::StringRef desc);

/// Lifts one method into a `func.func` at the end of `into`. Registers
/// become SSA values (block arguments for the live registers at each block
/// entry); exceptions inside try ranges become `jir.dispatch`.
mlir::FailureOr<mlir::func::FuncOp> liftMethod(MethodOp method, mlir::ModuleOp into,
                                                std::string &error);

/// Replaces a branch terminator (cf.br, cf.cond_br, cf.switch, jir.dispatch)
/// by the same branch with new destinations and forwarded operands (one
/// list per successor; a dispatch handler's exception is not in its list).
/// Returns the new terminator.
mlir::Operation *rebuildBranch(mlir::Operation *term, llvm::ArrayRef<mlir::Block *> dests,
                               llvm::ArrayRef<llvm::SmallVector<mlir::Value>> operands);
/// The forwarded operands of each successor of a branch terminator.
llvm::SmallVector<llvm::SmallVector<mlir::Value>> successorOperandLists(mlir::Operation *term);

/// Cleanup after lifting: reference types of block arguments refined from
/// their incoming values, canonicalization and CSE.
mlir::LogicalResult simplifyJIR(mlir::Operation *root);

} // namespace kraftwerk::dex

#endif
