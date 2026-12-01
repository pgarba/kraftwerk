//===- AArch64NEON.td - Advanced SIMD semantics ----------------------------===//
//
// Vectors are wide integers, lane 0 in the low bits (mach.concat of the
// lanes, which -mach-vectorize turns into LLVM vector code). 64-bit forms
// use d registers: writing them zeroes the upper half of v. Included from
// AArch64Semantics.td; operand numbers are MC operand indices.
//
//===----------------------------------------------------------------------===//

// An arrangement: MC suffix, lane width, lane count.
class Arr<string s, int lw, int n, string is = s> {
  string S = s;
  string IS = is; // FP arrangements: the integer spelling (compares with 0)
  int LW = lw;
  int N = n;
  int W = !mul(lw, n);
}
def A8B : Arr<"v8i8", 8, 8>;    def A16B : Arr<"v16i8", 8, 16>;
def A4H : Arr<"v4i16", 16, 4>;  def A8H : Arr<"v8i16", 16, 8>;
def A2S : Arr<"v2i32", 32, 2>;  def A4S : Arr<"v4i32", 32, 4>;
def A1D : Arr<"v1i64", 64, 1>;  def A2D : Arr<"v2i64", 64, 2>;
def F2S : Arr<"v2f32", 32, 2, "v2i32">;  def F4S : Arr<"v4f32", 32, 4, "v4i32">;
def F2D : Arr<"v2f64", 64, 2, "v2i64">;

defvar Bytes = [A8B, A16B];
defvar NoD = [A8B, A16B, A4H, A8H, A2S, A4S];
defvar All = [A8B, A16B, A4H, A8H, A2S, A4S, A2D];
defvar AllD = [A8B, A16B, A4H, A8H, A2S, A4S, A2D, A1D];
defvar FPs = [F2S, F4S, F2D];

//===--- Lane-wise integer operations --------------------------------------===//

multiclass VBin<string mn, list<Arr> arrs, dag expr> {
  foreach a = arrs in
    def : Sem<[mn#a.S], [(set (op 0), (lanes a.LW, $x, $y, (op 1), (op 2), expr))]>;
}
defm : VBin<"ADD", AllD, (add $x, $y)>;
defm : VBin<"SUB", AllD, (sub $x, $y)>;
defm : VBin<"MUL", NoD, (mul $x, $y)>;
defm : VBin<"UMAX", NoD, (umax $x, $y)>;
defm : VBin<"UMIN", NoD, (umin $x, $y)>;
defm : VBin<"SMAX", NoD, (smax $x, $y)>;
defm : VBin<"SMIN", NoD, (smin $x, $y)>;
defm : VBin<"UABD", NoD, (select (ult $x, $y), (sub $y, $x), (sub $x, $y))>;
defm : VBin<"SABD", NoD, (select (slt $x, $y), (sub $y, $x), (sub $x, $y))>;
defm : VBin<"UHADD", NoD, (halve (lshr (add (widen $x), (widen $y)), 1))>;
defm : VBin<"CMEQ", AllD, (mask $x, (eq $x, $y))>;
defm : VBin<"CMGT", AllD, (mask $x, (sgt $x, $y))>;
defm : VBin<"CMGE", AllD, (mask $x, (not (slt $x, $y)))>;
defm : VBin<"CMHI", AllD, (mask $x, (ugt $x, $y))>;
defm : VBin<"CMHS", AllD, (mask $x, (not (ult $x, $y)))>;
defm : VBin<"CMTST", AllD, (mask $x, (ne (and $x, $y), 0))>;
defm : VBin<"UQADD", AllD, (usatl $x, (add (widen $x), (widen $y)))>;
defm : VBin<"UQSUB", AllD, (usatl $x, (sub (widen $x), (widen $y)))>;
defm : VBin<"SQADD", AllD, (ssatl $x, (add (swiden $x), (swiden $y)))>;
defm : VBin<"SQSUB", AllD, (ssatl $x, (sub (swiden $x), (swiden $y)))>;
// Bitwise on bytes.
defm : VBin<"AND", Bytes, (and $x, $y)>;
defm : VBin<"ORR", Bytes, (or $x, $y)>;
defm : VBin<"EOR", Bytes, (xor $x, $y)>;
defm : VBin<"BIC", Bytes, (and $x, (not $y))>;
defm : VBin<"ORN", Bytes, (or $x, (not $y))>;

// Shifts by a register (signed per-lane amounts).
foreach a = AllD in {
  def : Sem<["USHL"#a.S], [(set (op 0), (vshl a.LW, (op 1), (op 2), 0))]>;
  def : Sem<["SSHL"#a.S], [(set (op 0), (vshl a.LW, (op 1), (op 2), 1))]>;
}

// Accumulating forms: Vd, Vd (tied), Vn, Vm.
foreach a = NoD in {
  def : Sem<["MLA"#a.S], [(set (op 0), (lanes a.LW, $d, $x, $y, (op 1), (op 2), (op 3),
                                              (add $d, (mul $x, $y))))]>;
  def : Sem<["MLS"#a.S], [(set (op 0), (lanes a.LW, $d, $x, $y, (op 1), (op 2), (op 3),
                                              (sub $d, (mul $x, $y))))]>;
}
foreach a = Bytes in {
  // bsl: d ? n : m; bit: m ? n : d; bif: m ? d : n (bitwise).
  def : Sem<["BSL"#a.S], [(set (op 0), (or (and (op 1), (op 2)),
                                           (and (not (op 1)), (op 3))))]>;
  def : Sem<["BIT"#a.S], [(set (op 0), (or (and (op 2), (op 3)),
                                           (and (op 1), (not (op 3)))))]>;
  def : Sem<["BIF"#a.S], [(set (op 0), (or (and (op 1), (op 3)),
                                           (and (op 2), (not (op 3)))))]>;
  def : Sem<["NOT"#a.S], [(set (op 0), (not (op 1)))]>;
}

