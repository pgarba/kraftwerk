//===- JIRToC.h - C output for `jir` ----------------------------*- C++ -*-===//
//
// Two printers over `jir` functions:
//
// - JNI C: compilable C that runs the method through the JNI (field and
//   method IDs cached, Java arithmetic semantics, explicit null, bounds and
//   exception checks). Each method becomes
//     static <ret> kw_<n>(JNIEnv *env, [jobject self,] <params>)
//   and, for the JVM difftest, a dispatcher that unboxes Object[] arguments
//   and boxes the result.
// - Pseudo-C: readable, structured Java-like code (see PseudoJava.cpp).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_CONVERSION_JIRTOC_H
#define KRAFTWERK_CONVERSION_JIRTOC_H

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "llvm/Support/raw_ostream.h"

#include <string>
#include <vector>

namespace kraftwerk::jir {

struct JNIOptions {
  /// Emit `kw_dispatch` and `Java_KwDiff_call` for the JVM difftest.
  bool difftestDispatch = false;
};

/// Prints the JNI C translation of every jir function in `module`. Fails
/// (with a message in `error`) on ops it cannot translate; the functions
/// translated so far are still printed.
mlir::LogicalResult printJNIC(mlir::ModuleOp module, llvm::raw_ostream &os, std::string &error,
                              const JNIOptions &opts = {});

/// Prints a function as structured Java-like pseudocode.
void printPseudoJava(mlir::func::FuncOp f, llvm::raw_ostream &os);

} // namespace kraftwerk::jir

#endif
