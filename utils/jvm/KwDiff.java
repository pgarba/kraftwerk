// KwDiff: the JVM difftest for kraftwerk-dex's JNI C output.
//
//   java -cp <original classes>:<dir of KwDiff.class> KwDiff <lib.so> [trials] [filter]
//
// The library is `kraftwerk-dex --emit=jni --difftest-dispatch` compiled for
// the host. For every lifted method, random arguments (edge values first)
// are passed to the original (reflection) and to the lifted code (JNI); the
// results, the thrown exception classes, the receiver's fields, the class's
// static fields and array arguments afterwards must agree.
import java.lang.reflect.*;
import java.util.*;

public class KwDiff {
  static native String[] methods();
  static native Object call(int idx, Object self, Object[] args);

  static Random rnd = new Random(12345);

  public static void main(String[] a) throws Exception {
    System.load(new java.io.File(a[0]).getAbsolutePath());
    int trials = a.length > 1 ? Integer.parseInt(a[1]) : 200;
    String filter = a.length > 2 ? a[2] : null;
    String[] names = methods();
    int pass = 0, fail = 0, skip = 0;
    for (int i = 0; i < names.length; i++) {
      String n = names[i];
      if (filter != null && !n.contains(filter)) continue;
      String r;
      try {
        r = test(i, n, trials);
      } catch (Throwable t) {
        r = "SKIP " + t;
      }
      System.out.println(r + "  " + n);
      if (r.startsWith("PASS")) pass++;
      else if (r.startsWith("FAIL")) fail++;
      else skip++;
    }
    System.out.println("passed " + pass + ", failed " + fail + ", skipped " + skip);
    System.exit(fail == 0 ? 0 : 1);
  }

  static Class<?> classOf(String d) throws ClassNotFoundException {
    switch (d.charAt(0)) {
      case 'Z': return boolean.class;
      case 'B': return byte.class;
      case 'C': return char.class;
      case 'S': return short.class;
      case 'I': return int.class;
      case 'J': return long.class;
      case 'F': return float.class;
      case 'D': return double.class;
      case 'V': return void.class;
      case 'L': return Class.forName(d.substring(1, d.length() - 1).replace('/', '.'), false, KwDiff.class.getClassLoader());
      default: return Class.forName(d.replace('/', '.'), false, KwDiff.class.getClassLoader());
    }
  }

  static List<String> params(String proto) {
    List<String> out = new ArrayList<>();
    int i = 1;
    while (proto.charAt(i) != ')') {
      int j = i;
      while (proto.charAt(j) == '[') j++;
      if (proto.charAt(j) == 'L') j = proto.indexOf(';', j);
      out.add(proto.substring(i, j + 1));
      i = j + 1;
    }
    return out;
  }