// Unary.
multiclass VUn<string mn, list<Arr> arrs, dag expr> {
  foreach a = arrs in
    def : Sem<[mn#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), expr))]>;
}
defm : VUn<"NEG", AllD, (neg $x)>;
defm : VUn<"ABS", AllD, (select (slt $x, 0), (neg $x), $x)>;
defm : VUn<"CLZ", NoD, (ctlz $x)>;
// Compares with zero (*rz).
multiclass VCmpZ<string mn, list<Arr> arrs, dag cmp> {
  foreach a = arrs in
    def : Sem<[mn#a.S#"rz"], [(set (op 0), (lanes a.LW, $x, (op 1), (mask $x, cmp)))]>;
}
defm : VCmpZ<"CMEQ", AllD, (eq $x, 0)>;
defm : VCmpZ<"CMGE", AllD, (not (slt $x, 0))>;
defm : VCmpZ<"CMGT", AllD, (sgt $x, 0)>;
defm : VCmpZ<"CMLE", AllD, (not (sgt $x, 0))>;
defm : VCmpZ<"CMLT", AllD, (slt $x, 0)>;
// Reversals within 16/32/64-bit containers.
foreach a = [A8B, A16B] in
  def : Sem<["REV16"#a.S], [(set (op 0), (revin 16, a.LW, (op 1)))]>;
foreach a = [A8B, A16B, A4H, A8H] in
  def : Sem<["REV32"#a.S], [(set (op 0), (revin 32, a.LW, (op 1)))]>;
foreach a = NoD in
  def : Sem<["REV64"#a.S], [(set (op 0), (revin 64, a.LW, (op 1)))]>;

//===--- Shifts by an immediate --------------------------------------------===//

foreach a = All in {
  def : Sem<["SHL"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1), (shl $x, (imm 2))))]>;
  def : Sem<["USHR"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1), (lshr $x, (imm 2))))]>;
  def : Sem<["SSHR"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1), (ashr $x, (imm 2))))]>;
  // Accumulating: Vd, Vd, Vn, imm.
  def : Sem<["USRA"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $d, $x, (op 1), (op 2),
                                                        (add $d, (lshr $x, (imm 3)))))]>;
  def : Sem<["SSRA"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $d, $x, (op 1), (op 2),
                                                        (add $d, (ashr $x, (imm 3)))))]>;
}
// Scalar d forms.
def : Sem<["SHLd"], [(set (op 0), (shl (op 1), (imm 2)))]>;
def : Sem<["USHRd"], [(set (op 0), (lshr (op 1), (imm 2)))]>;
def : Sem<["SSHRd"], [(set (op 0), (ashr (op 1), (imm 2)))]>;

// Widening shifts (uxtl/sxtl are #0): the low half of Vn, or the high half
// for the "2" forms (16b/8h/4s source arrangements).
multiclass Widen<string lo, string hi, int lw> {
  def : Sem<["USHLL"#lo#"_shift"], [(set (op 0), (lanes lw, $x, (slice (op 1), 0, 64),
                                                        (shl (widen $x), (imm 2))))]>;
  def : Sem<["SSHLL"#lo#"_shift"], [(set (op 0), (lanes lw, $x, (slice (op 1), 0, 64),
                                                        (shl (swiden $x), (imm 2))))]>;
  def : Sem<["USHLL"#hi#"_shift"], [(set (op 0), (lanes lw, $x, (slice (op 1), 64, 64),
                                                        (shl (widen $x), (imm 2))))]>;
  def : Sem<["SSHLL"#hi#"_shift"], [(set (op 0), (lanes lw, $x, (slice (op 1), 64, 64),
                                                        (shl (swiden $x), (imm 2))))]>;
}
defm : Widen<"v8i8", "v16i8", 8>;
defm : Widen<"v4i16", "v8i16", 16>;
defm : Widen<"v2i32", "v4i32", 32>;

