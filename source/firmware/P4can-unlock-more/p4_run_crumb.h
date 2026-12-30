#pragma once
// ── 崩溃面包屑：定位 PANIC / 热重启的现场 ────────────────────────────────
//
// 问题：模块崩掉以后，RAM 里的采样（rebootSamples）全部清零；
// RTC_DATA_ATTR 在掉电后也会清，于是「上次为什么挂」永远查不到，
// 页面上只能看到重启之后一切健康的样子。
//
// 这里补一条廉价但有效的证据链，且**不需要改分区表**（OTA 就能上）：
//   RTC_NOINIT：热重启（PANIC / TASK_WDT / 软复位）原样保留，写入零磨损，
//               阶段切换与 5 s 心跳都更新，崩溃点最精确；
//   NVS        ：掉电也能读，只在「阶段变化」或 ≥60 s 时落盘，避免磨损 flash；
//   RTC 自检   ：写魔数 + 启动序号，下次启动回读，明确告诉页面
//                「这台机器的复位历史到底可不可信」。
//
// 释放后由 /api/system/last-run 与 reboot-record 的 lastRun 对象给页面。

#include <Preferences.h>
#include <esp_attr.h>

enum : uint32_t {
  P4_CRUMB_NONE = 0,
  P4_CRUMB_SETUP_ENTRY = 1,
  P4_CRUMB_NET_PREPARE,
  P4_CRUMB_NVS_INIT,
  P4_CRUMB_PROFILE,
  P4_CRUMB_CONFIG,
  P4_CRUMB_CAN_INSTALL,
  P4_CRUMB_CAN_RETRY,
  P4_CRUMB_TASKS,
  P4_CRUMB_WEB_TASK,
  P4_CRUMB_BLE_TASK,
  P4_CRUMB_READY,
  P4_CRUMB_RUN,
  P4_CRUMB_WEB_REQUEST,
  P4_CRUMB_BLE_LINK,
  P4_CRUMB_TSL,
  P4_CRUMB_S3XY,
  P4_CRUMB_OTA,
  P4_CRUMB_CAN_RECOVERY,
};

struct P4RunCrumb {
  uint32_t magic;
  uint32_t seq;        // 写入时的启动计数
  uint32_t stage;
  uint32_t stageMs;    // 进入该阶段时的 uptime
  uint32_t uptimeSec;  // 最后一次心跳的 uptime
  uint32_t heapFree;
  uint32_t heapMin;
  uint32_t rxA;
  uint32_t rxB;
  uint32_t rxC;
  uint32_t rejected;
  uint32_t busOff;
};

static constexpr uint32_t P4_CRUMB_MAGIC = 0x50344352UL;  // 'P4CR'
static constexpr uint32_t P4_RTC_MAGIC = 0x50344341UL;    // 'P4CA'
static constexpr uint32_t P4_CRUMB_NVS_INTERVAL_SEC = 60;

// RTC 保留区（两种变量都放在 RTC slow memory，掉电即失效——这正好用来判断）。
RTC_NOINIT_ATTR P4RunCrumb p4CrumbRtc;
RTC_NOINIT_ATTR uint32_t p4RtcMagic;
RTC_NOINIT_ATTR uint32_t p4RtcBootSeq;

static P4RunCrumb p4CrumbPrev = {};       // 上一次运行留下的现场
static bool p4CrumbPrevValid = false;
static char p4CrumbPrevSource[8] = "NONE";  // RTC / NVS / NONE
static bool p4RtcRetentionValid = false;  // 复位历史（bootCount/环形）是否可信
static char p4RtcRetentionWhy[24] = "COLD";
static portMUX_TYPE p4CrumbMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t p4CrumbStageNow = P4_CRUMB_SETUP_ENTRY;
static bool p4CrumbOtaActive = false;
static bool p4CrumbOtaIsActive() {
  return __atomic_load_n(&p4CrumbOtaActive, __ATOMIC_ACQUIRE);
}
static uint32_t p4CrumbStageMs = 0;
static uint32_t p4CrumbLastNvsSec = 0;
static uint32_t p4CrumbLastNvsStage = 0xFFFFFFFFUL;
static uint32_t p4CrumbNvsWrites = 0;
static bool p4CrumbBootCounted = false;
// 面包屑写闸门。**RTC 和 NVS 都要挡**：setup 前半段（NVS_INIT 之前）就已经在
// 调 p4CrumbStage() 了，而那时内存里还躺着「上一次运行」的现场——
// 一旦先写，就把要读的东西覆盖成本次启动（RTC 版实测过：seq 直接等于本次
// bootCount，导致 lastRun 永远退回 NVS，且丢掉最精确的热重启现场）。
// 闸门保证：先把旧现场读进内存，读完之后才允许写。
static bool p4CrumbArmed = false;

