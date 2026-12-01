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
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>

namespace llvm {
class LLVMContext;
class Module;
} // namespace llvm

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

/// LLVM IR for analysis (see JIRToLLVM.cpp): object operations as calls of
/// declared runtime functions, exceptions explicit. `input` is not changed.
mlir::LogicalResult translateToLLVMIR(mlir::ModuleOp input, llvm::LLVMContext &llctx,
                                      std::unique_ptr<llvm::Module> &out, std::string &error);

/// Prints a function as structured Java-like pseudocode. `names` (optional):
/// user names for class descriptors, methods "Lc;->m(..)R" and fields
/// "Lc;->f:T", printed instead of the names in the DEX.
/// With `markDecrypted`, string literals the deobfuscator decrypted
/// (ConstStringOp with `jir.decrypted`) are wrapped in in-band markers
/// (see extractDecryptedMarks).
void printPseudoJava(mlir::func::FuncOp f, llvm::raw_ostream &os,
                     const llvm::StringMap<std::string> *names = nullptr,
                     bool markDecrypted = false);

/// In-band markers around a decrypted literal:
///   kMarkBegin LITERAL kMarkMid DECRYPTOR-METHOD kMarkEnd
constexpr char kMarkBegin = '\x01', kMarkMid = '\x02', kMarkEnd = '\x03';

/// A decrypted string literal in printed text: 1-based line, 0-based
/// column and length in bytes of the literal, and the decryptor method.
struct DecryptedMark {
  unsigned line = 0, col = 0, len = 0;
  std::string method, literal;
};

/// Removes the markers from `text` and returns where the literals are.
std::vector<DecryptedMark> extractDecryptedMarks(std::string &text);

} // namespace kraftwerk::jir

#endif
