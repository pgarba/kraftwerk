// Every integer comparison at 32 and 64 bits, as a branch and as a select:
// cmp + b.cond / cset / csel after the flag canonicalizations.
#include <stdint.h>

#define CMP(T, name, op)                                                     \
  int br_##name(T a, T b) {                                                  \
    if (a op b)                                                              \
      return 11;                                                             \
    __asm__ volatile("" ::: "memory");                                       \
    return 22;                                                               \
  }                                                                          \
  T sel_##name(T a, T b, T c, T d) { return a op b ? c : d; }

CMP(int64_t, slt64, <) CMP(int64_t, sle64, <=) CMP(int64_t, sgt64, >)
CMP(int64_t, sge64, >=) CMP(uint64_t, ult64, <) CMP(uint64_t, ule64, <=)
CMP(uint64_t, ugt64, >) CMP(uint64_t, uge64, >=) CMP(int64_t, eq64, ==)
CMP(int64_t, ne64, !=)
CMP(int32_t, slt32, <) CMP(int32_t, sle32, <=) CMP(int32_t, sgt32, >)
CMP(int32_t, sge32, >=) CMP(uint32_t, ult32, <) CMP(uint32_t, ule32, <=)
CMP(uint32_t, ugt32, >) CMP(uint32_t, uge32, >=)

// Overflow checks (adds/subs + b.vs / b.cs) and compare-with-negative (cmn).
int add_ovf(int64_t a, int64_t b) {
  int64_t r;
  return __builtin_add_overflow(a, b, &r) ? 1 : (int)(r & 7) + 2;
}
int sub_ovf32(int32_t a, int32_t b) {
  int32_t r;
  return __builtin_sub_overflow(a, b, &r) ? 1 : (int)(r & 7) + 2;
}
int uadd_carry(uint64_t a, uint64_t b) {
  uint64_t r;
  return __builtin_add_overflow(a, b, &r) ? 1 : (int)(r & 7) + 2;
}
int cmn_neg(int64_t a) { return a == -5 ? 3 : a < -100 ? 4 : 5; }
// 128-bit compare (cmp + sbcs / ccmp chains).
int lt128(unsigned __int128 a, unsigned __int128 b) { return a < b; }
int slt128(__int128 a, __int128 b) { return a < b; }