static const char *p4CrumbStageName(uint32_t stage) {
  switch (stage) {
    case P4_CRUMB_SETUP_ENTRY: return "SETUP_ENTRY";
    case P4_CRUMB_NET_PREPARE: return "NET_PREPARE";
    case P4_CRUMB_NVS_INIT: return "NVS_INIT";
    case P4_CRUMB_PROFILE: return "PROFILE_LOAD";
    case P4_CRUMB_CONFIG: return "CONFIG_LOAD";
    case P4_CRUMB_CAN_INSTALL: return "CAN_INSTALL";
    case P4_CRUMB_CAN_RETRY: return "CAN_RETRY";
    case P4_CRUMB_TASKS: return "TASK_CREATE";
    case P4_CRUMB_WEB_TASK: return "WEB_TASK_START";
    case P4_CRUMB_BLE_TASK: return "BLE_TASK_START";
    case P4_CRUMB_READY: return "BOOT_READY";
    case P4_CRUMB_RUN: return "RUN_LOOP";
    case P4_CRUMB_WEB_REQUEST: return "WEB_REQUEST";
    case P4_CRUMB_BLE_LINK: return "BLE_LINK";
    case P4_CRUMB_TSL: return "TSL_LINK";
    case P4_CRUMB_S3XY: return "S3XY_MAPPER";
    case P4_CRUMB_OTA: return "OTA_UPDATE";
    case P4_CRUMB_CAN_RECOVERY: return "CAN_RECOVERY";
    default: return "NONE";
  }
}

// 填充一次现场快照（调用方负责选目标：RTC 或本地镜像）。
static void p4CrumbFill(P4RunCrumb &c, uint32_t seq, uint32_t stage,
                        uint32_t stageMs, uint32_t uptimeSec) {
  c.magic = P4_CRUMB_MAGIC;
  c.seq = seq;
  c.stage = stage;
  c.stageMs = stageMs;
  c.uptimeSec = uptimeSec;
  c.heapFree = (uint32_t)ESP.getFreeHeap();
  c.heapMin = (uint32_t)ESP.getMinFreeHeap();
  c.rxA = __atomic_load_n(&p4CanRxCount[0], __ATOMIC_RELAXED);
  c.rxB = __atomic_load_n(&p4CanRxCount[1], __ATOMIC_RELAXED);
  c.rxC = __atomic_load_n(&p4CanRxCount[2], __ATOMIC_RELAXED);
  uint32_t rej = 0, bo = 0;
  for (uint8_t b = 0; b < P4_CAN_COUNT; ++b) {
    rej += p4CanTxRejected[b];
    bo += p4CanBusOffCount[b];
  }
  c.rejected = rej;
  c.busOff = bo;
}

// 写 NVS（低频）。命名空间独立，避免和配置页的写入互相干扰。
// 闸门未开（还没读过上一次运行的记录）时直接放弃，绝不能覆盖。
static bool p4CrumbNvsStore(const P4RunCrumb &c) {
  if (!p4CrumbArmed) return false;
  Preferences p;
  if (!p.begin("last-run", false)) return false;
  const size_t n = p.putBytes("crumb", &c, sizeof(c));
  p.end();
  if (n == sizeof(c)) {
    ++p4CrumbNvsWrites;
    return true;
  }
  return false;
}

static bool p4CrumbNvsLoad(P4RunCrumb &out) {
  Preferences p;
  if (!p.begin("last-run", true)) return false;
  const size_t n = p.getBytesLength("crumb");
  bool ok = false;
  if (n == sizeof(out)) ok = (p.getBytes("crumb", &out, sizeof(out)) == sizeof(out));
  p.end();
  return ok && out.magic == P4_CRUMB_MAGIC;
}

