#pragma once
// ─────────────────────────────────────────────────────────────
// 四轮胎压（TPMS）只读解码
//
// 车端在 CHASSIS（标配 3/Y 走 CAN B；YL 拓扑走 extra 路）周期发两类 TPMS 帧：
//
// 1) 0x31F ID31FTPMSsensors（8 字节，1 Hz，项目 _dbc.dbc 799 号报文）
//      d[0]=FL 压力 ×0.025 bar    d[1]=FL 温度 ℃-40
//      d[2]=FR 压力 ×0.025 bar    d[3]=FR 温度 ℃-40
//      d[4]=RL 压力 ×0.025 bar    d[5]=RL 温度 ℃-40
//      d[6]=RR 压力 ×0.025 bar    d[7]=RR 温度 ℃-40
//    → 四轮压力 + 温度一次全给，首选来源。
//
// 2) 0x219 VCSEC_TPMSData（CHASSIS，部分车型 BODY 也发）
//    a) DLC 5（老款 DBC 537）：
//         d[0]&3 = 传感器序号（0..3，每帧只带一轮，四帧循环）
//         d[1]   = 压力 ×0.025 bar
//         d[2]   = 温度 ℃-40
//         d[3]   = 电池电压 0.01 V + 1.5
//         d[4]&7 = 位置 0 FL / 1 FR / 2 RL / 3 RR / 4 未知
//       休眠时常见 `00 80 FF FF FF`：温度/电池/位置都是 0xFF → 过滤掉。
//    b) DLC 7（新款 2021+ 部分车型实测格式）：
//         d[0]=4：d[1],d[2] = 前/后标称胎压（×0.025 bar）
//         d[0]=5：d[1..4]   = 四轮最近一次胎压（按 FL/FR/RL/RR，无温度）
//         d[0]=0..3：同 DLC 5 前 4 字节（无位置字节，按序号落位；全 FF 自动过滤）
//
// 只读监听，绝不发帧。结果放 RAM，由 /api/feifan/gauge 输出给内置页。
// ─────────────────────────────────────────────────────────────
#include <Arduino.h>
#include <stdint.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace tpms {

static constexpr uint16_t ID_TPMS_31F = 0x31Fu;
static constexpr uint16_t ID_TPMS_219 = 0x219u;

enum Src : uint8_t { SRC_NONE = 0, SRC_31F = 1, SRC_219_5 = 2, SRC_219_7 = 3 };
enum WheelIdx : uint8_t { WHEEL_FL = 0, WHEEL_FR = 1, WHEEL_RL = 2, WHEEL_RR = 3, WHEEL_N = 4 };

struct Wheel {
  uint16_t raw;      // 压力原始字节（bar = raw * 0.025）
  int16_t tempC;     // 摄氏度；hasTemp=false 时忽略
  uint32_t ms;       // 收到该值的 millis()
  uint8_t src;       // Src
  bool valid;
  bool hasTemp;
};

static portMUX_TYPE tpmsMux = portMUX_INITIALIZER_UNLOCKED;
static Wheel liveW[WHEEL_N];      // 0x31F / 0x219 实时轮值
static Wheel lastW[WHEEL_N];      // 0x219 DLC7 d[0]=5 的四轮最近值（无温度）
static uint32_t frames31f = 0, frames219 = 0;
static uint16_t specFrontRaw = 0, specRearRaw = 0;
static uint32_t specMs = 0;
static uint8_t lastRaw31f[8];
static uint32_t lastRaw31fMs = 0;
static uint8_t lastBus31f = 0xFF;
static uint8_t lastRaw219[8];
static uint8_t lastRaw219Len = 0;
static uint32_t lastRaw219Ms = 0;
static uint8_t lastBus219 = 0xFF;
// 诊断用：按 mux（0..7；非 DLC7 记到槽 7）分别存最近一帧原始字节
static uint8_t raw219m[8][8];
static uint8_t raw219mLen[8];

// 合理压力范围 0.5 .. 5.75 bar（0xFF=6.375 bar 视为无传感器 / 未就绪）
static inline bool rawOk(uint8_t p) { return p >= 0x14u && p <= 0xE6u; }

static void storeLive(uint8_t w, uint8_t press, uint8_t temp, bool hasTemp,
                      uint8_t src, uint32_t now) {
  if (w >= WHEEL_N) return;
  liveW[w].raw = press;
  liveW[w].tempC = (int16_t)temp - 40;
  liveW[w].hasTemp = hasTemp;
  liveW[w].ms = now;
  liveW[w].src = src;
  liveW[w].valid = true;
}

