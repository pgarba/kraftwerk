// Test methods for the DEX lifter: every opcode family, compared on the JVM
// against the lifted JNI C (test/Dex/jvm-difftest.test). No lambdas: d8
// desugars them into classes the JVM does not have.
public class Ops {
  int fi; long fl; float ff; double fd; boolean fz; byte fb; char fc; short fs; String fstr; int[] farr;
  static int si; static long sl; static double sd; static String sstr = "init";

  interface Shape { double area(); }
  static class Rect implements Shape {
    final double w, h;
    Rect(double w, double h) { this.w = w; this.h = h; }
    public double area() { return w * h; }
    public String toString() { return "Rect(" + w + "x" + h + ")"; }
  }
  static class Square extends Rect {
    Square(double s) { super(s, s); }
    @Override public double area() { return super.area() + 0.0; }
  }

  // Integer arithmetic with Java semantics.
  static int intOps(int a, int b) {
    int r = a + b;
    r ^= a - b;
    r += a * b;
    r += a & b | a ^ b;
    r += a << b;
    r += a >> b;
    r += a >>> b;
    r += ~a;
    r += -b;
    r += a / (b == 0 ? 1 : b);
    r += a % (b == 0 ? 7 : b);
    r += a * 1000 + 7;
    r += a / 3 + a % 5 + (a << 3) + (a >>> 30) + (a >> 1);
    return r;
  }
  static long longOps(long a, long b, int s) {
    long r = a + b;
    r ^= a - b;
    r += a * b;
    r += a & b | a ^ b;
    r += a << s;
    r += a >> s;
    r += a >>> s;
    r += ~a + -b;
    r += a / (b == 0 ? 1 : b);
    r += a % (b == 0 ? 7 : b);
    r += a * 1000000007L + (a >> 7);
    return r;
  }
  static int divide(int a, int b) { return a / b; }
  static int remainder(int a, int b) { return a % b; }
  static long ldivide(long a, long b) { return a / b + a % b; }
  static int divLit(int a) { return a / 7 + a % 13 + a / -1 + a % -1; }

  static double floatOps(float a, float b, double c, double d) {
    float f = a + b;
    f += a - b;
    f += a * b;
    f += a / b;
    f += a % b;
    f = -f;
    double r = c + d;
    r += c - d;
    r += c * d;
    r += c / d;
    r += c % d;
    r = -r;
    return f + r;
  }
  static long conversions(int i, long l, float f, double d) {
    long r = (long) i + (int) l + (long) f + (int) f + (long) d + (int) d;
    r += (byte) i + (char) i + (short) i;
    r += (long) (float) l + (long) (double) l + (long) (float) i + (long) (double) i;
    r += (long) (double) f + (long) (float) d;
    return r;
  }
  static int compares(long a, long b, float c, float d, double e, double f) {
    int r = 0;
    if (a < b) r |= 1;
    if (a == b) r |= 2;
    if (c < d) r |= 4;
    if (c > d) r |= 8;
    if (c == d) r |= 16;
    if (e <= f) r |= 32;
    if (e >= f) r |= 64;
    if (e != f) r |= 128;
    r += Long.compare(a, b) + Float.compare(c, d) * 3 + Double.compare(e, f) * 9;
    return r;
  }

  // Arrays of every element type.
  static long arrays(int n) {
    if (n < 0) n = -n;
    n = n % 50;
    int[] ia = new int[n + 1];
    long[] la = new long[n + 1];
    float[] fa = new float[n + 1];
    double[] da = new double[n + 1];
    boolean[] za = new boolean[n + 1];
    byte[] ba = new byte[n + 1];
    char[] ca = new char[n + 1];
    short[] sa = new short[n + 1];
    String[] oa = new String[n + 1];
    for (int i = 0; i <= n; i++) {
      ia[i] = i * 3; la[i] = i * 100000000000L; fa[i] = i / 2f; da[i] = i * 1.25;
      za[i] = i % 3 == 0; ba[i] = (byte) (i * 37); ca[i] = (char) ('a' + i); sa[i] = (short) (i * 1000);
      oa[i] = "s" + i;
    }
    long r = 0;
    for (int i = 0; i <= n; i++)
      r += ia[i] + la[i] + (long) fa[i] + (long) da[i] + (za[i] ? 1 : 0) + ba[i] + ca[i] + sa[i] + oa[i].length();
    return r + ia.length;
  }
  static int arrayData() {
    int[] a = {1, 2, 3, -4, 100000, Integer.MIN_VALUE};
    byte[] b = {1, -2, 3, 127, -128};
    char[] c = {'x', 'y', '中'};
    short[] s = {-1, 300, 32767};
    long[] l = {1L << 40, -1L, 7};
    double[] d = {1.5, -2.25, 1e300};
    float[] f = {0.5f, -3f};
    boolean[] z = {true, false, true};
    int r = 0;
    for (int x : a) r += x;
    for (byte x : b) r += x;
    for (char x : c) r += x;
    for (short x : s) r += x;
    for (long x : l) r += (int) (x ^ (x >>> 32));
    for (double x : d) r += (int) x;
    for (float x : f) r += (int) (x * 10);
    for (boolean x : z) r += x ? 1 : 0;
    return r;
  }
  static int arrayIndex(int[] a, int i) { return a[i]; }
  static void arrayStore(Object[] a, int i, Object v) { a[i] = v; }
  static int[][] multi(int a, int b) {
    a = (a & 7) + 1;
    b = (b & 7) + 1;
    int[][] m = new int[a][b];
    for (int i = 0; i < a; i++) for (int j = 0; j < b; j++) m[i][j] = i * j;
    return m;
  }
  static int negativeArray(int n) { return new int[n].length; }

