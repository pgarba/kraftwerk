// Win64 register save slots above an escaping local: `saved` keeps x, y and
// z in callee-saved registers across a call that receives a pointer to its
// buffer. See test/Lift/savearea.test.

#define MS __attribute__((ms_abi))

MS __attribute__((noinline)) void fill(long *p, long n) {
  for (int i = 0; i < 4; ++i)
    p[i] = n * i + p[i & 1];
}

MS long saved(long a, long b, long c) {
  long buf[4] = {a, b, 0, 0};
  long x = a * 3, y = b * 5, z = c * 7;
  fill(buf, c);
  return buf[0] + buf[1] + buf[2] + buf[3] + x + y * z;
}
