//===- FunctionFuzzer.h - Coverage-guided fuzzing of one function ---------===//
//
// Mutates a chosen input region in emulator memory and re-runs a function in a
// loop (via emulateFunction), keeping inputs that reach new basic blocks
// (coverage-guided with the block trace emulate already emits) and reporting
// unique faults with a crash-triage verdict: for each distinct fault, whether
// the faulting address moves with the input (attacker-controlled -> a possible
// read/write primitive) or is fixed (a denial of service). For the agent's
// `fuzz` tool. Needs the Unicorn emulator; without it fuzzFunction reports that.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_FUNCTIONFUZZER_H
#define KRAFTWERK_SERVICE_FUNCTIONFUZZER_H

#include "kraftwerk/Service/FunctionEmulator.h"

#include <cstdint>
#include <string>
#include <vector>

namespace kraftwerk::service {

struct FuzzRequest {
  /// The starting state: entry address, arguments, register overrides, the
  /// base memory and the per-run instruction limit. The input region below is
  /// overwritten each iteration; everything else is held fixed.
  EmulateRequest base;
  /// The region mutated each run. If a `base.memory` block begins at
  /// `inputAddr`, its bytes seed the corpus (and it is taken out of the fixed
  /// base); otherwise the seed is zeros.
  uint64_t inputAddr = 0;
  uint64_t inputLen = 0;
  /// Stop after this many runs or this many seconds, whichever comes first.
  unsigned iterations = 50000;
  unsigned maxSeconds = 10;
  uint64_t seed = 0;
};

struct FuzzCrash {
  EmulateResult::FaultKind fault = EmulateResult::FaultKind::None;
  uint64_t pc = 0;        // where the fault was taken
  uint64_t faultAddr = 0; // the faulting address
  /// The faulting address moved when the input was perturbed: it is a function
  /// of attacker-controlled bytes, not a fixed sentinel.
  bool inputDerived = false;
  unsigned hits = 0;                // how many runs produced this fault
  std::vector<uint8_t> input;       // the region that first triggered it
};

struct FuzzResult {
  unsigned iterations = 0;    // runs actually performed
  unsigned coverageBlocks = 0; // distinct basic blocks reached in all
  unsigned corpusSize = 0;    // inputs kept for reaching new coverage
  std::vector<FuzzCrash> crashes;
  std::string note; // e.g. why it stopped early, or that no emulator is built
};

FuzzResult fuzzFunction(const BinaryImage &image, const FuzzRequest &request);

} // namespace kraftwerk::service

#endif
