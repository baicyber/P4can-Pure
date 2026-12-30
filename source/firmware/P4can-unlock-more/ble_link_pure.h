#pragma once
// BLE 控制通道的纯函数：CRC32、文本命令分词、OTA 分块头。
// 不依赖任何运行时状态，便于在 PC 上直接跑单元测试（tests/ble_link_pure_test.cpp）。
//
// 协议（与 F50 侧 p4link/proto.py 一一对应）：
//   CMD 特征：UTF-8 文本行，空格分隔，字段 key=value
//     ping
//     st
//     who
//     set hs=1 fog=0 perm=1 amb=1 ambp=3 ash=1
//     ota begin size=<bytes> crc=<32bit hex>
//     ota end
//     ota abort
//     reboot
//   RSP 特征：单行文本，ok ... / err <code> [k=v ...]
//   OTA 特征：write-without-response，帧 = [offset u32 LE][payload]
//     offset 是**绝对文件偏移**，顺序写入；不匹配时回 err ota gap expect=<n>，
//     主机从该偏移续传即可（Update.write 只要求顺序，不要求一次写完）。

#include <stdint.h>
#include <stddef.h>
#include <string.h>

// ── CRC32（IEEE 802.3，多项式 0xEDB88320，反射）──────────────────
static inline uint32_t bleLinkCrc32Update(uint32_t crc, const uint8_t *data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
  }
  return ~crc;
}
static inline uint32_t bleLinkCrc32(const uint8_t *data, size_t len) {
  return bleLinkCrc32Update(0u, data, len);
}

// ── 文本行分词 ──────────────────────────────────────────────────
// 返回字段数（不含命令词），最多 maxFields 个；每个字段写成 "k=v" 的切片。
struct BleLinkField {
  const char *key;
  uint8_t keyLen;
  const char *val;
  uint8_t valLen;
};

static inline bool bleLinkTokenEq(const char *tok, uint8_t len, const char *lit) {
  const size_t n = strlen(lit);
  return n == (size_t)len && memcmp(tok, lit, n) == 0;
}

static inline uint8_t bleLinkSplit(const char *line, uint8_t lineLen,
                                   const char **cmd, uint8_t *cmdLen,
                                   BleLinkField *fields, uint8_t maxFields) {
  *cmd = nullptr; *cmdLen = 0;
  uint8_t count = 0;
  uint16_t i = 0;
  while (i < lineLen) {
    while (i < lineLen && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) ++i;
    if (i >= lineLen) break;
    const uint16_t start = i;
    while (i < lineLen && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') ++i;
    const uint8_t len = (uint8_t)(i - start);
    if (!*cmd) {
      *cmd = line + start;
      *cmdLen = len;
      continue;
    }
    if (count >= maxFields) break;
    const char *tok = line + start;
    const char *eq = (const char *)memchr(tok, '=', (size_t)len);
    BleLinkField &f = fields[count];
    if (eq) {
      f.key = tok;
      f.keyLen = (uint8_t)(eq - tok);
      f.val = eq + 1;
      f.valLen = (uint8_t)(len - f.keyLen - 1u);
    } else {
      f.key = tok;
      f.keyLen = len;
      f.val = tok + len;   // 空值
      f.valLen = 0;
    }
    ++count;
  }
  return count;
}

// 无符号整数解析，整段必须是数字，越界返回 false。
static inline bool bleLinkParseU32(const char *s, uint8_t len, uint32_t *out) {
  if (!s || len == 0) return false;
  uint64_t v = 0;
  for (uint8_t i = 0; i < len; ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
    v = v * 10u + (uint64_t)(s[i] - '0');
    if (v > 0xFFFFFFFFull) return false;
  }
  *out = (uint32_t)v;
  return true;
}

static inline bool bleLinkParseHex32(const char *s, uint8_t len, uint32_t *out) {
  if (!s || len == 0 || len > 8) return false;
  uint32_t v = 0;
  for (uint8_t i = 0; i < len; ++i) {
    const char c = s[i];
    uint8_t d;
    if (c >= '0' && c <= '9') d = (uint8_t)(c - '0');
    else if (c >= 'a' && c <= 'f') d = (uint8_t)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = (uint8_t)(c - 'A' + 10);
    else return false;
    v = (v << 4) | d;
  }
  *out = v;
  return true;
}

// OTA 分块：前 4 字节为小端绝对偏移。返回 false 表示帧太短。
static inline bool bleLinkParseOtaChunk(const uint8_t *data, size_t len,
                                       uint32_t *offset, const uint8_t **payload, size_t *payloadLen) {
  if (!data || len < 5) return false;
  *offset = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
            ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
  *payload = data + 4;
  *payloadLen = len - 4;
  return true;
}
