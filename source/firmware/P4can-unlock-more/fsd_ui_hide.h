#pragma once
// ─────────────────────────────────────────────────────────────
// 隐藏 FSD 界面 / 权益等级（0x7FF mux2 tier + 0x331 byte0 低 6 位）
//
// 参考第三方 NANO v4.0.6 的修复版：召唤期间硬停发 + 30 s 冷却、只改静态工况、
// 250 ms 双路独立节流、队列只看余量、等级同源。
//
// 与 countryOverride 的协调：countryOverride 只碰 0x7FF 的 mux1(国家)/mux3(地图)，
// 本模块只碰 mux2(bits4:2)，天然不重叠；发送时仍用独立取消代守卫。
// 0x331 不新增 TX 路径：改写目标值由 fsdHideGradeRaw() 统一提供，
// doInjectTlsscRestore() / feifanEapNrTick() 照旧发帧，避免两套逻辑互顶。
// ─────────────────────────────────────────────────────────────
#include <Arduino.h>
#include <Preferences.h>
#include <string.h>
#include "p4can_core_state.h"
#include "json_writer_arduino.h"

namespace fsdhide {
static constexpr uint16_t FRAME_ID = 0x7FFu;
static constexpr uint8_t TIER_MASK = 0x1Cu;   // byte5 bits4:2
static constexpr uint32_t THROTTLE_MS = 250u;
static constexpr uint32_t SUMMON_COOLDOWN_MS = 30000u;
static constexpr uint8_t GRADE_EAP = 2u;
static constexpr uint8_t GRADE_FSD = 3u;

struct Config {
  bool enabled = false;       // 隐藏 FSD 界面（改 0x7FF tier）
  bool rewriteGrade = false;  // 改写权益等级（0x331 目标值可配）
  uint8_t grade = GRADE_FSD;  // 2=EAP(0x12) / 3=FSD(0x1B)，默认保持原行为
};

struct Stats {
  volatile uint32_t rxA = 0, rxB = 0;
  volatile uint32_t txA = 0, txB = 0;
  volatile uint32_t skipSummon = 0, skipContext = 0, skipQueue = 0, skipThrottle = 0, txFail = 0;
  uint32_t lastInjectMs = 0;
  uint32_t cooldownUntilMs = 0;
  uint32_t lastMsA = 0, lastMsB = 0;
  uint8_t lastTier = 0;
};

static inline bool configValid(const uint8_t *b, uint8_t n, Config &out) {
  if (!b || n != 3u || b[0] > 1u || b[1] > 1u) return false;
  if (b[2] != GRADE_EAP && b[2] != GRADE_FSD) return false;
  out.enabled = b[0] != 0u;
  out.rewriteGrade = b[1] != 0u;
  out.grade = b[2];
  return true;
}
static inline uint8_t encodeConfig(const Config &c, uint8_t *b) {
  if (!b) return 0u;
  b[0] = c.enabled ? 1u : 0u;
  b[1] = c.rewriteGrade ? 1u : 0u;
  b[2] = c.grade;
  return 3u;
}
// 0x331 目标等级：默认 0x1B 与现有固件一致；只有改写开关打开时才跟配置走。
static inline uint8_t gradeRaw(const Config &c) {
  if (!c.rewriteGrade) return 0x1Bu;
  return c.grade == GRADE_FSD ? 0x1Bu : 0x12u;
}
// 0x7FF tier 与权益等级同源：3→tier3，其它→tier2。
static inline uint8_t targetTier(const Config &c) {
  return c.grade == GRADE_FSD ? 3u : 2u;
}
static inline bool applyTier(uint8_t *d, uint8_t dlc, uint8_t tier) {
  if (!d || dlc != 8u || d[0] != 2u) return false;   // 只碰 mux2
  d[5] = (uint8_t)((d[5] & (uint8_t)~TIER_MASK) | ((tier & 7u) << 2));
  return true;
}
}  // namespace fsdhide

static fsdhide::Config fsdHideCfg;
static fsdhide::Stats fsdHideStats;
static volatile uint32_t fsdHideCancelGeneration = 0;

static void fsdHideConfigLoad() {
  Preferences p;
  if (!p.begin("fsdhide", true)) return;
  uint8_t raw[3] = {};
  const size_t n = p.getBytes("cfg_v1", raw, sizeof(raw));
  fsdhide::Config candidate;
  if (fsdhide::configValid(raw, (uint8_t)n, candidate)) fsdHideCfg = candidate;
  p.end();
}

