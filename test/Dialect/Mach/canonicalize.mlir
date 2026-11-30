// RUN: kraftwerk-opt %s -canonicalize -split-input-file | FileCheck %s

// CHECK-LABEL: @slice_full
// CHECK-NEXT: return %arg0
func.func @slice_full(%x: i64) -> i64 {
  %r = mach.slice %x[0] : i64 -> i64
  return %r : i64
}

// CHECK-LABEL: @slice_slice
// CHECK-NEXT: %[[R:.*]] = mach.slice %arg0[24] : i64 -> i8
// CHECK-NEXT: return %[[R]]
func.func @slice_slice(%x: i64) -> i8 {
  %a = mach.slice %x[16] : i64 -> i32
  %b = mach.slice %a[8] : i32 -> i8
  return %b : i8
}

// AH write, then AL read: AL comes from the untouched base.
// CHECK-LABEL: @slice_insert_disjoint
// CHECK-NEXT: %[[R:.*]] = mach.slice %arg0[0] : i64 -> i8
// CHECK-NEXT: return %[[R]]
func.func @slice_insert_disjoint(%rax: i64, %v: i8) -> i8 {
  %w = mach.insert %v into %rax[8] : i8 into i64
  %al = mach.slice %w[0] : i64 -> i8
  return %al : i8
}

// CHECK-LABEL: @slice_insert_exact
// CHECK-NEXT: return %arg1
func.func @slice_insert_exact(%rax: i64, %v: i16) -> i16 {
  %w = mach.insert %v into %rax[0] : i16 into i64
  %ax = mach.slice %w[0] : i64 -> i16
  return %ax : i16
}

// CHECK-LABEL: @slice_insert_inner
// CHECK-NEXT: %[[R:.*]] = mach.slice %arg1[8] : i16 -> i8
// CHECK-NEXT: return %[[R]]
func.func @slice_insert_inner(%rax: i64, %v: i16) -> i8 {
  %w = mach.insert %v into %rax[0] : i16 into i64
  %ah = mach.slice %w[8] : i64 -> i8
  return %ah : i8
}

// 32-bit GPR write zero-extends: the upper half is a constant 0.
// CHECK-LABEL: @slice_extui
// CHECK-NEXT: %[[Z:.*]] = arith.constant 0 : i32
// CHECK-NEXT: return %arg0, %[[Z]]
func.func @slice_extui(%eax: i32) -> (i32, i32) {
  %rax = arith.extui %eax : i32 to i64
  %lo = mach.slice %rax[0] : i64 -> i32
  %hi = mach.slice %rax[32] : i64 -> i32
  return %lo, %hi : i32, i32
}

// CHECK-LABEL: @slice_const
// CHECK-NEXT: %[[C:.*]] = arith.constant 52 : i8
// CHECK-NEXT: return %[[C]]
func.func @slice_const() -> i8 {
  %c = arith.constant 0x123456 : i64
  %r = mach.slice %c[8] : i64 -> i8
  return %r : i8
}

// CHECK-LABEL: @insert_reslice
// CHECK-NEXT: return %arg0
func.func @insert_reslice(%rax: i64) -> i64 {
  %ax = mach.slice %rax[0] : i64 -> i16
  %r = mach.insert %ax into %rax[0] : i16 into i64
  return %r : i64
}

// CHECK-LABEL: @insert_overwrite
// CHECK-NEXT: %[[R:.*]] = mach.insert %arg2 into %arg0[8] : i8 into i64
// CHECK-NEXT: return %[[R]]
func.func @insert_overwrite(%rax: i64, %a: i8, %b: i8) -> i64 {
  %w1 = mach.insert %a into %rax[8] : i8 into i64
  %w2 = mach.insert %b into %w1[8] : i8 into i64
  return %w2 : i64
}

// CHECK-LABEL: @insert_const
// CHECK-NEXT: %[[C:.*]] = arith.constant 4660 : i32
// CHECK-NEXT: return %[[C]]
func.func @insert_const() -> i32 {
  %d = arith.constant 0x1200 : i32
  %v = arith.constant 0x34 : i8
  %r = mach.insert %v into %d[0] : i8 into i32
  return %r : i32
}

// Unused lazy flags disappear.
// CHECK-LABEL: @dead_flags
// CHECK-NOT: mach.flag
func.func @dead_flags(%a: i64, %b: i64) -> i64 {
  %s = arith.addi %a, %b : i64
  %cf = mach.flag cf, add(%a, %b) : i64, i64
  %of = mach.flag of, add(%a, %b) : i64, i64
  return %s : i64
}

// -----