// setup 早期：判断 RTC 保留区是否跨过了这次复位。
// rtcBootCount 现在是 RTC_NOINIT（掉电清零、软复位/PANIC 累加），
// 保存的 p4RtcBootSeq 应当正好比它小 1；否则说明 RTC 被整体清空过，
// 此时「启动计数 = 1」「前次运行 = 0 秒」这类读数不可信。
static void p4CrumbRtcCheck(uint32_t bootCount) {
  const bool magicOk = (p4RtcMagic == P4_RTC_MAGIC);
  const bool seqOk = magicOk && p4RtcBootSeq != 0 && (p4RtcBootSeq + 1u == bootCount);
  p4RtcRetentionValid = magicOk && seqOk;
  if (p4RtcRetentionValid) {
    strncpy(p4RtcRetentionWhy, "HOT", sizeof(p4RtcRetentionWhy) - 1);
  } else if (!magicOk) {
    strncpy(p4RtcRetentionWhy, "COLD", sizeof(p4RtcRetentionWhy) - 1);
  } else if (p4RtcBootSeq == 0) {
    strncpy(p4RtcRetentionWhy, "SEQ_LOST", sizeof(p4RtcRetentionWhy) - 1);
  } else {
    strncpy(p4RtcRetentionWhy, "SEQ_MISMATCH", sizeof(p4RtcRetentionWhy) - 1);
  }
  p4RtcRetentionWhy[sizeof(p4RtcRetentionWhy) - 1] = '\0';
  p4RtcMagic = P4_RTC_MAGIC;
  p4RtcBootSeq = bootCount;
  p4CrumbBootCounted = true;
}

// 取出「上一次运行」的现场：RTC 优先（热重启最准），否则退回 NVS（掉电场景）。
// 注意：本函数返回后必须把闸门打开，否则本次运行永远不落 NVS。
static void p4CrumbLoadPrev(uint32_t bootCount) {
  (void)bootCount;
  p4CrumbPrevValid = false;
  strncpy(p4CrumbPrevSource, "NONE", sizeof(p4CrumbPrevSource) - 1);
  // 接受条件放宽到「比本次启动序号更早」而不是严格的 seq+1：
  // RTC_NOINIT 只被最近一次运行写过，所以正常就是 seq = bootCount-1；
  // 但若上一次运行在很早期就挂了、还没来得及写 crumb，seq 会更旧——
  // 那条记录仍然有效（就是再上一次运行的现场），不该被丢掉。
  if (p4CrumbRtc.magic == P4_CRUMB_MAGIC && p4CrumbRtc.seq != 0 &&
      p4CrumbRtc.seq < bootCount) {
    p4CrumbPrev = p4CrumbRtc;
    p4CrumbPrevValid = true;
    strncpy(p4CrumbPrevSource, "RTC", sizeof(p4CrumbPrevSource) - 1);
    p4CrumbPrevSource[sizeof(p4CrumbPrevSource) - 1] = '\0';
    p4CrumbArmed = true;
    return;
  }
  P4RunCrumb nvs = {};
  // 闸门从 setup 一开始就是关的，所以这里读到的必然是「上一次运行」的记录。
  // （掉电后 bootCount 会从 1 重来，用 seq 比较反而会误杀，故只靠闸门。）
  if (p4CrumbNvsLoad(nvs)) {
    p4CrumbPrev = nvs;
    p4CrumbPrevValid = true;
    strncpy(p4CrumbPrevSource, "NVS", sizeof(p4CrumbPrevSource) - 1);
  }
  p4CrumbPrevSource[sizeof(p4CrumbPrevSource) - 1] = '\0';
  p4CrumbArmed = true;
}

