// Strings encrypted with AES and Base64-encoded, keys derived in the
// class initializer (MD5 and SHA-256 of other strings); generated, see
// test/Dex/deobfuscate-crypto.test. Plain: greet(n) = "Hello, " + n + "!",
// url() = "https://example.invalid/api/v2", unicode() = "Größe 中文 😀".
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Base64;
import javax.crypto.Cipher;
import javax.crypto.spec.IvParameterSpec;
import javax.crypto.spec.SecretKeySpec;

public class Obf2 {
  private static final byte[] K1;
  private static final byte[] K2;
  private static final byte[] IV = {16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};

  static {
    K1 = hash("MD5", "kraftwerk-key");
    K2 = hash("SHA-256", "second key");
  }

  static byte[] hash(String alg, String s) {
    try {
      return MessageDigest.getInstance(alg).digest(s.getBytes(StandardCharsets.UTF_8));
    } catch (Exception e) {
      throw new RuntimeException(e);
    }
  }

  static String d(String enc) {
    try {
      Cipher c = Cipher.getInstance("AES/CBC/PKCS5Padding");
      c.init(Cipher.DECRYPT_MODE, new SecretKeySpec(K1, "AES"), new IvParameterSpec(IV));
      return new String(c.doFinal(Base64.getDecoder().decode(enc)), StandardCharsets.UTF_8);
    } catch (Exception e) {
      return null;
    }
  }

  static String e(String enc) {
    try {
      Cipher c = Cipher.getInstance("AES/ECB/PKCS5Padding");
      c.init(Cipher.DECRYPT_MODE, new SecretKeySpec(K2, "AES"));
      return new String(c.doFinal(Base64.getDecoder().decode(enc)), "UTF-8");
    } catch (Exception e) {
      return null;
    }
  }

  public static String greet(String n) { return d("EhSAKp3e8U4nhwcaIXjFvA==") + n + d("AsXA+AxqMU9tSg7crlZpuQ=="); }
  public static String url() { return e("ZARpPOMAGP7SObMcBD0HbW4xPP1NnVVXu60+/HBEhGE="); }
  public static String unicode() { return d("epjtE8idvMXCTIwPIOK0mwiBKw/fbmjyPdAHtnjAj8M="); }
}
