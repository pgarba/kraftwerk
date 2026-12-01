//===- AES.h - AES for the decryptor models ---------------------*- C++ -*-===//
//
// AES-128/192/256 block cipher (FIPS-197) with ECB and CBC and PKCS#5/7 or no
// padding, as javax.crypto.Cipher does it; used by the interpreter that runs
// string decryptors. Not constant time (it only runs on constants).
//
//===----------------------------------------------------------------------===//

#ifndef KRAFTWERK_TARGET_DALVIK_AES_H
#define KRAFTWERK_TARGET_DALVIK_AES_H

#include <cstdint>
#include <optional>
#include <vector>

namespace kraftwerk::dex::aes {

enum class Mode { ECB, CBC };

/// Encrypts (`encrypt`) or decrypts `data`. `key` is 16, 24 or 32 bytes; `iv`
/// 16 bytes for CBC. With padding, decryption checks and strips PKCS#5/7 padding
/// and encryption adds it; without, the length must be a multiple of 16.
/// nullopt on a bad key, IV, length or padding (Cipher throws there).
std::optional<std::vector<uint8_t>> crypt(bool encrypt, Mode mode, bool padding,
                                          const std::vector<uint8_t> &key,
                                          const std::vector<uint8_t> &iv,
                                          const std::vector<uint8_t> &data);

} // namespace kraftwerk::dex::aes

#endif
