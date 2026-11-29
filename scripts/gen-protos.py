#!/usr/bin/env python3
"""Generates Kraftwerk's prototype database from system headers.

Parses one translation unit per platform with libclang (the Python
bindings of the installed clang) and writes every external function
declaration and every named record, enum and typedef with its layout for
that target:

    data/protos/win64.json.gz   Windows API and CRT (x86_64-pc-windows-msvc)
    data/protos/linux64.json.gz glibc (x86_64-linux-gnu)

Windows headers come from Wine (/usr/include/wine) by default; any SDK
with the same layout works (--win-include, e.g. mingw-w64's include
directory). The output is checked in, so building Kraftwerk does not need
libclang.

Format (one JSON object, keys sorted):
  "functions": {name: {"ret": T, "params": [[name, T], ...], "variadic": b}}
  "records":   {name: {"kind": "struct"|"union", "size": bytes,
                       "align": bytes, "fields": [[name, T, bit offset], ...]}}
  "typedefs":  {name: T}
  "enums":     {name: [[constant, value], ...]}
where T is {"spelling": "LPCWSTR", "class": "int"|"fp"|"record"|"void",
"size": bytes, "pointer": true (if so)}; "class" is the canonical type's
class as the calling convention sees it.
"""

import argparse
import gzip
import json
import os
import subprocess
import sys

import clang.cindex as ci

WIN_HEADERS = """
winsock2.h ws2tcpip.h windows.h winternl.h ntsecapi.h
shellapi.h shlobj.h shlwapi.h commctrl.h commdlg.h richedit.h
winreg.h winsvc.h wincrypt.h bcrypt.h ncrypt.h wintrust.h softpub.h
wininet.h winhttp.h urlmon.h iphlpapi.h iphlpapi.h+icmpapi.h dnsapi.h
psapi.h tlhelp32.h dbghelp.h imagehlp.h winver.h
userenv.h wtsapi32.h lmcons.h lmaccess.h lmcons.h+lmapibuf.h sddl.h aclapi.h
setupapi.h cfgmgr32.h devguid.h
ole2.h objbase.h oleauto.h comdef.h
mmsystem.h dsound.h
winioctl.h powrprof.h shellscalingapi.h dwmapi.h uxtheme.h
d3d9.h d3d11.h dxgi.h
stdio.h stdlib.h string.h wchar.h ctype.h wctype.h math.h float.h
time.h locale.h signal.h setjmp.h errno.h stdarg.h stddef.h
process.h io.h fcntl.h direct.h conio.h malloc.h memory.h mbstring.h
search.h share.h sys/stat.h sys/types.h sys/timeb.h sys/utime.h
"""

LINUX_HEADERS = """
stdio.h stdlib.h string.h strings.h wchar.h wctype.h ctype.h math.h
time.h locale.h signal.h setjmp.h errno.h stdarg.h stddef.h stdint.h
unistd.h fcntl.h dirent.h dlfcn.h pthread.h sched.h semaphore.h
poll.h termios.h pwd.h grp.h glob.h fnmatch.h regex.h libgen.h
netdb.h ifaddrs.h arpa/inet.h netinet/in.h netinet/tcp.h
sys/types.h sys/stat.h sys/mman.h sys/socket.h sys/un.h sys/wait.h
sys/time.h sys/times.h sys/resource.h sys/ioctl.h sys/select.h
sys/epoll.h sys/eventfd.h sys/inotify.h sys/prctl.h sys/ptrace.h
sys/random.h sys/sendfile.h sys/syscall.h sys/sysinfo.h sys/uio.h
sys/utsname.h sys/xattr.h sys/statvfs.h sys/file.h sys/auxv.h
spawn.h iconv.h langinfo.h syslog.h utime.h elf.h link.h
"""


def resource_include():
    out = subprocess.run(["clang", "-print-resource-dir"], capture_output=True,
                         text=True, check=True).stdout.strip()
    return os.path.join(out, "include")


