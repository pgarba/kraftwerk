//===- AES.cpp - AES for the decryptor models -----------------------------===//

#include "AES.h"

#include <array>
#include <cstring>

using namespace kraftwerk::dex;

namespace {

struct Tables {
  uint8_t sbox[256], inv[256];
  Tables() {
    // S-box from the multiplicative inverse in GF(2^8) and the affine map.
    uint8_t p = 1, q = 1;
    do {
      p = uint8_t(p ^ (p << 1) ^ (p & 0x80 ? 0x1b : 0));
      q ^= uint8_t(q << 1);
      q ^= uint8_t(q << 2);
      q ^= uint8_t(q << 4);
      if (q & 0x80)
        q ^= 0x09;
      uint8_t x = uint8_t(q ^ rotl(q, 1) ^ rotl(q, 2) ^ rotl(q, 3) ^ rotl(q, 4));
      sbox[p] = x ^ 0x63;
    } while (p != 1);
    sbox[0] = 0x63;
    for (int i = 0; i < 256; ++i)
      inv[sbox[i]] = uint8_t(i);
  }
  static uint8_t rotl(uint8_t x, int s) { return uint8_t((x << s) | (x >> (8 - s))); }
};

const Tables &tables() {
  static const Tables t;
  return t;
}

uint8_t xtime(uint8_t x) { return uint8_t((x << 1) ^ (x & 0x80 ? 0x1b : 0)); }
uint8_t mul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  while (b) {
    if (b & 1)
      r ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return r;
}

class Cipher {
public:
  explicit Cipher(const std::vector<uint8_t> &key) {
    const Tables &t = tables();
    unsigned nk = unsigned(key.size() / 4);
    rounds = nk + 6;
    unsigned words = 4 * (rounds + 1);
    w.assign(words * 4, 0);
    std::memcpy(w.data(), key.data(), key.size());
    uint8_t rcon = 1;
    for (unsigned i = nk; i < words; ++i) {
      uint8_t tmp[4];
      std::memcpy(tmp, &w[(i - 1) * 4], 4);
      if (i % nk == 0) {
        uint8_t first = tmp[0];
        tmp[0] = uint8_t(t.sbox[tmp[1]] ^ rcon);
        tmp[1] = t.sbox[tmp[2]];
        tmp[2] = t.sbox[tmp[3]];
        tmp[3] = t.sbox[first];
        rcon = xtime(rcon);
      } else if (nk > 6 && i % nk == 4) {
        for (uint8_t &b : tmp)
          b = t.sbox[b];
      }
      for (int k = 0; k < 4; ++k)
        w[i * 4 + k] = w[(i - nk) * 4 + k] ^ tmp[k];
    }
  }

  void encrypt(uint8_t s[16]) const {
    const Tables &t = tables();
    addRound(s, 0);
    for (unsigned r = 1; r <= rounds; ++r) {
      for (int i = 0; i < 16; ++i)
        s[i] = t.sbox[s[i]];
      shiftRows(s);
      if (r != rounds)
        mixColumns(s);
      addRound(s, r);
    }
  }

