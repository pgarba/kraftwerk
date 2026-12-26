// Inputs for the small agent-tool tests: string literals (search_strings range),
// a call chain (xrefs_to kind filter), a function to comment (lift header).
const char *marker_a = "alpha_marker_string";
const char *marker_b = "beta_marker_string";
long g_sink;
__attribute__((noinline)) long leaf(long x) { return x * 7 + (x >> 2); }
__attribute__((noinline)) long mid(long x) { return leaf(x) + leaf(x + 1); }
long entry(long x) {
  g_sink = (long)marker_a;
  return mid(x) + (long)marker_b;
}