static bool p4CrumbPublish(uint32_t stage, bool updateStage, bool rtcOnly, P4RunCrumb &record) {
  const uint32_t now = millis();
  p4CrumbFill(record, p4RtcBootSeq, 0, 0, now / 1000u);
  portENTER_CRITICAL(&p4CrumbMux);
  if ((p4CrumbOtaIsActive() && stage != P4_CRUMB_OTA) ||
      (!rtcOnly && updateStage && stage == p4CrumbStageNow)) {
    portEXIT_CRITICAL(&p4CrumbMux);
    return false;
  }
  if (updateStage) {
    p4CrumbStageNow = stage;
    p4CrumbStageMs = now;
  }
  const bool armed = p4CrumbBootCounted && p4CrumbArmed;
  if (armed) {
    record.stage = p4CrumbStageNow;
    record.stageMs = p4CrumbStageMs;
    p4CrumbRtc = record;
  }
  portEXIT_CRITICAL(&p4CrumbMux);
  return armed;
}

static void p4CrumbStage(uint32_t stage) {
  P4RunCrumb record{};
  if (p4CrumbPublish(stage, true, false, record) && p4CrumbNvsStore(record)) {
    p4CrumbLastNvsSec = record.uptimeSec;
    p4CrumbLastNvsStage = record.stage;
  }
}

static void p4CrumbStageRtc(uint32_t stage) {
  P4RunCrumb record{};
  (void)p4CrumbPublish(stage, true, true, record);
}

static void p4CrumbOtaBegin() {
  portENTER_CRITICAL(&p4CrumbMux);
  __atomic_store_n(&p4CrumbOtaActive, true, __ATOMIC_RELEASE);
  portEXIT_CRITICAL(&p4CrumbMux);
  p4CrumbStageRtc(P4_CRUMB_OTA);
}

static void p4CrumbOtaEnd() {
  __atomic_store_n(&p4CrumbOtaActive, false, __ATOMIC_RELEASE);
  p4CrumbStageRtc(P4_CRUMB_RUN);
}

static void p4CrumbTick() {
  if (!p4CrumbBootCounted || p4CrumbOtaIsActive()) return;
  P4RunCrumb record{};
  if (!p4CrumbPublish(P4_CRUMB_RUN, false, false, record)) return;
  if (record.stage != p4CrumbLastNvsStage ||
      record.uptimeSec - p4CrumbLastNvsSec >= P4_CRUMB_NVS_INTERVAL_SEC) {
    if (p4CrumbNvsStore(record)) {
      p4CrumbLastNvsSec = record.uptimeSec;
      p4CrumbLastNvsStage = record.stage;
    }
  }
}

static void p4CrumbWriteJson(JsonWriterArduino &jw, const char *key) {
  jw.beginObject(key);
  jw.boolean("valid", p4CrumbPrevValid);
  jw.string("source", p4CrumbPrevSource);
  jw.u32("stage", p4CrumbPrev.stage);
  jw.string("stageName", p4CrumbStageName(p4CrumbPrev.stage));
  jw.u32("stageMs", p4CrumbPrev.stageMs);
  jw.u32("uptimeSec", p4CrumbPrev.uptimeSec);
  jw.u32("heapFree", p4CrumbPrev.heapFree);
  jw.u32("heapMin", p4CrumbPrev.heapMin);
  jw.u32("rxA", p4CrumbPrev.rxA);
  jw.u32("rxB", p4CrumbPrev.rxB);
  jw.u32("rxC", p4CrumbPrev.rxC);
  jw.u32("rejected", p4CrumbPrev.rejected);
  jw.u32("busOff", p4CrumbPrev.busOff);
  jw.u32("nvsWrites", p4CrumbNvsWrites);
  jw.u32("bootSeq", p4CrumbPrev.seq);
  jw.endObject();
}

static void p4CrumbWriteRtcJson(JsonWriterArduino &jw) {
  jw.boolean("rtcRetentionValid", p4RtcRetentionValid);
  jw.string("rtcRetentionWhy", p4RtcRetentionWhy);
  jw.u32("rtcSeqSeen", p4RtcBootSeq);
  // 原始 RTC 面包屑：诊断「为什么没走 RTC 分支」时不用再猜。
  jw.u32("rtcCrumbMagic", p4CrumbRtc.magic);
  jw.u32("rtcCrumbSeq", p4CrumbRtc.seq);
  jw.u32("rtcCrumbStage", p4CrumbRtc.stage);
  jw.u32("rtcCrumbUptime", p4CrumbRtc.uptimeSec);
}