// Narrowing: xtn (low half of Vd), xtn2 (Vd, Vd tied: high half, low kept);
// shrn; saturating sqxtn/uqxtn.
multiclass Narrow<string lo, string hi, int lw> {
  def : Sem<["XTN"#lo], [(set (op 0), (lanes lw, $x, (op 1), (halve $x)))]>;
  def : Sem<["XTN"#hi], [(set (op 0), (concat (lanes lw, $x, (op 2), (halve $x)),
                                              (slice (op 1), 0, 64)))]>;
  def : Sem<["SHRN"#lo#"_shift"], [(set (op 0), (lanes lw, $x, (op 1), (halve (lshr $x, (imm 2)))))]>;
  def : Sem<["SHRN"#hi#"_shift"], [(set (op 0), (concat (lanes lw, $x, (op 2),
                                                               (halve (lshr $x, (imm 3)))),
                                                        (slice (op 1), 0, 64)))]>;
  def : Sem<["UQXTN"#lo], [(set (op 0), (lanes lw, $x, (op 1),
                                               (uqhalve $x)))]>;
  def : Sem<["SQXTN"#lo], [(set (op 0), (lanes lw, $x, (op 1), (ssat !div(lw, 2), $x)))]>;
  def : Sem<["SQXTUN"#lo], [(set (op 0), (lanes lw, $x, (op 1), (usat !div(lw, 2), $x)))]>;
}
defm : Narrow<"v8i8", "v16i8", 16>;
defm : Narrow<"v4i16", "v8i16", 32>;
defm : Narrow<"v2i32", "v4i32", 64>;

// Long arithmetic: <op>L Vd(2w), Vn(w), Vm(w); "2" forms use high halves;
// <op>W: Vd(2w), Vn(2w), Vm(w); mlal: Vd, Vd, Vn, Vm.
multiclass Long<string lo, string hi, int lw, string dst> {
  defvar wl = !mul(lw, 2);
  foreach h = [0, 1] in {
    defvar src = !if(h, hi, lo);
    defvar off = !mul(h, 64);
    def : Sem<["UADDL"#src#"_"#dst], [(set (op 0), (lanes lw, $x, $y, (slice (op 1), off, 64),
        (slice (op 2), off, 64), (add (widen $x), (widen $y))))]>;
    def : Sem<["SADDL"#src#"_"#dst], [(set (op 0), (lanes lw, $x, $y, (slice (op 1), off, 64),
        (slice (op 2), off, 64), (add (swiden $x), (swiden $y))))]>;
    def : Sem<["USUBL"#src#"_"#dst], [(set (op 0), (lanes lw, $x, $y, (slice (op 1), off, 64),
        (slice (op 2), off, 64), (sub (widen $x), (widen $y))))]>;
    def : Sem<["SSUBL"#src#"_"#dst], [(set (op 0), (lanes lw, $x, $y, (slice (op 1), off, 64),
        (slice (op 2), off, 64), (sub (swiden $x), (swiden $y))))]>;
    def : Sem<["UMULL"#src#"_"#dst], [(set (op 0), (lanes lw, $x, $y, (slice (op 1), off, 64),
        (slice (op 2), off, 64), (mul (widen $x), (widen $y))))]>;
    def : Sem<["SMULL"#src#"_"#dst], [(set (op 0), (lanes lw, $x, $y, (slice (op 1), off, 64),
        (slice (op 2), off, 64), (mul (swiden $x), (swiden $y))))]>;
    def : Sem<["UADDW"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $y, (op 1),
        (lanes lw, $z, (slice (op 2), off, 64), (widen $z)), (add $d, $y)))]>;
    def : Sem<["SADDW"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $y, (op 1),
        (lanes lw, $z, (slice (op 2), off, 64), (swiden $z)), (add $d, $y)))]>;
    def : Sem<["UMLAL"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $p, (op 1),
        (lanes lw, $x, $y, (slice (op 2), off, 64), (slice (op 3), off, 64),
               (mul (widen $x), (widen $y))), (add $d, $p)))]>;
    def : Sem<["SMLAL"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $p, (op 1),
        (lanes lw, $x, $y, (slice (op 2), off, 64), (slice (op 3), off, 64),
               (mul (swiden $x), (swiden $y))), (add $d, $p)))]>;
  }
}
defm : Long<"v8i8", "v16i8", 8, "v8i16">;
defm : Long<"v4i16", "v8i16", 16, "v4i32">;
defm : Long<"v2i32", "v4i32", 32, "v2i64">;

//===--- Moves, immediates, lanes ------------------------------------------===//

// (MC may name q registers for the 64-bit arrangements: zextto writes the
// value zero-extended either way.)
def : Sem<["MOVIv2d_ns"], [(set (op 0), (zextto 0, (splat 2, (bytemask 1))))]>;
def : Sem<["MOVID"], [(set (op 0), (bytemask 1))]>;
def : Sem<["MOVIv16b_ns"], [(set (op 0), (zextto 0, (splat 16, (trunc 8, (imm 1)))))]>;
def : Sem<["MOVIv8b_ns"], [(set (op 0), (zextto 0, (splat 8, (trunc 8, (imm 1)))))]>;
foreach a = [A2S, A4S, A4H, A8H] in {
  def : Sem<["MOVI"#a.S], [(set (op 0), (zextto 0, (splat a.N, (shimm 1, a.LW))))]>;
  def : Sem<["MVNI"#a.S], [(set (op 0), (zextto 0, (splat a.N, (not (shimm 1, a.LW)))))]>;
}
def : Sem<["MOVIv2s_msl"], [(set (op 0), (zextto 0, (splat 2, (mslimm 1, 32))))]>;
def : Sem<["MOVIv4s_msl"], [(set (op 0), (zextto 0, (splat 4, (mslimm 1, 32))))]>;
def : Sem<["MVNIv2s_msl"], [(set (op 0), (zextto 0, (splat 2, (not (mslimm 1, 32)))))]>;
def : Sem<["MVNIv4s_msl"], [(set (op 0), (zextto 0, (splat 4, (not (mslimm 1, 32)))))]>;
// orr/bic immediate: Vd, Vd (tied), imm, shift.
foreach a = [A2S, A4S, A4H, A8H] in {
  // MC names a q register even for the 64-bit arrangements; the upper half
  // is zeroed as for any 64-bit vector write.
  def : Sem<["ORR"#a.S], [(set (op 0), (zextto 0, (or (trunc a.W, (op 1)),
                                                      (splat a.N, (shimm 2, a.LW)))))]>;
  def : Sem<["BIC"#a.S], [(set (op 0), (zextto 0, (and (trunc a.W, (op 1)),
                                                       (not (splat a.N, (shimm 2, a.LW))))))]>;
}
def : Sem<["FMOVv2f32_ns"], [(set (op 0), (zextto 0, (splat 2, (fpimm 1, 32))))]>;
def : Sem<["FMOVv4f32_ns"], [(set (op 0), (zextto 0, (splat 4, (fpimm 1, 32))))]>;
def : Sem<["FMOVv2f64_ns"], [(set (op 0), (zextto 0, (splat 2, (fpimm 1, 64))))]>;