// Condition codes over cmp/test flags become integer comparisons.
// CHECK-LABEL: @cc_l
// CHECK-NEXT: %[[R:.*]] = arith.cmpi slt, %arg0, %arg1 : i64
// CHECK-NEXT: return %[[R]]
func.func @cc_l(%a: i64, %b: i64) -> i1 {
  %sf = mach.flag sf, sub(%a, %b) : i64, i64
  %of = mach.flag of, sub(%a, %b) : i64, i64
  %l = arith.xori %sf, %of : i1
  return %l : i1
}

// CHECK-LABEL: @cc_be
// CHECK-NEXT: %[[R:.*]] = arith.cmpi ule, %arg0, %arg1 : i32
// CHECK-NEXT: return %[[R]]
func.func @cc_be(%a: i32, %b: i32) -> i1 {
  %cf = mach.flag cf, sub(%a, %b) : i32, i32
  %zf = mach.flag zf, sub(%a, %b) : i32, i32
  %be = arith.ori %cf, %zf : i1
  return %be : i1
}

// CHECK-LABEL: @cc_le
// CHECK-NEXT: %[[R:.*]] = arith.cmpi sle, %arg0, %arg1 : i32
// CHECK-NEXT: return %[[R]]
func.func @cc_le(%a: i32, %b: i32) -> i1 {
  %zf = mach.flag zf, sub(%a, %b) : i32, i32
  %sf = mach.flag sf, sub(%a, %b) : i32, i32
  %of = mach.flag of, sub(%a, %b) : i32, i32
  %l = arith.xori %sf, %of : i1
  %le = arith.ori %zf, %l : i1
  return %le : i1
}

// test r, r: ZF is r == 0, SF is r < 0, CF/OF are clear.
// CHECK-LABEL: @test_rr
// CHECK-DAG: %[[F:.*]] = arith.constant false
// CHECK-DAG: %[[Z:.*]] = arith.cmpi eq, %arg0, %{{.*}} : i64
// CHECK-DAG: %[[S:.*]] = arith.cmpi slt, %arg0, %{{.*}} : i64
// CHECK: return %[[Z]], %[[S]], %[[F]], %[[F]]
func.func @test_rr(%r: i64) -> (i1, i1, i1, i1) {
  %t = arith.andi %r, %r : i64
  %zf = mach.flag zf, logic(%t) : i64
  %sf = mach.flag sf, logic(%t) : i64
  %cf = mach.flag cf, logic(%t) : i64
  %of = mach.flag of, logic(%t) : i64
  return %zf, %sf, %cf, %of : i1, i1, i1, i1
}

// -----

// CHECK-LABEL: @slice_of_concat
// CHECK-NEXT: %[[S:.*]] = mach.slice %arg1[8] : i32 -> i16
// CHECK-NEXT: return %arg1, %[[S]]
func.func @slice_of_concat(%a: i32, %b: i32) -> (i32, i16) {
  %c = mach.concat %a, %b : i32, i32 -> i64
  %x = mach.slice %c[32] : i64 -> i32
  %y = mach.slice %c[40] : i64 -> i16
  return %x, %y : i32, i16
}

// -----

// Consecutive slices covering a value are the value.
// CHECK-LABEL: @concat_of_slices
// CHECK-NEXT: return %arg0
func.func @concat_of_slices(%x: i64) -> i64 {
  %lo = mach.slice %x[0] : i64 -> i32
  %hi = mach.slice %x[32] : i64 -> i32
  %c = mach.concat %lo, %hi : i32, i32 -> i64
  return %c : i64
}

// -----

// CHECK-LABEL: @concat_const
// CHECK: arith.constant 8589934593 : i64
func.func @concat_const() -> i64 {
  %one = arith.constant 1 : i32
  %two = arith.constant 2 : i32
  %c = mach.concat %one, %two : i32, i32 -> i64
  return %c : i64
}

// -----

// CHECK-LABEL: @bitcast_roundtrip
// CHECK-NEXT: return %arg0
func.func @bitcast_roundtrip(%x: i128) -> i128 {
  %v = mach.bitcast %x : i128 to vector<4xi32>
  %w = mach.bitcast %v : vector<4xi32> to vector<8xi16>
  %y = mach.bitcast %w : vector<8xi16> to i128
  return %y : i128
}

// -----

// CHECK-LABEL: @slice_of_sext
// CHECK-NEXT: %[[S:.*]] = mach.slice %arg0[8] : i32 -> i16
// CHECK-NEXT: return %arg0, %[[S]]
func.func @slice_of_sext(%x: i32) -> (i32, i16) {
  %e = arith.extsi %x : i32 to i64
  %lo = mach.slice %e[0] : i64 -> i32
  %mid = mach.slice %e[8] : i64 -> i16
  return %lo, %mid : i32, i16
}

