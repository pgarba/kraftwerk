Kraftwerk™ 0.5.1 — an MLIR-based lifter and deobfuscator for obfuscated code.

## What's new in 0.5.1

**Emulation in the release builds**
- The emulate / fuzz / snapshot / taint tools and PE loader emulation now ship in the packages. They use Unicorn (GPL-2.0-only), so the binaries link no GPL code: they load a `libunicorn` you install yourself, at runtime (`dlopen` / `LoadLibrary`). Install Unicorn 2 (`pacman -S unicorn`, `apt install libunicorn2`, `brew install unicorn`, or `unicorn.dll` beside the executables on Windows) to enable them; without it those tools report it is missing and everything else still works.

## About Kraftwerk

**Lifting**: x86-64, i386, AArch64, ARMv7, RISC-V and eBPF machine code (ELF, PE, Mach-O, COFF `.lib`) to the `mach` dialect, LLVM IR, pseudo C and recompiled assembly, differentially tested against Unicorn and real hardware; .NET / CIL assemblies to the `clr` dialect and pseudo-C#; Android DEX/APK and Java class files/JARs to typed Java SSA (`jir`) and Java; WebAssembly to the `wasm` dialect; JavaScript and inline HTML `<script>` blocks to the `js` dialect and deobfuscated JavaScript.

**ML model files**: static safety checks for pickle/PyTorch, TorchScript, GGUF, safetensors, ONNX and Keras files.

**Deobfuscation**: exact resolution of jump tables and computed jumps, opaque predicates, MBA simplification (SiMBA++), Lean verification, DEX string decryption and control-flow un-flattening, JavaScript deobfuscation (string arrays/base64/RC4, proxy objects, control-flow unflattening, `eval`/`Function`/JSFuck unpacking, anti-debug guards, int32 MBA and Z3 opaque predicates), native and JavaScript VM devirtualization (`vm` dialect), and CVE fix matching with Z3.

**Kraftwerk Studio**: a local web UI (`kraftwerk-server BINARY`, then http://127.0.0.1:8765) with disassembly, graph, hex, xrefs, synced output views, .NET, DEX/APK and JavaScript sessions, background lifts, a project database and a local LLM agent.

Packages: `linux-x64` (glibc 2.35+, Ubuntu 22.04 or later), `windows-x64` (Windows 10+), and `macos-arm64` (Apple Silicon, macOS 14+). See README.txt inside. Checksums in SHA256SUMS.txt.

The emulation features (emulate/fuzz/snapshot/taint and PE loader emulation) use Unicorn, which is GPL-2.0-only. The packages contain no GPL code: they load a `libunicorn` you install yourself, at runtime. Install Unicorn 2 (`pacman -S unicorn`, `apt install libunicorn2`, `brew install unicorn`, or `unicorn.dll` beside the executables on Windows) to enable them; without it those tools report it is missing and everything else still works.

Build it yourself: `scripts/build.sh --package` (Linux / macOS) or `scripts\build.ps1 -Package` (Windows).

This is a pre-release: expect rough edges.