// RX 热路径调用：bus=物理通道号，id=11 位标准帧 ID，dlc/ d=数据。
// 非 TPMS 帧只是一次 ID 比较直接返回，不碰锁。
static inline void observe(uint8_t bus, uint16_t id, uint8_t dlc, const uint8_t *d) {
  if (!d || dlc == 0u || dlc > 8u) return;
  if (id != ID_TPMS_31F && id != ID_TPMS_219) return;
  const uint32_t rawNow = (uint32_t)millis();
  const uint32_t now = rawNow ? rawNow : 1u;
  portENTER_CRITICAL(&tpmsMux);
  if (id == ID_TPMS_31F) {
    if (dlc == 8u) {
      frames31f++;
      lastBus31f = bus;
      memcpy(lastRaw31f, d, 8);
      lastRaw31fMs = now;
      for (uint8_t w = 0; w < WHEEL_N; ++w) {
        const uint8_t p = d[w * 2u];
        const uint8_t t = d[w * 2u + 1u];
        if (!rawOk(p)) continue;
        storeLive(w, p, t, t != 0xFFu, SRC_31F, now);
      }
    }
  } else {  // 0x219
    frames219++;
    lastBus219 = bus;
    lastRaw219Len = dlc;
    memset(lastRaw219, 0, sizeof(lastRaw219));
    memcpy(lastRaw219, d, dlc);
    lastRaw219Ms = now;
    {
      const uint8_t slot = (dlc == 7u) ? (uint8_t)(d[0] & 0x07u) : 7u;
      memcpy(raw219m[slot], d, dlc);
      raw219mLen[slot] = dlc;
    }
    if (dlc == 5u) {
      // 位置优先（0 FL / 1 FR / 2 RL / 3 RR）；4=未知时退回传感器序号。
      const uint8_t idx = (uint8_t)(d[0] & 0x03u);
      const uint8_t loc = (uint8_t)(d[4] & 0x07u);
      const uint8_t p = d[1];
      const uint8_t t = d[2];
      const uint8_t batt = d[3];
      if (rawOk(p) && t != 0xFFu && batt != 0xFFu && loc <= 4u) {
        const uint8_t w = (loc <= 3u) ? loc : idx;
        storeLive(w, p, t, true, SRC_219_5, now);
      }
    } else if (dlc == 7u) {
      const uint8_t mux = (uint8_t)(d[0] & 0x07u);
      if (mux == 4u) {
        // 前/后标称（B 柱铭牌）胎压
        if (rawOk(d[1]) && rawOk(d[2])) {
          specFrontRaw = d[1];
          specRearRaw = d[2];
          specMs = now;
        }
      } else if (mux == 5u) {
        // 四轮最近一次胎压（无温度，按 FL/FR/RL/RR 顺序）
        // 本车 2024+：05 00 FL FR RL RR 00（d[2..5]）；老款：05 P1 P2 P3 P4（d[1..4]）。
        // v99 修复「3.2→实际」跳变：占位帧 05 00 80 FF FF FF 里 0x80(=3.2bar)
        // okp 会判为合法，旧代码 d[2..5] 不全合法就回退 d+1，取到 0x80 幻影值。
        // 现在要求候选四字节全部合法（无 0xFF 占位）才整帧采纳，否则跳过该帧。
        const uint8_t *q = nullptr;
        if (rawOk(d[2]) && rawOk(d[3]) && rawOk(d[4]) && rawOk(d[5])) q = d + 2;
        else if (rawOk(d[1]) && rawOk(d[2]) && rawOk(d[3]) && rawOk(d[4])) q = d + 1;
        if (q) for (uint8_t w = 0; w < WHEEL_N; ++w) {
          const uint8_t p = q[w];
          lastW[w].ms = now;
          lastW[w].src = SRC_219_7;
          lastW[w].hasTemp = false;
          lastW[w].raw = p;
          lastW[w].tempC = 0;
          lastW[w].valid = true;
        }
      } else if (mux <= 3u) {
        // 同 DLC5 前 4 字节：序号 / 压力 / 温度 / 电池（无位置）
        const uint8_t p = d[1];
        const uint8_t t = d[2];
        const uint8_t batt = d[3];
        if (rawOk(p) && t != 0xFFu && batt != 0xFFu) {
          const uint8_t loc = (uint8_t)(d[4] & 0x07u);
          storeLive(loc <= 3u ? loc : mux, p, t, true, SRC_219_7, now);
        }
      }
    }
  }
  portEXIT_CRITICAL(&tpmsMux);
}

static inline const char *srcName(uint8_t src) {
  switch (src) {
    case SRC_31F: return "0x31F";
    case SRC_219_5: return "0x219";
    case SRC_219_7: return "0x219L";
    default: return "";
  }
}

// 实时值优先。实时值超过 5 秒后，允许使用最近一分钟收到的缓存值。
static constexpr uint32_t LIVE_MAX_AGE_MS = 5000u;
static constexpr uint32_t LAST_MAX_AGE_MS = 60000u;

static inline const Wheel *pickWheel(const Wheel &live, const Wheel &last, uint32_t now) {
  if (live.valid && uint32_t(now - live.ms) <= LIVE_MAX_AGE_MS) return &live;
  if (last.valid && uint32_t(now - last.ms) <= LAST_MAX_AGE_MS) return &last;
  return nullptr;
}

