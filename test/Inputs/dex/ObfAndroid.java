// Decryptor through android.util.Base64 (compiled against android.jar; see
// test/Dex/deobfuscate-crypto.test). Plain: message() = "Android Base64: ok".
import android.util.Base64;

public class ObfAndroid {
  static String d(String s) {
    byte[] b = Base64.decode(s, Base64.NO_WRAP);
    for (int i = 0; i < b.length; i++) b[i] ^= 0x5a;
    return new String(b);
  }
  public static String message() { return d("GzQ+KDUzPnoYOyk/bG5gejUx"); }
}