// dup from a general register / a lane; scalar dup (mov s0, v1.s[1]).
foreach a = All in {
  def : Sem<["DUP"#a.S#"gpr"], [(set (op 0), (splat a.N, (trunc a.LW, (op 1))))]>;
  def : Sem<["DUP"#a.S#"lane"], [(set (op 0), (splat a.N, (lane 1, a.LW, 2)))]>;
}
foreach w = [8, 16, 32, 64] in
  def : Sem<["DUPi"#w], [(set (op 0), (lane 1, w, 2))]>;
// ins (mov v0.s[2], w1 / v1.s[1]): Vd, Vd, idx, Rn | Vn, idx2.
foreach w = [8, 16, 32, 64] in {
  def : Sem<["INSvi"#w#"gpr"], [(set (op 0), (insertlane w, (op 1), (trunc w, (op 3)), (imm 2)))]>;
  def : Sem<["INSvi"#w#"lane"], [(set (op 0), (insertlane w, (op 1), (lane 3, w, 4), (imm 2)))]>;
  // umov/smov: Rd, Vn, idx (the _idx0 forms of mov have the index too).
  def : Sem<["UMOVvi"#w, "UMOVvi"#w#"_idx0"], [(set (op 0), (zextto 0, (lane 1, w, 2)))]>;
}
multiclass Smov<string sfx, int w> {
  def : Sem<["SMOVvi"#sfx, "SMOVvi"#sfx#"_idx0"], [(set (op 0), (sextto 0, (lane 1, w, 2)))]>;
}
defm : Smov<"8to32", 8>;
defm : Smov<"8to64", 8>;
defm : Smov<"16to32", 16>;
defm : Smov<"16to64", 16>;
defm : Smov<"32to64", 32>;

//===--- Permutations, tables, reductions ----------------------------------===//

foreach a = All in
  foreach k = ["zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"] in
    def : Sem<[!toupper(k)#a.S], [(set (op 0), (perm k, a.LW, (op 1), (op 2)))]>;
def : Sem<["EXTv8i8", "EXTv16i8"], [(set (op 0), (ext 1))]>;
// tbl Vd, {table}, Vidx; tbx Vd, Vd (tied), {table}, Vidx.
foreach n = ["One", "Two", "Three", "Four"] in {
  def : Sem<["TBLv8i8"#n, "TBLv16i8"#n], [(set (op 0), (tbl0 (op 1), (op 2)))]>;
  def : Sem<["TBXv8i8"#n, "TBXv16i8"#n], [(set (op 0), (tbx (op 2), (op 3), (op 1)))]>;
}
// Reductions to a scalar (ADDV of bytes is with the popcount idiom).
foreach a = [A4H, A8H, A4S] in
  def : Sem<["ADDV"#a.S#"v"], [(set (op 0), (reduce "add", a.LW, (op 1)))]>;
foreach a = [A8B, A16B, A4H, A8H, A4S] in {
  def : Sem<["UMAXV"#a.S#"v"], [(set (op 0), (reduce "umax", a.LW, (op 1)))]>;
  def : Sem<["UMINV"#a.S#"v"], [(set (op 0), (reduce "umin", a.LW, (op 1)))]>;
  def : Sem<["SMAXV"#a.S#"v"], [(set (op 0), (reduce "smax", a.LW, (op 1)))]>;
  def : Sem<["SMINV"#a.S#"v"], [(set (op 0), (reduce "smin", a.LW, (op 1)))]>;
  def : Sem<["UADDLV"#a.S#"v"], [(set (op 0), (reduce "add", !mul(a.LW, 2),
                                                     (lanes a.LW, $x, (op 1), (widen $x))))]>;
  def : Sem<["SADDLV"#a.S#"v"], [(set (op 0), (reduce "add", !mul(a.LW, 2),
                                                     (lanes a.LW, $x, (op 1), (swiden $x))))]>;
}
def : Sem<["ADDPv2i64p"], [(set (op 0), (reduce "add", 64, (op 1)))]>;
foreach a = All in
  def : Sem<["ADDP"#a.S], [(set (op 0), (pairwise "add", a.LW, (op 1), (op 2)))]>;
foreach a = NoD in {
  def : Sem<["UMAXP"#a.S], [(set (op 0), (pairwise "umax", a.LW, (op 1), (op 2)))]>;
  def : Sem<["UMINP"#a.S], [(set (op 0), (pairwise "umin", a.LW, (op 1), (op 2)))]>;
  def : Sem<["SMAXP"#a.S], [(set (op 0), (pairwise "smax", a.LW, (op 1), (op 2)))]>;
  def : Sem<["SMINP"#a.S], [(set (op 0), (pairwise "smin", a.LW, (op 1), (op 2)))]>;
}

//===--- Floating point ----------------------------------------------------===//

multiclass FVBin<string mn, dag expr> {
  foreach a = FPs in
    def : Sem<[mn#a.S], [(set (op 0), (lanes a.LW, $x, $y, (op 1), (op 2), expr))]>;
}
defm : FVBin<"FADD", (fadd $x, $y)>;
defm : FVBin<"FSUB", (fsub $x, $y)>;
defm : FVBin<"FMUL", (fmul $x, $y)>;
defm : FVBin<"FDIV", (fdiv $x, $y)>;
defm : FVBin<"FMAX", (fmaxa $x, $y)>;
defm : FVBin<"FMIN", (fmina $x, $y)>;
defm : FVBin<"FMAXNM", (fmaxnm $x, $y)>;
defm : FVBin<"FMINNM", (fminnm $x, $y)>;
defm : FVBin<"FABD", (fabs (fsub $x, $y))>;
defm : FVBin<"FCMEQ", (mask $x, (fcmp "oeq", $x, $y))>;
defm : FVBin<"FCMGE", (mask $x, (fcmp "oge", $x, $y))>;
defm : FVBin<"FCMGT", (mask $x, (fcmp "ogt", $x, $y))>;
defm : FVBin<"FACGE", (mask $x, (fcmp "oge", (fabs $x), (fabs $y)))>;
defm : FVBin<"FACGT", (mask $x, (fcmp "ogt", (fabs $x), (fabs $y)))>;
// Fused: Vd, Vd (tied), Vn, Vm.
foreach a = FPs in {
  def : Sem<["FMLA"#a.S], [(set (op 0), (lanes a.LW, $d, $x, $y, (op 1), (op 2), (op 3),
                                               (fma $x, $y, $d)))]>;
  def : Sem<["FMLS"#a.S], [(set (op 0), (lanes a.LW, $d, $x, $y, (op 1), (op 2), (op 3),
                                               (fma (fneg $x), $y, $d)))]>;
  def : Sem<["FNEG"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fneg $x)))]>;
  def : Sem<["FABS"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fabs $x)))]>;
  def : Sem<["FSQRT"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fsqrt $x)))]>;
  def : Sem<["FCMEQ"#a.IS#"rz"], [(set (op 0), (lanes a.LW, $x, (op 1), (mask $x, (fcmp "oeq", $x, (cst 0, a.LW)))))]>;
  def : Sem<["FCMGE"#a.IS#"rz"], [(set (op 0), (lanes a.LW, $x, (op 1), (mask $x, (fcmp "oge", $x, (cst 0, a.LW)))))]>;
  def : Sem<["FCMGT"#a.IS#"rz"], [(set (op 0), (lanes a.LW, $x, (op 1), (mask $x, (fcmp "ogt", $x, (cst 0, a.LW)))))]>;
  def : Sem<["FCMLE"#a.IS#"rz"], [(set (op 0), (lanes a.LW, $x, (op 1), (mask $x, (fcmp "ole", $x, (cst 0, a.LW)))))]>;
  def : Sem<["FCMLT"#a.IS#"rz"], [(set (op 0), (lanes a.LW, $x, (op 1), (mask $x, (fcmp "olt", $x, (cst 0, a.LW)))))]>;
  def : Sem<["FADDP"#a.S], [(set (op 0), (pairwise "fadd", a.LW, (op 1), (op 2)))]>;
  def : Sem<["FMAXP"#a.S], [(set (op 0), (pairwise "fmax", a.LW, (op 1), (op 2)))]>;
  def : Sem<["FMINP"#a.S], [(set (op 0), (pairwise "fmin", a.LW, (op 1), (op 2)))]>;
  def : Sem<["FMAXNMP"#a.S], [(set (op 0), (pairwise "fmaxnm", a.LW, (op 1), (op 2)))]>;
  def : Sem<["FMINNMP"#a.S], [(set (op 0), (pairwise "fminnm", a.LW, (op 1), (op 2)))]>;
  def : Sem<["FRINTN"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (frint 0, $x)))]>;
  def : Sem<["FRINTM"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (frint 1, $x)))]>;
  def : Sem<["FRINTP"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (frint 2, $x)))]>;
  def : Sem<["FRINTZ"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (frint 3, $x)))]>;
  def : Sem<["FRINTA"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (frint 4, $x)))]>;
  def : Sem<["FRINTX"#a.S, "FRINTI"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (frint 0, $x)))]>;
  // Conversions (FP and integer lanes have the same width).
  def : Sem<["SCVTF"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (itofp a.LW, 1, $x)))]>;
  def : Sem<["UCVTF"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (itofp a.LW, 0, $x)))]>;
  def : Sem<["FCVTZS"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fcvtint a.LW, 1, 3, $x)))]>;
  def : Sem<["FCVTZU"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fcvtint a.LW, 0, 3, $x)))]>;
  def : Sem<["FCVTNS"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fcvtint a.LW, 1, 0, $x)))]>;
  def : Sem<["FCVTAS"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fcvtint a.LW, 1, 4, $x)))]>;
  def : Sem<["FCVTMS"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fcvtint a.LW, 1, 1, $x)))]>;
  def : Sem<["FCVTPS"#a.S], [(set (op 0), (lanes a.LW, $x, (op 1), (fcvtint a.LW, 1, 2, $x)))]>;
}
// By element: Vd, Vn, Vm, idx (fmla: Vd, Vd, Vn, Vm, idx).
multiclass FIndexed<string sfx, int lw, int n> {
  def : Sem<["FMUL"#sfx#"_indexed"], [(bind $e, (splat n, (lane 2, lw, 3))),
      (set (op 0), (lanes lw, $x, $y, (op 1), $e, (fmul $x, $y)))]>;
  def : Sem<["FMLA"#sfx#"_indexed"], [(bind $e, (splat n, (lane 3, lw, 4))),
      (set (op 0), (lanes lw, $d, $x, $y, (op 1), (op 2), $e, (fma $x, $y, $d)))]>;
  def : Sem<["FMLS"#sfx#"_indexed"], [(bind $e, (splat n, (lane 3, lw, 4))),
      (set (op 0), (lanes lw, $d, $x, $y, (op 1), (op 2), $e, (fma (fneg $x), $y, $d)))]>;
}
defm : FIndexed<"v2i32", 32, 2>;
defm : FIndexed<"v4i32", 32, 4>;
defm : FIndexed<"v2i64", 64, 2>;
defm : FIndexed<"v1i32", 32, 1>;
defm : FIndexed<"v1i64", 64, 1>;
multiclass IIndexed<string sfx, int lw, int n> {
  def : Sem<["MUL"#sfx#"_indexed"], [(bind $e, (splat n, (lane 2, lw, 3))),
      (set (op 0), (lanes lw, $x, $y, (op 1), $e, (mul $x, $y)))]>;
  def : Sem<["MLA"#sfx#"_indexed"], [(bind $e, (splat n, (lane 3, lw, 4))),
      (set (op 0), (lanes lw, $d, $x, $y, (op 1), (op 2), $e, (add $d, (mul $x, $y))))]>;
  def : Sem<["MLS"#sfx#"_indexed"], [(bind $e, (splat n, (lane 3, lw, 4))),
      (set (op 0), (lanes lw, $d, $x, $y, (op 1), (op 2), $e, (sub $d, (mul $x, $y))))]>;
}
defm : IIndexed<"v4i16", 16, 4>;
defm : IIndexed<"v8i16", 16, 8>;
defm : IIndexed<"v2i32", 32, 2>;
defm : IIndexed<"v4i32", 32, 4>;
// Precision: fcvtl (low half), fcvtl2 (high), fcvtn (Vd low), fcvtn2 (tied).
def : Sem<["FCVTLv2i32"], [(set (op 0), (lanes 32, $x, (slice (op 1), 0, 64), (fpconv 64, $x)))]>;
def : Sem<["FCVTLv4i32"], [(set (op 0), (lanes 32, $x, (slice (op 1), 64, 64), (fpconv 64, $x)))]>;
def : Sem<["FCVTNv2i32"], [(set (op 0), (lanes 64, $x, (op 1), (fpconv 32, $x)))]>;
def : Sem<["FCVTNv4i32"], [(set (op 0), (concat (lanes 64, $x, (op 2), (fpconv 32, $x)),
                                                (slice (op 1), 0, 64)))]>;
