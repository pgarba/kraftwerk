//===- MachineState.h - AArch64 machine state layout -----------*- C++ -*-===//
//
// The lifted function signature and every block's arguments are the full
// machine state in this order:
//   x0-x30 (i64), sp (i64), the flags n z c v (i1), v0-v31 (i128),
//   tpidr_el0 (i64), memory.
// W registers are the low halves of the X registers (writes zero the upper
// half); xzr/wzr are not state (reads give 0, writes are dropped). Scalar
// FP/SIMD registers b/h/s/d/q are the low bits of v (writes zero the rest).
// FPCR is not state: FP semantics assume its default (round to nearest, no
// flush to zero, IEEE NaNs), like MXCSR on x86.
// The C struct `kraftwerk_a64_state` (lifted test wrappers) uses the same
// order (StateLayout).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_AARCH64_MACHINESTATE_H
#define KRAFTWERK_TARGET_AARCH64_MACHINESTATE_H

#include "kraftwerk/Dialect/Mach/MachOps.h"
#include "mlir/IR/Value.h"
#include "llvm/ADT/SmallVector.h"

#include <array>
#include <cstdint>

namespace kraftwerk::a64 {

/// x0-x30 and sp, in state order. FP is x29, LR x30.
enum class Reg : unsigned {
  X0, X1, X2, X3, X4, X5, X6, X7, X8, X9, X10, X11, X12, X13, X14, X15,
  X16, X17, X18, X19, X20, X21, X22, X23, X24, X25, X26, X27, X28, X29,
  X30, SP
};

/// The NZCV flags in state order.
enum class Flag : unsigned { N, Z, C, V };

constexpr unsigned kNumXRegs = 31;
constexpr unsigned kNumFlags = 4;
constexpr unsigned kNumVRegs = 32;
constexpr unsigned kSpIdx = kNumXRegs;
constexpr unsigned kFlagIdx0 = kSpIdx + 1;
constexpr unsigned kVIdx0 = kFlagIdx0 + kNumFlags;
constexpr unsigned kTpidrIdx = kVIdx0 + kNumVRegs;
constexpr unsigned kMemIdx = kTpidrIdx + 1;
constexpr unsigned kNumStateValues = kMemIdx + 1;

// Must match the AArch64 layout in Target/Common (ArchState.cpp,
// Convention.cpp).
static_assert(kSpIdx == 31 && kFlagIdx0 == 32 && kVIdx0 == 36 &&
                  kTpidrIdx == 68 && kMemIdx == 69,
              "AArch64 state layout changed: update Target/Common");

/// Condition codes in encoding order.
enum class CondCode { EQ, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE,
                      AL, NV };

/// SSA values of the machine state at one program point.
struct MachineState {
  std::array<mlir::Value, kNumXRegs + 1> x; // x0-x30, sp
  std::array<mlir::Value, kNumFlags> flags;
  std::array<mlir::Value, kNumVRegs> v;
  mlir::Value tpidr;
  mlir::Value mem;

  llvm::SmallVector<mlir::Value> flatten() const;
  static MachineState fromRange(mlir::ValueRange values);
};

/// C layout used by test wrappers: field offsets in bytes.
struct StateLayout {
  static constexpr unsigned x(unsigned i) { return 8 * i; } // incl. sp = 31
  static constexpr unsigned flag(unsigned i) { return 256 + i; }
  static constexpr unsigned v(unsigned i) { return 272 + 16 * i; }
  static constexpr unsigned tpidr = 272 + 16 * kNumVRegs;
  static constexpr unsigned size = tpidr + 8;
};

} // namespace kraftwerk::a64

#endif
