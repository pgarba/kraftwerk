//===- FunctionFuzzer.cpp - Coverage-guided fuzzing of one function -------===//

#include "kraftwerk/Service/FunctionFuzzer.h"

#include "kraftwerk/Emu/LoaderEmulator.h"

#include "llvm/Support/Error.h"

#include <chrono>
#include <iterator>
#include <map>
#include <random>
#include <set>

using namespace kraftwerk;
using namespace kraftwerk::service;

namespace {

constexpr unsigned kMaxCorpus = 2000;
// Values that tend to sit on a bound or sign boundary.
const uint8_t kInterestingBytes[] = {0x00, 0x01, 0x7f, 0x80, 0xff};
const uint64_t kInterestingWords[] = {0, 1, 2, 3, 4, 8, 0x7f, 0x80, 0xff, 0x100,
                                      0x7fff, 0x8000, 0xffff, 0x7fffffff,
                                      0x80000000, 0xffffffff, ~0ull};

/// One round of "havoc" mutation on a copy of `base` (its length is kept: the
/// region is a fixed window, a size/length field inside it is what matters).
std::vector<uint8_t> havoc(const std::vector<uint8_t> &base, std::mt19937_64 &rng) {
  std::vector<uint8_t> v = base;
  if (v.empty())
    return v;
  unsigned rounds = 1 + (rng() % 6);
  for (unsigned i = 0; i < rounds; ++i) {
    switch (rng() % 4) {
    case 0: // flip a bit
      v[rng() % v.size()] ^= uint8_t(1u << (rng() % 8));
      break;
    case 1: // set an interesting byte
      v[rng() % v.size()] = kInterestingBytes[rng() % std::size(kInterestingBytes)];
      break;
    case 2: // random byte
      v[rng() % v.size()] = uint8_t(rng());
      break;
    case 3: { // overwrite a little-endian window with an interesting word
      unsigned w = 1u << (rng() % 4); // 1,2,4,8
      if (w > v.size())
        w = 1;
      size_t off = rng() % (v.size() - w + 1);
      uint64_t word = kInterestingWords[rng() % std::size(kInterestingWords)];
      for (unsigned b = 0; b < w; ++b)
        v[off + b] = uint8_t(word >> (8 * b));
      break;
    }
    }
  }
  return v;
}

/// Build the emulate request for one run: the fixed base plus the input region.
EmulateRequest withInput(const EmulateRequest &base, uint64_t addr,
                         const std::vector<uint8_t> &bytes) {
  EmulateRequest r = base;
  r.trace = true;
  r.memory.push_back({addr, bytes});
  return r;
}

uint64_t faultKey(const EmulateResult &r) {
  // Bucket the fault address to a page so near-identical crashes collapse.
  return (uint64_t(r.fault) << 62) ^ (r.stoppedAt * 1315423911u) ^
         (r.faultAddr & ~0xfffull);
}

} // namespace

FuzzResult service::fuzzFunction(const BinaryImage &image,
                                 const FuzzRequest &req) {
  FuzzResult out;
  if (!haveEmulator()) {
    out.note = "emulation is not available in this build (no Unicorn)";
    return out;
  }
  if (req.inputLen == 0) {
    out.note = "no input region to mutate (give input.addr and input.len)";
    return out;
  }

  // Seed the corpus: the input block already in base.memory, else zeros. Take
  // that block out of the fixed base so each run supplies its own.
  EmulateRequest base = req.base;
  std::vector<uint8_t> seed(req.inputLen, 0);
  for (auto it = base.memory.begin(); it != base.memory.end(); ++it)
    if (it->first == req.inputAddr) {
      for (size_t i = 0; i < req.inputLen && i < it->second.size(); ++i)
        seed[i] = it->second[i];
      base.memory.erase(it);
      break;
    }

  std::mt19937_64 rng(req.seed);
  std::vector<std::vector<uint8_t>> corpus{seed};
  std::set<uint64_t> coverage;
  std::map<uint64_t, FuzzCrash> crashes;

  auto run = [&](const std::vector<uint8_t> &input) -> EmulateResult {
    auto r = emulateFunction(image, withInput(base, req.inputAddr, input));
    if (!r) {
      // Should not happen past the haveEmulator() check; stop cleanly.
      out.note = "emulator error: " + llvm::toString(r.takeError());
      return EmulateResult{};
    }
    return std::move(*r);
  };

  auto start = std::chrono::steady_clock::now();
  unsigned it = 0;
  for (; it < req.iterations; ++it) {
    if (req.base.cancel && req.base.cancel->load())
      break;
    if ((it & 0x3f) == 0) {
      auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
      if (secs >= req.maxSeconds)
        break;
    }
    std::vector<uint8_t> input = havoc(corpus[rng() % corpus.size()], rng);
    EmulateResult r = run(input);
    if (!out.note.empty() && out.note.rfind("emulator error", 0) == 0)
      break;

    bool newCov = false;
    for (auto &[addr, cnt] : r.blocks)
      newCov |= coverage.insert(addr).second;
    if (newCov && corpus.size() < kMaxCorpus)
      corpus.push_back(input);

    if (r.fault != EmulateResult::FaultKind::None) {
      uint64_t k = faultKey(r);
      auto [ci, inserted] = crashes.try_emplace(k);
      FuzzCrash &c = ci->second;
      if (inserted) {
        c.fault = r.fault;
        c.pc = r.stoppedAt;
        c.faultAddr = r.faultAddr;
        c.input = input;
      }
      ++c.hits;
    }
  }

  // Triage: does the faulting address move when the input is perturbed? If so
  // it is a function of attacker bytes (a possible read/write primitive); if it
  // stays put across perturbations it is a fixed sentinel (a DoS).
  for (auto &[k, c] : crashes) {
    for (unsigned t = 0; t < 12 && !c.inputDerived; ++t) {
      std::vector<uint8_t> perturbed = havoc(c.input, rng);
      EmulateResult r = run(perturbed);
      if (r.fault == c.fault && r.faultAddr != c.faultAddr)
        c.inputDerived = true;
    }
    out.crashes.push_back(c);
  }

  out.iterations = it;
  out.coverageBlocks = unsigned(coverage.size());
  out.corpusSize = unsigned(corpus.size());
  return out;
}