// Scalar pairwise and reductions.
def : Sem<["FADDPv2i32p"], [(set (op 0), (reduce "fadd", 32, (slice (op 1), 0, 64)))]>;
def : Sem<["FADDPv2i64p"], [(set (op 0), (reduce "fadd", 64, (op 1)))]>;
def : Sem<["FMAXVv4i32v"], [(set (op 0), (reduce "fmax", 32, (op 1)))]>;
def : Sem<["FMINVv4i32v"], [(set (op 0), (reduce "fmin", 32, (op 1)))]>;
def : Sem<["FMAXNMVv4i32v"], [(set (op 0), (reduce "fmaxnm", 32, (op 1)))]>;
def : Sem<["FMINNMVv4i32v"], [(set (op 0), (reduce "fminnm", 32, (op 1)))]>;

//===--- Structure loads and stores ----------------------------------------===//

// MC arrangement suffix, element width, register width.
class LArr<string s, int ew, int rw> {
  string S = s;
  int EW = ew;
  int RW = rw;
  int N = !div(rw, ew);
}
def L8B : LArr<"8b", 8, 64>;   def L16B : LArr<"16b", 8, 128>;
def L4H : LArr<"4h", 16, 64>;  def L8H : LArr<"8h", 16, 128>;
def L2S : LArr<"2s", 32, 64>;  def L4S : LArr<"4s", 32, 128>;
def L1D : LArr<"1d", 64, 64>;  def L2D : LArr<"2d", 64, 128>;
defvar LAll = [L8B, L16B, L4H, L8H, L2S, L4S, L1D, L2D];
defvar LNo1D = [L8B, L16B, L4H, L8H, L2S, L4S, L2D];

