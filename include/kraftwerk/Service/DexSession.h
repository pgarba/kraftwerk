//===- DexSession.h - a loaded DEX/APK for Kraftwerk Studio ----*- C++ -*-===//
//
// The DEX counterpart of Session: classes and methods, per-method views
// (structured Java-like pseudocode, smali, jir, JNI C, the dex dialect),
// optionally after deobfuscation, cross references and string literals.
// Requests are serialized (one MLIRContext); views are cached.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_SERVICE_DEXSESSION_H
#define KRAFTWERK_SERVICE_DEXSESSION_H

#include "llvm/Support/Error.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mlir {
class MLIRContext;
}

namespace kraftwerk {
namespace dex {
class DexProgram;
}

class DexSession {
public:
  struct MethodInfo {
    std::string name, proto;
    uint32_t access = 0;
    bool hasCode = false;
  };
  struct ClassInfo {
    std::string descriptor, super, source;
    uint32_t access = 0;
    std::vector<MethodInfo> methods;
    std::vector<std::pair<std::string, std::string>> fields; ///< name, type
  };
  struct View {
    std::string text, error;
    std::string stats; ///< deobfuscation summary
  };
  struct Ref {
    std::string method; ///< "Lcls;->m(..)R"
    int64_t pc;
    std::string kind; ///< invoke, field, string, type
    std::string text; ///< the referenced string (strings) or ref
  };

  /// True for a DEX file or a zip/APK with classes.dex.
  static bool looksLikeDex(const std::string &path);
  static llvm::Expected<std::unique_ptr<DexSession>> open(const std::string &path);
  ~DexSession();

  const std::string &path() const { return filePath; }
  std::string format() const; ///< "DEX" or "APK"
  unsigned dexFiles() const;
  const std::vector<ClassInfo> &classes() const { return classList; }
  unsigned methodCount() const;

  /// `kind`: java, smali, jir, jni, dex.
  View view(const std::string &sym, const std::string &kind, bool deobfuscate);
  /// Places that reference `ref` (a method, field or type descriptor).
  std::vector<Ref> xrefs(const std::string &ref);
  /// Methods called from a method.
  std::vector<std::string> callees(const std::string &sym);
  /// String literals with where they are used.
  std::vector<Ref> strings();

private:
  DexSession() = default;
  void buildIndex();
  std::mutex mu;
  std::string filePath;
  std::unique_ptr<mlir::MLIRContext> ctx;
  std::unique_ptr<dex::DexProgram> prog;
  std::vector<ClassInfo> classList;
  std::map<std::string, View> cache;
  bool indexed = false;
  std::multimap<std::string, Ref> refIndex;
  std::vector<Ref> stringList;
};

} // namespace kraftwerk

#endif
