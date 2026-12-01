// Jump tables and computed jumps on AArch64 (--resolve).
#include <stdint.h>

// Dense switch: different work per case (no lookup table), so a jump
// table (adr + ldrb/ldrh + add + br).
long dense(int x, long y) {
  switch (x) {
  case 0: return y * 11 + 1;
  case 1: return y / 7 + x;
  case 2: return (y << 3) - y;
  case 3: return y ^ (y >> 9);
  case 4: return ~y + 5;
  case 5: return y * y - 3;
  case 6: return -y | 0x40;
  case 7: return (y & 0xff) * 13;
  case 8: return y % 1000;
  default: return -1;
  }
}

// An interpreter loop with an offset range.
long interp(const unsigned char *code, long acc) {
  for (int pc = 0; pc < 16; ++pc) {
    switch (code[pc] % 8 + 10) {
    case 10: acc += 3; break;
    case 11: acc *= 5; break;
    case 12: acc ^= 0x1234; break;
    case 13: acc -= pc; break;
    case 14: acc = acc << 1 | (long)((unsigned long)acc >> 63); break;
    case 15: acc += code[pc]; break;
    case 16: acc = ~acc; break;
    case 17: return acc;
    }
  }
  return acc;
}

// A large switch (wider table entries).
long big(unsigned x, long y) {
  switch (x) {
#define C(n) case n: y = y * (n + 3) ^ (y >> (n % 13)); break;
  C(0) C(1) C(2) C(3) C(4) C(5) C(6) C(7) C(8) C(9) C(10) C(11) C(12) C(13)
  C(14) C(15) C(16) C(17) C(18) C(19) C(20) C(21) C(22) C(23) C(24) C(25)
  C(26) C(27) C(28) C(29) C(30) C(31) C(32) C(33) C(34) C(35) C(36) C(37)
  C(38) C(39) C(40) C(41) C(42) C(43) C(44) C(45) C(46) C(47) C(48) C(49)
  default: return 0;
  }
  return y + x;
}

// A computed jump through a constant table of addresses.
typedef int (*op_fn)(int);
static int inc(int x) { return x + 1; }
static int dbl(int x) { return x * 2; }
static int neg(int x) { return -x; }
static op_fn const ops[3] = {inc, dbl, neg};
int dispatch(int x) { return ops[1](x) + ops[2](x); }
