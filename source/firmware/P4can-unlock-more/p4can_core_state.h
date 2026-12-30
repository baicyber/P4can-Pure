#pragma once

// COMMON TYPES / CORE STATE
// Kept in the same translation unit to preserve proven runtime behavior.

struct NagConfig;
struct NagContext;

// Declared before the first sketch function so Arduino's generated prototypes
// can reference the recovery-barrier type.
static constexpr uint8_t CAN_TX_FRESH_PARTY = 0x01;
static constexpr uint8_t CAN_TX_FRESH_VH = 0x02;
static constexpr uint8_t CAN_TX_FRESH_BOTH = CAN_TX_FRESH_PARTY | CAN_TX_FRESH_VH;

// 0x331 (DAS_autopilotConfig) refresh / replay only targets CAN B (VH) on
// standard 3/Y; Model Y L is explicitly excluded from the path. Requiring the
// CAN A / PARTY fresh bit as well used to veto the entire 60 s replay window
// AND the stock-frame rewrite whenever CAN A came up late (or carried no
// frames after a GPIO pin remap). The head unit then latched the banned DAS
// config and rebooted -- an intermittent power-on reboot. For a frame that
// only travels on VH, the VH fresh bit is the relevant barrier.
static constexpr bool FEIFAN_EAP_NR_VH_ONLY_BARRIER = true;
static constexpr uint8_t FEIFAN_EAP_NR_TX_MASK =
    FEIFAN_EAP_NR_VH_ONLY_BARRIER ? CAN_TX_FRESH_VH : CAN_TX_FRESH_BOTH;

// 上电补发优先窗口：首帧 0x331 成功发出前，灯光等高频注入任务主动让路。
// 不是改 FreeRTOS 任务优先级 —— CAN B 在 core 1、灯光在 core 0，且所有
// 注入拿 TX 屏障都是非阻塞的，优先级继承根本不触发。让路才真正有效。
static constexpr bool FEIFAN_EAP_NR_PRIORITY_HOLD = true;
// 补发窗口开启后的前 5 s：0x331 是本固件唯一的最高 TX 优先级。
static constexpr uint32_t FEIFAN_EAP_NR_PRIORITY_HOLD_MS = 5000u;
// 上电后所有非 0x331 周期注入统一延迟 2 s（对齐作者 3.35.3.11 的
// 「其余功能延迟启动」）：把 CAN 启动头 2 s 完整留给 0x331 补发与回显。
static constexpr uint32_t FEIFAN_BOOT_TX_DEFER_MS = 2000u;
// 补发窗口内把 CAN B 任务临时提到 CAN A 之上（CAN A=5, CAN B 原为 4）。
static constexpr uint8_t FEIFAN_EAP_NR_CANB_BOOST_PRIO = 6;
static volatile bool eapNrPriorityHold = false;

struct CanTxBarrierState {
  uint32_t epoch;
  uint8_t freshMask;
};

// BEGIN HOST-TESTABLE LOGIC
// Pure NAG helper kept free of Arduino/ESP-IDF dependencies for host regression tests.
static inline uint16_t nagModeCNextRawPure(uint16_t previousRaw, uint16_t &seed) {
  static constexpr uint16_t kMin = 0x898; // +1.50 Nm
  static constexpr uint16_t kMax = 0x8B6; // +1.80 Nm
  static constexpr uint16_t kStep = 15;   // 0.15 Nm / 200 ms maximum
  if (previousRaw < kMin) previousRaw = kMin;
  if (previousRaw > kMax) previousRaw = kMax;
  const uint16_t low = previousRaw > (uint16_t)(kMin + kStep) ? (uint16_t)(previousRaw - kStep) : kMin;
  const uint16_t high = previousRaw < (uint16_t)(kMax - kStep) ? (uint16_t)(previousRaw + kStep) : kMax;
  seed = (uint16_t)(seed * 1103u + 12345u);
  const uint16_t span = (uint16_t)(high - low + 1u);
  return (uint16_t)(low + (seed % span));
}


static inline void canTxBarrierMarkFreshPure(CanTxBarrierState &state, uint8_t busBit) {
  state.freshMask = (uint8_t)(state.freshMask | busBit);
}

static inline bool canTxBarrierAllowsMaskedPure(
    const CanTxBarrierState &state, uint32_t expectedEpoch, uint8_t requiredFreshMask) {
  if (requiredFreshMask == 0) return false;
  return state.epoch == expectedEpoch &&
         (uint8_t)(state.freshMask & requiredFreshMask) == requiredFreshMask;
}

