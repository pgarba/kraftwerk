# Kraftwerk for Android: lifting DEX on MLIR (plan)

Status: D1-D4 implemented (2026-12-01, see "Implementation status" at the end); D5 not started. Read with `docs/design.md` (the native lifter) and `docs/webui.md`.

## Goal

Lift Dalvik bytecode (DEX in APKs, multidex, also loose `.dex`) to MLIR, simplify and deobfuscate it there,
and emit:

1. **Pseudo-C**: readable C-like code per method (`obj->field`, `String.valueOf(x)`, structured
   `if`/`while`/`switch`/`try`), for analysis in Kraftwerk Studio.
2. **JNI C**: compilable C (`env->CallObjectMethodA(...)`, local references, pending exceptions) like
   dex2c generates, so a method can be compiled with the NDK and run natively.
3. LLVM IR (from the JNI form), for the existing tooling (`-O2` view, MBA at the LLVM level, Pseudo C pane).

dex2c (`/home/adam/github/dex2c`, Apache-2.0, built on androguard) is the reference for the JNI mapping and the
runtime (`project/jni/nc`: `D2C_RESOLVE_METHOD`, `D2C_NOT_NULL`, landing pads through `ExceptionCheck`, local
reference management). It writes C text straight from a Python SSA IR. The point here is a typed SSA IR in MLIR
first, with analyses and rewrites on it, and C as one of several outputs.

Non-goals for v1: compiling back to DEX, ART-internal semantics (hidden API, JIT), Kotlin/R8 metadata beyond names,
native libraries inside the APK (those go through the native lifter; AArch64 is milestone 5 there).

## Why MLIR fits

- Dalvik integer arithmetic is 32/64-bit two's complement with Java shift semantics (count masked to 5/6 bits):
  it maps onto `arith` exactly, so the MBA stack (SiMBA, `proveConstantCondition`, the path prover) and the
  opaque-predicate machinery apply unchanged.
- Java is type-safe: fields of different classes/names never alias, so field-sensitive memory effects are sound
  (unlike x86, where every store may alias).
- MLIR already has `emitc` (C/C++ emission from IR), `scf` (structured control flow for pseudo-C) and `cf`.

## Pipeline

```
APK/DEX reader -> dex (decoded, one op per opcode)
               -> jir (typed SSA: values, objects, calls, explicit exceptions)
               -> jir passes (types, constants, inlining, deobfuscation, MBA)
               -> pseudo-C  (jir -> scf structuring -> printer)
               -> JNI C     (jir -> emitc -> C)  -> NDK -> .so
               -> LLVM IR   (jir -> llvm with JNI calls)
```

## Front end

- **Reader**: own C++ DEX reader (header, string/type/proto/field/method ids, class defs, code items, try/catch,
  debug info, encoded arrays and annotations). The format is small and fully specified; owning the reader keeps
  dependencies down and lets it tolerate malformed files that protectors produce (overlapping code items, junk
  past `data_size`, bogus checksums). Compact DEX (`cdex`) and VDEX later. Alternative: AOSP `slicer` (dexter,
  Apache-2.0), which also writes DEX; worth taking if the rewriting milestone (D5) is wanted.
- **APK**: zip reading (minizip-ng or LLVM's zip support), `classes*.dex`, `AndroidManifest.xml` (binary XML:
  package, application class, entry points), `resources.arsc` only for names later.
- **Platform API**: `android.jar` from `~/Android/Sdk/platforms/android-*` read as class files for method and
  field signatures of framework classes (the analogue of the Win64 headers database for prototypes and names).
- **Check**: `dexdump -d` from the build tools as the reference disassembly (`d8`, `dexdump`, `apksigner`, NDK 30
  are installed in `~/Android/Sdk`).

## Dialects

### `dex`: decoded instructions

One op per opcode form (about 220, incl. `invoke-polymorphic`/`invoke-custom`, `const-method-handle`), generated
from a TableGen spec like the x86 `Sem` records: operand kinds (register vA/vB/vC/range, literal, string/type/
field/method index, branch offset, payload), width, and the throw and branch behaviour. Registers are still
registers here (`%v3`), so this level prints as smali, round-trips against `dexdump`, and is the level for
pattern matching on bytecode (obfuscator idioms, VM handlers of DEX virtualizers).