// 一次快照返回四轮毫巴值。缺失或过期的轮返回 -1。
static inline void wheelMillibars(int (&values)[WHEEL_N]) {
  Wheel live[WHEEL_N], last[WHEEL_N];
  portENTER_CRITICAL(&tpmsMux);
  const uint32_t tick = uint32_t(millis());
  const uint32_t now = tick ? tick : 1u;
  memcpy(live, liveW, sizeof(live));
  memcpy(last, lastW, sizeof(last));
  portEXIT_CRITICAL(&tpmsMux);
  for (uint8_t w = 0; w < WHEEL_N; ++w) {
    const Wheel *value = pickWheel(live[w], last[w], now);
    values[w] = value ? int(value->raw) * 25 : -1;
  }
}

static inline void appendBar(String &j, uint16_t raw) {
  // 0.025 bar/计数 → 百分之一 bar，四舍五入成整数避免浮点误差
  const uint32_t h = ((uint32_t)raw * 25u + 5u) / 10u;
  j += String((unsigned long)(h / 100u));
  j += '.';
  const uint16_t f = (uint16_t)(h % 100u);
  if (f < 10u) j += '0';
  j += String((unsigned long)f);
}

static inline void appendHex(String &j, const uint8_t *d, uint8_t n) {
  // 注意：不能叫 HEX —— Arduino Print.h 把 HEX 定义成宏 16。
  static const char *kHexDig = "0123456789ABCDEF";
  for (uint8_t i = 0; i < n; ++i) {
    j += kHexDig[(d[i] >> 4) & 0x0Fu];
    j += kHexDig[d[i] & 0x0Fu];
  }
}

// 生成 /api/feifan/gauge 响应：
//   {"ok":true,"tpms":[{bar,temp,ageMs,src} ×4],"src":"0x31F","ageMs":123,
//    "counts":{"31f":N,"219":N},"spec":{front,rear},"raw31f":"…","raw219":"…"}
// 每轮使用与 App 相同的来源和有效期；无有效数据时返回 {}。
static String json() {
  Wheel live[WHEEL_N], last[WHEEL_N];
  uint32_t f31, f219, spMs, r31ms, r219ms;
  uint16_t spF, spR;
  uint8_t r31[8], r219[8], r219Len, bus31, bus219;
  uint8_t rm[8][8], rml[8];
  portENTER_CRITICAL(&tpmsMux);
  memcpy(live, liveW, sizeof(live));
  memcpy(last, lastW, sizeof(last));
  f31 = frames31f;
  f219 = frames219;
  spF = specFrontRaw;
  spR = specRearRaw;
  spMs = specMs;
  r31ms = lastRaw31fMs;
  memcpy(r31, lastRaw31f, sizeof(r31));
  bus31 = lastBus31f;
  r219ms = lastRaw219Ms;
  memcpy(r219, lastRaw219, sizeof(r219));
  r219Len = lastRaw219Len;
  bus219 = lastBus219;
  memcpy(rm, raw219m, sizeof(rm));
  memcpy(rml, raw219mLen, sizeof(rml));
  const uint32_t tick = uint32_t(millis());
  const uint32_t now = tick ? tick : 1u;
  portEXIT_CRITICAL(&tpmsMux);
  String j;
  j.reserve(460);
  j = "{\"ok\":true,\"tpms\":[";
  bool any = false;
  uint32_t newestMs = 0;
  uint8_t newestSrc = SRC_NONE;
  for (uint8_t w = 0; w < WHEEL_N; ++w) {
    if (w) j += ',';
    const Wheel *u = pickWheel(live[w], last[w], now);
    if (!u) {
      j += "{}";
      continue;
    }
    any = true;
    if (u->ms > newestMs) {
      newestMs = u->ms;
      newestSrc = u->src;
    }
    j += "{\"bar\":";
    appendBar(j, u->raw);
    if (u->hasTemp) {
      j += ",\"temp\":";
      j += String((long)u->tempC);
    }
    j += ",\"ageMs\":";
    j += String((unsigned long)(now - u->ms));
    j += ",\"src\":\"";
    j += srcName(u->src);
    j += "\"}";
  }
  j += "],\"src\":\"";
  j += any ? srcName(newestSrc) : "";
  j += "\",\"ageMs\":";
  j += any ? String((unsigned long)(now - newestMs)) : String(0);
  j += ",\"counts\":{\"31f\":";
  j += String((unsigned long)f31);
  j += ",\"219\":";
  j += String((unsigned long)f219);
  j += "},\"spec\":{";
  if (spF && spR) {
    j += "\"front\":";
    appendBar(j, spF);
    j += ",\"rear\":";
    appendBar(j, spR);
    j += ",\"ageMs\":";
    j += String((unsigned long)(now - spMs));
  }
  j += "},\"raw31f\":\"";
  if (r31ms) appendHex(j, r31, 8);
  j += "\",\"raw219\":\"";
  if (r219ms) appendHex(j, r219, r219Len > 8u ? 8u : r219Len);
  j += "\",\"raw219m\":[";
  for (uint8_t m = 0; m < 8u; ++m) {
    if (m) j += ',';
    j += '"';
    if (rml[m]) appendHex(j, rm[m], rml[m] > 8u ? 8u : rml[m]);
    j += '"';
  }
  j += "]}";
  (void)bus31;
  (void)bus219;
  return j;
}

}  // namespace tpms