// ld1/st1 with 1-4 registers: contiguous. Operands: {regs}, Xn; post-index:
// Xn (written back), {regs}, Xn, Xm (xzr: by the transfer size).
multiclass LdSt1<string cnt, int n> {
  foreach a = LAll in {
    defvar nb = !mul(a.RW, n);
    def : Sem<["LD1"#cnt#"v"#a.S], [(set (op 0), (load nb, (op 1)))]>;
    def : Sem<["ST1"#cnt#"v"#a.S], [(store (op 1), (op 0))]>;
    def : Sem<["LD1"#cnt#"v"#a.S#"_POST"], [(set (op 1), (load nb, (op 2))),
        (set (op 0), (add (op 2), (postoff 3, !div(nb, 8))))]>;
    def : Sem<["ST1"#cnt#"v"#a.S#"_POST"], [(store (op 2), (op 1)),
        (set (op 0), (add (op 2), (postoff 3, !div(nb, 8))))]>;
  }
}
defm : LdSt1<"One", 1>;
defm : LdSt1<"Two", 2>;
defm : LdSt1<"Three", 3>;
defm : LdSt1<"Four", 4>;

// ld2-ld4/st2-st4: elements interleaved in memory.
multiclass LdStN<string ld, string st, string cnt, int n> {
  foreach a = LNo1D in {
    defvar nb = !mul(a.RW, n);
    def : Sem<[ld#cnt#"v"#a.S], [(set (op 0), (deint n, a.EW, (load nb, (op 1))))]>;
    def : Sem<[st#cnt#"v"#a.S], [(store (op 1), (inter n, a.EW, (op 0)))]>;
    def : Sem<[ld#cnt#"v"#a.S#"_POST"], [(set (op 1), (deint n, a.EW, (load nb, (op 2)))),
        (set (op 0), (add (op 2), (postoff 3, !div(nb, 8))))]>;
    def : Sem<[st#cnt#"v"#a.S#"_POST"], [(store (op 2), (inter n, a.EW, (op 1))),
        (set (op 0), (add (op 2), (postoff 3, !div(nb, 8))))]>;
  }
}
defm : LdStN<"LD2", "ST2", "Two", 2>;
defm : LdStN<"LD3", "ST3", "Three", 3>;
defm : LdStN<"LD4", "ST4", "Four", 4>;

// ld1r: one element replicated to every lane.
foreach a = LAll in {
  def : Sem<["LD1Rv"#a.S], [(set (op 0), (splat a.N, (load a.EW, (op 1))))]>;
  def : Sem<["LD1Rv"#a.S#"_POST"], [(set (op 1), (splat a.N, (load a.EW, (op 2)))),
      (set (op 0), (add (op 2), (postoff 3, !div(a.EW, 8))))]>;
}

// One lane: ld1 {v.s}[i]: Vd, Vd (tied), idx, Xn; post: Xn, Vd, Vd, idx,
// Xn, Xm. st1 {v.s}[i]: Vt, idx, Xn; post: Xn, Vt, idx, Xn, Xm.
foreach w = [8, 16, 32, 64] in {
  def : Sem<["LD1i"#w], [(set (op 0), (insertlane w, (op 1), (load w, (op 3)), (imm 2)))]>;
  def : Sem<["LD1i"#w#"_POST"], [(set (op 1), (insertlane w, (op 2), (load w, (op 4)), (imm 3))),
      (set (op 0), (add (op 4), (postoff 5, !div(w, 8))))]>;
  def : Sem<["ST1i"#w], [(store (op 2), (lane 0, w, 1))]>;
  def : Sem<["ST1i"#w#"_POST"], [(store (op 3), (lane 1, w, 2)),
      (set (op 0), (add (op 3), (postoff 4, !div(w, 8))))]>;
}

//===--- Scalar forms in SIMD registers, more widening/narrowing -----------===//

// Conversions of a scalar in an s/d register.
def : Sem<["SCVTFv1i32"], [(set (op 0), (itofp 32, 1, (op 1)))]>;
def : Sem<["UCVTFv1i32"], [(set (op 0), (itofp 32, 0, (op 1)))]>;
def : Sem<["SCVTFv1i64"], [(set (op 0), (itofp 64, 1, (op 1)))]>;
def : Sem<["UCVTFv1i64"], [(set (op 0), (itofp 64, 0, (op 1)))]>;
def : Sem<["FCVTZSv1i32"], [(set (op 0), (fcvtint 32, 1, 3, (op 1)))]>;
def : Sem<["FCVTZUv1i32"], [(set (op 0), (fcvtint 32, 0, 3, (op 1)))]>;
def : Sem<["FCVTZSv1i64"], [(set (op 0), (fcvtint 64, 1, 3, (op 1)))]>;
def : Sem<["FCVTZUv1i64"], [(set (op 0), (fcvtint 64, 0, 3, (op 1)))]>;
// Fixed point vectors: Vd, Vn, fbits.
foreach a = [A2S, A4S, A2D] in {
  def : Sem<["FCVTZS"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1),
                                                         (fcvtintfixed a.LW, 1, $x, 2)))]>;
  def : Sem<["FCVTZU"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1),
                                                         (fcvtintfixed a.LW, 0, $x, 2)))]>;
  def : Sem<["SCVTF"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1),
                                                        (itofpfixed a.LW, 1, $x, 2)))]>;
  def : Sem<["UCVTF"#a.S#"_shift"], [(set (op 0), (lanes a.LW, $x, (op 1),
                                                        (itofpfixed a.LW, 0, $x, 2)))]>;
}
// Scalar saturating add/subtract.
def S1B : Arr<"v1i8", 8, 1>; def S1H : Arr<"v1i16", 16, 1>; def S1S : Arr<"v1i32", 32, 1>;
defm : VBin<"UQADD", [S1B, S1H, S1S], (usatl $x, (add (widen $x), (widen $y)))>;
defm : VBin<"UQSUB", [S1B, S1H, S1S], (usatl $x, (sub (widen $x), (widen $y)))>;
defm : VBin<"SQADD", [S1B, S1H, S1S], (ssatl $x, (add (swiden $x), (swiden $y)))>;
defm : VBin<"SQSUB", [S1B, S1H, S1S], (ssatl $x, (sub (swiden $x), (swiden $y)))>;

