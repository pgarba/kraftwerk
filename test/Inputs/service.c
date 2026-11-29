// Win64-convention functions for the service tests (test/Service): wrapped
// into a PE by make-pe-from-elf.py, then analyzed, lifted and patched.

#define W __attribute__((ms_abi, noinline))

long g_counter;
volatile long g_sink;

W long helper(long x) { return x * 7 + (x >> 3); }

W void store_global(long v) { g_counter = v; }

W long caller(long a, long b) {
  store_global(a);
  return helper(a) + helper(b) * 3;
}

W long sum_to(long n) {
  long s = 0;
  for (long i = 0; i < n; ++i)
    s += i ^ (s >> 2);
  return s;
}

W long classify(long x) {
  switch (x & 7) {
  case 0: return 11;
  case 1: return 23;
  case 2: return 5;
  case 3: return 99;
  case 4: return 7;
  case 5: return 1;
  default: return -1;
  }
}

W long divide(long a, long b) { return b ? a / b + a % b : 0; }

W _Bool is_even(long x) { return (x & 1) == 0; }

W long five_args(long a, long b, long c, long d, long e) {
  return a + 2 * b + 3 * c + 4 * d + 5 * e;
}

W long calls_five(long x) { return five_args(x, x + 1, x + 2, x + 3, x + 4); }

W void no_result(long x) { g_sink = x * 3; }
