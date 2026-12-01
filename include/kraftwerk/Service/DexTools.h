//===- DexTools.h - Agent tools for DEX/APK sessions ------------*- C++ -*-===//
//
// The Studio agent's tools when a DEX or APK is open: classes, methods,
// method views (pseudo-Java, smali, jir, JNI C, LLVM IR; optionally
// deobfuscated), cross references and string literals; names and comments
// saved in the project database.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_DEXTOOLS_H
#define KRAFTWERK_SERVICE_DEXTOOLS_H

#include "kraftwerk/Service/DexSession.h"
#include "kraftwerk/Service/Tools.h"

#include "llvm/Support/JSON.h"

#include <functional>
#include <string>

namespace kraftwerk::service {

struct DexToolContext {
  DexSession &session;
  ResultStore &store;
  /// UI events: "open_method" {sym}, "annotate" {sym, name|comment}.
  std::function<void(const std::string &type, llvm::json::Value data)> emit;
};

/// The tool list in the OpenAI `tools` format.
llvm::json::Array dexToolSchemas();
/// Runs a tool; errors come back as text starting with "error:".
std::string runDexTool(DexToolContext &ctx, llvm::StringRef name, llvm::StringRef argumentsJson);
std::string dexAgentSystemPrompt(DexSession &session);

} // namespace kraftwerk::service

#endif
