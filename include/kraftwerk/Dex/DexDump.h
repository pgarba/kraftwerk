//===- DexDump.h - dexdump-compatible listing --------------------*- C++ -*-===//
//
// Prints a DEX file exactly like `dexdump -d` (AOSP art/dexdump), so the
// reader and the instruction decoder can be checked against it byte for byte.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DEX_DEXDUMP_H
#define KRAFTWERK_DEX_DEXDUMP_H

#include "kraftwerk/Dex/DexFile.h"

#include "llvm/Support/raw_ostream.h"

namespace kraftwerk::dex {

/// Dumps dex file `i` of `n` loaded from `fileName` (the "Opened" line names
/// the multidex entry when n > 1). Does not print the "Processing" line.
void dumpDexFile(llvm::raw_ostream &os, const DexFile &dex, llvm::StringRef fileName,
                 size_t i, size_t n);

/// dexdump's string escaping (including its quirk for control characters).
std::string dexdumpEscape(llvm::StringRef s);

} // namespace kraftwerk::dex

#endif
