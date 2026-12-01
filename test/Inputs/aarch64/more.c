// AArch64 leaf functions for the lifter's difftest (no calls, no libc).
// Built with: clang --target=aarch64-linux-gnu -O2 -fno-vectorize
//   -fno-slp-vectorize -nostdlib -static -fuse-ld=lld -Wl,-e,0
#include <stdint.h>

// Stack frame with a local array (stp/ldp, sp-relative addressing).
uint64_t local_array(uint64_t seed, uint32_t n) {
  volatile uint64_t buf[24];
  for (unsigned i = 0; i < 24; ++i)
    buf[i] = seed * (i + 1) ^ (seed >> i);
  uint64_t s = 0;
  for (unsigned i = 0; i < (n & 31) && i < 24; ++i)
    s += buf[i];
  return s;
}

// Callee-saved registers under pressure (stp x19-x28 in the prologue).
uint64_t pressure(const uint64_t *p, uint32_t n) {
  uint64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8, i = 9,
           j = 10, k = 11, l = 12;
  for (uint32_t t = 0; t < (n & 15); ++t) {
    uint64_t x = p[t];
    a += x; b ^= a; c += b << 3; d -= c; e ^= d >> 7; f += e * 3;
    g ^= f; h += g >> 1; i -= h; j ^= i << 5; k += j; l ^= k * 5;
  }
  return a ^ b ^ c ^ d ^ e ^ f ^ g ^ h ^ i ^ j ^ k ^ l;
}

// Atomics without LSE: ldxr/stxr (ldaxr/stlxr) retry loops.
uint64_t fetch_add(uint64_t *p, uint64_t v) {
  return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}
int cas32(uint32_t *p, uint32_t expect, uint32_t desired) {
  return __atomic_compare_exchange_n(p, &expect, desired, 0, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST);
}
uint8_t xchg8(uint8_t *p, uint8_t v) {
  return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL);
}

// Bitfields: ubfx/sbfx/bfi/bfxil, extr.
struct packed {
  unsigned a : 3, b : 9, c : 13, d : 7;
};
uint32_t bitfields(uint32_t raw, uint32_t v) {
  struct packed p;
  __builtin_memcpy(&p, &raw, 4);
  p.b = v;
  p.d = p.a + p.c;
  uint32_t out;
  __builtin_memcpy(&out, &p, 4);
  return out;
}
int64_t sbits(int64_t x) { return (x << 7) >> 19; }
uint64_t extr_rot(uint64_t a, uint64_t b) { return (a << 17) | (b >> 47); }

// Wide multiplies and divisions (umulh, smulh, madd, sdiv by -1).
uint64_t mul128_hi(uint64_t a, uint64_t b) {
  return (uint64_t)(((unsigned __int128)a * b) >> 64);
}
int64_t smul128_hi(int64_t a, int64_t b) {
  return (int64_t)(((__int128)a * b) >> 64);
}
int64_t sdiv_any(int64_t a, int64_t b) { return b ? a / b : 0; }
uint32_t udiv_mod(uint32_t a, uint32_t b) { return b ? a / b * 31 + a % b : 7; }

// Conditional compares and selects (ccmp, csinc, csneg, cinv).
int range_check(int64_t x, int64_t lo, int64_t hi, int64_t y) {
  return (x >= lo && x <= hi) || y == 42 ? 1 : -1;
}
int64_t csel_mix(int64_t a, int64_t b) {
  int64_t r = a > b ? a + 1 : -b;
  return a == b ? ~r : r;
}

// Bit tests and counting (tbz/tbnz, clz, rbit, rev16).
uint64_t bit_tests(uint64_t x) {
  uint64_t r = 0;
  if (x & (1ull << 37))
    r |= 1;
  if (!(x & 4))
    r |= 2;
  return r + __builtin_clzll(x | 1) + __builtin_ctzll(x | (1ull << 63));
}
uint32_t rev16w(uint32_t x) {
  return ((x & 0x00ff00ffu) << 8) | ((x >> 8) & 0x00ff00ffu);
}