### `jir`: Java-level SSA (the counterpart of `mach`)

- **Types**: builtin `i1/i8/i16/i32/i64/f32/f64` for the primitive kinds (`char` as `i16` with an unsigned
  attribute), `!jir.ref<"Ljava/lang/String;">`, `!jir.array<i32>`, `!jir.null`.
- **Values**: Dalvik registers become SSA values (registers as block arguments at lift, as in `mach`, then
  pruned); wide pairs become one `i64`/`f64` value.
- **Ops**: `jir.new`, `jir.new_array`, `jir.array_length`, `jir.aload`/`astore`, `jir.get_field`/`put_field`,
  `jir.get_static`/`put_static`, `jir.invoke {kind = virtual|direct|static|interface|super|polymorphic|custom}`,
  `jir.const_string`, `jir.const_class`, `jir.check_cast`, `jir.instance_of`, `jir.throw`,
  `jir.monitor_enter`/`exit`, `jir.class_init` (explicit `<clinit>` triggers), plus `arith` for arithmetic and
  `cf` for control flow. `div`/`rem` by zero and `cmp-long`/`cmpg/cmpl` (NaN ordering) get exact `jir` ops or
  expansions.
- **Exceptions**: explicit, not implicit. Each op that can throw (null receiver, bounds, cast, division, any
  call) returns an optional `!jir.throwable` result; inside a try range it is followed by a branch to the
  handler dispatch (`jir.catch_dispatch` with the catch types, in order), outside one by a branch to the unwind
  block that returns the pending exception. Ops stay non-terminators and SSA stays plain, and this is exactly
  the JNI model (`ExceptionCheck` after every call) that the JNI C output needs. Implicit null checks become
  `jir.null_check` that later passes remove where a value is known non-null.
- **Memory effects**: MLIR side-effect resources per field (`Lcom/a/B;->x:I`), per array element type, and one
  for "unknown" (calls); this lets CSE and forwarding move loads across stores to other fields.

### `pseudo`: structured output

`jir` -> `scf` (structuring: loops, if/else, switch, try regions; irreducible parts keep labels and `goto`),
then a printer with Java-ish C: `this->count`, `String.valueOf(i)`, `new StringBuilder()`, `(String) o`,
`try { } catch (IOException e) { }`. Variable names from debug info where present, else typed names (`str1`,
`i2`), plus user names from the project database.

### JNI C via `emitc`

`jir` -> `emitc`: method/field ID caching (`static jmethodID`), `env->Call<Type>MethodA` with `jvalue` arrays,
`NewObject`, `Get/Set<Type>Field`, `Get/Set<Type>ArrayRegion`, local reference deletion at last use, monitor
calls, exception checks with jumps to landing pads; then `mlir-translate --mlir-to-cpp`. Runtime helpers like
dex2c's (`D2C_*`), written fresh or taken from dex2c (Apache-2.0, compatible). The same lowering to the `llvm`
dialect gives LLVM IR.

## Passes on `jir`