  static Object randomValue(Class<?> t, int trial) throws Exception {
    boolean edge = trial < 12;
    if (t == int.class) {
      int[] e = {0, 1, -1, 2, 7, -7, 31, 32, Integer.MIN_VALUE, Integer.MAX_VALUE, 100, -100};
      return edge ? e[trial % e.length] : (rnd.nextBoolean() ? rnd.nextInt() : rnd.nextInt(200) - 100);
    }
    if (t == long.class) {
      long[] e = {0, 1, -1, 2, 63, 64, Long.MIN_VALUE, Long.MAX_VALUE, Integer.MIN_VALUE, 1L << 40, -100, 5};
      return edge ? e[trial % e.length] : (rnd.nextBoolean() ? rnd.nextLong() : (long) (rnd.nextInt(200) - 100));
    }
    if (t == float.class) {
      float[] e = {0f, -0f, 1f, -1.5f, Float.NaN, Float.POSITIVE_INFINITY, Float.NEGATIVE_INFINITY, 3e9f, -3e9f, Float.MIN_VALUE, 0.5f, 1e20f};
      return edge ? e[trial % e.length] : (float) (rnd.nextGaussian() * 1000);
    }
    if (t == double.class) {
      double[] e = {0, -0.0, 1, -1.5, Double.NaN, Double.POSITIVE_INFINITY, Double.NEGATIVE_INFINITY, 1e19, -1e19, Double.MIN_VALUE, 0.5, 3e9};
      return edge ? e[trial % e.length] : rnd.nextGaussian() * 1e6;
    }
    if (t == boolean.class) return rnd.nextBoolean();
    if (t == char.class) return edge ? "\0a￿9 Zé中xyz!".charAt(trial % 12) : (char) rnd.nextInt(0x10000);
    if (t == byte.class) return (byte) rnd.nextInt();
    if (t == short.class) return (short) rnd.nextInt();
    if (t == String.class) {
      String[] e = {null, "", "a", "hello world", "12345", "-17", "é中😀", "AbCdEf", "  x  ", "0", "9999999999", "a,b,c"};
      if (edge) return e[trial % e.length];
      StringBuilder sb = new StringBuilder();
      for (int i = rnd.nextInt(12); i > 0; i--) sb.append((char) (32 + rnd.nextInt(95)));
      return sb.toString();
    }
    if (t.isArray()) {
      if (trial % 7 == 0) return null;
      int n = rnd.nextInt(9);
      Object arr = Array.newInstance(t.getComponentType(), n);
      for (int i = 0; i < n; i++) Array.set(arr, i, randomValue(t.getComponentType(), 100 + trial));
      return arr;
    }
    if (t == Object.class || t == CharSequence.class) {
      Object[] e = {null, "s", 42, 3.5, "\u00e9t\u00e9"}; // no identity-hashed objects
      return e[rnd.nextInt(e.length)];
    }
    if (t == Integer.class) return trial % 5 == 0 ? null : (Integer) randomValue(int.class, trial);
    if (t == Long.class) return trial % 5 == 0 ? null : (Long) randomValue(long.class, trial);
    if (trial % 5 == 0) return null;
    Object o = newInstance(t);
    return o;
  }

  static Object newInstance(Class<?> c) {
    if (c.isInterface() || Modifier.isAbstract(c.getModifiers())) return null;
    try {
      Constructor<?> k = c.getDeclaredConstructor();
      k.setAccessible(true);
      return k.newInstance();
    } catch (Throwable t) {
      return allocate(c);
    }
  }

  /** An instance without running a constructor (all fields zero). */
  static Object allocate(Class<?> c) {
    try {
      Field f = Class.forName("sun.misc.Unsafe").getDeclaredField("theUnsafe");
      f.setAccessible(true);
      Object u = f.get(null);
      return u.getClass().getMethod("allocateInstance", Class.class).invoke(u, c);
    } catch (Throwable t) {
      return null;
    }
  }

  static Object deepCopy(Object o) {
    if (o == null || !o.getClass().isArray()) return o;
    int n = Array.getLength(o);
    Object c = Array.newInstance(o.getClass().getComponentType(), n);
    for (int i = 0; i < n; i++) Array.set(c, i, deepCopy(Array.get(o, i)));
    return c;
  }

  static String show(Object o) {
    if (o == null) return "null";
    if (o.getClass().isArray()) {
      StringBuilder sb = new StringBuilder("[");
      for (int i = 0; i < Array.getLength(o); i++) sb.append(i > 0 ? ", " : "").append(show(Array.get(o, i)));
      return sb.append("]").toString();
    }
    if (o instanceof Float || o instanceof Double || o instanceof Number || o instanceof Boolean ||
        o instanceof Character || o instanceof String) return o.getClass().getSimpleName() + ":" + o;
    return o.getClass().getName() + (o.getClass().getName().startsWith("java.") ? ":" + o : "");
  }

  static List<Field> fields(Class<?> c, boolean statics) {
    List<Field> out = new ArrayList<>();
    for (Class<?> k = c; k != null && k != Object.class; k = k.getSuperclass())
      for (Field f : k.getDeclaredFields())
        if (Modifier.isStatic(f.getModifiers()) == statics) {
          try { f.setAccessible(true); out.add(f); } catch (Throwable t) { }
        }
    return out;
  }

  static String state(Object self, List<Field> fs) throws Exception {
    StringBuilder sb = new StringBuilder();
    for (Field f : fs) sb.append(f.getName()).append('=').append(show(f.get(self))).append(';');
    return sb.toString();
  }