static inline bool canTxBarrierAllowsPure(
    const CanTxBarrierState &state, uint32_t expectedEpoch) {
  return canTxBarrierAllowsMaskedPure(state, expectedEpoch, CAN_TX_FRESH_BOTH);
}

static inline void canTxBarrierInvalidatePreservePure(
    CanTxBarrierState &state, uint8_t preservedFreshMask) {
  state.epoch++;
  if (state.epoch == 0) state.epoch = 1;
  state.freshMask = (uint8_t)(preservedFreshMask & CAN_TX_FRESH_BOTH);
}

static inline uint8_t canTxPreservedFreshMaskPure(
    uint8_t currentFreshMask, uint8_t invalidatedBusMask,
    uint8_t physicallyFreshMask) {
  return (uint8_t)(currentFreshMask & (uint8_t)~invalidatedBusMask & physicallyFreshMask);
}


struct RoadContext238Pure {
  bool valid;
  uint8_t roadClass;
  bool gpsRoadMatch;
  bool navRouteActive;
  bool controlledAccess;
  bool nextBranchLeftOffRamp;
  bool nextBranchRightOffRamp;
};

static inline RoadContext238Pure decodeRoadContext238Pure(const uint8_t *data, uint8_t dlc) {
  RoadContext238Pure r = {};
  if (!data || dlc < 5) return r;
  r.valid = true;
  r.roadClass = (uint8_t)((data[0] >> 3) & 0x07u);       // bits 3..5
  r.gpsRoadMatch = ((data[3] >> 4) & 0x01u) != 0;       // bit 28
  r.navRouteActive = ((data[3] >> 5) & 0x01u) != 0;     // bit 29
  r.controlledAccess = ((data[4] >> 5) & 0x01u) != 0;   // bit 37
  r.nextBranchLeftOffRamp = ((data[4] >> 6) & 0x01u) != 0;  // bit 38
  r.nextBranchRightOffRamp = ((data[4] >> 7) & 0x01u) != 0; // bit 39
  return r;
}

struct TlsscHighwayHysteresisPure {
  uint8_t positiveCount;
  uint8_t negativeCount;
  bool confirmed;
};

static inline bool tlsscHighwayUpdatePure(TlsscHighwayHysteresisPure &state,
                                          bool trustedMapContext,
                                          bool controlledAccess) {
  if (!trustedMapContext) {
    state.positiveCount = 0;
    state.negativeCount = 0;
    state.confirmed = false;
    return false;
  }

  if (controlledAccess) {
    state.negativeCount = 0;
    if (state.positiveCount < 2) state.positiveCount++;
    if (state.positiveCount >= 2) state.confirmed = true;
  } else {
    state.positiveCount = 0;
    if (state.negativeCount < 2) state.negativeCount++;
    if (state.negativeCount >= 2) state.confirmed = false;
  }
  return state.confirmed;
}
// END HOST-TESTABLE LOGIC

static unsigned long bootTime = 0;
// 非 0x331 注入模块的统一让路判据（millis() 声明由 Arduino 头提供）。
//   · 上电头 2 s 一律不发（给车机读 DAS 配置让出总线与队列）；
//   · 0x331 补发窗口开启后的前 5 s，除 0x331 回显/补发外一律让路。
// 各模块 tick 顶部调用，不需要自己拿锁即可零开销退出。
static inline bool feifanEapNrTxDeferActive() {
  if (__atomic_load_n(&eapNrPriorityHold, __ATOMIC_ACQUIRE)) return true;
  const uint32_t now = (uint32_t)millis();
  return (uint32_t)(now - (uint32_t)bootTime) < FEIFAN_BOOT_TX_DEFER_MS;
}
static unsigned long canInitTime = 0;
static volatile bool twaiReady = false;
static volatile bool nativeAReady = false;
static volatile unsigned long lastCanFrameMs = 0;
static volatile uint32_t canBeat = 0;
static volatile uint32_t canARxCount = 0;
static volatile uint32_t canBRxCount = 0;
static volatile uint32_t webBeat = 0;
static volatile uint32_t runtimeStatsResetCount = 0;
static volatile uint32_t runtimeStatsLastResetMs = 0;
// ── 跨复位保留的计数（RTC_NOINIT）──────────────────────────────────
// 这些量原来写成 RTC_DATA_ATTR，但 RTC_DATA_ATTR 落在 `.rtc.data` 段，
// 每次启动都会被 bootloader 从 app 镜像重新初始化，所以 rtcBootCount
// 永远是 1、复位历史环永远只有一条。真正能在软复位/PANIC 后保留的是
// RTC_NOINIT，代价是掉电后是随机值，必须在启动最早期做一次消毒。
RTC_NOINIT_ATTR uint32_t rtcBootCount;
// 上次复位原因：记录并在 /api/system 暴露（TASK_WDT / INT_WDT / PANIC /
// SOFTWARE_RESET 等），热重启定位用。
RTC_NOINIT_ATTR uint32_t lastResetReasonRaw;