static bool fsdHideConfigApply(const fsdhide::Config &next) {
  uint8_t raw[3] = {};
  const uint8_t n = fsdhide::encodeConfig(next, raw);
  Preferences p;
  if (!p.begin("fsdhide", false) || p.putBytes("cfg_v1", raw, n) != n) return false;
  p.end();
  fsdHideCfg = next;
  // 配置切换让在途改写帧失效（镜像 countryOverride 的做法）。
  if (canTxBarrierMutex && xSemaphoreTake(canTxBarrierMutex, portMAX_DELAY) == pdTRUE) {
    __atomic_add_fetch(&fsdHideCancelGeneration, 1u, __ATOMIC_ACQ_REL);
    xSemaphoreGive(canTxBarrierMutex);
  }
  return true;
}

static uint8_t fsdHideGradeRaw() { return fsdhide::gradeRaw(fsdHideCfg); }
static uint8_t fsdHideTargetTier() { return fsdhide::targetTier(fsdHideCfg); }

// v4.0.6 的核心防护：召唤 READY/ACTIVE 或闩存成立时一律停发，并留 30 s 冷却。
static bool fsdHideSummonBlocked(uint32_t now) {
  const uint8_t priority = summonPriorityStateSnapshot(now);
  if (gateSummoning || priority == SUMMON_PRIORITY_READY ||
      priority == SUMMON_PRIORITY_ACTIVE) {
    fsdHideStats.cooldownUntilMs = now + fsdhide::SUMMON_COOLDOWN_MS;
    fsdHideStats.skipSummon++;
    return true;
  }
  if (fsdHideStats.cooldownUntilMs &&
      (int32_t)(now - fsdHideStats.cooldownUntilMs) < 0) {
    fsdHideStats.skipSummon++;
    return true;
  }
  return false;
}

// 只改静态工况：确认 P 挡 + 车速确认 0（≤1 km/h）。行车中不改整车配置。
static bool fsdHideStaticContextOpen(uint32_t now) {
  uint8_t gearRaw = TESLA_GEAR_INVALID;
  if (!r79FreshGearRawLocked(now, gearRaw) || gearRaw != TESLA_GEAR_P) return false;
  uint16_t speedRaw = 0;
  bool speedValid = false;
  portENTER_CRITICAL(&nagCtxMux);
  speedValid = nagCtx.vehicleSpeedValid && (now - nagCtx.lastVehicleSpeedMs) < 2000u;
  speedRaw = nagCtx.vehicleSpeedRaw;
  portEXIT_CRITICAL(&nagCtxMux);
  return speedValid && speedRaw >= 500u && speedRaw <= 508u;
}

static void fsdHideObserve7ffCanA(const struct CanFrame &src, uint32_t txEpoch) {
  if (feifanEapNrTxDeferActive()) return;
  if (!fsdHideCfg.enabled || (src.can_id & 0xC0000000UL) != 0 || src.can_dlc != 8u) return;
  fsdHideStats.rxA++;
  const uint32_t now = (uint32_t)millis();
  if (now - fsdHideStats.lastMsA < fsdhide::THROTTLE_MS) { fsdHideStats.skipThrottle++; return; }
  if (fsdHideSummonBlocked(now)) return;
  if (!fsdHideStaticContextOpen(now)) { fsdHideStats.skipContext++; return; }
  if (!twaiNonSummonAdmissionOpen()) { fsdHideStats.skipQueue++; return; }
  const uint32_t guard = canTxCancellationGenerationSnapshot(&fsdHideCancelGeneration);
  struct CanFrame out = src;
  if (!fsdhide::applyTier(out.data, out.can_dlc, fsdHideTargetTier())) return;
  esp_err_t err = ESP_FAIL;
  const bool attempted = canTxNativeASendTaggedGuarded(
      &out, txEpoch, CAN_TX_TRACE_SOURCE_DEFAULT,
      &fsdHideCancelGeneration, guard, err, nullptr);
  if (!attempted || err != ESP_OK) { fsdHideStats.txFail++; return; }
  fsdHideStats.txA++;
  fsdHideStats.lastMsA = now;
  fsdHideStats.lastInjectMs = now;
  fsdHideStats.lastTier = fsdHideTargetTier();
}

