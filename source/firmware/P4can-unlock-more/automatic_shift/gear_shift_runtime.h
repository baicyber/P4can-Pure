#pragma once

#include <stdint.h>
#include <string.h>

#include <Arduino.h>
#include <Preferences.h>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "../p4_can.h"
#include "../vehicle_profile.h"

#include "gear_shift_pure.h"
#include "gear_shift_policy_pure.h"
#include "gear_hint_display_runtime.h"

// 换挡让位保护：驾驶员刚动过换挡杆（0x229 边沿）后的 8 s 内不往 VEH 发
// 0x229/0x678。老款 3/Y 的手动换挡和自动换挡共用同一条 0x229，抢总线的
// 后果是「拨杆没反应」。定义在命名空间外，供连续 AP / S3 共用。
static constexpr uint32_t kGearStalkYieldMs = 8000u;
static inline bool gearStalkYieldActive() {
  const uint32_t seen = gearStalkActionMs;
  if (seen == 0u) return false;
  return (uint32_t)((uint32_t)millis() - seen) < kGearStalkYieldMs;
}

static gearshift::Config gearShiftConfig;
static gearshift::ExecutionEngine gearShiftEngine;
static portMUX_TYPE gearShiftMux = portMUX_INITIALIZER_UNLOCKED;
static bool gearShiftConfigReadOk = true;
static bool gearShiftConfigWriteOk = true;
static int32_t gearShiftLastTxResult = 0;
static uint32_t gearShiftLastTxMs = 0;
static gearshift::Deny gearShiftLastDeny = gearshift::Deny::Disabled;
static gearshift::SafetyInputs gearShiftLastSafety;
static gearshift::Decision gearShiftLastDecision;
static uint32_t gearShiftServiceCount = 0;
static gearshift::BrakeEpochTracker gearShiftBrakeEpochTracker;
static gearhintv12live::PrearmTracker gearShiftPrearmTracker;
static gearhintv12live::BrakeSteeringTracker gearShiftBrakeSteeringTracker;
static gearhintv12live::RadarSteeringTracker gearShiftRadarSteeringTracker;
static gearhintv12live::PrearmResult gearShiftLastPrearm;
static uint32_t gearShiftLastPrearmMs = 0;
static gearhintv12live::Inputs gearShiftLastInputs;

// ── 滚轮换挡（Albert gearScroll*）─────────────────────────────────
// 0x3C2 MUX1 的左右滚轮刻度由 Observer 缓存；这里做边沿判定、授权保持与
// 去抖。刻度回到 0 表示滚轮静止，只在「非零且与上次不同」时算一次拨动。
static int8_t gearScrollLastLeft = 0;
static int8_t gearScrollLastRight = 0;
static bool gearScrollPrimed = false;
static bool gearScrollAuthorized = false;   // 刹车授权保持
static uint32_t gearScrollLastEdgeMs = 0;
static uint8_t gearScrollLastAction = 0;

static inline void gearShiftScrollReset() {
  gearScrollLastLeft = 0;
  gearScrollLastRight = 0;
  gearScrollPrimed = false;
  gearScrollAuthorized = false;
  gearScrollLastEdgeMs = 0;
  gearScrollLastAction = 0;
}

// 由 tick 调用。true = 产生了一次滚轮换挡请求，覆盖其它候选。
static inline bool gearShiftScrollRequest(const gearshift::Config &cfg,
                                          const gearhintv12live::Observer &obs,
                                          const gearshift::SafetyInputs &safety,
                                          uint32_t now,
                                          gearshift::Decision &out) {
  if (!cfg.scrollEnabled || !obs.scrollSeen) return false;
  // 刻度帧必须新鲜；过期后重新建立基线，避免拿旧值当拨动。
  if (static_cast<uint32_t>(now - obs.scrollMs) >= 400u) {
    gearScrollPrimed = false;
    return false;
  }
  const int8_t left = obs.scrollLeft;
  const int8_t right = obs.scrollRight;
  const bool leftEdge = gearScrollPrimed && left != 0 && left != gearScrollLastLeft;
  const bool rightEdge = gearScrollPrimed && right != 0 && right != gearScrollLastRight;
  gearScrollLastLeft = left;
  gearScrollLastRight = right;
  if (!gearScrollPrimed) {
    gearScrollPrimed = true;
    return false;  // 第一帧只建立基线
  }
  if ((!leftEdge && !rightEdge) || static_cast<uint32_t>(now - gearScrollLastEdgeMs) < 150u)
    return false;
  gearScrollLastEdgeMs = now;
  const uint8_t action = leftEdge ? (left > 0 ? cfg.scrollLP : cfg.scrollLN)
                                  : (right > 0 ? cfg.scrollRP : cfg.scrollRN);
  gearScrollLastAction = action;
  const gearshift::Target target = gearshift::scrollActionTarget(
      static_cast<gearshift::ScrollAction>(action), safety.gear);
  if (target == gearshift::Target::None) return false;
  const bool brakeDown = safety.driverBrake == 2;
  const bool heldAuth = cfg.scrollBrakeAuth && gearScrollAuthorized;
  if (!cfg.brakeBypass && !brakeDown && !heldAuth) return false;
  out.valid = true;
  out.target = target;
  out.source = "SCROLL";
  out.authorizeDuringBrakeHold = true;
  // 没在踩刹车、靠授权保持通过的请求，需要跳过 safetyDeny 的刹车门。
  out.scrollAuthorized = !cfg.brakeBypass && !brakeDown && heldAuth;
  return true;
}

