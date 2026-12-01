//===- ClassPath.cpp - framework classes from android.jar -----------------===//

#include "kraftwerk/Dex/ClassPath.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"

#include <cstdlib>

using namespace kraftwerk::dex;

std::optional<ClassPath::Class> kraftwerk::dex::parseClassFile(llvm::ArrayRef<uint8_t> d) {
  size_t p = 0;
  bool ok = true;
  auto u1 = [&]() -> uint32_t { if (p + 1 > d.size()) { ok = false; return 0; } return d[p++]; };
  auto u2 = [&]() -> uint32_t { uint32_t a = u1(); return (a << 8) | u1(); };
  auto u4 = [&]() -> uint32_t { uint32_t a = u2(); return (a << 16) | u2(); };
  if (u4() != 0xCAFEBABE)
    return std::nullopt;
  u2(), u2();
  uint32_t n = u2();
  std::vector<std::string> utf8(n);
  std::vector<uint32_t> classIdx(n, 0);
  for (uint32_t i = 1; i < n && ok; ++i) {
    uint32_t tag = u1();
    switch (tag) {
    case 1: {
      uint32_t len = u2();
      if (p + len > d.size()) return std::nullopt;
      utf8[i].assign(reinterpret_cast<const char *>(d.data() + p), len);
      p += len;
      break;
    }
    case 3: case 4: u4(); break;
    case 5: case 6: u4(), u4(); ++i; break;
    case 7: classIdx[i] = u2(); break;
    case 8: case 16: case 19: case 20: u2(); break;
    case 9: case 10: case 11: case 12: case 17: case 18: u2(), u2(); break;
    case 15: u1(), u2(); break;
    default: return std::nullopt;
    }
  }
  auto className = [&](uint32_t i) -> std::string {
    return i < n && classIdx[i] < n ? utf8[classIdx[i]] : std::string();
  };
  ClassPath::Class c;
  c.access = uint16_t(u2());
  c.name = className(u2());
  c.super = className(u2());
  for (uint32_t i = 0, k = u2(); i < k && ok; ++i)
    c.interfaces.push_back(className(u2()));
  auto skipAttrs = [&]() {
    for (uint32_t a = 0, k = u2(); a < k && ok; ++a) {
      u2();
      uint32_t len = u4();
      p += len;
      if (p > d.size()) ok = false;
    }
  };
  for (uint32_t i = 0, k = u2(); i < k && ok; ++i) {
    u2(), u2(), u2();
    skipAttrs();
  }
  for (uint32_t i = 0, k = u2(); i < k && ok; ++i) {
    uint16_t acc = uint16_t(u2());
    uint32_t ni = u2(), di = u2();
    if (ni < n && di < n)
      c.methods.push_back({utf8[ni], utf8[di], acc});
    skipAttrs();
  }
  if (!ok)
    return std::nullopt;
  return c;
}

llvm::Expected<std::unique_ptr<ClassPath>> ClassPath::openJar(llvm::StringRef path) {
  auto buf = llvm::MemoryBuffer::getFile(path, false, false);
  if (!buf)
    return llvm::createStringError(buf.getError(), "%s: cannot read", path.str().c_str());
  std::vector<uint8_t> bytes((*buf)->getBufferStart(), (*buf)->getBufferEnd());
  auto z = ZipArchive::open(std::move(bytes));
  if (!z)
    return z.takeError();
  auto cp = std::make_unique<ClassPath>();
  cp->zip = std::make_unique<ZipArchive>(std::move(*z));
  return std::move(cp);
}

std::string ClassPath::defaultAndroidJar() {
  std::vector<std::string> roots;
  if (const char *h = getenv("ANDROID_HOME")) roots.push_back(h);
  if (const char *h = getenv("ANDROID_SDK_ROOT")) roots.push_back(h);
  if (const char *h = getenv("HOME")) roots.push_back(std::string(h) + "/Android/Sdk");
  for (const std::string &r : roots) {
    std::error_code ec;
    int best = -1;
    std::string bestPath;
    for (llvm::sys::fs::directory_iterator it(r + "/platforms", ec), e; it != e && !ec; it.increment(ec)) {
      llvm::StringRef name = llvm::sys::path::filename(it->path());
      int v = 0;
      if (!name.consume_front("android-") || name.consumeInteger(10, v))
        continue;
      std::string jar = it->path() + "/android.jar";
      if (v > best && llvm::sys::fs::exists(jar))
        best = v, bestPath = jar;
    }
    if (best >= 0)
      return bestPath;
  }
  return "";
}

const ClassPath::Class *ClassPath::find(llvm::StringRef name) {
  auto it = cache.find(name);
  if (it != cache.end())
    return it->second.get();
  std::unique_ptr<Class> c;
  if (const ZipArchive::Entry *e = zip->find((name + ".class").str()))
    if (auto data = zip->extract(*e)) {
      if (auto parsed = parseClassFile(*data))
        c = std::make_unique<Class>(std::move(*parsed));
    } else {
      llvm::consumeError(data.takeError());
    }
  const Class *r = c.get();
  cache[name] = std::move(c);
  return r;
}

std::optional<std::string> ClassPath::resolve(llvm::StringRef cls, llvm::StringRef name,
                                              const std::vector<std::string> &params) {
  std::string want = "(";
  for (const std::string &p : params)
    want += p;
  want += ")";
  std::vector<std::string> work = {cls.str()};
  for (size_t i = 0; i < work.size() && i < 64; ++i) {
    const Class *c = find(work[i]);
    if (!c)
      continue;
    for (const Method &m : c->methods)
      if (m.name == name && llvm::StringRef(m.descriptor).starts_with(want))
        return "L" + c->name + ";->" + m.name + m.descriptor;
    if (!c->super.empty())
      work.push_back(c->super);
    for (const std::string &i2 : c->interfaces)
      work.push_back(i2);
  }
  return std::nullopt;
}
