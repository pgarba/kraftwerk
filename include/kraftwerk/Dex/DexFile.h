//===- DexFile.h - DEX file reader ------------------------------*- C++ -*-===//
//
// A reader for DEX files (format versions 035-041). Every access is bounds
// checked: malformed files (as protectors produce them) give errors, never
// out-of-bounds reads. The checksum and signature are not verified.
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_DEX_DEXFILE_H
#define KRAFTWERK_DEX_DEXFILE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kraftwerk::dex {

constexpr uint32_t kNoIndex = 0xffffffff;

enum AccessFlags : uint32_t {
  AccPublic = 0x1,
  AccPrivate = 0x2,
  AccProtected = 0x4,
  AccStatic = 0x8,
  AccFinal = 0x10,
  AccSynchronized = 0x20,
  AccVolatile = 0x40,
  AccBridge = 0x40,
  AccTransient = 0x80,
  AccVarargs = 0x80,
  AccNative = 0x100,
  AccInterface = 0x200,
  AccAbstract = 0x400,
  AccStrict = 0x800,
  AccSynthetic = 0x1000,
  AccAnnotation = 0x2000,
  AccEnum = 0x4000,
  AccConstructor = 0x10000,
  AccDeclaredSynchronized = 0x20000,
};

struct Header {
  char version[4] = {}; ///< "035".."041", NUL-terminated
  uint32_t fileSize = 0, headerSize = 0, endianTag = 0;
  uint32_t mapOff = 0;
  uint32_t stringIdsSize = 0, stringIdsOff = 0;
  uint32_t typeIdsSize = 0, typeIdsOff = 0;
  uint32_t protoIdsSize = 0, protoIdsOff = 0;
  uint32_t fieldIdsSize = 0, fieldIdsOff = 0;
  uint32_t methodIdsSize = 0, methodIdsOff = 0;
  uint32_t classDefsSize = 0, classDefsOff = 0;
  uint32_t dataSize = 0, dataOff = 0;
};

struct ProtoId {
  uint32_t shortyIdx, returnTypeIdx, parametersOff;
};
struct FieldId {
  uint16_t classIdx, typeIdx;
  uint32_t nameIdx;
};
struct MethodId {
  uint16_t classIdx, protoIdx;
  uint32_t nameIdx;
};

struct EncodedField {
  uint32_t fieldIdx, access;
};
struct EncodedMethod {
  uint32_t methodIdx, access, codeOff;
};

/// An encoded_value (static values, annotations, call sites).
struct EncodedValue {
  enum Kind : uint8_t {
    Byte = 0x00, Short = 0x02, Char = 0x03, Int = 0x04, Long = 0x06,
    Float = 0x10, Double = 0x11, MethodType = 0x15, MethodHandle = 0x16,
    String = 0x17, Type = 0x18, Field = 0x19, Method = 0x1a, Enum = 0x1b,
    Array = 0x1c, Annotation = 0x1d, Null = 0x1e, Boolean = 0x1f,
  };
  Kind kind = Null;
  /// Integer kinds: the sign- or zero-extended value. Float/Double: the bit
  /// pattern. Index kinds: the index. Boolean: 0 or 1.
  uint64_t bits = 0;
  uint32_t typeIdx = kNoIndex; ///< Annotation: the annotation type
  std::vector<EncodedValue> elements;
  std::vector<uint32_t> names; ///< Annotation: element name string indices
};

struct ClassDef {
  uint32_t classIdx, access, superclassIdx, interfacesOff, sourceFileIdx,
      annotationsOff, classDataOff, staticValuesOff;
  // From class_data_item (empty if classDataOff == 0).
  std::vector<EncodedField> staticFields, instanceFields;
  std::vector<EncodedMethod> directMethods, virtualMethods;
};

struct CatchHandler {
  std::vector<std::pair<uint32_t, uint32_t>> handlers; ///< (type index, address)
  std::optional<uint32_t> catchAll;
};

struct TryItem {
  uint32_t start;
  uint16_t count;
  uint16_t handlerOff; ///< byte offset into the handler list
  CatchHandler handler;
};

struct CodeItem {
  uint32_t offset = 0; ///< file offset of the code_item
  uint16_t registers = 0, ins = 0, outs = 0;
  uint32_t debugInfoOff = 0;
  std::vector<uint16_t> insns;
  std::vector<TryItem> tries;
};

struct PositionEntry {
  uint32_t address, line;
};
struct LocalEntry {
  uint32_t start, end;
  uint16_t reg;
  const char *name = nullptr;       ///< MUTF-8, nullptr if absent
  const char *descriptor = nullptr; ///< nullptr if absent
  const char *signature = nullptr;  ///< nullptr if absent
};

class DexFile {
public:
  /// Parses a DEX image. `location` names it in messages.
  static llvm::Expected<std::unique_ptr<DexFile>> create(std::vector<uint8_t> data,
                                                         std::string location);
  static bool hasDexMagic(llvm::ArrayRef<uint8_t> data);