// ── 右滚轮按压切 P（零速）───────────────────────────────────────
// 0x3C2 MUX1 d1[5:4]：1 = 松开、2 = 按下。车机约 100 ms 一帧，短按可能只
// 采到一帧，所以「单击」不等松开，看到按下即触发；「长按」要求持续按住。
// 两种模式都只在真静止（≤0.1 km/h 且已保持 400 ms）时生成请求，靠
// pressAuthorized 跳过刹车门——这是唯一不需要踩刹车的换挡入口。
static constexpr uint32_t kPressParkHoldMs = 600;    // 长按判定
static constexpr uint32_t kPressParkZeroMs = 400;    // 零速需持续
static constexpr uint32_t kPressParkLockMs = 1500;   // 触发后锁定，防连发
static uint32_t gearPressParkDownMs = 0;
static uint32_t gearPressParkLastMs = 0;
static uint32_t gearPressParkZeroSince = 0;
static bool gearPressParkDown = false;   // 本轮按下已开始计时
static bool gearPressParkFired = false;  // 本轮按下已经发过
static bool gearPressParkZeroSeen = false;

static inline void gearShiftPressParkReset() {
  gearPressParkDownMs = 0;
  gearPressParkLastMs = 0;
  gearPressParkZeroSince = 0;
  gearPressParkDown = false;
  gearPressParkFired = false;
  gearPressParkZeroSeen = false;
}

// 由 tick 调用。true = 生成了一次「切 P」请求，覆盖其它候选。
static inline bool gearShiftPressParkRequest(const gearshift::Config &cfg,
                                             const gearhintv12live::Observer &obs,
                                             const gearshift::SafetyInputs &safety,
                                             uint32_t now,
                                             gearshift::Decision &out) {
  if (cfg.pressParkMode == 0 || !obs.rightPressSeen) return false;
  // 帧过期：不拿旧值当按下，并把这一轮按下的状态清掉。
  if (static_cast<uint32_t>(now - obs.rightPressMs) >= 400u) {
    gearPressParkDown = false;
    gearPressParkFired = false;
    return false;
  }
  // 零速累计：只有连续静止才累计，出现任何速度立刻清零。
  const int speed =
      safety.speedCentiKph < 0 ? -safety.speedCentiKph : safety.speedCentiKph;
  if (safety.speedValid && speed <= 10) {
    if (!gearPressParkZeroSeen) {
      gearPressParkZeroSeen = true;
      gearPressParkZeroSince = now;
    }
  } else {
    gearPressParkZeroSeen = false;
  }
  const bool pressed = obs.rightPress == 2u;
  if (!pressed) {  // 松手：允许下一次按下
    gearPressParkDown = false;
    gearPressParkDownMs = 0;
    gearPressParkFired = false;
    return false;
  }
  if (safety.gear == 1) {
    // 已经在 P：把这一轮按下记成「已用掉」，否则一直按住不放、随后切出 P
    // 时会在零速下补发一次 P，等于刚挂上 D 又被弹回 P。
    gearPressParkDown = true;
    gearPressParkDownMs = now;
    gearPressParkFired = true;
    return false;
  }
  if (!gearPressParkZeroSeen ||
      static_cast<uint32_t>(now - gearPressParkZeroSince) < kPressParkZeroMs)
    return false;
  if (!gearPressParkDown) {
    gearPressParkDown = true;
    gearPressParkDownMs = now;
    gearPressParkFired = false;
  }
  if (gearPressParkFired) return false;
  if (gearPressParkLastMs &&
      static_cast<uint32_t>(now - gearPressParkLastMs) < kPressParkLockMs)
    return false;
  // 单击：看到按下的第一帧就发；长按：必须按住够久。
  const bool fire = cfg.pressParkMode == 1u
                        ? true
                        : static_cast<uint32_t>(now - gearPressParkDownMs) >=
                              kPressParkHoldMs;
  if (!fire) return false;
  gearPressParkFired = true;
  gearPressParkLastMs = now;
  out.valid = true;
  out.target = gearshift::Target::Park;
  out.source = "PRESS";
  out.authorizeDuringBrakeHold = true;
  out.pressAuthorized = true;
  return true;
}

