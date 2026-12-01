// The unobfuscated original of Obf.java.
public class Plain {
  public static String greet(String name) { return "Hello, " + name + "!"; }

  public static int compute(int a, int b) { return a * 3 + b - (a ^ b); }

  public static String classify(int x) {
    switch (x) {
      case 1: return "one";
      case 2: return "two";
      default: return x < 0 ? "neg" : "many";
    }
  }

  public static boolean checkLicense(String key) {
    if (key == null || !key.startsWith("KW-")) return false;
    int sum = 0;
    for (int i = 3; i < key.length(); i++) {
      char c = key.charAt(i);
      if (c < '0' || c > '9') return false;
      sum += c - '0';
    }
    return (sum * 7) % 100 == 91;
  }

  public static String reflect(String s) { return new StringBuilder(s).reverse().toString(); }
}
