// Scalar floating point on AArch64 (no libc: builtins only).
#include <stdint.h>

double poly(double x, double y) { return x * x * 0.5 - y / 3.0 + 1.25; }
float fpoly(float x, float y) { return x * y - x / 7.0f + 2.0f; }
double fused(double a, double b, double c) { return __builtin_fma(a, b, -c); }
double mix_prec(float a, double b) { return (double)a * b + (float)(b - a); }
int64_t to_i64(double x) { return (int64_t)x; }
uint32_t to_u32(float x) { return (uint32_t)x; }
int32_t round_i32(double x) { return (int32_t)__builtin_round(x); }
double from_ints(int32_t a, uint64_t b) { return (double)a + (double)b; }
float from_u32(uint32_t a) { return (float)a; }
double minmax(double a, double b) {
  return __builtin_fmin(a, b) * 2 + __builtin_fmax(a, b);
}
double rounding(double a) {
  return __builtin_floor(a) + __builtin_ceil(a) * 2 + __builtin_trunc(a) * 4 +
         __builtin_round(a) * 8 + __builtin_rint(a) * 16;
}
double roots(double a) { return __builtin_sqrt(__builtin_fabs(a)) - a; }
int compare(double a, double b) {
  if (a < b) return 1;
  if (a == b) return 2;
  if (a > b) return 3;
  return 4; // unordered
}
float select_f(float a, float b, int c) { return c > 3 ? a : -b; }
int both(double a, double b, double c) { return a < b && b <= c; }
double constants(double a) { return a * 1.5 + 0.25 - 31.0; }
uint64_t bits_of(double a) {
  uint64_t u;
  __builtin_memcpy(&u, &a, 8);
  return u ^ (u >> 52);
}