// P 档与真实刹车灯同步：微动开关边沿只进入 ARMED，真正发帧要等 0x3E2 的
// 刹车灯亮（或 AutoHold 场景下持续 150 ms），避免液压还没建立就换挡。
struct ParkBrakeLightSync {
  uint32_t activeEpoch = 0;
  uint32_t pressStartMs = 0;
  int initialLamp = -1;
  bool armed = false;
  bool fired = false;
  void reset() {
    activeEpoch = 0;
    pressStartMs = 0;
    initialLamp = -1;
    armed = false;
    fired = false;
  }
};
static ParkBrakeLightSync gearShiftParkBrakeSync;

static inline void gearShiftConfigLoad() {
  gearshift::Config loaded;
  Preferences prefs;
  const bool opened = prefs.begin("gearshift", true);
  const bool present = opened && prefs.isKey("cfg_v1");
  uint8_t bytes[32] = {};
  const size_t length = opened && present ? prefs.getBytesLength("cfg_v1") : 0;
  const bool read = present &&
      (length == 16 || length == 18 || length == 20 || length == 22 || length == 26 || length == 28 || length == 32) &&
      prefs.getBytes("cfg_v1", bytes, sizeof(bytes)) == length;
  gearShiftConfigReadOk =
      opened && (!present || (read && gearshift::deserializeConfig(bytes, length, loaded)));
  prefs.end();
  if (!gearShiftConfigReadOk) loaded.enabled = false;
  portENTER_CRITICAL(&gearShiftMux);
  gearShiftConfig = loaded;
  if (!gearShiftConfigReadOk) {
    gearShiftEngine.reset();
    gearShiftParkBrakeSync.reset();
  }
  portEXIT_CRITICAL(&gearShiftMux);
}

static inline bool gearShiftConfigSave(const gearshift::Config &candidate) {
  if (!gearshift::configValid(candidate)) return false;
  uint8_t bytes[32] = {};
  gearshift::serializeConfig(candidate, bytes);
  Preferences prefs;
  if (!prefs.begin("gearshift", false)) return false;
  const size_t written = prefs.putBytes("cfg_v1", bytes, sizeof(bytes));
  const bool ok = written == sizeof(bytes) && prefs.getBytesLength("cfg_v1") == sizeof(bytes);
  prefs.end();
  gearShiftConfigWriteOk = ok;
  if (!ok) return false;
  gearShiftConfigReadOk = true;
  portENTER_CRITICAL(&gearShiftMux);
  uint8_t previous[32] = {};
  gearshift::serializeConfig(gearShiftConfig, previous);
  if (memcmp(previous, bytes, sizeof(bytes)) != 0) {
    gearShiftPrearmTracker.reset();
    gearShiftBrakeSteeringTracker.reset();
    gearShiftRadarSteeringTracker.reset();
    gearShiftParkBrakeSync.reset();
    gearShiftLastPrearm = {};
    // 滚轮映射改动后旧刻度不再有意义，重新建立基线。
    gearScrollLastLeft = gearScrollLastRight = 0;
    gearScrollPrimed = false;
  }
  gearShiftConfig = candidate;
  // 不重置 ExecutionEngine：关掉再打开不能绕过「一次刹车只换一次」。
  portEXIT_CRITICAL(&gearShiftMux);
  return true;
}

static inline gearshift::Config gearShiftConfigSnapshot() {
  gearshift::Config out;
  portENTER_CRITICAL(&gearShiftMux);
  out = gearShiftConfig;
  portEXIT_CRITICAL(&gearShiftMux);
  return out;
}