  /** The original constructor vs the lifted one run on a blank instance. */
  static String testConstructor(int idx, Class<?> c, Class<?>[] pt, int trials) throws Exception {
    if (Modifier.isAbstract(c.getModifiers())) return "SKIP abstract";
    Constructor<?> k = c.getDeclaredConstructor(pt);
    k.setAccessible(true);
    List<Field> inst = fields(c, false);
    int done = 0;
    for (int t = 0; t < trials; t++) {
      Object[] args = new Object[pt.length];
      for (int i = 0; i < pt.length; i++) args[i] = randomValue(pt[i], t);
      String ra, rb, sa = "", sb = "";
      try {
        Object o = k.newInstance(args);
        ra = "ok";
        sa = state(o, inst);
      } catch (InvocationTargetException e) {
        ra = "throws " + e.getCause().getClass().getName();
      }
      Object blank = allocate(c);
      if (blank == null) return "SKIP no allocation";
      try {
        call(idx, blank, args);
        rb = "ok";
        sb = state(blank, inst);
      } catch (Throwable e) {
        rb = "throws " + e.getClass().getName();
      }
      if (!ra.equals(rb) || !sa.equals(sb))
        return "FAIL args " + show(args) + ": original " + ra + " " + sa + " / lifted " + rb + " " + sb;
      done++;
    }
    return "PASS " + done;
  }

  static String test(int idx, String name, int trials) throws Exception {
    String cls = name.substring(0, name.indexOf("->"));
    String rest = name.substring(name.indexOf("->") + 2);
    String mname = rest.substring(0, rest.indexOf('('));
    String proto = rest.substring(rest.indexOf('('));
    if (mname.equals("<clinit>")) return "SKIP class initializer";
    Class<?> c = classOf(cls);
    List<String> ps = params(proto);
    Class<?>[] pt = new Class<?>[ps.size()];
    for (int i = 0; i < pt.length; i++) pt[i] = classOf(ps.get(i));
    if (mname.equals("<init>")) return testConstructor(idx, c, pt, trials);
    Method m = c.getDeclaredMethod(mname, pt);
    m.setAccessible(true);
    boolean isStatic = Modifier.isStatic(m.getModifiers());
    List<Field> inst = fields(c, false), stat = fields(c, true);
    stat.removeIf(f -> Modifier.isFinal(f.getModifiers()));
    int done = 0;
    for (int t = 0; t < trials; t++) {
      Object[] args = new Object[pt.length];
      for (int i = 0; i < pt.length; i++) args[i] = randomValue(pt[i], t);
      Object selfA = null, selfB = null;
      if (!isStatic) {
        selfA = newInstance(c);
        selfB = newInstance(c);
        if (selfA == null) return "SKIP no instance";
      }
      Object[] argsA = new Object[args.length], argsB = new Object[args.length];
      for (int i = 0; i < args.length; i++) { argsA[i] = deepCopy(args[i]); argsB[i] = deepCopy(args[i]); }
      Object[] statics0 = new Object[stat.size()];
      for (int i = 0; i < statics0.length; i++) statics0[i] = deepCopy(stat.get(i).get(null));

      String ra, rb;
      try {
        ra = "ret " + show(m.invoke(selfA, argsA));
      } catch (InvocationTargetException e) {
        ra = "throws " + e.getCause().getClass().getName();
      }
      String sa = state(null, stat) + (isStatic ? "" : state(selfA, inst));
      for (int i = 0; i < statics0.length; i++) stat.get(i).set(null, deepCopy(statics0[i]));
      try {
        rb = "ret " + show(call(idx, selfB, argsB));
      } catch (Throwable e) {
        rb = "throws " + e.getClass().getName();
      }
      String sb = state(null, stat) + (isStatic ? "" : state(selfB, inst));
      String aa = show(argsA), ab = show(argsB);
      if (!ra.equals(rb) || !sa.equals(sb) || !aa.equals(ab)) {
        return "FAIL args " + show(args) + ": original " + ra + " " + sa + " " + aa + " / lifted " + rb + " " + sb + " " + ab;
      }
      done++;
    }
    return "PASS " + done;
  }
}