// High-half saturating narrows (Vd, Vd tied, Vn).
multiclass Narrow2<string hi, int lw> {
  def : Sem<["SQXTN"#hi], [(set (op 0), (concat (lanes lw, $x, (op 2), (ssat !div(lw, 2), $x)),
                                                (slice (op 1), 0, 64)))]>;
  def : Sem<["UQXTN"#hi], [(set (op 0), (concat (lanes lw, $x, (op 2), (uqhalve $x)),
                                                (slice (op 1), 0, 64)))]>;
  def : Sem<["SQXTUN"#hi], [(set (op 0), (concat (lanes lw, $x, (op 2), (usat !div(lw, 2), $x)),
                                                 (slice (op 1), 0, 64)))]>;
}
defm : Narrow2<"v16i8", 16>;
defm : Narrow2<"v8i16", 32>;
defm : Narrow2<"v4i32", 64>;

// Pairwise add long (uaddlp/saddlp: Vd, Vn) and accumulate (uadalp: Vd, Vd,
// Vn): lane i = lanes 2i + 2i+1 of the source, widened.
multiclass AddLP<string src, string dst, int lw> {
  defvar wl = !mul(lw, 2);
  def : Sem<["UADDLP"#src#"_"#dst], [(set (op 0), (lanes wl, $p, (op 1),
                                                         (add (zext wl, (slice $p, 0, lw)),
                                                              (zext wl, (slice $p, lw, lw)))))]>;
  def : Sem<["SADDLP"#src#"_"#dst], [(set (op 0), (lanes wl, $p, (op 1),
                                                         (add (sext wl, (slice $p, 0, lw)),
                                                              (sext wl, (slice $p, lw, lw)))))]>;
  def : Sem<["UADALP"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $p, (op 1), (op 2),
                                                         (add $d, (add (zext wl, (slice $p, 0, lw)),
                                                                       (zext wl, (slice $p, lw, lw))))))]>;
  def : Sem<["SADALP"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $p, (op 1), (op 2),
                                                         (add $d, (add (sext wl, (slice $p, 0, lw)),
                                                                       (sext wl, (slice $p, lw, lw))))))]>;
}
defm : AddLP<"v8i8", "v4i16", 8>;
defm : AddLP<"v16i8", "v8i16", 8>;
defm : AddLP<"v4i16", "v2i32", 16>;
defm : AddLP<"v8i16", "v4i32", 16>;
defm : AddLP<"v2i32", "v1i64", 32>;
defm : AddLP<"v4i32", "v2i64", 32>;