static inline gearshift::SafetyInputs gearShiftSafetyFromInputs(
    const gearhintv12live::Inputs &in, uint32_t now, bool brakeApplyRequired) {
  gearshift::SafetyInputs out;
  out.gear = in.gear;
  out.driverBrake = in.driverBrake;
  out.brakeApply = in.brakeApply;
  out.brakeLamp = in.brakeLamp;
  out.accelerator = in.accelRaw;
  out.speedCentiKph = in.speedCentiKph;
  const auto &speed = in.tracks[gearhintv12live::Speed];
  out.speedValid = speed.seen && speed.valid &&
      static_cast<uint32_t>(now - speed.frame.observedMs) < gearhintv12live::kFreshMs &&
      gearhintv12live::speedRaw(speed.frame.data) != 4095;
  out.leftFront = in.leftFront;
  out.leftRear = in.leftRear;
  out.rightFront = in.rightFront;
  out.rightRear = in.rightRear;
  out.trunk = in.trunk;
  out.buckle = in.buckle;
  out.brakeApplyRequired = brakeApplyRequired;
  // 过期的缓存值绝不能通过最终执行授权。
  if (!gearhintv12live::freshTrack(in.tracks[gearhintv12live::Gear], now))
    out.gear = out.accelerator = -1;
  if (!gearhintv12live::freshTrack(in.tracks[gearhintv12live::Brake], now))
    out.driverBrake = out.brakeApply = out.brakeLamp = -1;
  if (!gearhintv12live::freshTrack(in.tracks[gearhintv12live::LeftDoors], now))
    out.leftFront = out.leftRear = -1;
  if (!gearhintv12live::freshTrack(in.tracks[gearhintv12live::RightDoors], now))
    out.rightFront = out.rightRear = out.trunk = -1;
  if (!gearhintv12live::freshTrack(in.tracks[gearhintv12live::Buckle], now)) out.buckle = -1;
  return out;
}

// 调用者持 gearShiftMux。快照按年龄衰减，避免每次 HTTP 读取都续命。
static inline gearhintv12live::PrearmResult gearShiftPrearmSnapshot(uint32_t now) {
  auto out = gearShiftLastPrearm;
  const uint32_t age = now - gearShiftLastPrearmMs;
  if (out.remainingMs && out.remainingMs <= age) {
    out.ready = false;
    out.candidate = gearhintv12live::Candidate::None;
    out.remainingMs = 0;
    if (!out.speedCut) out.reason = gearhintv12live::Reason::Stale;
  } else if (out.remainingMs > age) {
    out.remainingMs -= age;
  }
  return out;
}

static inline bool gearShiftProfileAvailable(const gearshift::Config &cfg) {
  if (vehicleProfileSetupMode || vehicleProfileNvsError || canSubsystemBusy ||
      canUsbTxHeld() || canUsbPassive() || canTxAdministrativeHold) return false;
  // 标准 TRIPLE 与 YL 都能跑：YL 的 A 口是 PARTY，所以不能只认
  // activeCanAIsBody()（那条函数对 YL 返回 false）。
  const bool topology = (activeCanAIsBody() && activeCanBIsChassis()) || activeProfileIsYl();
  if (!topology || cfg.speedBus > 2) return false;
  for (uint8_t bus = 0; bus < static_cast<uint8_t>(P4_CAN_COUNT); ++bus) {
    if (!p4CanOnline[bus] || p4CanState[bus] != TWAI_STATE_RUNNING) return false;
  }
  return true;
}