def type_info(t):
    c = t.get_canonical()
    k = c.kind
    if k == ci.TypeKind.VOID:
        cls = "void"
    elif k in (ci.TypeKind.FLOAT, ci.TypeKind.DOUBLE, ci.TypeKind.LONGDOUBLE,
               ci.TypeKind.FLOAT128, ci.TypeKind.HALF):
        cls = "fp"
    elif k == ci.TypeKind.RECORD:
        cls = "record"
    else:
        cls = "int"
    size = c.get_size()
    info = {"spelling": t.spelling, "class": cls, "size": size if size > 0 else 0}
    if k in (ci.TypeKind.POINTER, ci.TypeKind.BLOCKPOINTER, ci.TypeKind.LVALUEREFERENCE,
             ci.TypeKind.RVALUEREFERENCE, ci.TypeKind.INCOMPLETEARRAY, ci.TypeKind.CONSTANTARRAY):
        info["pointer"] = True
    return info


def collect(tu, keep_file):
    functions, records, typedefs, enums, inline = {}, {}, {}, {}, {}

    def visit(cur):
        for c in cur.get_children():
            loc = c.location.file
            if c.kind == ci.CursorKind.LINKAGE_SPEC:
                visit(c)
                continue
            if loc is None or not keep_file(loc.name):
                continue
            k = c.kind
            if k == ci.CursorKind.FUNCTION_DECL:
                # Static inline wrappers (Wine's CRT headers define hypot,
                # printf, ... that way) describe the exported function of
                # the same name where there is one; declarations win.
                external = c.linkage == ci.LinkageKind.EXTERNAL
                target = functions if external else inline
                if c.spelling in target or c.spelling.startswith("__builtin"):
                    continue
                ft = c.type
                target[c.spelling] = {
                    "ret": type_info(c.result_type),
                    "params": [[a.spelling, type_info(a.type)] for a in c.get_arguments()],
                    "variadic": ft.kind == ci.TypeKind.FUNCTIONPROTO and ft.is_function_variadic(),
                }
            elif k in (ci.CursorKind.STRUCT_DECL, ci.CursorKind.UNION_DECL):
                name = c.spelling
                if not c.is_definition() or not name or "unnamed" in name or "anonymous" in name:
                    continue
                if name in records:
                    continue
                t = c.type
                if t.get_size() <= 0:
                    continue
                fields = []
                for f in c.get_children():
                    if f.kind == ci.CursorKind.FIELD_DECL:
                        off = t.get_offset(f.spelling) if f.spelling else -1
                        fields.append([f.spelling, type_info(f.type), off])
                records[name] = {
                    "kind": "struct" if k == ci.CursorKind.STRUCT_DECL else "union",
                    "size": t.get_size(), "align": t.get_align(), "fields": fields,
                }
            elif k == ci.CursorKind.TYPEDEF_DECL:
                if c.spelling not in typedefs:
                    typedefs[c.spelling] = type_info(c.underlying_typedef_type)
                    # typedef struct { ... } NAME: give the record the name
                    # (not for pointer typedefs declared alongside it).
                    is_record = c.underlying_typedef_type.get_canonical().kind == ci.TypeKind.RECORD
                    for d in c.get_children():
                        if is_record and d.kind in (ci.CursorKind.STRUCT_DECL, ci.CursorKind.UNION_DECL) \
                                and d.is_definition() and c.spelling not in records:
                            t = d.type
                            if t.get_size() > 0:
                                fields = []
                                for f in d.get_children():
                                    if f.kind == ci.CursorKind.FIELD_DECL:
                                        off = t.get_offset(f.spelling) if f.spelling else -1
                                        fields.append([f.spelling, type_info(f.type), off])
                                records[c.spelling] = {
                                    "kind": "struct" if d.kind == ci.CursorKind.STRUCT_DECL else "union",
                                    "size": t.get_size(), "align": t.get_align(), "fields": fields,
                                }
            elif k == ci.CursorKind.ENUM_DECL and c.is_definition():
                consts = [[e.spelling, e.enum_value] for e in c.get_children()
                          if e.kind == ci.CursorKind.ENUM_CONSTANT_DECL]
                if c.spelling and "unnamed" not in c.spelling and "anonymous" not in c.spelling:
                    enums.setdefault(c.spelling, consts)

    visit(tu.cursor)
    for name, f in inline.items():
        functions.setdefault(name, f)
    return {"functions": functions, "records": records, "typedefs": typedefs, "enums": enums}