  void decrypt(uint8_t s[16]) const {
    const Tables &t = tables();
    addRound(s, rounds);
    for (unsigned r = rounds; r-- > 0;) {
      invShiftRows(s);
      for (int i = 0; i < 16; ++i)
        s[i] = t.inv[s[i]];
      addRound(s, r);
      if (r)
        invMixColumns(s);
    }
  }

private:
  void addRound(uint8_t s[16], unsigned r) const {
    for (int i = 0; i < 16; ++i)
      s[i] ^= w[r * 16 + i];
  }
  // State is column-major: s[4 * c + r].
  static void shiftRows(uint8_t s[16]) {
    uint8_t t[16];
    for (int c = 0; c < 4; ++c)
      for (int r = 0; r < 4; ++r)
        t[4 * c + r] = s[4 * ((c + r) % 4) + r];
    std::memcpy(s, t, 16);
  }
  static void invShiftRows(uint8_t s[16]) {
    uint8_t t[16];
    for (int c = 0; c < 4; ++c)
      for (int r = 0; r < 4; ++r)
        t[4 * ((c + r) % 4) + r] = s[4 * c + r];
    std::memcpy(s, t, 16);
  }
  static void mixColumns(uint8_t s[16]) {
    for (int c = 0; c < 4; ++c) {
      uint8_t *a = s + 4 * c, b0 = a[0], b1 = a[1], b2 = a[2], b3 = a[3];
      a[0] = uint8_t(xtime(b0) ^ (xtime(b1) ^ b1) ^ b2 ^ b3);
      a[1] = uint8_t(b0 ^ xtime(b1) ^ (xtime(b2) ^ b2) ^ b3);
      a[2] = uint8_t(b0 ^ b1 ^ xtime(b2) ^ (xtime(b3) ^ b3));
      a[3] = uint8_t((xtime(b0) ^ b0) ^ b1 ^ b2 ^ xtime(b3));
    }
  }
  static void invMixColumns(uint8_t s[16]) {
    for (int c = 0; c < 4; ++c) {
      uint8_t *a = s + 4 * c, b0 = a[0], b1 = a[1], b2 = a[2], b3 = a[3];
      a[0] = uint8_t(mul(b0, 14) ^ mul(b1, 11) ^ mul(b2, 13) ^ mul(b3, 9));
      a[1] = uint8_t(mul(b0, 9) ^ mul(b1, 14) ^ mul(b2, 11) ^ mul(b3, 13));
      a[2] = uint8_t(mul(b0, 13) ^ mul(b1, 9) ^ mul(b2, 14) ^ mul(b3, 11));
      a[3] = uint8_t(mul(b0, 11) ^ mul(b1, 13) ^ mul(b2, 9) ^ mul(b3, 14));
    }
  }
  unsigned rounds;
  std::vector<uint8_t> w;
};

} // namespace

std::optional<std::vector<uint8_t>> aes::crypt(bool encrypt, Mode mode, bool padding,
                                               const std::vector<uint8_t> &key,
                                               const std::vector<uint8_t> &iv,
                                               const std::vector<uint8_t> &data) {
  if (key.size() != 16 && key.size() != 24 && key.size() != 32)
    return std::nullopt;
  if (mode == Mode::CBC && iv.size() != 16)
    return std::nullopt;
  Cipher c(key);
  std::vector<uint8_t> in = data;
  if (encrypt && padding) {
    uint8_t n = uint8_t(16 - in.size() % 16);
    in.insert(in.end(), n, n);
  }
  if (in.size() % 16)
    return std::nullopt;
  std::vector<uint8_t> out(in.size());
  uint8_t chain[16] = {};
  if (mode == Mode::CBC)
    std::memcpy(chain, iv.data(), 16);
  for (size_t off = 0; off < in.size(); off += 16) {
    uint8_t blk[16];
    std::memcpy(blk, &in[off], 16);
    if (encrypt) {
      if (mode == Mode::CBC)
        for (int i = 0; i < 16; ++i)
          blk[i] ^= chain[i];
      c.encrypt(blk);
      if (mode == Mode::CBC)
        std::memcpy(chain, blk, 16);
    } else {
      uint8_t saved[16];
      std::memcpy(saved, blk, 16);
      c.decrypt(blk);
      if (mode == Mode::CBC) {
        for (int i = 0; i < 16; ++i)
          blk[i] ^= chain[i];
        std::memcpy(chain, saved, 16);
      }
    }
    std::memcpy(&out[off], blk, 16);
  }
  if (!encrypt && padding) {
    if (out.empty())
      return std::nullopt;
    uint8_t n = out.back();
    if (n == 0 || n > 16 || n > out.size())
      return std::nullopt;
    for (size_t i = out.size() - n; i < out.size(); ++i)
      if (out[i] != n)
        return std::nullopt;
    out.resize(out.size() - n);
  }
  return out;
}