static inline gearshift::Decision gearShiftDecisionSnapshot(
    const gearshift::Config &cfg, const gearhint::DisplayHintObserver &vision,
    gearhintv12live::Observer &live, uint8_t speedBus, uint32_t now,
    bool profileAvailable, gearshift::SafetyInputs &safety,
    gearhintv12live::Inputs &liveInputs, gearhintv12live::PrearmResult &prearm) {
  // 超过硬门限时不做雷达扫描、也不做候选与方向盘评估。
  auto in = live.inputs(speedBus, now, false);
  liveInputs = in;
  // 刹车只看 driverBrake==2 这一个硬互锁；brakeApply 只作诊断，不参与放行。
  safety = gearShiftSafetyFromInputs(in, now, false);
  const bool speedCut = gearhintv12live::hardSpeedCut(in, now, cfg.hardCutSpeedKph);
  live.setDecisionSpeedCut(speedCut || !safety.speedValid);
  if (speedCut || !profileAvailable || !safety.speedValid) {
    gearShiftPrearmTracker.reset();
    prearm = {};
    prearm.speedCut = speedCut;
    prearm.reason = speedCut ? gearhintv12live::Reason::HardSpeedCut
                             : !profileAvailable ? gearhintv12live::Reason::ReceiverUnavailable
                                                 : gearhintv12live::Reason::SpeedInvalid;
    return {};
  }
  in = live.inputs(speedBus, now);
  liveInputs = in;
  gearhintv12live::Config liveCfg;
  liveCfg.requireSeatbelt = cfg.requireSeatbelt;
  liveCfg.brakeBypass = cfg.brakeBypass;
  liveCfg.requireSteering = cfg.requireSteering;
  liveCfg.steeringFallback = cfg.steeringFallback;
  liveCfg.parkSteeringFallback = cfg.parkSteeringFallback;
  liveCfg.maxSpeedKph = cfg.maxSpeedKph;
  liveCfg.hardCutSpeedKph = cfg.hardCutSpeedKph;
  liveCfg.cooldownMs = cfg.cooldownMs;
  liveCfg.pConfirmDeg = cfg.parkConfirmDeg;
  liveCfg.drConfirmDeg = cfg.driveReverseConfirmDeg;
  liveCfg.obstacleDeg = cfg.obstacleConfirmDeg;
  liveCfg.obstacleThresholdCm = cfg.obstacleThresholdCm;
  liveCfg.parkSideThresholdCm = cfg.parkSideThresholdCm;
  liveCfg.parkRearDeltaCm = cfg.parkRearDeltaCm;
  const bool juniperProfile = activeVehicleProfile == VEHICLE_MODEL_Y_JUNIPER;
  const bool vehiclePairOnly = gearShiftVehiclePairOnly(juniperProfile, cfg.protocol);
  liveCfg.parkSteeringCalibrated = gearShiftParkSteeringCalibrated(
      juniperProfile, activeVehicleProfile == VEHICLE_MODEL_Y_LEGACY, cfg.protocol);
  liveCfg.parkSteeringLeftIsNegative = true;
  gearhint::HintResult pair;
  if (cfg.protocol != gearshift::Protocol::V12)
    pair = vision.result(now, profileAvailable, gearhint::kPrearmPairHoldMs);
  gearhintv12live::Proposal visionProposal;
  if (pair.hint != gearhint::DisplayHint::None) {
    visionProposal.candidate = pair.hint == gearhint::DisplayHint::Forward
                                   ? gearhintv12live::Candidate::Forward
                                   : gearhintv12live::Candidate::Reverse;
    visionProposal.reason = gearhintv12live::Reason::CandidateReady;
    visionProposal.rule = "V13V14_PAIR";
  }
  const bool visionSelected = vehiclePairOnly ||
      (cfg.protocol == gearshift::Protocol::Auto &&
       visionProposal.candidate != gearhintv12live::Candidate::None &&
       !gearhintv12live::sameGear(visionProposal.candidate, in.gear));
  if (cfg.protocol == gearshift::Protocol::Auto && visionSelected && !vehiclePairOnly) {
    auto radar = in.front.valid && in.rear.valid ? gearhintv12live::propose(in, liveCfg)
                                                 : gearhintv12live::Proposal{};
    if (gearhintv12live::sameGear(radar.candidate, in.gear)) radar = {};
    if (radar.candidate != gearhintv12live::Candidate::None &&
        radar.candidate != visionProposal.candidate) {
      gearShiftPrearmTracker.reset();
      prearm = {};
      prearm.reason = gearhintv12live::Reason::ProbeUnknown;
      return {};
    }
  }
  prearm = gearShiftPrearmTracker.update(in, now, liveCfg,
                                         visionSelected ? &visionProposal : nullptr);
  if (prearm.source == gearhintv12live::CandidateSource::VehiclePair &&
      pair.remainingMs < prearm.remainingMs)
    prearm.remainingMs = pair.remainingMs;
  gearshift::Decision decision;
  if (prearm.ready && !(prearm.radarSteeringRequired &&
                        prearm.source == gearhintv12live::CandidateSource::Radar)) {
    decision.valid = true;
    decision.target = prearm.candidate == gearhintv12live::Candidate::Forward
                          ? gearshift::Target::Drive
                          : gearshift::Target::Reverse;
    decision.source = gearhintv12live::sourceName(prearm.source);
  }
  return decision;
}

