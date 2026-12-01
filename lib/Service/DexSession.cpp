//===- DexSession.cpp - a loaded DEX/APK for Kraftwerk Studio -------------===//

#include "kraftwerk/Service/DexSession.h"
#include "kraftwerk/Conversion/JIRToC.h"
#include "kraftwerk/Dex/DexFile.h"
#include "kraftwerk/Service/LiftPipeline.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "kraftwerk/Target/Dalvik/DexImport.h"
#include "kraftwerk/Target/Dalvik/Program.h"

#include "mlir/IR/MLIRContext.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/FileSystem.h"

#include <cstring>
#include <sqlite3.h>

using namespace kraftwerk;
using namespace kraftwerk::dex;

bool DexSession::looksLikeDex(const std::string &path) {
  auto buf = llvm::MemoryBuffer::getFile(path, false, false);
  if (!buf)
    return false;
  llvm::ArrayRef<uint8_t> d(reinterpret_cast<const uint8_t *>((*buf)->getBufferStart()), (*buf)->getBufferSize());
  if (DexFile::hasDexMagic(d))
    return true;
  if (!ZipArchive::hasZipMagic(d))
    return false;
  auto z = ZipArchive::open(std::vector<uint8_t>(d.begin(), d.end()));
  if (!z) {
    llvm::consumeError(z.takeError());
    return false;
  }
  return z->find("classes.dex") != nullptr;
}

llvm::Expected<std::unique_ptr<DexSession>> DexSession::open(const std::string &path) {
  std::unique_ptr<DexSession> s(new DexSession());
  s->filePath = path;
  s->ctx = std::make_unique<mlir::MLIRContext>();
  s->ctx->disableMultithreading();
  auto p = DexProgram::open(path, *s->ctx);
  if (!p)
    return p.takeError();
  s->prog = std::move(*p);
  for (auto cls : s->prog->dexModule().getOps<ClassOp>()) {
    ClassInfo ci;
    ci.descriptor = cls.getName().str();
    ci.access = cls.getAccess();
    if (auto sup = cls.getSuper())
      ci.super = sup->str();
    if (auto src = cls.getSourceFile())
      ci.source = src->str();
    for (auto f : cls.getBody().getOps<FieldOp>())
      ci.fields.push_back({f.getName().str(), f.getType().str()});
    for (auto m : cls.getBody().getOps<MethodOp>())
      ci.methods.push_back({m.getName().str(), m.getProto().str(), m.getAccess(), !m.getBody().empty()});
    s->classList.push_back(std::move(ci));
  }
  s->openDatabase();
  return std::move(s);
}

DexSession::~DexSession() {
  if (db)
    sqlite3_close(db);
}

//===----------------------------------------------------------------------===//
// Project database
//===----------------------------------------------------------------------===//

void DexSession::openDatabase() {
  dbPath = filePath + ".kraftwerk.db";
  if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK) {
    llvm::errs() << dbPath << ": " << sqlite3_errmsg(db) << "\n";
    sqlite3_close(db);
    db = nullptr;
    return;
  }
  sqlite3_busy_timeout(db, 5000);
  char *err = nullptr;
  if (sqlite3_exec(db,
                   "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
                   "CREATE TABLE IF NOT EXISTS dex_names(sym TEXT PRIMARY KEY, name TEXT);"
                   "CREATE TABLE IF NOT EXISTS dex_comments(sym TEXT PRIMARY KEY, text TEXT);"
                   "CREATE TABLE IF NOT EXISTS extra(key TEXT PRIMARY KEY, json TEXT);",
                   nullptr, nullptr, &err) != SQLITE_OK) {
    llvm::errs() << dbPath << ": " << (err ? err : "error") << "\n";
    sqlite3_free(err);
    sqlite3_close(db);
    db = nullptr;
    return;
  }
  auto load = [&](const char *sql, std::map<std::string, std::string> &into) {
    sqlite3_stmt *st = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &st, nullptr);
    while (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char *k = sqlite3_column_text(st, 0), *v = sqlite3_column_text(st, 1);
      if (k && v)
        into[reinterpret_cast<const char *>(k)] = reinterpret_cast<const char *>(v);
    }
    sqlite3_finalize(st);
  };
  load("SELECT sym, name FROM dex_names", userNames);
  load("SELECT sym, text FROM dex_comments", userComments);
  load("SELECT key, json FROM extra", extras);
}

