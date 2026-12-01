//===- DexImport.h - DEX file to `dex` dialect ------------------*- C++ -*-===//

#ifndef KRAFTWERK_TARGET_DALVIK_DEXIMPORT_H
#define KRAFTWERK_TARGET_DALVIK_DEXIMPORT_H

#include "kraftwerk/Dex/DexFile.h"

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"

#include <functional>

namespace kraftwerk::dex {

class ClassOp;
class MethodOp;

struct ImportOptions {
  /// Classes to import (by descriptor); all if unset.
  std::function<bool(llvm::StringRef)> classFilter;
  /// Methods to import ("name" or "name(proto)"); all if unset. Classes
  /// without a selected method are still imported (fields only).
  std::function<bool(llvm::StringRef name, llvm::StringRef proto)> methodFilter;
};

/// Imports the classes of a DEX file into `module` as `dex.class` ops.
/// Methods whose code cannot be decoded get an empty body and a `dex.error`
/// string attribute; the import itself only fails on a broken file.
mlir::LogicalResult importDexFile(mlir::ModuleOp module, const DexFile &dex,
                                  const ImportOptions &opts = {});

/// Imports one method's code into `method` (whose body must be empty).
mlir::LogicalResult importMethodBody(MethodOp method, const DexFile &dex, uint32_t methodIdx,
                                     uint32_t codeOff, std::string &error);

/// Prints a class as smali (baksmali-like).
void printSmali(ClassOp cls, llvm::raw_ostream &os);

} // namespace kraftwerk::dex

#endif
