//===- ProjectPaths.cpp - Where project databases live ----------------------===//

#include "kraftwerk/Service/ProjectPaths.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <mutex>

using namespace llvm;

namespace kraftwerk::service {

namespace {
std::mutex mu;
std::string chosen; // from setProjectDir
bool chosenSet = false;

std::string defaultDirectory() {
  SmallString<256> d;
#ifdef _WIN32
  if (const char *e = getenv("LOCALAPPDATA"))
    d = e;
  else if (!sys::path::home_directory(d))
    return "";
  sys::path::append(d, "kraftwerk", "projects");
#elif defined(__APPLE__)
  if (!sys::path::home_directory(d))
    return "";
  sys::path::append(d, "Library", "Application Support", "kraftwerk",
                    "projects");
#else
  if (const char *e = getenv("XDG_DATA_HOME"); e && *e) {
    d = e;
  } else {
    if (!sys::path::home_directory(d))
      return "";
    sys::path::append(d, ".local", "share");
  }
  sys::path::append(d, "kraftwerk", "projects");
#endif
  return std::string(d);
}

std::string setting() {
  std::lock_guard<std::mutex> g(mu);
  if (chosenSet && !chosen.empty())
    return chosen;
  if (const char *e = getenv("KRAFTWERK_PROJECT_DIR"); e && *e)
    return e;
  return "";
}

/// NAME-HASH: the file name (kept readable) and 16 hex digits of the
/// SHA-256 of its absolute path.
std::string keyOf(StringRef filePath) {
  SmallString<256> abs;
  if (sys::fs::real_path(filePath, abs)) {
    abs = filePath;
    sys::fs::make_absolute(abs);
  }
  std::array<uint8_t, 32> h = SHA256::hash(
      ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(abs.data()),
                        abs.size()));
  std::string name = sys::path::filename(filePath).str();
  if (name.size() > 80)
    name.resize(80);
  return name + "-" + toHex(ArrayRef<uint8_t>(h.data(), 8), /*LowerCase=*/true);
}
} // namespace

void setProjectDir(StringRef dir) {
  std::lock_guard<std::mutex> g(mu);
  chosen = dir.str();
  chosenSet = true;
}

std::string projectDirectory() {
  std::string s = setting();
  if (s == "beside")
    return "";
  return s.empty() ? defaultDirectory() : s;
}

std::string projectDatabasePath(StringRef filePath) {
  std::string beside = filePath.str() + ".kraftwerk.db";
  // Earlier versions kept it next to the file: keep using such a database.
  if (sys::fs::exists(beside))
    return beside;
  std::string dir = projectDirectory();
  if (dir.empty())
    return beside;
  if (std::error_code ec = sys::fs::create_directories(dir)) {
    errs() << "kraftwerk: cannot create the project directory " << dir
           << " (" << ec.message() << "); the project database goes next to "
           << filePath << "\n";
    return beside;
  }
  SmallString<256> p(dir);
  sys::path::append(p, keyOf(filePath) + ".kraftwerk.db");
  return std::string(p);
}

std::string projectDatabasePath(StringRef filePath, StringRef contentHashHex) {
  std::string pathKeyed = projectDatabasePath(filePath);
  // A database for this exact path (or a legacy one beside the file) wins.
  if (contentHashHex.empty() || sys::fs::exists(pathKeyed))
    return pathKeyed;
  // Adoption makes sense only in a shared project directory (the same bytes
  // opened under another path): in "beside the file" mode the database is tied
  // to the path, and scanning the file's own directory would wrongly adopt an
  // unrelated database that happens to sit next to it.
  std::string projDir = projectDirectory();
  if (projDir.empty())
    return pathKeyed;
  // None yet: adopt one recorded for the same bytes, if any. The sidecars sit
  // beside the databases, in the project directory.
  SmallString<256> dir(projDir);
  std::error_code ec;
  for (sys::fs::directory_iterator it(dir, ec), end; it != end && !ec;
       it.increment(ec)) {
    StringRef p = it->path();
    if (!p.ends_with(".kraftwerk.db.sha"))
      continue;
    auto buf = MemoryBuffer::getFile(p);
    if (!buf || (*buf)->getBuffer().trim() != contentHashHex)
      continue;
    std::string db = p.drop_back(4).str(); // strip ".sha"
    if (sys::fs::exists(db))
      return db;
  }
  return pathKeyed;
}

void recordContentHash(StringRef dbPath, StringRef contentHashHex) {
  if (contentHashHex.empty())
    return;
  std::error_code ec;
  raw_fd_ostream os((dbPath + ".sha").str(), ec, sys::fs::OF_None);
  if (!ec)
    os << contentHashHex << "\n";
}

std::string projectDataPath(StringRef filePath, StringRef what) {
  std::string old = filePath.str() + ".kraftwerk-" + what.str();
  if (sys::fs::is_directory(old))
    return old;
  std::string dir = projectDirectory();
  if (dir.empty())
    return old;
  SmallString<256> p(dir);
  sys::path::append(p, keyOf(filePath) + "." + what.str());
  return std::string(p);
}

} // namespace kraftwerk::service
