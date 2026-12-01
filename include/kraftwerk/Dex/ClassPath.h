//===- ClassPath.h - framework classes from android.jar ---------*- C++ -*-===//
//
// Reads class files from a jar (android.jar of the SDK) on demand: names,
// superclasses, interfaces and method signatures. This is what the native
// side gets from the Windows headers: prototypes of platform code.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DEX_CLASSPATH_H
#define KRAFTWERK_DEX_CLASSPATH_H

#include "kraftwerk/Dex/Apk.h"

#include "llvm/ADT/StringMap.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::dex {

class ClassPath {
public:
  struct Method {
    std::string name, descriptor;
    uint16_t access;
  };
  struct Class {
    std::string name, super; ///< internal names ("java/lang/String")
    std::vector<std::string> interfaces;
    std::vector<Method> methods;
    uint16_t access = 0;
  };

  static llvm::Expected<std::unique_ptr<ClassPath>> openJar(llvm::StringRef path);
  /// android.jar of the newest platform in $ANDROID_HOME or ~/Android/Sdk.
  static std::string defaultAndroidJar();

  /// The class with internal name `name`, or nullptr.
  const Class *find(llvm::StringRef name);
  /// A method by name and parameter descriptors, in the class or its
  /// superclasses and interfaces. Returns "Lowner;->name(params)ret".
  std::optional<std::string> resolve(llvm::StringRef cls, llvm::StringRef name,
                                     const std::vector<std::string> &params);

private:
  std::unique_ptr<ZipArchive> zip;
  llvm::StringMap<std::unique_ptr<Class>> cache;
};

/// Parses one class file.
std::optional<ClassPath::Class> parseClassFile(llvm::ArrayRef<uint8_t> data);

} // namespace kraftwerk::dex

#endif
