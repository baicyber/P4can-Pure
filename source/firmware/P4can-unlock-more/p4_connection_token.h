#pragma once

#include <Arduino.h>
#include <esp_random.h>
#include <mbedtls/sha256.h>

class P4ConnectionToken {
 public:
  static constexpr size_t kBytes = 32;
  static constexpr size_t kHexLength = 2 * kBytes;

  struct Digest {
    uint8_t value[kBytes]{};
  };

  static String issue(Digest &storedDigest) {
    uint8_t bytes[kBytes];
    esp_fill_random(bytes, sizeof(bytes));
    constexpr char alphabet[] = "0123456789abcdef";
    char hex[kHexLength + 1]{};
    for (size_t i = 0; i < kBytes; ++i) {
      hex[2 * i] = alphabet[bytes[i] >> 4];
      hex[2 * i + 1] = alphabet[bytes[i] & 15];
    }
    String token(hex);
    if (token.length() != kHexLength || !hash(token, storedDigest)) return String();
    return token;
  }

  static bool matches(const String &token, const Digest &storedDigest) {
    Digest computed;
    if (!hash(token, computed)) return false;
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < kBytes; ++i) {
      difference = difference | (computed.value[i] ^ storedDigest.value[i]);
    }
    return difference == 0;
  }

 private:
  static bool hash(const String &token, Digest &result) {
    if (token.length() != kHexLength) return false;
    for (size_t i = 0; i < kHexLength; ++i) {
      const char c = token[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return mbedtls_sha256(reinterpret_cast<const uint8_t *>(token.c_str()),
                          token.length(), result.value, 0) == 0;
  }
};
