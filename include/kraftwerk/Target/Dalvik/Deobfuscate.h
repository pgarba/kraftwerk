//===- Deobfuscate.h - deobfuscation passes on `jir` ------------*- C++ -*-===//
//
// Iterated to a fixpoint, each step exact:
//
// - String decryption: calls of app methods with constant arguments are
//   run by a jir interpreter (pure code, a model of String, StringBuilder
//   and arrays, a step budget); a String result replaces the call.
// - Jump threading: an edge into a block that only computes a branch from
//   its arguments, carrying constants, goes straight to the branch target.
//   This removes control-flow flattening (state-machine dispatchers).
// - Opaque predicates: branch conditions proven constant by the MBA prover
//   (Z3), when built with SiMBA.
// - MBA: linear and nonlinear mixed boolean-arithmetic simplified by SiMBA.
// - Reflection: Class.forName / getMethod / getConstructor with constant
//   names followed by invoke / newInstance become direct calls (method
//   signatures from the app or from android.jar).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_DALVIK_DEOBFUSCATE_H
#define KRAFTWERK_TARGET_DALVIK_DEOBFUSCATE_H

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

#include <functional>
#include <string>

namespace kraftwerk::dex {

class ClassPath;

struct DeobfuscateOptions {
  bool strings = true, threading = true, predicates = true, mba = true, reflection = true;
  unsigned maxRounds = 30;
  /// Interpreter budget per call (executed ops).
  unsigned stepBudget = 2000000;
};

struct DeobfuscateStats {
  unsigned strings = 0, threaded = 0, predicates = 0, mbaSimplified = 0, reflective = 0, rounds = 0;
};

/// Access to the rest of the program.
struct ProgramModel {
  /// The jir function of an app method ("Lcls;->m(..)R"), lifted on demand;
  /// null if it is not app code or cannot be lifted.
  std::function<mlir::func::FuncOp(llvm::StringRef)> method;
  /// The initial value of a static field ("Lcls;->f:T") from the class's
  /// static values, or null.
  std::function<mlir::Attribute(llvm::StringRef)> staticInitial;
  /// Whether a class is app code (its <clinit> may be run by the interpreter).
  std::function<bool(llvm::StringRef)> isAppClass;
  /// Whether a static field is written outside its class's <clinit>: its
  /// value at a call is then unknown to the interpreter.
  std::function<bool(llvm::StringRef)> staticMutable;
  ClassPath *framework = nullptr;
};

mlir::LogicalResult deobfuscate(mlir::ModuleOp module, ProgramModel &program,
                                const DeobfuscateOptions &opts, DeobfuscateStats &stats);

} // namespace kraftwerk::dex

#endif
