#include "kraftwerk/Support/BinaryImage.h"

#include <set>

#include "llvm/Object/COFF.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/MachO.h"
#include "llvm/Object/ObjectFile.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MemoryBuffer.h"

#include <cstring>

#include <algorithm>

using namespace llvm;
using namespace llvm::object;

namespace kraftwerk {

static void addSection(BinaryImage::Segment &seg, const SectionRef &sec) {
  seg.addr = sec.getAddress();
  seg.executable = sec.isText();
  seg.writable = sec.isData() || sec.isBSS();
  seg.bytes.assign(sec.getSize(), 0);
  if (!sec.isBSS() && !sec.isVirtual())
    if (auto contents = sec.getContents())
      std::copy(contents->begin(), contents->end(), seg.bytes.begin());
}

/// A copy of the PE file `in` with every data directory whose range does
/// not fit in SizeOfImage cleared, or null if nothing needed clearing.
static std::unique_ptr<MemoryBuffer> sanitizePE(const MemoryBuffer &in) {
  StringRef d = in.getBuffer();
  auto rd16 = [&](size_t o) { return support::endian::read16le(d.data() + o); };
  auto rd32 = [&](size_t o) { return support::endian::read32le(d.data() + o); };
  if (d.size() < 0x40 || !d.starts_with("MZ"))
    return nullptr;
  size_t pe = rd32(0x3c);
  if (pe + 24 + 112 > d.size() || d.substr(pe, 4) != StringRef("PE\0\0", 4))
    return nullptr;
  size_t opt = pe + 24;
  bool plus = rd16(opt) == COFF::PE32Header::PE32_PLUS;
  size_t numOff = opt + (plus ? 108 : 92);
  if (numOff + 4 > d.size())
    return nullptr;
  uint32_t sizeOfImage = rd32(opt + 56);
  uint32_t num = std::min<uint32_t>(rd32(numOff), 16);
  auto out = WritableMemoryBuffer::getNewUninitMemBuffer(d.size(),
                                                         in.getBufferIdentifier());
  std::memcpy(out->getBufferStart(), d.data(), d.size());
  bool changed = false;
  for (uint32_t i = 0; i < num; ++i) {
    size_t e = numOff + 4 + 8 * i;
    if (e + 8 > d.size())
      break;
    uint64_t rva = rd32(e), size = rd32(e + 4);
    // The security directory holds a file offset, not an RVA.
    if (i == COFF::CERTIFICATE_TABLE || rva + size <= sizeOfImage)
      continue;
    std::memset(out->getBufferStart() + e, 0, 8);
    changed = true;
  }
  if (!changed)
    return nullptr;
  return out;
}

/// PE function starts: exports and the x64 exception directory (.pdata).
/// Chained unwind entries describe split-off parts of a function (cold code,
/// funclets), not entries, and are skipped.
void BinaryImage::addPEFunctions(BinaryImage &img, const COFFObjectFile &coff) {
  uint64_t base = coff.getImageBase();
  for (const ExportDirectoryEntryRef &e : coff.export_directories()) {
    bool fwd = false;
    uint32_t rva = 0, ordinal = 0;
    StringRef name;
    Export ex;
    if (!errorToBool(e.getSymbolName(name)))
      ex.name = name.str();
    if (!errorToBool(e.getOrdinal(ordinal)))
      ex.ordinal = ordinal;
    if (!errorToBool(e.isForwarder(fwd)) && fwd) {
      StringRef to;
      if (!errorToBool(e.getForwardTo(to)))
        ex.forwarder = to.str();
      img.exportList.push_back(std::move(ex));
      continue;
    }
    if (errorToBool(e.getExportRVA(rva)) || rva == 0)
      continue;
    ex.addr = base + rva;
    img.exportList.push_back(std::move(ex));
    if (!errorToBool(e.getSymbolName(name)) && !name.empty() &&
        img.symbols.try_emplace(name, base + rva).second)
      img.byAddr.push_back({base + rva, name.str()});
    img.funcs.push_back(base + rva);
  }
  const data_directory *dir = coff.getDataDirectory(COFF::EXCEPTION_TABLE);
  if (!dir || dir->Size == 0 || coff.getMachine() != COFF::IMAGE_FILE_MACHINE_AMD64)
    return;
  auto read32 = [&](uint64_t addr) -> std::optional<uint32_t> {
    ArrayRef<uint8_t> b = img.bytesAt(addr);
    if (b.size() < 4)
      return std::nullopt;
    return support::endian::read32le(b.data());
  };
  for (uint32_t off = 0; off + 12 <= dir->Size; off += 12) {
    uint64_t ent = base + dir->RelativeVirtualAddress + off;
    auto begin = read32(ent), unwind = read32(ent + 8);
    if (!begin || !unwind || *begin == 0)
      continue;
    // UNWIND_INFO byte 0: version (3 bits), flags (5 bits).
    ArrayRef<uint8_t> ui = img.bytesAt(base + (*unwind & ~1u));
    if (!ui.empty() && ((ui[0] >> 3) & 0x4 /*UNW_FLAG_CHAININFO*/))
      continue;
    img.funcs.push_back(base + *begin);
  }
}

Expected<BinaryImage> BinaryImage::load(StringRef path) {
  auto buf = MemoryBuffer::getFile(path, /*IsText=*/false,
                                   /*RequiresNullTerminator=*/false);
  if (!buf)
    return errorCodeToError(buf.getError());
  std::unique_ptr<MemoryBuffer> data = std::move(*buf);
  auto parsed = ObjectFile::createObjectFile(data->getMemBufferRef());
  if (!parsed) {
    // Some PE files carry data directories that point outside the image
    // (protectors do this on purpose), which LLVM rejects. Retry with those
    // directories cleared; the loader does not use them.
    std::unique_ptr<MemoryBuffer> fixed = sanitizePE(*data);
    if (!fixed)
      return parsed.takeError();
    consumeError(parsed.takeError());
    data = std::move(fixed);
    parsed = ObjectFile::createObjectFile(data->getMemBufferRef());
    if (!parsed)
      return parsed.takeError();
  }
  std::unique_ptr<ObjectFile> owning = std::move(*parsed);
  ObjectFile *obj = owning.get();

  BinaryImage img;
  switch (obj->getArch()) {
  case Triple::x86_64: img.archKind = Arch::X86_64; break;
  case Triple::aarch64: img.archKind = Arch::AArch64; break;
  default: img.archKind = Arch::Unknown; break;
  }

  // Sections give precise contents and are present in all three formats.
  // Only allocated sections with an address are mapped.
  for (const SectionRef &sec : obj->sections()) {
    if (sec.getAddress() == 0 || sec.getSize() == 0)
      continue;
    if (auto *elf = dyn_cast<ELFObjectFileBase>(obj)) {
      (void)elf;
      if (!(ELFSectionRef(sec).getFlags() & ELF::SHF_ALLOC))
        continue;
    }
    Segment seg;
    addSection(seg, sec);
    if (auto name = sec.getName())
      seg.name = name->str();
    else
      consumeError(name.takeError());
    if (isa<ELFObjectFileBase>(obj)) {
      uint64_t flags = ELFSectionRef(sec).getFlags();
      seg.executable = flags & ELF::SHF_EXECINSTR;
      seg.writable = flags & ELF::SHF_WRITE;
    }
    if (auto *coff = dyn_cast<COFFObjectFile>(obj)) {
      // PE: map the whole virtual size (zero-filled past the raw data) and
      // take permissions from the memory flags; packers and protectors put
      // code in sections without IMAGE_SCN_CNT_CODE.
      const coff_section *cs = coff->getCOFFSection(sec);
      uint32_t ch = cs->Characteristics;
      seg.executable = ch & COFF::IMAGE_SCN_MEM_EXECUTE;
      seg.writable = ch & COFF::IMAGE_SCN_MEM_WRITE;
      if (cs->VirtualSize > seg.bytes.size())
        seg.bytes.resize(cs->VirtualSize, 0);
    }
    img.segs.push_back(std::move(seg));
  }
  std::sort(img.segs.begin(), img.segs.end(),
            [](const Segment &a, const Segment &b) { return a.addr < b.addr; });

  auto addSymbol = [&](const SymbolRef &sym) {
    auto name = sym.getName();
    auto addr = sym.getAddress();
    auto type = sym.getType();
    if (!name || !addr || !type || name->empty() || *addr == 0) {
      consumeError(name.takeError());
      consumeError(addr.takeError());
      consumeError(type.takeError());
      return;
    }
    if (img.symbols.try_emplace(*name, *addr).second)
      img.byAddr.push_back({*addr, name->str()});
    if (*type == SymbolRef::ST_Function)
      img.funcs.push_back(*addr);
  };
  for (const SymbolRef &sym : obj->symbols())
    addSymbol(sym);
  if (auto *elf = dyn_cast<ELFObjectFileBase>(obj))
    for (const SymbolRef &sym : elf->getDynamicSymbolIterators()) {
      addSymbol(sym);
      // Defined global dynamic symbols are the exports.
      Expected<uint32_t> flags = sym.getFlags();
      auto name = sym.getName();
      auto addr = sym.getAddress();
      if (flags && name && addr && *addr && !name->empty() &&
          !(*flags & SymbolRef::SF_Undefined) &&
          (*flags & SymbolRef::SF_Global))
        img.exportList.push_back({name->str(), *addr, 0, ""});
      else {
        if (!flags)
          consumeError(flags.takeError());
        if (!name)
          consumeError(name.takeError());
        if (!addr)
          consumeError(addr.takeError());
      }
    }
  if (auto *coff = dyn_cast<COFFObjectFile>(obj)) {
    addPEFunctions(img, *coff);
    // Import address table slots.
    for (const ImportDirectoryEntryRef &dir : coff->import_directories()) {
      StringRef dll;
      uint32_t iat = 0;
      if (errorToBool(dir.getName(dll)) ||
          errorToBool(dir.getImportAddressTableRVA(iat))) {
        continue;
      }
      uint64_t slot = coff->getImageBase() + iat;
      // Names from the import lookup table: the IAT holds the same name
      // references only until the loader binds it (bound imports, memory
      // dumps, zero-filled IATs); without a lookup table, from the IAT.
      auto symbols = dir.lookup_table_symbols();
      if (symbols.begin() == symbols.end())
        symbols = dir.imported_symbols();
      for (const ImportedSymbolRef &sym : symbols) {
        StringRef name;
        std::string n;
        if (!errorToBool(sym.getSymbolName(name)) && !name.empty()) {
          n = (dll + "!" + name).str();
        } else {
          uint16_t ord = 0;
          (void)errorToBool(sym.getOrdinal(ord));
          n = (dll + "!#" + Twine(ord)).str();
        }
        StringRef fn = StringRef(n).rsplit('!').second;
        if (fn == "VirtualProtect" || fn == "VirtualProtectEx" ||
            fn == "NtProtectVirtualMemory" || fn == "ZwProtectVirtualMemory")
          img.mayProtect = true;
        img.imports[slot] = n;
        slot += coff->getBytesInAddress();
      }
    }
  }
  if (isa<ELFObjectFileBase>(obj)) {
    // GOT slots written by the dynamic linker (JUMP_SLOT, GLOB_DAT).
    for (const SectionRef &sec : obj->sections())
      for (const RelocationRef &r : sec.relocations()) {
        uint64_t type = r.getType();
        if (type != ELF::R_X86_64_JUMP_SLOT && type != ELF::R_X86_64_GLOB_DAT)
          continue;
        auto sym = r.getSymbol();
        if (sym == obj->symbol_end())
          continue;
        auto name = sym->getName();
        if (!name) {
          consumeError(name.takeError());
          continue;
        }
        img.imports[r.getOffset()] = name->str();
      }
  }
  std::sort(img.byAddr.begin(), img.byAddr.end());
  llvm::erase_if(img.funcs, [&](uint64_t a) { return !img.isExecutable(a); });
  llvm::sort(img.funcs);
  img.funcs.erase(std::unique(img.funcs.begin(), img.funcs.end()),
                  img.funcs.end());

  if (auto *elf = dyn_cast<ELFObjectFileBase>(obj)) {
    if (auto start = elf->getStartAddress())
      img.entry = *start;
    else
      consumeError(start.takeError());
  }
  else if (auto *coff = dyn_cast<COFFObjectFile>(obj)) {
    if (const auto *pe = coff->getPE32PlusHeader())
      img.entry = coff->getImageBase() + pe->AddressOfEntryPoint;
    if (img.entry && img.isExecutable(img.entry)) {
      img.funcs.push_back(img.entry);
      llvm::sort(img.funcs);
      img.funcs.erase(std::unique(img.funcs.begin(), img.funcs.end()),
                      img.funcs.end());
    }
  }
  img.addImportThunks();
  return img;
}

unsigned BinaryImage::addImportThunks() {
  if (imports.empty() || archKind != Arch::X86_64)
    return 0;
  // The import a thunk at `a` jumps through: [48] FF 25 disp32.
  auto thunkAt = [&](uint64_t a) -> std::optional<std::string> {
    if (!isExecutable(a))
      return std::nullopt;
    ArrayRef<uint8_t> b = bytesAt(a);
    unsigned p = 0;
    if (b.size() >= 1 && b[0] == 0x48)
      p = 1;
    if (b.size() < p + 6 || b[p] != 0xFF || b[p + 1] != 0x25)
      return std::nullopt;
    int32_t disp = int32_t(uint32_t(b[p + 2]) | uint32_t(b[p + 3]) << 8 |
                           uint32_t(b[p + 4]) << 16 | uint32_t(b[p + 5]) << 24);
    uint64_t slot = a + p + 6 + int64_t(disp);
    auto it = imports.find(slot);
    if (it == imports.end())
      return std::nullopt;
    return it->second;
  };
  std::set<uint64_t> cands(funcs.begin(), funcs.end());
  // Targets of direct calls and jumps (E8/E9 rel32). A byte scan: what
  // matters is that the target is a thunk, which its own bytes decide.
  for (const Segment &sg : segs) {
    if (!sg.executable)
      continue;
    const std::vector<uint8_t> &b = sg.bytes;
    for (size_t i = 0; i + 5 <= b.size(); ++i) {
      if (b[i] != 0xE8 && b[i] != 0xE9)
        continue;
      int32_t rel = int32_t(uint32_t(b[i + 1]) | uint32_t(b[i + 2]) << 8 |
                            uint32_t(b[i + 3]) << 16 | uint32_t(b[i + 4]) << 24);
      uint64_t t = sg.addr + i + 5 + int64_t(rel);
      if (isExecutable(t) && bytesAt(t).size() >= 6) {
        ArrayRef<uint8_t> tb = bytesAt(t);
        if (tb[0] == 0xFF || (tb[0] == 0x48 && tb[1] == 0xFF))
          cands.insert(t);
      }
    }
  }
  unsigned added = 0;
  for (uint64_t a : cands) {
    if (thunks.count(a))
      continue;
    auto imp = thunkAt(a);
    if (!imp)
      continue;
    thunks[a] = *imp;
    ++added;
    if (std::binary_search(funcs.begin(), funcs.end(), a) == false)
      funcs.insert(std::upper_bound(funcs.begin(), funcs.end(), a), a);
    if (symbolAt(a))
      continue; // a real symbol wins
    StringRef base = StringRef(*imp).rsplit('!').second;
    if (base.empty())
      base = *imp;
    std::string name = base.str();
    for (unsigned n = 1; symbols.count(name); ++n)
      name = (base + "_" + Twine(n)).str();
    symbols[name] = a;
    auto pos = std::lower_bound(byAddr.begin(), byAddr.end(),
                                std::make_pair(a, std::string()));
    byAddr.insert(pos, {a, name});
  }
  return added;
}

BinaryImage BinaryImage::fromBytes(uint64_t addr, std::vector<uint8_t> bytes,
                                   Arch arch) {
  BinaryImage img;
  img.archKind = arch;
  Segment seg;
  seg.addr = addr;
  seg.bytes = std::move(bytes);
  seg.executable = true;
  seg.writable = true;
  img.segs.push_back(std::move(seg));
  img.entry = addr;
  return img;
}

const BinaryImage::Segment *BinaryImage::segmentFor(uint64_t addr) const {
  auto it = std::upper_bound(
      segs.begin(), segs.end(), addr,
      [](uint64_t a, const Segment &s) { return a < s.addr; });
  if (it == segs.begin())
    return nullptr;
  --it;
  if (addr >= it->addr + it->bytes.size())
    return nullptr;
  return &*it;
}

ArrayRef<uint8_t> BinaryImage::bytesAt(uint64_t addr) const {
  const Segment *s = segmentFor(addr);
  if (!s)
    return {};
  return ArrayRef<uint8_t>(s->bytes).drop_front(addr - s->addr);
}

std::optional<std::string> BinaryImage::importAt(uint64_t addr) const {
  auto it = imports.find(addr);
  if (it == imports.end())
    return std::nullopt;
  return it->second;
}

ArrayRef<uint8_t> BinaryImage::readOnlyBytes(uint64_t addr,
                                             size_t size) const {
  if (mayProtect)
    return {};
  const Segment *s = segmentFor(addr);
  if (!s || s->writable || addr - s->addr + size > s->bytes.size())
    return {};
  // Import slots (8 bytes) are filled by the loader.
  auto it = imports.upper_bound(addr + size - 1);
  if (it != imports.begin() && std::prev(it)->first + 8 > addr)
    return {};
  return ArrayRef<uint8_t>(s->bytes).slice(addr - s->addr, size);
}

void BinaryImage::writeBytes(uint64_t addr, ArrayRef<uint8_t> bytes) {
  for (Segment &s : segs) {
    uint64_t lo = std::max(addr, s.addr);
    uint64_t hi = std::min(addr + bytes.size(), s.addr + s.bytes.size());
    if (lo >= hi)
      continue;
    std::copy(bytes.begin() + (lo - addr), bytes.begin() + (hi - addr),
              s.bytes.begin() + (lo - s.addr));
  }
}

void BinaryImage::markWritable(uint64_t addr, uint64_t size) {
  for (Segment &s : segs)
    if (addr < s.addr + s.bytes.size() && s.addr < addr + size)
      s.writable = true;
}

bool BinaryImage::isExecutable(uint64_t addr) const {
  const Segment *s = segmentFor(addr);
  return s && s->executable;
}

std::optional<uint64_t> BinaryImage::symbolAddress(StringRef name) const {
  auto it = symbols.find(name);
  if (it == symbols.end())
    return std::nullopt;
  return it->second;
}

std::optional<std::string> BinaryImage::symbolAt(uint64_t addr) const {
  auto it = std::lower_bound(byAddr.begin(), byAddr.end(),
                             std::make_pair(addr, std::string()));
  if (it != byAddr.end() && it->first == addr)
    return it->second;
  return std::nullopt;
}

} // namespace kraftwerk
