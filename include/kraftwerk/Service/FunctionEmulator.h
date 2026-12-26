//===- FunctionEmulator.h - Run one function in Unicorn --------*- C++ -*-===//
//
// Runs a function of the image from chosen arguments, registers and memory
// and reports what it did: final registers, API calls (PE images run in the
// minimal Windows environment of Emu/WinEnvironment.h), memory writes and
// optionally the executed basic blocks. For the agent's `emulate` tool.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_FUNCTIONEMULATOR_H
#define KRAFTWERK_SERVICE_FUNCTIONEMULATOR_H

#include "kraftwerk/Emu/LoaderEmulator.h"
#include "kraftwerk/Support/BinaryImage.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::service {

/// A captured emulator state: the full register file and the memory that is
/// not the unchanged image (the stack, the scratch buffer and every written
/// range), taken at one program counter during a real run. Replaying from it
/// gives a context-heavy handler the real state it expects (a fat context
/// struct a caller set up), so it can be run or fuzzed standalone.
struct EmuSnapshot {
  uint64_t pc = 0;
  std::vector<std::pair<std::string, uint64_t>> regs;
  std::vector<std::pair<uint64_t, std::vector<uint8_t>>> memory;
};

struct EmulateRequest {
  uint64_t addr = 0;
  /// Integer arguments in the convention's registers (win64 for PE images,
  /// sysv otherwise), then on the stack.
  std::vector<uint64_t> args;
  /// Register overrides by name (rax..r15, rflags).
  std::map<std::string, uint64_t> regs;
  /// Memory to write before running; addresses outside mapped memory get a
  /// fresh mapping. A scratch buffer at `scratch()` is always mapped.
  std::vector<std::pair<uint64_t, std::vector<uint8_t>>> memory;
  uint64_t stopAt = 0;
  uint64_t maxInstructions = 2'000'000;
  bool trace = false;
  unsigned maxTraceBlocks = 20000;
  bool windows = false;
  /// Loader run whose thunk assignments the image's memory already holds.
  const LoaderRun *loader = nullptr;
  const std::atomic<bool> *cancel = nullptr;
  /// Capture a snapshot (into EmulateResult::snapshot) the first time the PC
  /// reaches this address, then stop. 0 disables.
  uint64_t snapshotAt = 0;
  /// Start from this snapshot instead of setting up arguments and a stack: its
  /// memory is written over the mapped image and its registers restored, and
  /// the run begins at its PC (unless `addr` is given). Null disables.
  const EmuSnapshot *restore = nullptr;

  static constexpr uint64_t scratch() { return 0x0000600000000000ull; }
  static constexpr uint64_t scratchSize() { return 0x100000; }
};

struct EmulateResult {
  std::string stopReason;
  bool returned = false;
  uint64_t stoppedAt = 0;
  /// The memory fault that stopped the run, if any (for crash triage).
  enum class FaultKind { None, Read, Write, Fetch };
  FaultKind fault = FaultKind::None;
  uint64_t faultAddr = 0;
  std::vector<std::pair<std::string, uint64_t>> regs; // in a fixed order
  std::vector<std::string> apiLog;
  /// Memory writes outside the stack, merged into ranges, with the final
  /// bytes (at most 64 per range).
  struct Write {
    uint64_t addr = 0, size = 0;
    std::vector<uint8_t> bytes;
  };
  std::vector<Write> writes;
  unsigned stackWrites = 0;
  /// Basic blocks in execution order (first visits), with visit counts.
  std::vector<std::pair<uint64_t, unsigned>> blocks;
  bool traceTruncated = false;
  /// Set when EmulateRequest::snapshotAt was reached (and the run stopped).
  std::shared_ptr<EmuSnapshot> snapshot;
};

llvm::Expected<EmulateResult> emulateFunction(const BinaryImage &image,
                                              const EmulateRequest &request);

} // namespace kraftwerk::service

#endif
