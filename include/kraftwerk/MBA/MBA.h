//===- MBA.h - Mixed boolean-arithmetic simplification ---------*- C++ -*-===//
//
// Expression slices of arith ops are simplified with SiMBA (SiMBACore); see
// lib/MBA/SimplifyMBA.cpp. Only built with -DKRAFTWERK_SIMBA_DIR.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_MBA_MBA_H
#define KRAFTWERK_MBA_MBA_H

#include "mlir/Pass/Pass.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::mba {

struct SimplifyOptions {
  /// Accept only exact results: by construction (linear MBA) or proven by
  /// Z3. With false, results that agree on random inputs are taken too.
  bool requireProof = true;
  /// Smallest expression (nodes) worth simplifying.
  unsigned minNodes = 5;
  /// Largest expression handed to SiMBA.
  unsigned maxNodes = 400;
};

struct SimplifyStats {
  unsigned candidates = 0, simplified = 0, rejected = 0;
  /// The first simplifications as "location: before -> after".
  std::vector<std::string> examples;
  unsigned maxExamples = 0;
};

std::unique_ptr<mlir::Pass>
createSimplifyMBAPass(const SimplifyOptions &options = {},
                      SimplifyStats *stats = nullptr);

void registerMBAPasses();

/// Whether the i1 value `cond`, computed by arith ops (expand mach ops
/// first), is the same for all inputs: evaluated on samples, then proven
/// by Z3. Returns that value, or nullopt if not proven.
std::optional<bool> proveConstantCondition(mlir::Value cond);

} // namespace kraftwerk::mba

#endif
