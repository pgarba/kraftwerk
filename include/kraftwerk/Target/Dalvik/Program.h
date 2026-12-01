//===- Program.h - a loaded DEX/APK program ---------------------*- C++ -*-===//
//
// All DEX files of an input imported into one `dex` module, methods lifted
// to jir on demand (cached), static field initial values, and the framework
// class path. This is the program model the deobfuscation passes, the
// command line and Studio share.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_DALVIK_PROGRAM_H
#define KRAFTWERK_TARGET_DALVIK_PROGRAM_H

#include "kraftwerk/Dex/Apk.h"
#include "kraftwerk/Dex/ClassPath.h"
#include "kraftwerk/Dialect/Dex/DexOps.h"
#include "kraftwerk/Target/Dalvik/Deobfuscate.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/OwningOpRef.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace kraftwerk::dex {

class DexProgram {
public:
  /// Loads a .dex or APK/zip and imports every class. `androidJar` names the
  /// framework jar ("" for the newest SDK platform; a missing jar only loses
  /// reflection resolution for framework classes).
  static llvm::Expected<std::unique_ptr<DexProgram>> open(llvm::StringRef path, mlir::MLIRContext &ctx,
                                                          llvm::StringRef androidJar = "");

  mlir::MLIRContext &context() { return ctx; }
  mlir::ModuleOp dexModule() { return *module; }
  const std::vector<LoadedDex> &files() const { return dexFiles; }
  llvm::StringRef path() const { return filePath; }

  /// "Lcls;->name(args)ret" -> the method, or null.
  MethodOp method(llvm::StringRef sym) const { return methods.lookup(sym); }
  ClassOp classOf(llvm::StringRef descriptor) const { return classes.lookup(descriptor); }
  bool isAppClass(llvm::StringRef descriptor) const { return classes.count(descriptor); }

  /// The method lifted and simplified (cached, inside the program's library
  /// module; do not modify it). Null if it has no code or does not lift.
  mlir::func::FuncOp lifted(llvm::StringRef sym, std::string *error = nullptr);

  /// Lifts methods into `into` (a fresh copy each), simplified, and
  /// deobfuscated if asked.
  mlir::LogicalResult liftInto(llvm::ArrayRef<std::string> syms, mlir::ModuleOp into, bool deobfuscate,
                               std::string &error, DeobfuscateStats *stats = nullptr);

  /// liftInto for many methods on `threads` threads (0: all cores): each
  /// method is lifted, simplified and deobfuscated in its own module, and
  /// the functions are moved into `into` in the order of `syms`. Methods
  /// that fail are skipped and reported in `failures`.
  mlir::LogicalResult liftParallel(llvm::ArrayRef<std::string> syms, mlir::ModuleOp into, bool deobfuscate,
                                   std::vector<std::string> &failures, DeobfuscateStats *stats = nullptr,
                                   unsigned threads = 0);

  ProgramModel &model() { return prog; }

private:
  DexProgram(mlir::MLIRContext &ctx) : ctx(ctx) {}
  mlir::MLIRContext &ctx;
  std::string filePath;
  std::vector<LoadedDex> dexFiles;
  mlir::OwningOpRef<mlir::ModuleOp> module, library;
  llvm::StringMap<MethodOp> methods;
  llvm::StringMap<ClassOp> classes;
  llvm::StringMap<mlir::Attribute> staticInit;
  llvm::StringSet<> mutableStatics; ///< static fields written outside their <clinit>
  llvm::StringMap<mlir::func::FuncOp> liftCache;
  llvm::StringMap<std::string> liftErrors;
  std::recursive_mutex liftMu; ///< the cache and the library module
  std::unique_ptr<ClassPath> framework;
  ProgramModel prog;
};

} // namespace kraftwerk::dex

#endif