1. **Type inference** (from the DEX verifier rules, cf. ART `method_verifier` and dex2c's `infer_type`): the
   kind of every register value, `const 0` as `null` or `0`, `const-wide` as `long` or `double`, array element
   types from use; then the block arguments get their final types.
2. **Cleanup**: canonicalize, CSE, SCCP, null-check elimination, dead code, removal of the `move-result`
   plumbing, inlining of synthetic accessors (`access$000`) and trivial getters.
3. **Deobfuscation**:
   - String decryption: partial evaluation of static decryptors called with constant arguments (`jir`
     interpreter on pure code, with budgets; results become `jir.const_string`, decryptor calls removed).
   - Reflection: `Class.forName("a.b").getMethod("m", ...).invoke(o, args)` with constant names -> direct
     `jir.invoke`.
   - Arithmetic: MBA and opaque predicates through the existing stack (`arith`-level SiMBA, Z3 proofs, edge and
     path proofs, re-proved until the fixpoint as in the native resolver).
   - Control-flow flattening (`switch(state)` dispatch loops): unflattening by state propagation, the same
     resolution idea as for computed jumps; decisions only from exact folding or proofs, with stubs until the
     fixpoint.
4. **Library recognition**: AndroidX/Kotlin stdlib/OkHttp method fingerprints from known versions, to name
   obfuscated (R8-renamed) library code; mapping files (`mapping.txt`) when available.

## Studio integration

The service layer generalizes from `BinaryImage` to a program model with two front ends:

| Native | DEX |
| --- | --- |
| functions | classes -> methods tree (packages, inner classes) |
| disassembly | smali view (`dex` dialect printer) |
| strings, imports | strings, framework API references, manifest entry points |
| xrefs | method/field/class xrefs (invoke, field access, `const-class`) |
| lift: mach / LLVM IR / Pseudo C | lift: jir / Pseudo-C / JNI C / LLVM IR |

Names, comments, the agent tools (lift, decompile, xrefs, rename) and the project database stay as they are,
keyed by method signature instead of address.

## Validation

- **Instruction forms**: every opcode lifted on random inputs and compared against a reference interpreter:
  host ART (`dalvikvm` from an AOSP host build) if available, else the original bytecode run on the host JVM
  after `d8`'s inverse (or javac-compiled test sources, since d8 is installed: `javac` -> `d8` -> our lift).
- **Methods (difftest)**: pure methods (no Android framework) from test sources and real APKs: the original
  bytecode on the JVM vs our JNI C compiled for the host and loaded through `System.loadLibrary` in the same
  JVM, same random arguments, results and thrown exception types compared. This is the counterpart of
  `kraftwerk-difftest` with Unicorn.
- **Corpus**: test sources compiled with `javac` + `d8` as lit tests (like the clang-built inputs), plus
  obfuscated samples (ProGuard/R8, open obfuscators such as Obfuscapk; protected commercial samples under NDA
  in `corpus-private/`).

## Code layout

```
include/kraftwerk/Dex/        reader, APK, manifest, android.jar index
include/kraftwerk/Dialect/Dex  dex dialect (TableGen-generated ops)
include/kraftwerk/Dialect/JIR  jir dialect, types, effects
lib/Target/Dalvik/            dex -> jir lifter, type inference
lib/Conversion/JIRToEmitC     JNI C
lib/Conversion/JIRToLLVM      LLVM IR with JNI calls
lib/Conversion/JIRToPseudo    structuring and printer
lib/Analysis/                 opaque predicates and path proofs, moved out of Target/X86/Resolve.cpp so
                              both front ends use them
tools/kraftwerk-dex           command line: list, disassemble, lift, decompile, emit JNI C, difftest
```

## Milestones

| | Contents | Done when |
| --- | --- | --- |
| D1 | DEX/APK reader, `dex` dialect (all opcodes, TableGen), smali printer; Studio opens APK/DEX | `dexdump -d` and our disassembly agree on a corpus of APKs |
| D2 | `jir`, lifting with type inference and explicit exceptions; JNI C via `emitc`; JVM difftest harness | dex2c parity: its test methods compile with the NDK and pass the difftest |
| D3 | Structuring and pseudo-C; Studio panes (classes tree, smali, pseudo-C, xrefs) | readable output for javac/d8-compiled sources; all control-flow forms incl. try/finally and switch |
| D4 | Deobfuscation: constant propagation, string decryption, reflection, MBA/opaque predicates, unflattening | an obfuscated corpus lifts to code equal (difftest) to the unobfuscated build |
| D5 | Optional: APK rewriting like dex2c (methods replaced by native stubs, loader class, signing with `apksigner`) | a rewritten APK runs on an emulator with the same behaviour |

## Decisions (settled with the user, 2026-12-01)

1. **Analysis first**: readable pseudo-C and deobfuscation; JNI C is an output; APK rewriting (D5) last and
   optional.
2. **Java-like pseudo-C** is the default view; **JNI C** is a second tab.
3. **Own DEX reader** (no AOSP `slicer`).
4. **Host JVM** is the difftest reference (original bytecode on the JVM vs our JNI C loaded into the same JVM).
5. **Same repository**: shared MBA stack, provers, service layer and Studio.

## Implementation status (2026-12-01)

Deviations from the plan above are marked **(changed)**.

| | State | Where |
| --- | --- | --- |
| D1 | Done. Own reader (header, ids, class data, code items, try/catch, debug info, encoded values, map list), zip/APK with multidex, `android.jar` class-file reader. `kraftwerk-dex --dexdump` is byte-identical to AOSP `dexdump -d` on all 201 DEX-bearing files found on this machine (Gradle caches, SDK, apps; up to 475k lines). `dex` dialect generated from one TableGen spec (224 opcodes) that also generates the decoder table (`kraftwerk-tblgen -gen-dex-opcodes`); importer folds payloads into ops, splits blocks, keeps try ranges as an attribute; smali printer. 1,080,653 methods import with 0 failures. | `lib/Dex`, `include/kraftwerk/Dialect/Dex/DexOps.td`, `lib/Target/Dalvik/{DexImport,Smali}.cpp` |
| D2 | Done. `jir` dialect; lifter with register categories (narrow/zero/wide/ref) and liveness, block arguments only for live registers, explicit exceptions (`in_try` exception result + `jir.dispatch`); all 1,038,324 methods with code lift to verified IR. JNI C **(changed: printed directly from jir, not via `emitc`)**: readable and controllable, Java semantics spelled out (wrapping arithmetic, div by zero, MIN/-1, saturating f2i, NaN compares, null/bounds checks before JNI calls, exceptions after each call). Compiles for the host and with NDK r30 for arm64; JVM difftest (`utils/kraftwerk-jvm-difftest`, `utils/jvm/KwDiff.java`): 40/40 test methods incl. constructors pass, and 9/9 for `invokedynamic`/method handles (`test/Inputs/dex/Indy.java`, built with `d8 --no-desugaring`: string concatenation, lambdas, method references, `MethodHandle.invokeExact`, `const-method-handle/type`; JNI C runs the bootstrap method once per call site through `MethodHandles.privateLookupIn` and caches the `CallSite`'s target). LLVM IR **(added)** from jir (`--emit=llvm`, `lib/Conversion/JIRToC/JIRToLLVM.cpp`): arithmetic and control flow through MLIR's LLVM conversions, Java compares and float-to-int expanded exactly (checked against the JVM on 345 edge-case inputs), object operations as calls of declared runtime functions named after the op (`jir.get_field:LOps;->fi:I`), exceptions as `jir.take_exception` plus `jir.is_instance:<type>` chains; every module passes LLVM's verifier (kotlin-stdlib: 10,446 functions). Methods lift in parallel (`DexProgram::liftParallel`, `kraftwerk-dex --threads`; output identical to one thread; the R8 app below 9 s instead of 149 s). dex2c has no test methods, so the parity criterion became our own test corpus (`test/Inputs/dex/Ops.java`, every opcode family). | `include/kraftwerk/Dialect/JIR`, `lib/Target/Dalvik/LiftJIR.cpp`, `lib/Conversion/JIRToC/JNIC.cpp` |
| D3 | Done (pseudo-Java) **(changed: structuring in the printer, not via `scf`)**: loops (`while (c)`, `while (true)` with break/continue, labeled break out of switches), if/else to the post-dominator, switch with grouped cases, try chains as `try/catch` with handlers jumping to their join, `new T(args)`, array initializers, NaN-exact float compares, compound assignments; goto with labels for the rest. Local variable names and types from debug info (`dex.locals`, `NameLoc`s on the defining ops; one declaration for names shared across blocks, suffixes where one name has two types); `"a" + x` for `StringConcatFactory`, `Owner::method` for `LambdaMetafactory`. Studio: classes tree, method views (Java, smali, jir, JNI C, LLVM IR, LLVM IR -O2, dex), xrefs (callers/callees), strings, deobfuscate switch, the agent with DEX tools (`lib/Service/DexTools.cpp`), a project database with user names for classes, methods and fields and comments (printed in the Java view; `DexSession`, see `docs/webui.md`). | `lib/Conversion/JIRToC/PseudoJava.cpp`, `lib/Service/DexSession.cpp`, `web/src/components/DexPanes.tsx` |
| D4 | Done for the techniques below; checked on a protector-style sample (`test/Inputs/dex/Obf.java`, the obfuscated form of `Plain.java`): the deobfuscated lift prints like the plain source and passes the JVM difftest against the obfuscated original (except the documented reflection deviation). Robustness: `--deobfuscate --emit=java` over all 203 DEX/APK files on this machine (1,147,514 methods incl. the uploaded AppsFlyer/Facebook-SDK app) in 92 s with 0 failures (the first run found a crash in jump threading on `jir.dispatch` edges, fixed); 202 calls folded to strings, 31,408 jumps threaded, 26 constant branches, 1,165 MBA simplifications, 7 reflective calls resolved. | `lib/Target/Dalvik/Deobfuscate.cpp`, `lib/Target/Dalvik/Program.cpp` |
| D5 | Not started. | |

Deobfuscation passes (`--deobfuscate`, Studio switch), iterated to a fixpoint:

- **String decryption**: calls of app methods returning String with arguments built from constants (literals, arrays filled before the call) are run by a jir interpreter (arith, arrays, String/StringBuilder model, static fields with `<clinit>` run once, nested app calls, 2M-op budget). Static fields written anywhere but in their own class's `<clinit>` are unknown to it (otherwise a getter of mutable state would fold to its initial value). The result replaces the call; the argument arrays are removed. Library models for decryptors: `android.util.Base64` and `java.util.Base64` (decoders and encoders), `javax.crypto.Cipher` with AES (ECB/CBC, PKCS5/NoPadding; own AES in `lib/Target/Dalvik/AES.cpp`, FIPS-197 vectors), `SecretKeySpec`, `IvParameterSpec`, `MessageDigest` MD5/SHA-1/SHA-256, `String(byte[], charset)`/`getBytes(charset)` with UTF-8 (Java's malformed-input rules), ISO-8859-1, US-ASCII, `StandardCharsets`, `Charset.forName`, `Integer.parseInt`. Test: `test/Inputs/dex/Obf2.java` (AES-CBC and AES-ECB with keys hashed in `<clinit>`, generated with openssl).
- **Unflattening**: jump threading of dispatcher blocks (only pure ops before a switch/cond_br, and every argument the branch depends on constant on every incoming edge, i.e. a state variable). Before threading, values used across blocks are routed through block arguments (maximal SSA) so edges can be redirected; normal cleanup minimizes again.
- **Opaque predicates**: `mba::proveConstantCondition` (Z3) on each conditional branch; `ProveCondition.cpp` now also handles `divsi`/`remsi` by constants (jir.div by a constant other than 0/-1 canonicalizes to them).
- **MBA**: SiMBA (`SimplifyMBA` pass) plus a linear-combination normalizer for the common identities (`(a^b)+2(a&b)`, `(a|b)+(a&b)`, `~y = -y-1`, shifts as multiplications).
- **Reflection**: `Class.forName`/`getMethod`/`getConstructor` with constant names and `invoke`/`newInstance` with locally built argument arrays become direct calls (signatures from the app or `android.jar`), with boxing/unboxing. Deviation: exceptions of the target are no longer wrapped in `InvocationTargetException`, and `Class.forName`'s class initialization moves to the call.

Known gaps: the LLVM IR keeps object operations as opaque calls (no runtime library to link it against; the JNI C is the runnable form); the interpreter has no models for DES/RC4/ChaCha ciphers, `Cipher.update`, `SecretKeyFactory`/PBKDF2 or `Mac`; SiMBA sometimes returns an equivalent but not smaller linear form (the normalizer catches the common cases); MLIR 23.1.6 prints negative `cf.switch` case values unsigned and cannot parse them back.
