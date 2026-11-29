//===- Patcher.h - Recompile lifted functions into the binary --*- C++ -*-===//
//
// Exact-mode binary rewriting for PE images: chosen functions are lifted
// (full machine state, no calling convention), compiled with LLVM into a
// new section, and their entries jump to a trampoline that runs the
// compiled code with the complete register state. Calls out of the lifted
// code run the real callees through a bridge; unresolved jumps and code
// without semantics continue in the original code. Everything else in the
// file stays byte for byte. See docs/webui.md, "Recompiling into the
// binary".
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_PATCHER_H
#define KRAFTWERK_SERVICE_PATCHER_H

#include "kraftwerk/Service/Session.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace kraftwerk::service {

struct PatchOptions {
  std::vector<uint64_t> functions;
  /// Fill the rest of a replaced function's original code with int3 when
  /// nothing outside the function jumps into it.
  bool wipeOriginal = false;
  /// Distance between the original stack pointer and the native stack of
  /// the compiled code (the original code's own frames and its callees
  /// live in between).
  unsigned stackGapKB = 256;
  bool resolve = true;
  /// Run each patched function against the original in the emulator.
  bool verify = true;
  unsigned verifyTrials = 6;
  /// Output path; empty: NAME.kraftwerk.EXT next to the input.
  std::string output;
};

struct PatchedFunction {
  uint64_t addr = 0;
  std::string name;
  /// "patched", "skipped: <why>", "failed: <why>"
  std::string status;
  bool patched = false;
  bool wiped = false;
  uint64_t trampoline = 0; // address of the trampoline in the new section
  /// Verification: "ok (N trials)", "mismatch: ...", "not run"
  std::string verification;
  bool verified = false;
};

struct PatchResult {
  bool ok = false;
  std::string error;
  std::string output;
  uint64_t sectionAddr = 0, sectionSize = 0;
  std::vector<PatchedFunction> functions;
  std::vector<std::string> notes;
  double seconds = 0;
};

/// LLVM IR of the patch module (lifted functions in exact mode, state
/// wrappers, runtime) without building a binary.
std::string exportPatchIR(Session &session, const PatchOptions &options,
                          std::string &error);

PatchResult buildPatchedBinary(Session &session, const PatchOptions &options,
                               const std::atomic<bool> *cancel = nullptr);

} // namespace kraftwerk::service

#endif