static inline void gearShiftServiceTick() {
  if (feifanEapNrTxDeferActive()) return;
  // 驾驶员正在拨杆换挡：完全不进 tick，连重试也不发。8 s 后才恢复。
  if (gearStalkYieldActive()) return;
  if (!canTxBarrierMutex) return;
  if (xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;

  static uint32_t nextServiceMs = 0;
  const uint32_t now = static_cast<uint32_t>(millis());
  if (static_cast<int32_t>(now - nextServiceMs) < 0) {
    xSemaphoreGive(canTxBarrierMutex);
    return;
  }
  nextServiceMs = now + 10;  // 硬超速时由下面的 speedCut 拉长到 100 ms

  gearshift::Action action;
  gearshift::Config cfg;
  gearshift::EngineState engineState;
  gearshift::TemplateObserver templates;
  gearshift::SafetyInputs safety;
  gearshift::Decision decision;
  gearhintv12live::Inputs liveInputs;
  bool profileAvailable = false;
  bool txFailed = false;

  // 在构造并提交一次性动作期间，保持接收观察者稳定。
  portENTER_CRITICAL(&gearHintDisplayMux);
  portENTER_CRITICAL(&gearShiftMux);
  cfg = gearShiftConfig;
  cfg.protocol = gearShiftEffectiveProtocol(
      activeVehicleProfile == VEHICLE_MODEL_Y_JUNIPER, cfg.protocol);
  templates = gearShiftTemplateObserver;
  const auto brakeLightCopy = gearShiftBrakeLightObserver;
  profileAvailable = gearShiftProfileAvailable(cfg);
  gearhintv12live::PrearmResult prearm;
  decision = gearShiftDecisionSnapshot(cfg, gearHintPrearmVisionObserver,
                                       gearHintV12LiveObserver, cfg.speedBus, now,
                                       profileAvailable, safety, liveInputs, prearm);
  gearShiftLastPrearmMs = now;
  if (prearm.speedCut) nextServiceMs = now + 100;
  // 真实物理刹车灯取自 body 路（0x3E2 / 0x3E3）。
  const bool brakeLightFresh = brakeLightCopy.seen &&
      static_cast<uint32_t>(now - brakeLightCopy.observedMs) < 1000;
  safety.brakeLamp = brakeLightFresh ? (brakeLightCopy.status == 1 ? 1 : 0) : -1;
  liveInputs.brakeLamp = safety.brakeLamp;
  const bool brakePressed = safety.driverBrake == 2;
  const bool physicalBrakeEdge = gearShiftBrakeEpochTracker.update(
      brakePressed, safety.driverBrake == 1 || safety.driverBrake == 2);
  safety.brakeEdge = physicalBrakeEdge;
  safety.brakeEpoch = gearShiftBrakeEpochTracker.epoch();
  safety.brakeEpochValid = gearShiftBrakeEpochTracker.armed(brakePressed);

  // P 档：换挡触发严格跟随真实刹车灯。微动开关边沿进入 ARMED 并抑制提前
  // 触发；0x3E2 由 0→1 时发帧，或刹车灯本来就亮（AutoHold）时稳定 150 ms 发帧。
  if (liveInputs.gear == 1) {
    if (physicalBrakeEdge) {
      gearShiftParkBrakeSync.activeEpoch = safety.brakeEpoch;
      gearShiftParkBrakeSync.pressStartMs = now;
      gearShiftParkBrakeSync.initialLamp = safety.brakeLamp;
      gearShiftParkBrakeSync.armed = true;
      gearShiftParkBrakeSync.fired = false;
      safety.brakeEdge = false;
    } else if (brakePressed && gearShiftParkBrakeSync.armed &&
               !gearShiftParkBrakeSync.fired &&
               safety.brakeEpoch == gearShiftParkBrakeSync.activeEpoch) {
      bool trigger = false;
      if (gearShiftParkBrakeSync.initialLamp <= 0) {
        if (safety.brakeLamp == 1) trigger = true;
      } else {
        if (static_cast<uint32_t>(now - gearShiftParkBrakeSync.pressStartMs) >= 150)
          trigger = true;
      }
      if (trigger) {
        gearShiftParkBrakeSync.fired = true;
        safety.brakeEdge = true;
      }
    }
  } else {
    gearShiftParkBrakeSync.reset();
  }
  if (!brakePressed) gearShiftParkBrakeSync.reset();

  // 滚轮刹车授权保持（Albert gearScrollBrakeAuthorizationEnabled）：踩住刹车
  // 即授权，换一次挡或车速超过门限就失效。关掉保持则要求每次都踩着刹车。
  if (cfg.scrollEnabled && cfg.scrollBrakeAuth) {
    if (brakePressed) gearScrollAuthorized = true;
    const int speedNow = safety.speedCentiKph < 0 ? -safety.speedCentiKph : safety.speedCentiKph;
    if (safety.speedValid && speedNow > static_cast<int>(cfg.maxSpeedKph) * 100)
      gearScrollAuthorized = false;
  } else {
    gearScrollAuthorized = false;
  }

  // D/R 雷达确认：刹车优先。边沿时已就绪的雷达候选锁定优先级，随后由相对
  // 方向盘转角触发执行。
  bool radarPriority = false;
  const bool juniperVehiclePair = gearShiftVehiclePairOnly(
      activeVehicleProfile == VEHICLE_MODEL_Y_JUNIPER, cfg.protocol);
  if (cfg.requireSteering && !juniperVehiclePair && liveInputs.gear != 1 &&
      !prearm.speedCut && profileAvailable) {
    gearhintv12live::Config liveCfg;
    liveCfg.requireSeatbelt = cfg.requireSeatbelt;
    liveCfg.brakeBypass = cfg.brakeBypass;
    liveCfg.requireSteering = cfg.requireSteering;
    liveCfg.steeringFallback = cfg.steeringFallback;
    liveCfg.parkSteeringFallback = cfg.parkSteeringFallback;
    liveCfg.maxSpeedKph = cfg.maxSpeedKph;
    liveCfg.hardCutSpeedKph = cfg.hardCutSpeedKph;
    liveCfg.cooldownMs = cfg.cooldownMs;
    liveCfg.pConfirmDeg = cfg.parkConfirmDeg;
    liveCfg.drConfirmDeg = cfg.driveReverseConfirmDeg;
    liveCfg.obstacleDeg = cfg.obstacleConfirmDeg;
    liveCfg.obstacleThresholdCm = cfg.obstacleThresholdCm;
    liveCfg.parkSideThresholdCm = cfg.parkSideThresholdCm;
    liveCfg.parkRearDeltaCm = cfg.parkRearDeltaCm;
    auto radar = gearShiftRadarSteeringTracker.update(
        liveInputs, now, liveCfg, safety.brakeEpoch, physicalBrakeEdge,
        safety.brakeEpochValid,
        prearm.ready && prearm.source == gearhintv12live::CandidateSource::Radar,
        prearm.candidate);
    if (radar.radarPriority) {
      prearm = radar;
      radarPriority = true;
      if (radar.ready) {
        decision.valid = true;
        decision.target = radar.candidate == gearhintv12live::Candidate::Forward
                              ? gearshift::Target::Drive
                              : gearshift::Target::Reverse;
        decision.source = gearhintv12live::sourceName(radar.source);
        decision.authorizeDuringBrakeHold = true;
      }
    }
  }
  // 只有雷达/原车配对都没有可执行候选时，刹车保持期间的手动方向盘才记录
  // 基准并可能在同一次踩刹车内触发。
  if (!decision.valid && !prearm.speedCut && profileAvailable && !radarPriority) {
    const bool manualEnabled =
        liveInputs.gear == 1 ? cfg.parkSteeringFallback : cfg.steeringFallback;
    if (manualEnabled) {
      gearhintv12live::Config liveCfg;
      liveCfg.requireSeatbelt = cfg.requireSeatbelt;
      liveCfg.brakeBypass = cfg.brakeBypass;
      liveCfg.requireSteering = cfg.requireSteering;
      liveCfg.steeringFallback = cfg.steeringFallback;
      liveCfg.parkSteeringFallback = cfg.parkSteeringFallback;
      liveCfg.parkSteeringCalibrated = gearShiftParkSteeringCalibrated(
          activeVehicleProfile == VEHICLE_MODEL_Y_JUNIPER,
          activeVehicleProfile == VEHICLE_MODEL_Y_LEGACY, cfg.protocol);
      liveCfg.parkSteeringLeftIsNegative = true;
      liveCfg.maxSpeedKph = cfg.maxSpeedKph;
      liveCfg.hardCutSpeedKph = cfg.hardCutSpeedKph;
      liveCfg.cooldownMs = cfg.cooldownMs;
      liveCfg.pConfirmDeg = cfg.parkConfirmDeg;
      liveCfg.drConfirmDeg = cfg.driveReverseConfirmDeg;
      liveCfg.obstacleDeg = cfg.obstacleConfirmDeg;
      liveCfg.obstacleThresholdCm = cfg.obstacleThresholdCm;
      liveCfg.parkSideThresholdCm = cfg.parkSideThresholdCm;
      liveCfg.parkRearDeltaCm = cfg.parkRearDeltaCm;
      auto manual = gearShiftBrakeSteeringTracker.update(
          liveInputs, now, liveCfg, safety.brakeEpoch, physicalBrakeEdge,
          safety.brakeEpochValid);
      prearm = manual;
      if (manual.ready) {
        decision.valid = true;
        decision.target = manual.candidate == gearhintv12live::Candidate::Forward
                              ? gearshift::Target::Drive
                              : gearshift::Target::Reverse;
        decision.source = gearhintv12live::sourceName(manual.source);
        decision.authorizeDuringBrakeHold = true;
      }
    }
  }
  // 滚轮是驾驶员主动命令，优先于雷达 / 方向盘推导出的候选。
  if (!prearm.speedCut && cfg.scrollEnabled)
    gearShiftScrollRequest(cfg, gearHintV12LiveObserver, safety, now, decision);
  // 右滚轮「按压」切 P 放在滚动之后：同一帧里两者都成立时，P（安全方向）胜出。
  if (!prearm.speedCut && cfg.pressParkMode != 0)
    gearShiftPressParkRequest(cfg, gearHintV12LiveObserver, safety, now, decision);
  action = gearShiftEngine.service(now, profileAvailable, safety, cfg, decision, templates);
  if (action.send) gearScrollAuthorized = false;  // 换过一次，授权保持失效
  gearShiftLastPrearm = prearm;
  engineState = gearShiftEngine.state;
  gearShiftLastDeny = action.reason;
  if (prearm.speedCut) gearShiftLastDeny = gearshift::Deny::HardSpeedCut;
  gearShiftLastSafety = safety;
  gearShiftLastDecision = decision;
  gearShiftLastInputs = liveInputs;
  if (gearShiftServiceCount != UINT32_MAX) ++gearShiftServiceCount;
  portEXIT_CRITICAL(&gearShiftMux);
  portEXIT_CRITICAL(&gearHintDisplayMux);

  // 发送放在临界区外：p4CanSendFrame 可能等待总线，不能把观察者锁在里面。
  if (action.send) {
    CanFrame frame = {};
    frame.bus = P4_BODY;  // 两种拓扑下 VEH 都在 P4_BODY
    frame.can_id = action.canId;
    frame.can_dlc = action.dlc;
    memcpy(frame.data, action.data, sizeof(frame.data));
    const esp_err_t result = p4CanSendFrame(&frame);
    gearShiftLastTxResult = static_cast<int32_t>(result);
    gearShiftLastTxMs = now;
    txFailed = result != ESP_OK;
    if (txFailed) {
      portENTER_CRITICAL(&gearShiftMux);
      gearShiftEngine.state.state = gearshift::ExecutionState::Failed;
      gearShiftEngine.state.resultMs = now;
      gearShiftEngine.state.lastAttemptMs = now;
      if (gearShiftEngine.state.failures != UINT32_MAX) ++gearShiftEngine.state.failures;
      gearShiftLastDeny = gearshift::Deny::TxFailed;
      portEXIT_CRITICAL(&gearShiftMux);
    }
  }
  xSemaphoreGive(canTxBarrierMutex);
}

// can_runtime.h 在已持有 canTxBarrierMutex 时调用本函数，所以这里只取
// gearHintDisplayMux / gearShiftMux，顺序与 tick 一致（barrier → display → shift）。
static inline void gearShiftInvalidateInputs() {
  portENTER_CRITICAL(&gearHintDisplayMux);
  gearHintDisplayObserver = {};
  gearHintPrearmVisionObserver = {};
  gearHintPrearmVisionObserver.brakeGated = false;
  gearHintV12RawObserver.reset();
  gearHintV12LiveObserver.reset();
  gearHintV12LiveObserver.resetScroll();
  gearShiftTemplateObserver.reset();
  gearShiftBrakeLightObserver.reset();
  portEXIT_CRITICAL(&gearHintDisplayMux);

  portENTER_CRITICAL(&gearShiftMux);
  gearShiftPrearmTracker.reset();
  gearShiftBrakeSteeringTracker.reset();
  gearShiftRadarSteeringTracker.reset();
  gearShiftParkBrakeSync.reset();
  gearShiftScrollReset();
  gearShiftPressParkReset();
  gearShiftLastPrearm = {};
  portEXIT_CRITICAL(&gearShiftMux);
}

static inline void gearShiftTask(void *param) {
  (void)param;
  TickType_t lastWake = xTaskGetTickCount();
  for (;;) {
    gearShiftServiceTick();
    vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(10));
  }
}