// ── 复位历史（RTC 环形，掉电即清）────────────────────────────────
static constexpr uint8_t RTC_RESET_RING_LEN = 6;
struct RtcResetEntry {
  uint32_t reason;      // esp_reset_reason_t
  uint32_t uptimeSec;   // 本次复位前已运行秒数
};
RTC_NOINIT_ATTR RtcResetEntry rtcResetRing[RTC_RESET_RING_LEN];
RTC_NOINIT_ATTR uint8_t rtcResetRingHead;
RTC_NOINIT_ATTR uint8_t rtcResetRingCount;
// 上次复位前已运行多久（loop 每 10 s 落一次）。
RTC_NOINIT_ATTR uint32_t rtcUptimeSec;

// 启动失败（CAN bring-up / 任务创建）短时连续发生的计数。阻止「接线错、
// 配置错 → 每次上电都倒在 CAN 初始化 → 重启 → 再倒在同一步」的无限循环。
RTC_NOINIT_ATTR uint32_t rtcCanBootFailCount;
RTC_NOINIT_ATTR uint32_t rtcCanBootFailFirstMs;

// ── RTC_NOINIT 指纹与冷启动标记 ─────────────────────────────────
// 掉电后 RTC_NOINIT 是随机值：只钳位指针救不了内容，头尾指针完全可能恰好
// 落在合法区间，于是几组随机数被当成「上一次复位历史 / 上次运行时长」，
// 进而污染任何基于 earlyFault 的启动守卫。先看指纹，对不上就整块作废。
static constexpr uint32_t P4_RTC_PERSIST_MAGIC = 0x50345243UL;  // 'P4RC'
RTC_NOINIT_ATTR uint32_t p4RtcPersistMagic;
RTC_NOINIT_ATTR bool p4RtcColdBoot;

static inline bool p4RtcReasonPlausible(uint32_t r) { return r <= 15UL; }
static inline bool p4RtcUptimePlausible(uint32_t s) { return s <= 2592000UL; }