def parse(src, args):
    index = ci.Index.create()
    return index.parse("protos.c", args=args + ["-ferror-limit=0"],
                       unsaved_files=[("protos.c", src)],
                       options=ci.TranslationUnit.PARSE_SKIP_FUNCTION_BODIES)


def generate(name, base, headers, args, keep_dirs, out_dir, include_dirs):
    """One translation unit per header on top of `base`, merged (the first
    definition wins): headers that clash with each other (wininet/winhttp,
    dbghelp/imagehlp) then only lose themselves."""
    # "a.h+b.h": b.h needs a.h first.
    exists = lambda h: all(any(os.path.exists(os.path.join(d, p)) for d in include_dirs)
                           for p in h.split("+"))
    missing = sorted(h for h in base.split() + headers.split() if not exists(h))
    if missing:
        print(f"{name}: skipping missing headers: {' '.join(missing)}", file=sys.stderr)
    base_src = "".join(f"#include <{h}>\n" for h in base.split() if exists(h))
    keep = lambda f: any(f.startswith(d) for d in keep_dirs)
    db = {"functions": {}, "records": {}, "typedefs": {}, "enums": {}}
    failed = []
    for h in [None] + [h for h in headers.split() if exists(h)]:
        src = base_src + "".join(f"#include <{p}>\n" for p in (h.split("+") if h else []))
        tu = parse(src, args)
        errors = [d for d in tu.diagnostics if d.severity >= ci.Diagnostic.Error]
        if errors:
            failed.append(f"{h or 'base'} ({errors[0]})")
            if h is None:
                break
            continue
        part = collect(tu, keep)
        for k in db:
            for key, v in part[k].items():
                db[k].setdefault(key, v)
    for f in failed:
        print(f"{name}: left out {f}", file=sys.stderr)
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, f"{name}.json.gz")
    data = json.dumps(db, sort_keys=True, separators=(",", ":")).encode()
    with gzip.GzipFile(path, "wb", mtime=0) as f:
        f.write(data)
    print(f"{path}: {len(db['functions'])} functions, {len(db['records'])} records, "
          f"{len(db['typedefs'])} typedefs, {len(db['enums'])} enums, "
          f"{len(data) // 1024} KiB ({os.path.getsize(path) // 1024} KiB compressed)")


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "data", "protos"))
    p.add_argument("--win-include", nargs="*",
                   default=["/usr/include/wine/msvcrt", "/usr/include/wine/windows"])
    p.add_argument("--only", choices=["win64", "linux64"])
    a = p.parse_args()
    res = resource_include()
    if a.only in (None, "win64"):
        args = ["-target", "x86_64-pc-windows-msvc", "-fms-extensions", "-fms-compatibility",
                "-nostdinc", "-isystem", res, "-DWIN32_LEAN_AND_MEAN_UNUSED",
                "-D_WIN32_WINNT=0x0A00", "-DNTDDI_VERSION=0x0A000000"]
        for d in a.win_include:
            args += ["-I", d]
        here = os.path.abspath(os.path.dirname(__file__))
        args += ["-I", here]
        generate("win64", "winsock2.h ws2tcpip.h windows.h", WIN_HEADERS + " protos-extra-win64.h",
                 args, a.win_include + [here], a.out, a.win_include + [here])
    if a.only in (None, "linux64"):
        args = ["-target", "x86_64-linux-gnu", "-D_GNU_SOURCE", "-isystem", res]
        generate("linux64", "stddef.h", LINUX_HEADERS, args, ["/usr/include"], a.out, ["/usr/include", res])


if __name__ == "__main__":
    main()
