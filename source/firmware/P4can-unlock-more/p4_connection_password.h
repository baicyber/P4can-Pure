#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include <esp_random.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>

// Transport-independent password verifier. Callers must serialize verification
// and configuration changes and apply rate limits before invoking this class.
class P4ConnectionPassword {
 public:
  bool load(Preferences &storage) {
    if (storage.getBytesLength("verifier") != sizeof(record_)) return false;
    Record candidate{};
    if (storage.getBytes("verifier", &candidate, sizeof(candidate)) != sizeof(candidate) ||
        candidate.version != kVersion) return false;
    record_ = candidate;
    configured_ = true;
    return true;
  }

  bool configured() const { return configured_; }
  const uint8_t *revisionSalt() const { return record_.salt; }

  bool check(const String &password) const {
    if (!configured_ || !validLength(password)) return false;
    uint8_t calculated[kDigestLength]{};
    if (!derive(password, record_.salt, calculated)) return false;
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < sizeof(calculated); ++i) {
      difference = difference | (calculated[i] ^ record_.digest[i]);
    }
    mbedtls_platform_zeroize(calculated, sizeof(calculated));
    return difference == 0;
  }

  bool replace(Preferences &storage, const String &newPassword) {
    if (!validLength(newPassword)) return false;
    Record candidate{};
    candidate.version = kVersion;
    esp_fill_random(candidate.salt, sizeof(candidate.salt));
    if (!derive(newPassword, candidate.salt, candidate.digest)) return false;
    const bool saved = storage.putBytes("verifier", &candidate, sizeof(candidate)) == sizeof(candidate);
    if (saved) {
      record_ = candidate;
      configured_ = true;
    }
    mbedtls_platform_zeroize(&candidate, sizeof(candidate));
    return saved;
  }

  // 清空口令：verifier 键不存在即代表「无口令」，与 load() 的既有语义一致，
  // 老设备无需迁移。同时归零内存副本，杜绝清空后仍可用旧 verifier 校验。
  bool clear(Preferences &storage) {
    storage.remove("verifier");
    mbedtls_platform_zeroize(&record_, sizeof(record_));
    configured_ = false;
    return !storage.isKey("verifier");
  }

 private:
  static constexpr uint8_t kVersion = 1;
  static constexpr size_t kDigestLength = 32;
  static constexpr unsigned kRounds = 120000;
  struct Record {
    uint8_t version;
    uint8_t salt[16];
    uint8_t digest[kDigestLength];
  };
  Record record_{};
  bool configured_ = false;

  static bool validLength(const String &password) {
    return password.length() >= 8 && password.length() <= 64;
  }

  static bool derive(const String &password, const uint8_t (&salt)[16],
                     uint8_t (&output)[kDigestLength]) {
    return mbedtls_pkcs5_pbkdf2_hmac_ext(
        MBEDTLS_MD_SHA256, reinterpret_cast<const uint8_t *>(password.c_str()),
        password.length(), salt, sizeof(salt), kRounds, sizeof(output), output) == 0;
  }
};