static void fsdHideObserve7ffCanB(const twai_message_t &src, uint32_t txEpoch) {
  if (feifanEapNrTxDeferActive()) return;
  if (!fsdHideCfg.enabled || src.extd || src.rtr || src.data_length_code != 8u) return;
  fsdHideStats.rxB++;
  const uint32_t now = (uint32_t)millis();
  if (now - fsdHideStats.lastMsB < fsdhide::THROTTLE_MS) { fsdHideStats.skipThrottle++; return; }
  if (fsdHideSummonBlocked(now)) return;
  if (!fsdHideStaticContextOpen(now)) { fsdHideStats.skipContext++; return; }
  if (!twaiNonSummonAdmissionOpen()) { fsdHideStats.skipQueue++; return; }
  const uint32_t guard = canTxCancellationGenerationSnapshot(&fsdHideCancelGeneration);
  twai_message_t out = src;
  if (!fsdhide::applyTier(out.data, out.data_length_code, fsdHideTargetTier())) return;
  const esp_err_t err = canTxTwaiTransmitWithMaskTaggedGuarded(
      &out, txEpoch, CAN_TX_FRESH_VH, CAN_TX_TRACE_SOURCE_DEFAULT,
      &fsdHideCancelGeneration, guard);
  if (err != ESP_OK) { fsdHideStats.txFail++; return; }
  fsdHideStats.txB++;
  fsdHideStats.lastMsB = now;
  fsdHideStats.lastInjectMs = now;
  fsdHideStats.lastTier = fsdHideTargetTier();
}

static String fsdHideStatsJson() {
  String j;
  j.reserve(420);
  JsonWriterArduino jw(j);
  jw.boolean("ok", true);
  jw.boolean("enabled", fsdHideCfg.enabled);
  jw.boolean("rewriteGrade", fsdHideCfg.rewriteGrade);
  jw.u32("grade", fsdHideCfg.grade);
  jw.u32("gradeRaw", fsdHideGradeRaw());
  jw.u32("targetTier", fsdHideTargetTier());
  jw.u32("rxA", fsdHideStats.rxA);
  jw.u32("rxB", fsdHideStats.rxB);
  jw.u32("txA", fsdHideStats.txA);
  jw.u32("txB", fsdHideStats.txB);
  jw.u32("skipSummon", fsdHideStats.skipSummon);
  jw.u32("skipContext", fsdHideStats.skipContext);
  jw.u32("skipQueue", fsdHideStats.skipQueue);
  jw.u32("skipThrottle", fsdHideStats.skipThrottle);
  jw.u32("txFail", fsdHideStats.txFail);
  jw.u32("lastTier", fsdHideStats.lastTier);
  jw.u32("lastAgeMs", fsdHideStats.lastInjectMs ? (uint32_t)millis() - fsdHideStats.lastInjectMs : 999999UL);
  jw.u32("cooldownRemainingMs",
         fsdHideStats.cooldownUntilMs && (int32_t)((uint32_t)millis() - fsdHideStats.cooldownUntilMs) < 0
             ? fsdHideStats.cooldownUntilMs - (uint32_t)millis() : 0u);
  jw.finish();
  return j;
}

static void httpFsdHideStats() {
  server.send(200, "application/json", fsdHideStatsJson());
}

static bool fsdHideBoolArg(const char *name, bool &out) {
  const String v = server.arg(name);
  if (v == "1" || v.equalsIgnoreCase("true") || v.equalsIgnoreCase("on")) { out = true; return true; }
  if (v == "0" || v.equalsIgnoreCase("false") || v.equalsIgnoreCase("off")) { out = false; return true; }
  return false;
}

static void httpFsdHideUpdate() {
  fsdhide::Config next = fsdHideCfg;
  bool hasAny = false;
  bool b = false;
  if (server.hasArg("enabled")) { if (!fsdHideBoolArg("enabled", b)) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad-enabled\"}"); return; } next.enabled = b; hasAny = true; }
  if (server.hasArg("rewriteGrade")) { if (!fsdHideBoolArg("rewriteGrade", b)) { server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad-rewriteGrade\"}"); return; } next.rewriteGrade = b; hasAny = true; }
  if (server.hasArg("grade")) {
    const String g = server.arg("grade");
    if (g != "2" && g != "3") { server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad-grade\"}"); return; }
    next.grade = (uint8_t)g.toInt(); hasAny = true;
  }
  if (!hasAny || !fsdHideConfigApply(next)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"save-failed\"}");
    return;
  }
  server.send(200, "application/json", fsdHideStatsJson());
}
