// invokedynamic / invoke-custom and method handles, kept in the DEX with
// `d8 --no-desugaring --min-api 26`: string concatenation (javac's
// StringConcatFactory), lambdas and method references (LambdaMetafactory),
// MethodHandle.invoke/invokeExact (invoke-polymorphic).
import java.lang.invoke.MethodHandle;
import java.lang.invoke.MethodHandles;
import java.lang.invoke.MethodType;
import java.util.function.Function;
import java.util.function.IntBinaryOperator;
import java.util.function.Supplier;

public class Indy {
  static String concat(String s, int n, char c, long l, double d) {
    return "s=" + s + " n=" + n + " c=" + c + " l=" + l + " d=" + d + "!";
  }
  static int lambda(int a, int b) {
    IntBinaryOperator op = (x, y) -> x * 31 + y;
    return op.applyAsInt(a, b);
  }
  static int capture(int a, int k) {
    Function<Integer, Integer> f = x -> x + k;
    return f.apply(a);
  }
  static String methodRef(String s) {
    Function<String, String> up = String::toUpperCase;
    Supplier<String> sup = s == null ? () -> "none" : s::trim;
    return up.apply(sup.get());
  }
  static int handles(int a, int b) throws Throwable {
    MethodHandle max = MethodHandles.lookup().findStatic(Math.class, "max",
        MethodType.methodType(int.class, int.class, int.class));
    int m = (int) max.invokeExact(a, b);
    Object o = max.invoke(b, 7);
    return m * 100 + (Integer) o;
  }
}