/// Writes (empty value: deletes) one row; called with annMu held.
void DexSession::dbPut(const char *table, const std::string &key, const std::string &value) {
  if (!db)
    return;
  std::string sql = value.empty() ? std::string("DELETE FROM ") + table + " WHERE " +
                                        (std::strcmp(table, "extra") ? "sym" : "key") + "=?"
                                  : std::string("INSERT OR REPLACE INTO ") + table + " VALUES(?,?)";
  sqlite3_stmt *st = nullptr;
  sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr);
  sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
  if (!value.empty())
    sqlite3_bind_text(st, 2, value.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

bool DexSession::knownSymbol(const std::string &sym) {
  llvm::StringRef s(sym);
  auto [cls, member] = s.split("->");
  for (const ClassInfo &c : classList) {
    if (c.descriptor != cls)
      continue;
    if (member.empty())
      return !s.contains("->");
    if (member.contains('(')) {
      for (const MethodInfo &m : c.methods)
        if (m.name + m.proto == member)
          return true;
    } else {
      for (const auto &f : c.fields)
        if (f.first + ":" + f.second == member)
          return true;
    }
    return false;
  }
  return false;
}

std::map<std::string, std::string> DexSession::names() {
  std::lock_guard<std::mutex> g(annMu);
  return userNames;
}

std::map<std::string, std::string> DexSession::comments() {
  std::lock_guard<std::mutex> g(annMu);
  return userComments;
}

std::string DexSession::userName(const std::string &sym) {
  std::lock_guard<std::mutex> g(annMu);
  auto it = userNames.find(sym);
  return it == userNames.end() ? std::string() : it->second;
}

static bool isJavaIdentifier(llvm::StringRef n) {
  if (n.empty() || llvm::isDigit(n[0]))
    return false;
  return llvm::all_of(n, [](char c) { return llvm::isAlnum(c) || c == '_' || c == '$'; });
}

bool DexSession::rename(const std::string &sym, const std::string &name, std::string &error) {
  if (!knownSymbol(sym)) {
    error = "no class, method or field " + sym;
    return false;
  }
  if (!name.empty() && !isJavaIdentifier(name)) {
    error = "not a Java identifier: " + name;
    return false;
  }
  if (llvm::StringRef(sym).contains("-><init>(") || llvm::StringRef(sym).contains("-><clinit>(")) {
    error = "constructors and class initializers take the class's name";
    return false;
  }
  {
    std::lock_guard<std::mutex> g(annMu);
    if (name.empty())
      userNames.erase(sym);
    else
      userNames[sym] = name;
    dbPut("dex_names", sym, name);
  }
  dropJavaViews();
  return true;
}

/// Names and comments are printed into the pseudo-Java views.
void DexSession::dropJavaViews() {
  std::lock_guard<std::mutex> g(mu);
  for (auto it = cache.begin(); it != cache.end();)
    it = llvm::StringRef(it->first).contains("\njava") ? cache.erase(it) : std::next(it);
}

bool DexSession::setComment(const std::string &sym, const std::string &text, std::string &error) {
  if (!knownSymbol(sym)) {
    error = "no class, method or field " + sym;
    return false;
  }
  {
    std::lock_guard<std::mutex> g(annMu);
    if (text.empty())
      userComments.erase(sym);
    else
      userComments[sym] = text;
    dbPut("dex_comments", sym, text);
  }
  dropJavaViews();
  return true;
}

std::string DexSession::extra(const std::string &key) {
  std::lock_guard<std::mutex> g(annMu);
  auto it = extras.find(key);
  return it == extras.end() ? std::string() : it->second;
}

void DexSession::setExtra(const std::string &key, const std::string &json) {
  std::lock_guard<std::mutex> g(annMu);
  extras[key] = json;
  dbPut("extra", key, json);
}

std::string DexSession::format() const {
  return prog->files().size() == 1 && prog->files()[0].entryName.empty() ? "DEX" : "APK";
}

unsigned DexSession::dexFiles() const { return unsigned(prog->files().size()); }

unsigned DexSession::methodCount() const {
  unsigned n = 0;
  for (const ClassInfo &c : classList)
    n += unsigned(c.methods.size());
  return n;
}

DexSession::View DexSession::view(const std::string &sym, const std::string &kind, bool deobfuscate) {
  std::lock_guard<std::mutex> g(mu);
  std::string key = sym + "\n" + kind + (deobfuscate ? "\nD" : "");
  auto it = cache.find(key);
  if (it != cache.end())
    return it->second;
  View v;
  MethodOp m = prog->method(sym);
  if (!m) {
    v.error = "no such method: " + sym;
    return v;
  }
  llvm::raw_string_ostream os(v.text);
  if (kind == "dex") {
    m->print(os);
  } else if (kind == "smali") {
    // The method's part of its class's smali.
    std::string all;
    llvm::raw_string_ostream as(all);
    printSmali(m->getParentOfType<ClassOp>(), as);
    std::string head = ".method ";
    size_t pos = 0;
    std::string want = (m.getName() + m.getProto()).str();
    while ((pos = all.find(head, pos)) != std::string::npos) {
      size_t eol = all.find('\n', pos);
      llvm::StringRef line = llvm::StringRef(all).slice(pos, eol);
      if (line.ends_with(" " + want) || line == ".method " + want) {
        size_t end = all.find(".end method", pos);
        os << all.substr(pos, end == std::string::npos ? std::string::npos : end + 11 - pos) << "\n";
        break;
      }
      pos = eol;
    }
  } else if (kind == "java" || kind == "jir" || kind == "jni" || kind == "llvm" || kind == "llvm-opt") {
    if (m.getBody().empty()) {
      v.error = m->hasAttr("dex.error") ? m->getAttrOfType<mlir::StringAttr>("dex.error").getValue().str()
                                        : "the method has no code (abstract or native)";
    } else {
      mlir::OwningOpRef<mlir::ModuleOp> out = mlir::ModuleOp::create(mlir::UnknownLoc::get(ctx.get()));
      std::string err;
      DeobfuscateStats ds;
      if (!prog->lifted(sym, &err)) {
        v.error = err;
      } else if (failed(prog->liftInto({sym}, *out, deobfuscate, err, &ds))) {
        v.error = err;
      } else {
        if (deobfuscate)
          v.stats = std::to_string(ds.strings) + " strings decrypted, " + std::to_string(ds.threaded) +
                    " jumps threaded, " + std::to_string(ds.predicates) + " opaque predicates, " +
                    std::to_string(ds.mbaSimplified) + " MBA simplifications, " + std::to_string(ds.reflective) +
                    " reflective calls resolved";
        if (kind == "jir") {
          out->print(os);
        } else if (kind == "llvm" || kind == "llvm-opt") {
          llvm::LLVMContext llctx;
          std::unique_ptr<llvm::Module> mod;
          std::string e2;
          if (failed(jir::translateToLLVMIR(*out, llctx, mod, e2))) {
            v.error = e2;
          } else {
            std::string ir;
            llvm::raw_string_ostream irs(ir);
            mod->print(irs, nullptr);
            irs.flush();
            if (kind == "llvm") {
              os << ir;
            } else {
              std::string optIR, e3;
              service::compileLLVM(ir, 2, e3, &optIR);
              if (optIR.empty())
                v.error = e3.empty() ? "optimization failed" : e3;
              else
                os << optIR;
            }
          }
        } else if (kind == "jni") {
          std::string e2;
          if (failed(jir::printJNIC(*out, os, e2)))
            v.error = e2;
        } else {
          llvm::StringMap<std::string> names;
          std::string comment;
          {
            std::lock_guard<std::mutex> ga(annMu);
            for (auto &[k, n] : userNames)
              names[k] = n;
            if (auto c = userComments.find(sym); c != userComments.end())
              comment = c->second;
          }
          if (!comment.empty())
            for (llvm::StringRef l : llvm::split(comment, '\n'))
              os << "// " << l << "\n";
          for (auto f : out->getOps<mlir::func::FuncOp>())
            jir::printPseudoJava(f, os, names.empty() ? nullptr : &names,
                                 /*markDecrypted=*/deobfuscate);
        }
      }
    }
  } else {
    v.error = "unknown view " + kind;
  }
  os.flush();
  markDecrypted(v, kind);
  cache[key] = v;
  return v;
}

/// Where the decrypted strings are: the pseudo-Java printer's markers, the
/// JNI C printer's `// decrypted by M: "..."` comments, and in jir the
/// const_string ops that carry `jir.decrypted`.
void DexSession::markDecrypted(View &v, const std::string &kind) {
  if (kind == "java") {
    for (jir::DecryptedMark &m : jir::extractDecryptedMarks(v.text))
      v.marks.push_back({m.line, m.col, m.len, m.method, m.literal});
    return;
  }
  if (kind != "jni" && kind != "jir")
    return;
  unsigned lineNo = 0;
  for (llvm::StringRef l : llvm::split(v.text, '\n')) {
    ++lineNo;
    View::Mark m;
    m.line = lineNo;
    if (kind == "jni") {
      size_t at = l.find("// decrypted by ");
      if (at == llvm::StringRef::npos)
        continue;
      llvm::StringRef rest = l.drop_front(at + 16);
      size_t colon = rest.find(": \"");
      if (colon == llvm::StringRef::npos)
        continue;
      m.method = rest.take_front(colon).str();
      m.col = unsigned(at + 16 + colon + 2);
      m.len = unsigned(l.size() - m.col);
    } else {
      size_t at = l.find("jir.decrypted = \"");
      if (at == llvm::StringRef::npos)
        continue;
      llvm::StringRef rest = l.drop_front(at + 17);
      m.method = rest.take_front(rest.find('"')).str();
      size_t q = l.find('"');
      if (q == llvm::StringRef::npos || q >= at)
        continue;
      size_t q2 = l.find("\" ", q + 1);
      m.col = unsigned(q);
      m.len = unsigned((q2 == llvm::StringRef::npos ? at : q2 + 1) - q);
    }
    m.literal = l.substr(m.col, m.len).str();
    v.marks.push_back(std::move(m));
  }
}

void DexSession::buildIndex() {
  if (indexed)
    return;
  indexed = true;
  for (auto cls : prog->dexModule().getOps<ClassOp>())
    for (auto m : cls.getBody().getOps<MethodOp>()) {
      std::string owner = (cls.getName() + "->" + m.getName() + m.getProto()).str();
      m.walk([&](mlir::Operation *op) {
        auto ref = op->getAttrOfType<mlir::StringAttr>("ref");
        if (!ref)
          return;
        llvm::StringRef name = op->getName().getStringRef();
        int64_t pc = getDexPc(op);
        std::string kind = name.contains("invoke") ? "invoke"
                           : name.contains("const_string") ? "string"
                           : ref.getValue().contains("->") ? "field"
                                                           : "type";
        Ref r{owner, pc, kind, ref.getValue().str()};
        if (kind == "string")
          stringList.push_back(r);
        else
          refIndex.insert({ref.getValue().str(), r});
      });
    }
}

std::vector<DexSession::Ref> DexSession::xrefs(const std::string &ref) {
  std::lock_guard<std::mutex> g(mu);
  buildIndex();
  std::vector<Ref> out;
  auto [b, e] = refIndex.equal_range(ref);
  for (auto it = b; it != e; ++it)
    out.push_back(it->second);
  return out;
}

std::vector<std::string> DexSession::callees(const std::string &sym) {
  std::lock_guard<std::mutex> g(mu);
  std::vector<std::string> out;
  MethodOp m = prog->method(sym);
  if (!m)
    return out;
  m.walk([&](mlir::Operation *op) {
    if (op->getName().getStringRef().contains("invoke"))
      if (auto ref = op->getAttrOfType<mlir::StringAttr>("ref"))
        if (std::find(out.begin(), out.end(), ref.getValue().str()) == out.end())
          out.push_back(ref.getValue().str());
  });
  return out;
}

std::vector<DexSession::Ref> DexSession::strings() {
  std::lock_guard<std::mutex> g(mu);
  buildIndex();
  return stringList;
}
