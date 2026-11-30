// Loop shapes for the pseudo C's for loops. See test/Service/pseudoc.test.

long sum(const int *a, long n) {
  long s = 0;
  for (long i = 0; i < n; ++i)
    s += a[i] * 3;
  return s;
}

void fill2d(int *m, int rows, int cols) {
  for (int r = 0; r < rows; ++r)
    for (int c = 0; c < cols; ++c)
      m[r * cols + c] = r ^ c;
}

unsigned long strlen_(const char *s) {
  const char *p = s;
  while (*p)
    ++p;
  return (unsigned long)(p - s);
}

int countdown(volatile int *x, int n) {
  int k = 0;
  for (int i = n; i > 0; i -= 2)
    k += *x + i;
  return k;
}

struct node { struct node *next; long value; };

long list_sum(const struct node *p) {
  long s = 0;
  while (p) {
    s += p->value;
    p = p->next;
  }
  return s;
}

unsigned long gcd(unsigned long a, unsigned long b) {
  while (b) {
    unsigned long t = a % b;
    a = b;
    b = t;
  }
  return a;
}