// shll (shift left by the lane width, widening; "2": high half).
multiclass Shll<string lo, string hi, int lw> {
  def : Sem<["SHLL"#lo], [(set (op 0), (lanes lw, $x, (slice (op 1), 0, 64),
                                              (shl (widen $x), lw)))]>;
  def : Sem<["SHLL"#hi], [(set (op 0), (lanes lw, $x, (slice (op 1), 64, 64),
                                              (shl (widen $x), lw)))]>;
}
defm : Shll<"v8i8", "v16i8", 8>;
defm : Shll<"v4i16", "v8i16", 16>;
defm : Shll<"v2i32", "v4i32", 32>;

// Wide subtract (usubw/ssubw: Vd(2w), Vn(2w), Vm(w); "2": high half).
multiclass SubW<string lo, string hi, int lw, string dst> {
  defvar wl = !mul(lw, 2);
  foreach h = [0, 1] in {
    defvar src = !if(h, hi, lo);
    defvar off = !mul(h, 64);
    def : Sem<["USUBW"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $y, (op 1),
        (lanes lw, $z, (slice (op 2), off, 64), (widen $z)), (sub $d, $y)))]>;
    def : Sem<["SSUBW"#src#"_"#dst], [(set (op 0), (lanes wl, $d, $y, (op 1),
        (lanes lw, $z, (slice (op 2), off, 64), (swiden $z)), (sub $d, $y)))]>;
  }
}
defm : SubW<"v8i8", "v16i8", 8, "v8i16">;
defm : SubW<"v4i16", "v8i16", 16, "v4i32">;
defm : SubW<"v2i32", "v4i32", 32, "v2i64">;