  const Header &header() const { return hdr; }
  llvm::StringRef location() const { return loc; }
  llvm::ArrayRef<uint8_t> bytes() const { return data; }

  /// Raw MUTF-8 string data (NUL-terminated in the file), or nullptr.
  const char *stringData(uint32_t idx) const;
  /// Type descriptor ("Ljava/lang/String;"), or nullptr.
  const char *typeDescriptor(uint32_t typeIdx) const;
  llvm::StringRef string(uint32_t idx) const {
    const char *s = stringData(idx);
    return s ? llvm::StringRef(s) : llvm::StringRef();
  }
  llvm::StringRef type(uint32_t typeIdx) const {
    const char *s = typeDescriptor(typeIdx);
    return s ? llvm::StringRef(s) : llvm::StringRef();
  }

  const std::vector<ProtoId> &protoIds() const { return protos; }
  const std::vector<FieldId> &fieldIds() const { return fields; }
  const std::vector<MethodId> &methodIds() const { return methods; }
  const std::vector<ClassDef> &classDefs() const { return classes; }
  uint32_t callSiteCount() const { return callSiteIdsSize; }
  uint32_t methodHandleCount() const { return methodHandlesSize; }

  /// A method_handle_item: kind (0 static-put, 1 static-get, 2 instance-put,
  /// 3 instance-get, 4 invoke-static, 5 invoke-instance, 6 invoke-constructor,
  /// 7 invoke-direct, 8 invoke-interface) and the field or method index.
  struct MethodHandleItem {
    uint16_t kind = 0;
    uint16_t ref = 0;
  };
  std::optional<MethodHandleItem> methodHandle(uint32_t idx) const;
  /// "invoke-static Lcls;->m(...)R" / "static-get Lcls;->f:T".
  std::string methodHandleText(uint32_t idx) const;
  /// A call site's encoded array: [bootstrap method handle, name, method
  /// type, extra bootstrap arguments...].
  llvm::Expected<std::vector<EncodedValue>> callSite(uint32_t idx) const;
  /// File offset of a call site's encoded array.
  uint32_t callSiteOffset(uint32_t idx) const;

  /// Parameter type indices of a proto.
  std::vector<uint32_t> protoParameters(uint32_t protoIdx) const;
  /// "(IJLjava/lang/String;)V".
  std::string protoSignature(uint32_t protoIdx) const;
  /// "Lcls;->name(args)ret" and "Lcls;->name:type".
  std::string methodRef(uint32_t methodIdx) const;
  std::string fieldRef(uint32_t fieldIdx) const;

  /// The code item at `off` (from an EncodedMethod).
  llvm::Expected<CodeItem> codeItem(uint32_t off) const;
  /// Static values of a class (encoded_array at staticValuesOff).
  llvm::Expected<std::vector<EncodedValue>> staticValues(const ClassDef &cd) const;
  /// Interfaces of a class as type indices.
  std::vector<uint32_t> interfaces(const ClassDef &cd) const;

  /// Debug info: positions and locals as ART decodes them (locals are
  /// reported when they end). Return false on a malformed stream; entries
  /// reported before the error stay reported.
  bool decodePositions(const CodeItem &code,
                       const std::function<void(const PositionEntry &)> &cb) const;
  bool decodeLocals(const CodeItem &code, bool isStatic, uint32_t methodIdx,
                    const std::function<void(const LocalEntry &)> &cb) const;

private:
  DexFile() = default;
  llvm::Error parse();
  llvm::Error parseClassData(ClassDef &cd);
  bool readValue(size_t &pos, EncodedValue &out, unsigned depth) const;

  std::vector<uint8_t> data;
  std::string loc;
  Header hdr;
  std::vector<uint32_t> stringOffs, typeIds;
  std::vector<ProtoId> protos;
  std::vector<FieldId> fields;
  std::vector<MethodId> methods;
  std::vector<ClassDef> classes;
  uint32_t callSiteIdsSize = 0, callSiteIdsOff = 0;
  uint32_t methodHandlesSize = 0, methodHandlesOff = 0;
};

/// Decodes MUTF-8 into UTF-8. Unpaired surrogates (legal in Java strings)
/// keep their 3-byte form, so the result is WTF-8: lossless, but not always
/// valid UTF-8 (sanitize before handing it to strict consumers).
std::string mutf8ToUtf8(llvm::StringRef s);
/// WTF-8 <-> UTF-16, lossless for unpaired surrogates (unlike LLVM's
/// strict converters, which fail on them). Invalid bytes become U+FFFD.
std::u16string wtf8ToUtf16(llvm::StringRef s);
std::string utf16ToWtf8(const std::u16string &s);

} // namespace kraftwerk::dex

#endif
