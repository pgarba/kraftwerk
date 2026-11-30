//===- Lifter.h - x86-64 function lifter -----------------------*- C++ -*-===//

#ifndef KRAFTWERK_TARGET_X86_LIFTER_H
#define KRAFTWERK_TARGET_X86_LIFTER_H

#include "kraftwerk/Support/BinaryImage.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

#include <functional>
#include <map>
#include <set>
#include <vector>

namespace kraftwerk::x86 {

struct LiftOptions {
  /// Upper bound on decoded instructions per function.
  unsigned maxInstructions = 100000;
  /// Also emit `<name>.state(ptr)`, which loads the machine state from a
  /// kraftwerk_x86_state struct, calls the lifted function and stores it back.
  bool emitStateWrapper = false;
  /// If set, instructions without semantics (or that fail to lift) are
  /// reported here and skipped instead of failing the lift. The resulting
  /// function is not meaningful; this is for coverage surveys.
  std::function<void(uint64_t addr, llvm::StringRef mnemonic,
                     llvm::StringRef text, llvm::StringRef reason)>
      onUnsupported;

  //===--- Control-flow resolution (see Resolve.h) ----------------------===//
  /// Known targets of indirect jumps (jump instruction address -> targets).
  /// The jump becomes a cf.switch over them whose default edge stays a
  /// mach.jump_indirect, so an incomplete set is never wrong.
  std::map<uint64_t, std::vector<uint64_t>> indirectTargets;
  /// Conditional branches whose condition was proven constant (instruction
  /// address -> taken target). The other side is not decoded; it becomes a
  /// stub block continuing at its address through mach.jump_indirect, so
  /// the lift stays exact even if the proof were wrong.
  std::map<uint64_t, uint64_t> branchTaken;
  /// Decisions in branchTaken whose condition was proven constant for all
  /// inputs (opaque predicates): the jcc becomes an unconditional branch to
  /// the taken side instead of keeping the stub for the other side.
  std::set<uint64_t> branchProven;
  /// Lift proven branches like folded ones (a cond_br and a stub for the
  /// other side), so the resolver can check the proofs again on later,
  /// more complete lifts; the final lift drops the other side.
  bool keepProvenStubs = false;
  /// Lift what cannot be translated as exact stand-ins instead of failing:
  /// undecodable bytes trap (#UD), and code that is unmapped or has no
  /// semantics becomes mach.jump_indirect to its address.
  bool stubUntranslatable = false;

  /// Optional outputs for the resolver.
  struct Info {
    std::map<mlir::Block *, uint64_t> blockAddrs; // first instruction
    std::set<uint64_t> condBranches;              // jcc addresses
    std::set<uint64_t> indirectJumps;             // jmp reg/mem addresses
    std::set<uint64_t> stubs;                     // addresses of stub blocks
    std::map<uint64_t, uint64_t> untaken; // decided jcc -> untaken address
  };
  Info *info = nullptr;
};

/// Lifts the function at `entry` into `module` as `func.func @name`.
/// The signature is (MachineState) -> (MachineState); see MachineState.h.
/// Emits a diagnostic and fails on undecodable or unsupported instructions.
mlir::FailureOr<mlir::func::FuncOp>
liftFunction(mlir::ModuleOp module, const BinaryImage &image, uint64_t entry,
             llvm::StringRef name, const LiftOptions &options = {});

} // namespace kraftwerk::x86

#endif