// RTC_NOINIT 消毒：必须早于 setup() 里对上述任何变量的使用。
static void p4RtcPersistSanitize() {
  const bool persistOk = (p4RtcPersistMagic == P4_RTC_PERSIST_MAGIC);
  p4RtcColdBoot = !persistOk;
  if (!persistOk) {
    rtcBootCount = 0;
    lastResetReasonRaw = 0;
    rtcUptimeSec = 0;
    rtcResetRingHead = 0;
    rtcResetRingCount = 0;
    for (uint8_t i = 0; i < RTC_RESET_RING_LEN; i++) {
      rtcResetRing[i].reason = 0;
      rtcResetRing[i].uptimeSec = 0;
    }
    p4RtcPersistMagic = P4_RTC_PERSIST_MAGIC;
  }
  if (rtcBootCount > 1000000UL) rtcBootCount = 0;
  if (rtcResetRingHead >= RTC_RESET_RING_LEN) rtcResetRingHead = 0;
  if (rtcResetRingCount > RTC_RESET_RING_LEN) rtcResetRingCount = 0;
  if (lastResetReasonRaw > 32UL) lastResetReasonRaw = 0;
  if (rtcUptimeSec > 31536000UL) rtcUptimeSec = 0;
  // 逐条清洗历史记录本身，丢掉不可信条目后按顺序压到环首。
  {
    const uint8_t n = (rtcResetRingCount > RTC_RESET_RING_LEN)
                          ? RTC_RESET_RING_LEN
                          : rtcResetRingCount;
    RtcResetEntry keep[RTC_RESET_RING_LEN];
    uint8_t kept = 0;
    for (uint8_t k = 0; k < n; k++) {
      const uint8_t idx = (uint8_t)((rtcResetRingHead + RTC_RESET_RING_LEN - n + k) %
                                    RTC_RESET_RING_LEN);
      const RtcResetEntry e = rtcResetRing[idx];
      if (!p4RtcReasonPlausible(e.reason)) continue;
      if (!p4RtcUptimePlausible(e.uptimeSec)) continue;
      if (e.reason == 0U && e.uptimeSec == 0U) continue;
      keep[kept++] = e;
    }
    if (kept != n) {
      for (uint8_t i = 0; i < kept; i++) rtcResetRing[i] = keep[i];
      for (uint8_t i = kept; i < RTC_RESET_RING_LEN; i++) {
        rtcResetRing[i].reason = 0;
        rtcResetRing[i].uptimeSec = 0;
      }
      rtcResetRingHead = (uint8_t)(kept % RTC_RESET_RING_LEN);
      rtcResetRingCount = kept;
    }
  }
  if (rtcCanBootFailCount > 1000UL) rtcCanBootFailCount = 0;
  if (rtcCanBootFailFirstMs > 86400000UL) rtcCanBootFailFirstMs = 0;
}
// CAN bring-up 连续失败后主动放弃 CAN 的标记（见 can_runtime.h restartP4CanSafely）。
static bool canBootDegradedMode = false;
// p4BootGuardActive 死局守卫已移除（与 No-Reboot 对齐）：
// 连续 4 次开机 20 s 内异常时，旧守卫会让 setup() 直接 return——CAN 不初始化、
// 任务不启动；若同时 radio_on=0/boot_on=0，AP 也不起，Wi-Fi 与 BLE 全断，
// 板子每次断电重启都复现，插拔无用，只有整片线刷才能恢复。
// OTA 回滚已由 p4BootHealthTick + P0-17 看门狗兜底，不再需要这道会锁死 CAN 的守卫。
static constexpr uint32_t P4_BOOT_STABLE_MS = 20000u;
static Preferences prefs;

// Shared vehicle/AP state is consumed by can_core.h before vehicle_logic.h is
// included. Keep the mutex and the ALC snapshot in the common-state header so
// the Arduino translation unit sees these declarations before Mode H uses them.
static portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t dasAutoLaneChangeState = 0xFF;
static volatile bool dasAutoLaneChangeStateValid = false;
// SmartShift / 连续 AP 让位共用：驾驶员最后一次拨杆换挡的时间（ms）。
static volatile uint32_t gearStalkActionMs = 0;
// v3.3 top-level feature switches loaded before CAN/BLE runtime starts.
static volatile bool labMenuEnabled = false;
static volatile bool bannedCar = false;
static volatile bool tlsscRestoreEnabled = false;
static volatile bool doorOpenCancelEnabled = false;
static portMUX_TYPE driverMonitoringControlMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool driverMonitoringDisableEnabled = false;
static portMUX_TYPE isaSuppressionControlMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool isaSuppressionEnabled = false;
static volatile uint32_t isaSuppressionGeneration = 0;
static volatile uint32_t isaSuppressionModified = 0;
static volatile uint32_t isaSuppressionTxOk = 0;
static volatile uint32_t isaSuppressionTxFail = 0;
static SemaphoreHandle_t canTxBarrierMutex = nullptr;
static CanTxBarrierState canTxBarrierState = {1, 0};

enum CanRxBus : uint8_t {
  CAN_RX_BUS_PARTY = 0,
  CAN_RX_BUS_VH = 1
};

// CAN A and CAN B run on separate FreeRTOS tasks. GCC atomic builtins prevent
// lost read-modify-write updates while retaining lock-free telemetry reads.
static inline void canRxObserve(uint8_t bus, uint32_t frameNow) {
  if (bus == CAN_RX_BUS_PARTY)
    __atomic_add_fetch(&canARxCount, 1U, __ATOMIC_RELAXED);
  else
    __atomic_add_fetch(&canBRxCount, 1U, __ATOMIC_RELAXED);
  __atomic_store_n(&lastCanFrameMs, (unsigned long)frameNow, __ATOMIC_RELAXED);
}

static inline uint32_t canRxTotal() {
  return p4CanRxCount[P4_BODY] + p4CanRxCount[P4_CHASSIS] + p4CanRxCount[P4_PARTY];
}



// Web server instance is shared by the web API module and a few feature status helpers.
static WebServer server(80);