  // Control flow.
  static int packed(int x) {
    switch (x) {
      case 0: return 10; case 1: return 11; case 2: return 12; case 3: return 13;
      case 4: return 14; case 5: return 15; default: return -1;
    }
  }
  static int sparse(int x) {
    switch (x) {
      case -1000000: return 1; case -5: return 2; case 17: return 3;
      case 4096: return 4; case Integer.MAX_VALUE: return 5; default: return 0;
    }
  }
  static int stringSwitch(String s) {
    if (s == null) return -2;
    switch (s) {
      case "a": return 1; case "hello world": return 2; case "12345": return 3; default: return 0;
    }
  }
  static long loops(int n) {
    long r = 0;
    n = n & 1023;
    for (int i = 0; i < n; i++) {
      if (i % 3 == 0) continue;
      int j = i;
      while (j > 0) { r += j & 5; j >>= 1; }
      do { r ^= i; } while (r < 0);
      if (r > 1000000) break;
    }
    return r;
  }
  static int fib(int n) { n &= 15; return n < 2 ? n : fib(n - 1) + fib(n - 2); }

  // Exceptions.
  static int tryCatch(int a, int b) {
    int r = 0;
    try {
      r = a / b;
      r += 1;
    } catch (ArithmeticException e) {
      r = -1;
    } finally {
      r += 100;
    }
    return r;
  }
  static String nestedTry(String s, int i) {
    StringBuilder sb = new StringBuilder();
    try {
      try {
        sb.append(s.charAt(i));
      } catch (StringIndexOutOfBoundsException e) {
        sb.append("oob");
        if (i < -5) throw new IllegalStateException("deep");
      }
      sb.append(s.length());
    } catch (NullPointerException e) {
      sb.append("npe");
    } catch (IllegalStateException e) {
      sb.append(e.getMessage());
    }
    return sb.toString();
  }
  static int throwsOut(int x) {
    if (x > 100) throw new IllegalArgumentException("too big");
    return x;
  }
  static String castFail(Object o) {
    try {
      return (String) o;
    } catch (ClassCastException e) {
      return "cce";
    }
  }
  static int instanceOf(Object o) {
    return (o instanceof String ? 1 : 0) + (o instanceof Integer ? 2 : 0) + (o instanceof Number ? 4 : 0);
  }
  static int nullField(Ops o) { return o.fi; }
  static String throwNull(int k) {
    RuntimeException e = k > 0 ? null : new IllegalStateException("x");
    try {
      throw e;
    } catch (NullPointerException n) {
      return "npe";
    } catch (IllegalStateException i) {
      return "ise";
    }
  }

  // Objects, fields, calls.
  int fields(int x) {
    fi += x; fl += x * 3L; ff += x / 2f; fd += x * 1.5; fz = !fz; fb += (byte) x; fc += (char) x; fs += (short) x;
    fstr = "v" + x;
    farr = new int[] {x, fi};
    si += x; sl -= x; sd += 0.5; sstr = sstr + "!";
    return fi + (int) fl + (int) ff + (int) fd + (fz ? 1 : 0) + fb + fc + fs + fstr.length() + farr.length;
  }
  static double shapes(int n) {
    Shape[] s = {new Rect(2, 3), new Square(n & 15), new Rect(n, 0.5)};
    double r = 0;
    for (Shape x : s) r += x.area();
    return r + s[0].toString().length();
  }
  static String strings(String s, int n) {
    if (s == null) s = "null";
    StringBuilder sb = new StringBuilder(s);
    sb.append(n).append('-').append(n * 0.5).append(true).append((char) ('A' + (n & 15)));
    String t = sb.reverse().toString().toUpperCase();
    return t + t.indexOf('A') + s.isEmpty() + String.valueOf(n).hashCode() + s.equals("a");
  }
  synchronized int sync(int x) {
    synchronized (Ops.class) { si += x; }
    return si;
  }
  static Object boxes(int i, long l, double d) {
    Integer bi = i; Long bl = l; Double bd = d;
    return bi.toString() + bl.hashCode() + bd.isNaN() + Integer.valueOf(i).equals(bi);
  }
  static int ternaryNull(String a, String b) {
    String s = a != null ? a : b;
    return s == null ? -1 : s.length();
  }
  static Class<?> klass(int i) { return i > 0 ? String.class : int[].class; }
}