// -----

// Store-to-load forwarding: addresses compared as base + constant, no
// stack-pointer analysis needed (the base here is an unknown block value).
// CHECK-LABEL: @forward_same_slot
// CHECK-NEXT: return %arg2
func.func @forward_same_slot(%m: !mach.mem, %sp: i64, %v: i64) -> i64 {
  %c-48 = arith.constant -48 : i64
  %a = arith.addi %sp, %c-48 : i64
  %m1 = mach.store %v, %m[%a] : i64
  %x = mach.load %m1[%a] : i64
  return %x : i64
}

// A store to another offset from the same base is skipped; the covering
// store's high dword is extracted.
// CHECK-LABEL: @forward_past_disjoint
// CHECK: %[[S:.*]] = arith.shrui %arg2, %{{.*}} : i64
// CHECK-NEXT: %[[T:.*]] = arith.trunci %[[S]] : i64 to i32
// CHECK-NEXT: return %[[T]]
func.func @forward_past_disjoint(%m: !mach.mem, %sp: i64, %v: i64, %w: i64) -> i32 {
  %c8 = arith.constant 8 : i64
  %c-16 = arith.constant -16 : i64
  %c-12 = arith.constant -12 : i64
  %a = arith.addi %sp, %c8 : i64
  %b = arith.addi %sp, %c-16 : i64
  %d = arith.addi %sp, %c-12 : i64
  %m1 = mach.store %v, %m[%a] : i64
  %m2 = mach.store %w, %m1[%b] : i64
  %m3 = mach.store %w, %m2[%sp] : i64
  %x = mach.load %m3[%a] : i64
  %h = arith.addi %sp, %c8 : i64
  %c4 = arith.constant 4 : i64
  %hi = arith.addi %h, %c4 : i64
  %y = mach.load %m3[%hi] : i32
  return %y : i32
}

// Another base, or a partial overlap: no forwarding.
// CHECK-LABEL: @no_forward
// CHECK: mach.load
// CHECK: mach.load
func.func @no_forward(%m: !mach.mem, %p: i64, %q: i64, %v: i64) -> i64 {
  %m1 = mach.store %v, %m[%p] : i64
  %x = mach.load %m1[%q] : i64
  %c4 = arith.constant 4 : i64
  %p4 = arith.addi %p, %c4 : i64
  %y = mach.load %m1[%p4] : i64
  %r = arith.addi %x, %y : i64
  return %r : i64
}

// A narrower store inside the loaded bytes (`and dword ptr [rsp], r15d`
// after `push r15`, then `pop r15`): the low dword is inserted into the
// pushed value.
// CHECK-LABEL: @forward_partial_store
// CHECK-NOT: mach.load
// CHECK: arith.andi %arg2, %{{.*}} : i64
// CHECK: arith.ori
func.func @forward_partial_store(%m: !mach.mem, %sp: i64, %v: i64, %w: i32) -> i64 {
  %m1 = mach.store %v, %m[%sp] : i64
  %m2 = mach.store %w, %m1[%sp] : i32
  %x = mach.load %m2[%sp] : i64
  return %x : i64
}

// Across a block with a single predecessor; the base is the incoming value.
// CHECK-LABEL: @forward_single_pred
// CHECK-NEXT: return %arg2
func.func @forward_single_pred(%m: !mach.mem, %sp: i64, %v: i64) -> i64 {
  %m1 = mach.store %v, %m[%sp] : i64
  cf.br ^bb1(%m1, %sp : !mach.mem, i64)
^bb1(%mm: !mach.mem, %s: i64):
  %x = mach.load %mm[%s] : i64
  return %x : i64
}

// -----

// rcl eax, 10: the rotate of CF:a over 33 bits becomes 32-bit arithmetic,
// the carry out bit 22 of a.
// CHECK-LABEL: @rcl_const
// CHECK-NOT: i33
// CHECK: arith.shli %{{.*}}, %c9_i32
// CHECK: mach.slice %arg0[22] : i32 -> i1
func.func @rcl_const(%a: i32, %cf: i1) -> (i32, i1) {
  %c10 = arith.constant 10 : i33
  %c23 = arith.constant 23 : i33
  %c32 = arith.constant 32 : i33
  %x = mach.concat %a, %cf : i32, i1 -> i33
  %l = arith.shli %x, %c10 : i33
  %r = arith.shrui %x, %c23 : i33
  %o = arith.ori %l, %r : i33
  %res = mach.slice %o[0] : i33 -> i32
  %h = arith.shrui %o, %c32 : i33
  %co = mach.slice %h[0] : i33 -> i1
  return %res, %co : i32, i1
}