// Sign/zero-extending loads and narrow stores.
int64_t loads(const int8_t *b, const int16_t *h, const int32_t *w,
              const uint8_t *ub) {
  return b[3] + h[5] * 3 + w[1] * 5 + ub[7] * 7 + (uint16_t)h[2];
}
void stores(uint8_t *p, uint64_t v) {
  p[0] = (uint8_t)v;
  *(uint16_t *)(p + 2) = (uint16_t)(v >> 8);
  *(uint32_t *)(p + 4) = (uint32_t)(v >> 16);
  *(uint64_t *)(p + 8) = v ^ 0x5555;
}

// 16-byte copies (ldp/stp q or x pairs).
struct big {
  uint64_t a[6];
};
void copy_big(struct big *d, const struct big *s) { *d = *s; }

// Thread pointer (mrs tpidr_el0).
uint64_t thread_word(void) {
  uint64_t tp;
  __asm__("mrs %0, tpidr_el0" : "=r"(tp));
  return *(volatile uint64_t *)(tp + 16);
}

// More live values than scratch registers: x19-x28 are saved with stp in
// the prologue and restored with ldp (stack promotion removes the pairs).
#define A(n) uint64_t a##n = p[n];
#define U(n) a##n = a##n * 3 + (a##n >> 5) + x;
#define X(n) ^ a##n
uint64_t spills(const uint64_t *p, uint32_t n) {
  A(0) A(1) A(2) A(3) A(4) A(5) A(6) A(7) A(8) A(9) A(10) A(11) A(12) A(13)
  A(14) A(15) A(16) A(17) A(18) A(19) A(20) A(21) A(22) A(23) A(24) A(25)
  for (uint32_t t = 0; t < (n & 7); ++t) {
    uint64_t x = p[t + 26];
    U(0) U(1) U(2) U(3) U(4) U(5) U(6) U(7) U(8) U(9) U(10) U(11) U(12)
    U(13) U(14) U(15) U(16) U(17) U(18) U(19) U(20) U(21) U(22) U(23) U(24)
    U(25)
  }
  return 0 X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11)
      X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23)
      X(24) X(25);
}

// Calls (bl, blr, tail calls); in the difftest callees run in Unicorn.
__attribute__((noinline)) uint64_t callee_mix(uint64_t a, uint64_t b) {
  return a * 7 + (b ^ (a >> 3));
}
uint64_t caller(uint64_t a, uint64_t b) {
  uint64_t x = callee_mix(a, b);
  uint64_t y = callee_mix(b, x);
  return x + y * 3;
}
uint64_t call_ptr(uint64_t (*fn)(uint64_t, uint64_t), uint64_t a) {
  return fn(a, a + 1) + 1;
}
uint64_t tail(uint64_t a) { return callee_mix(a + 1, a); }

// System calls (svc #0): number in x8, arguments x0-x5, result x0; the
// difftest runs a fake kernel on both sides.
static inline long sys3(long nr, long a, long b, long c) {
  register long x8 __asm__("x8") = nr;
  register long x0 __asm__("x0") = a;
  register long x1 __asm__("x1") = b;
  register long x2 __asm__("x2") = c;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
  return x0;
}
long syscalls(long fd, long *buf, long n) {
  long before = buf[0];
  long r = sys3(63, fd, (long)buf, n); // read: writes buf[0]
  long w = sys3(64, fd + 1, (long)buf, buf[0] & 255);
  return r + w * 3 + before + buf[0];
}

// Compare-and-swap that succeeds (the expected value is read first) and a
// 16-bit atomic min.
int cas_hit(uint64_t *p, uint64_t desired) {
  uint64_t e = __atomic_load_n(p, __ATOMIC_RELAXED);
  int ok = __atomic_compare_exchange_n(p, &e, desired, 0, __ATOMIC_ACQ_REL,
                                       __ATOMIC_RELAXED);
  return ok * 2 + (int)(e & 1);
}
uint16_t umin16(uint16_t *p, uint16_t v) {
  return __atomic_fetch_min(p, v, __ATOMIC_RELAXED);
}

// 128-bit compare-and-swap that succeeds (casp with LSE) and dc zva.
int cas128_hit(unsigned __int128 *p, uint64_t lo) {
  p = (unsigned __int128 *)((unsigned long)p & ~15ul);
  unsigned __int128 e = *p;
  unsigned __int128 d = ((unsigned __int128)~lo << 64) | lo;
  return __atomic_compare_exchange_n(p, &e, d, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE);
}
void zero_block(char *p) { __asm__ volatile("dc zva, %0" ::"r"(p) : "memory"); }
