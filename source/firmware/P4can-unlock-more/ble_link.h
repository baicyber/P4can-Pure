#pragma once
// F50 ←BLE→ P4 控制 / OTA 通道（peripheral 角色）
//
// 为什么要有这个文件：P4 原来的 BLE 只做 central（连 S3XY 按钮、TSL 模块），
// 没有任何对外暴露的 GATT 服务，所以 F50 网关根本无处可连。这里补一个
// peripheral 服务，用 4 个特征承载「命令 / 应答 / 固件分块 / 设备信息」。
//
// 与 S3XY/TSL 共用同一套 NimBLE host（见 ble_host.h 的引用计数），
// 因此打开这个通道不会把 S3XY 挤掉，关掉 S3XY 也不会把它带走。
//
// 服务设计刻意保持"窄"：只做状态读取、几个高频开关、以及 OTA。
// 全部配置项仍走 WiFi 的 dashboard，避免两条通路的语义漂移。
//
// 帧格式见 ble_link_pure.h 顶部注释。

#include <BLEDevice.h>
#include <BLEServer.h>
#include <Update.h>
#include <Preferences.h>

#include "ble_host.h"
#include "ble_link_pure.h"

// ═══════════════════════════════════════════════════════════════
// GATT 定义
// ═══════════════════════════════════════════════════════════════
// 5043414e = "PCAN"（ASCII），避免与车厂/模块 UUID 撞车。
static const char *BLELINK_SVC_UUID  = "5043414e-0001-4e00-8000-00805f9b34fb";
static const char *BLELINK_CMD_UUID  = "5043414e-0002-4e00-8000-00805f9b34fb";  // write / write-nr
static const char *BLELINK_RSP_UUID  = "5043414e-0003-4e00-8000-00805f9b34fb";  // notify
static const char *BLELINK_OTA_UUID  = "5043414e-0004-4e00-8000-00805f9b34fb";  // write-nr
static const char *BLELINK_INFO_UUID = "5043414e-0005-4e00-8000-00805f9b34fb";  // read

static constexpr uint8_t  BLELINK_PROTO        = 1;
static constexpr uint16_t BLELINK_MTU_WANT     = 517;
static constexpr uint16_t BLELINK_CMD_MAX      = 191;
static constexpr uint16_t BLELINK_RSP_MAX      = 200;
static constexpr uint32_t BLELINK_RETRY_MS     = 2000;
static constexpr uint32_t BLELINK_RING_BYTES   = 16384;
static constexpr uint32_t BLELINK_PROGRESS_BYTES = 4096;   // 同时兼作主机侧流控窗口
static constexpr uint32_t BLELINK_OTA_EXPECT_GAP_MS = 60;  // 续传提示的最小间隔
static constexpr uint32_t BLELINK_OTA_PROGRESS_GAP_MS = 20; // 进度通知的最小间隔
static constexpr uint32_t BLELINK_HEALTH_MS = 2000;         // 广播/主机健康检查周期
// 假活链路超时：手机 App 退到后台 / 系统把 GATT 缓存在手里时，链路在控制器里
// 还挂着但我们再也收不到任何写；这种链路必须先踢掉，否则 F50 / 手机换一个客户端
// 来连，BlueZ 侧只会回 "ATT error 0x0e (Unlikely Error)"，谁也连不上。
static constexpr uint32_t BLELINK_IDLE_DISCONNECT_MS = 20000;
// 连上之后多久既没订阅也没写入就当成半开链路（连接建立了但 GATT 事务没起来）。
static constexpr uint32_t BLELINK_WARMUP_MS = 10000;
// 被踢掉的客户端在这段时间内再连就直接拒绝，避免两个客户端来回互踢。
static constexpr uint32_t BLELINK_KICK_COOLDOWN_MS = 20000;
// 老链路静默这么久才允许被新连接直接接管：正在用的链路不抢。
static constexpr uint32_t BLELINK_TAKEOVER_IDLE_MS = 6000;
// 新连接先作为候补留在 NimBLE 槽位里；老链路静默超过这个时间就自动扶正
// 候补（并踢掉老链路）。手机 App 退后台 / 离开后残留的“假活”链路会在
// 2 秒内让位给 F50，而不是把 F50 的连接直接拒掉（BlueZ 会报 ATT 0x0e）。
static constexpr uint32_t BLELINK_PROMOTE_IDLE_MS = 2000;

// ═══════════════════════════════════════════════════════════════
// 配置：独立命名空间 p4link，不碰 features 位域
//   bit0 = 通道开关（默认开；关掉后不初始化 BLE 主机，省电/排查用）
// ═══════════════════════════════════════════════════════════════
static constexpr const char *BLELINK_NVS_NS = "p4link";
// 旧版保存的关闭状态不继承到这个发行版，升级后默认开始广播。
// 后续显式保存的设置仍会跨重启保留。
static constexpr const char *BLELINK_NVS_CFG = "cfg_v2";
static bool bleLinkEnabled = true;

static void bleLinkSettingsLoad() {
  Preferences p;
  uint32_t cfg = 1u;
  if (p.begin(BLELINK_NVS_NS, true)) {
    cfg = p.getUInt(BLELINK_NVS_CFG, 1u);
    p.end();
  }
  bleLinkEnabled = (cfg & 1u) != 0u;
}

static bool bleLinkSettingsSave(bool on) {
  Preferences p;
  if (!p.begin(BLELINK_NVS_NS, false)) return false;
  const uint32_t cfg = on ? 1u : 0u;
  const bool ok = p.putUInt(BLELINK_NVS_CFG, cfg) == sizeof(uint32_t) && p.getUInt(BLELINK_NVS_CFG, 1u) == cfg;
  p.end();
  if (ok) bleLinkEnabled = on;
  return ok;
}

// ═══════════════════════════════════════════════════════════════
// 运行状态
// ═══════════════════════════════════════════════════════════════
static BLEServer *bleLinkServer = nullptr;
static BLEService *bleLinkSvc = nullptr;
static BLECharacteristic *bleLinkCmdChr = nullptr;
static BLECharacteristic *bleLinkRspChr = nullptr;
static BLECharacteristic *bleLinkOtaChr = nullptr;
static BLECharacteristic *bleLinkInfoChr = nullptr;

static volatile bool bleLinkStarted = false;
static volatile bool bleLinkConnected = false;
// 连接代次：每次新连接 +1。API 事务绑定开始时的代次，旧链路的迟到响应
// 不会写进新链路（避免 App 重连/接管时收到上一会话的残留帧）。
static volatile uint32_t bleLinkEpoch = 0;
static volatile bool bleLinkRspSubscribed = false;
static volatile uint16_t bleLinkMtu = 23;
static uint32_t bleLinkStartMs = 0;
static uint32_t bleLinkLastAttemptMs = 0;
static uint32_t bleLinkConnects = 0;
static uint32_t bleLinkDisconnects = 0;
static uint32_t bleLinkAdvRestarts = 0;
static uint32_t bleLinkTakeovers = 0;     // 新连接接管旧链路的次数
static uint32_t bleLinkKicks = 0;         // 主动踢掉链路的次数
static uint32_t bleLinkZombieKicks = 0;   // 其中因为「半开 / 假活」踢的
static uint32_t bleLinkHealthMs = 0;
static uint32_t bleLinkLastActiveMs = 0;
static uint32_t bleLinkConnectMs = 0;
// 待踢的链路：在 NimBLE 回调里直接 disconnect 会和 onDisconnect 重入打架，
// 统一记下句柄交给 bleLinkTask 去执行。用一个小队列，接管踢旧链路和
// 冷静期拒绝新连接可能同时发生，单槽会互相覆盖。
struct BleLinkKickReq {
  uint16_t handle;
  uint32_t coolMs;   // 0 = 不写入/延长冷静期
};
static BleLinkKickReq bleLinkKickQ[4] = {};
static volatile uint8_t bleLinkKickCount = 0;
static portMUX_TYPE bleLinkKickMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t bleLinkKickAddr[6] = {0, 0, 0, 0, 0, 0};
static uint32_t bleLinkKickUntilMs = 0;
static uint16_t bleLinkConnId = 0xFFFF;
// 主链路正忙（或 OTA 中）时，新连上的客户端先留在这个候补槽里，不再像以前
// 那样当场踢掉：NimBLE 允许 3 条连接，主链路一空闲/断开就把候补扶正。
static uint16_t bleLinkAuxHandle = 0xFFFF;
static ble_addr_t bleLinkAuxAddr = {};
static bool bleLinkAuxValid = false;
static uint32_t bleLinkAuxLastActiveMs = 0;
static uint32_t bleLinkAuxPromotions = 0;
// 每个连接各自的 RSP 订阅状态（characteristic 在 NimBLE 里按连接维护 CCCD）。
struct BleLinkSubEntry {
  uint16_t handle;
  uint8_t sub;
};
static BleLinkSubEntry bleLinkSubs[4] = {{0xFFFF, 0}, {0xFFFF, 0}, {0xFFFF, 0}, {0xFFFF, 0}};

static uint8_t bleLinkSubValueFor(uint16_t h) {
  for (unsigned i = 0; i < 4; ++i)
    if (bleLinkSubs[i].handle == h) return bleLinkSubs[i].sub;
  return 0;
}
static void bleLinkSubSet(uint16_t h, uint8_t sub) {
  if (h == 0xFFFF) return;
  for (unsigned i = 0; i < 4; ++i) {
    if (bleLinkSubs[i].handle == h) { bleLinkSubs[i].sub = sub; return; }
    if (bleLinkSubs[i].handle == 0xFFFF) { bleLinkSubs[i].handle = h; bleLinkSubs[i].sub = sub; return; }
  }
  // 表满：覆盖最旧的一格（只用于恢复订阅状态，丢一格不影响连接）
  bleLinkSubs[0].handle = h;
  bleLinkSubs[0].sub = sub;
}
static void bleLinkSubClear(uint16_t h) {
  if (h == 0xFFFF) return;
  for (unsigned i = 0; i < 4; ++i)
    if (bleLinkSubs[i].handle == h) { bleLinkSubs[i].handle = 0xFFFF; bleLinkSubs[i].sub = 0; return; }
}
static void bleLinkQueueKick(uint16_t h, uint32_t coolMs) {
  if (h == 0xFFFF) return;
  portENTER_CRITICAL(&bleLinkKickMux);
  if (bleLinkKickCount >= 4) {
    for (uint8_t i = 1; i < bleLinkKickCount; ++i) bleLinkKickQ[i - 1] = bleLinkKickQ[i];
    --bleLinkKickCount;
  }
  bleLinkKickQ[bleLinkKickCount].handle = h;
  bleLinkKickQ[bleLinkKickCount].coolMs = coolMs;
  ++bleLinkKickCount;
  portEXIT_CRITICAL(&bleLinkKickMux);
}
static void bleLinkClearKicks() {
  portENTER_CRITICAL(&bleLinkKickMux);
  bleLinkKickCount = 0;
  portEXIT_CRITICAL(&bleLinkKickMux);
}
// 只有自己 acquire 成功过，才允许 release —— 否则会和正在 acquire 的
// S3XY/TSL 那一路抢引用计数，把人家刚建起来的主机拆掉。
static bool bleLinkHostHeld = false;
// 连接对端地址：空口 handle 会被回收复用（S3XY 按钮的中心连接也用同一张表），
// 空闲踢线前必须确认这个 handle 还是我们那条链路。
static bool bleLinkPeerValid = false;
static ble_addr_t bleLinkPeerAddr = {};
static uint32_t bleLinkCmdCount = 0;
static uint32_t bleLinkErrCount = 0;

// 命令队列：GATT 回调只做拷贝，NVS / flash 操作全部交给 bleLinkTask。
struct BleLinkCmdMsg {
  uint8_t len;
  char text[BLELINK_CMD_MAX + 1];
};
static QueueHandle_t bleLinkCmdQ = nullptr;

// OTA：环形缓冲 + 绝对偏移。BLE 侧只写内存，flash 由任务顺序消费，
// 避免在 NimBLE host 任务里做 4 KB 擦除导致断链。
static volatile bool bleOtaActive = false;
static volatile bool bleOtaRebootPending = false;
static bool bleOtaDisconnectPending = false;
static uint32_t bleOtaTotal = 0;
static uint32_t bleOtaWritten = 0;
static uint32_t bleOtaCrcExpected = 0;
static uint32_t bleOtaCrcRun = 0;
static uint32_t bleOtaLastProgress = 0;
static uint32_t bleOtaProgressMs = 0;
static uint32_t bleOtaAccepted = 0;      // 已收进环的字节数（单调，等于 expect 值）
static uint32_t bleOtaExpectSent = 0;
static uint32_t bleOtaExpectMs = 0;
static uint32_t bleOtaResumes = 0;
static uint32_t bleOtaAborts = 0;
static uint32_t bleOtaRebootAtMs = 0;
static uint8_t bleOtaRing[BLELINK_RING_BYTES];
static volatile uint32_t bleOtaHead = 0;   // 累计写入字节（单调递增）
static volatile uint32_t bleOtaTail = 0;   // 累计消费字节（单调递增）
static volatile uint32_t bleOtaBase = 0;   // 环内第一个未消费字节对应的文件偏移

// 两个任务都会发 notify（进度在 bleLinkTask，续传提示在 NimBLE host 任务），
// setValue+notify 不是原子操作，必须串行，否则会发出对方刚写进去的内容。
// 用带超时的互斥量：拿不到就丢这一条，绝不把 BLE 任务堵住。
static SemaphoreHandle_t bleLinkTxMutex = nullptr;
static uint32_t bleLinkTxDrops = 0;

static bool bleLinkTxLock(uint32_t ms = 150) {
  if (!bleLinkTxMutex) return true;
  return xSemaphoreTake(bleLinkTxMutex, pdMS_TO_TICKS(ms)) == pdTRUE;
}
static void bleLinkTxUnlock() {
  if (bleLinkTxMutex) xSemaphoreGive(bleLinkTxMutex);
}

// 单帧 notify 上限。MTU 517 时 ATT payload 是 514，但 NimBLE 的发送缓冲按 512 B
// 的 mbuf 分配，514 的 notify 会被整帧丢掉（BLE 层不报错）—— 表现是「小接口秒回、
// 响应超过 512 B 的接口永远收不完」（如 /api/profile/status 卡 25 秒）。
// 所以按 480 截断，和 OTA 单包上限保持一致。
static constexpr uint16_t BLELINK_TX_MAX = 480;

static uint32_t bleLinkMtuPayload() {
  const uint16_t mtu = bleLinkMtu;
  uint32_t payload = mtu > 4 ? (uint32_t)(mtu - 3) : 20u;
  if (payload > BLELINK_TX_MAX) payload = BLELINK_TX_MAX;
  return payload;
}

// ═══════════════════════════════════════════════════════════════
// 应答
// ═══════════════════════════════════════════════════════════════
static void bleLinkReply(const char *text) {
  if (!text || !bleLinkRspChr || !bleLinkConnected || !bleLinkRspSubscribed) return;
  if (!bleLinkTxLock()) { ++bleLinkTxDrops; return; }
  const size_t n = strlen(text);
  const size_t limit = bleLinkMtuPayload();
  bleLinkRspChr->setValue((const uint8_t *)text, n > limit ? limit : n);
  bleLinkRspChr->notify();
  bleLinkTxUnlock();
}

// 裸字节版：给 API 隧道分帧用（可能含 0x00，不能走 strlen）
static bool bleLinkReplyRaw(const uint8_t *data, size_t len) {
  if (!data || !len || !bleLinkRspChr || !bleLinkConnected || !bleLinkRspSubscribed) return false;
  if (!bleLinkTxLock()) { ++bleLinkTxDrops; return false; }
  const size_t limit = bleLinkMtuPayload();
  if (len > limit) len = limit;
  bleLinkRspChr->setValue(data, len);
  bleLinkRspChr->notify();
  bleLinkTxUnlock();
  return true;
}

static void bleLinkReplyErr(const char *code, const char *detail = nullptr) {
  char buf[BLELINK_RSP_MAX];
  if (detail && detail[0])
    snprintf(buf, sizeof(buf), "err %s %s", code, detail);
  else
    snprintf(buf, sizeof(buf), "err %s", code);
  ++bleLinkErrCount;
  bleLinkReply(buf);
}

// ── HTTP over BLE：全功能通路（见 ble_link_api.h 顶部说明）────────
// 位置有讲究：这里已经定义了 reply / err / mtu / OTA 状态，模块可以直接用。
#include "ble_link_api.h"

// ═══════════════════════════════════════════════════════════════
// 状态行：字段刻意短，保证一帧 notify 装得下（MTU 23 也能完整读出）
// ═══════════════════════════════════════════════════════════════
static void bleLinkSendStatus() {
  portENTER_CRITICAL(&ffLightMux);
  const bool perm = ffLightAp, hs = ffLightStrobe, fog = ffLightRearFog;
  const bool amb = ffLightAmbEnabled;
  const uint8_t ambPreset = ffLightAmbPreset;
  portEXIT_CRITICAL(&ffLightMux);
  bool ash = false;
  portENTER_CRITICAL(&gearShiftMux);
  ash = gearShiftConfig.enabled;
  portEXIT_CRITICAL(&gearShiftMux);

  char buf[BLELINK_RSP_MAX];
  snprintf(buf, sizeof(buf),
           "st fw=%s up=%lus heap=%lu can=%u perm=%u hs=%u fog=%u amb=%u ambp=%u ash=%u ota=%u ws=%lu wsp=%lu",
           FW_VERSION, (unsigned long)(millis() / 1000UL),
           (unsigned long)ESP.getFreeHeap(), p4CanAllRunning() ? 1u : 0u,
           perm ? 1u : 0u, hs ? 1u : 0u, fog ? 1u : 0u,
           amb ? 1u : 0u, (unsigned)ambPreset, ash ? 1u : 0u,
           bleOtaActive ? 1u : 0u,
           (unsigned long)p4WebStallCount, (unsigned long)p4WebStallPeakMs);
  bleLinkReply(buf);
}

// ═══════════════════════════════════════════════════════════════
// OTA
// ═══════════════════════════════════════════════════════════════
static void bleOtaReset() {
  bleOtaActive = false;
  bleOtaTotal = 0;
  bleOtaWritten = 0;
  bleOtaCrcExpected = 0;
  bleOtaCrcRun = 0;
  bleOtaLastProgress = 0;
  bleOtaProgressMs = 0;
  bleOtaAccepted = 0;
  bleOtaExpectSent = 0;
  bleOtaExpectMs = 0;
  bleOtaHead = 0;
  bleOtaTail = 0;
  bleOtaBase = 0;
}

// 续传提示要节流：爆闪式地每丢一块就回一条 err，会把 notify 通道堵死
// （主机读得比我们发得慢），最后连进度通知都发不出去 —— 实测卡在 67%。
// 同一条 expect 60 ms 内只回一次，主机靠重发+这条提示自然收敛。
static void bleLinkOtaExpect() {
  const uint32_t want = bleOtaAccepted;
  const uint32_t now = millis();
  if (want == bleOtaExpectSent && (uint32_t)(now - bleOtaExpectMs) < BLELINK_OTA_EXPECT_GAP_MS) return;
  bleOtaExpectSent = want;
  bleOtaExpectMs = now;
  char buf[40];
  snprintf(buf, sizeof(buf), "expect=%lu", (unsigned long)want);
  ++bleOtaResumes;
  bleLinkReplyErr("ota", buf);
}

static void bleOtaScheduleRestart() {
  // OTA has already entered maintenance. Restart returns CAN to its normal boot path.
  bleOtaRebootAtMs = millis() + 1200;
  bleOtaRebootPending = true;
}

static bool bleOtaBegin(uint32_t total, uint32_t crc) {
  if (bleOtaActive) {
    bleLinkReplyErr("ota", "already-active");
    return false;
  }
  if (total == 0) {
    bleLinkReplyErr("ota", "bad-size");
    return false;
  }
  if (!otaTryClaim(OTA_OWNER_BLE)) {
    bleLinkReplyErr("ota", "update-busy");
    return false;
  }
  // Both transports use the same maintenance and crash-record lifecycle.
  p4CrumbOtaBegin();
  if (!prepareCanForMaintenance()) {
    bleLinkReplyErr("ota", "can-busy");
    otaCancelMaintenance();
    return false;
  }
  // 板型强校验已撤销：BLE OTA 也不再因为缺少 P4-OTA-TARGET 标记而拒收。
  if (!Update.begin(total)) {
    bleLinkReplyErr("ota", "begin-failed");
    otaCancelMaintenance();
    return false;
  }
  bleOtaReset();
  bleOtaTotal = total;
  bleOtaCrcExpected = crc;
  bleOtaActive = true;
  char buf[96];
  snprintf(buf, sizeof(buf), "ok ota begin size=%lu mtu=%u",
           (unsigned long)total, (unsigned)bleLinkMtu);
  bleLinkReply(buf);
  return true;
}

static void bleOtaFinalize() {
  const bool crcOk = bleOtaCrcRun == bleOtaCrcExpected;
  if (crcOk && Update.end(false)) {
    char buf[96];
    snprintf(buf, sizeof(buf), "ok ota done bytes=%lu crc=%08lX",
             (unsigned long)bleOtaWritten, (unsigned long)bleOtaCrcRun);
    bleLinkReply(buf);
    bleOtaActive = false;
    bleOtaScheduleRestart();
  } else {
    Update.abort();
    ++bleOtaAborts;
    char buf[96];
    snprintf(buf, sizeof(buf), "err ota %s expect=%08lX got=%08lX",
             crcOk ? "end-failed" : "crc",
             (unsigned long)bleOtaCrcExpected, (unsigned long)bleOtaCrcRun);
    ++bleLinkErrCount;
    bleLinkReply(buf);
    bleOtaReset();
    otaCancelMaintenance();
  }
}

// 消费者：把环内数据顺序写进 flash。一次最多 1 KB，避免长时间占住任务。
static void bleLinkOtaDrain() {
  while (bleOtaActive) {
    const uint32_t head = bleOtaHead;
    const uint32_t tail = bleOtaTail;
    if (head == tail) break;
    uint32_t pos = tail % BLELINK_RING_BYTES;
    uint32_t contig = BLELINK_RING_BYTES - pos;
    if (contig > head - tail) contig = head - tail;
    if (contig > 1024u) contig = 1024u;

    const size_t wrote = Update.write(&bleOtaRing[pos], contig);
    if (wrote != contig) {
      Update.abort();
      ++bleOtaAborts;
      bleLinkReplyErr("ota", "write-failed");
      bleOtaReset();
      otaCancelMaintenance();
      return;
    }
    bleOtaCrcRun = bleLinkCrc32Update(bleOtaCrcRun, &bleOtaRing[pos], contig);
    bleOtaTail = tail + contig;
    bleOtaBase += contig;
    bleOtaWritten += contig;

    // 进度通知：够 4 KB 且离上一条 ≥20 ms。主机把这个当流控信号，发太密会
    // 反过来把 notify 队列塞满，把 drain 自己的发送也堵住。
    if (bleOtaWritten - bleOtaLastProgress >= BLELINK_PROGRESS_BYTES &&
        (uint32_t)(millis() - bleOtaProgressMs) >= BLELINK_OTA_PROGRESS_GAP_MS) {
      bleOtaLastProgress = bleOtaWritten;
      bleOtaProgressMs = millis();
      char buf[64];
      snprintf(buf, sizeof(buf), "p ota %lu/%lu",
               (unsigned long)bleOtaWritten, (unsigned long)bleOtaTotal);
      bleLinkReply(buf);
    }
    if (bleOtaTotal && bleOtaWritten >= bleOtaTotal) {
      bleOtaFinalize();
      return;
    }
  }
}

// 生产者：GATT 回调里只做内存拷贝，遇到断号就告诉主机从哪续传。
static void bleLinkOtaWrite(const uint8_t *data, size_t len) {
  if (!bleOtaActive) return;   // 没 begin 就来的块直接丢，主机侧会收到 end 失败
  uint32_t offset = 0;
  const uint8_t *payload = nullptr;
  size_t payloadLen = 0;
  if (!bleLinkParseOtaChunk(data, len, &offset, &payload, &payloadLen)) {
    bleLinkReplyErr("ota", "bad-chunk");
    return;
  }
  // 期望偏移用单调的 bleOtaAccepted：以前拿 base + (head-tail) 现算，drain 在
  // 另一个任务里边擦边改这两个变量，读到半路就会算出偏 16/1024 的假 offset，
  // 主机据此「续传」到错误位置，来回抖动直到超时。
  if (offset != bleOtaAccepted || offset > bleOtaTotal || payloadLen > bleOtaTotal - offset) {
    // 断号（手机/网关丢包）：报告期望偏移，主机从那里续传，不整包重来。
    bleLinkOtaExpect();
    return;
  }
  if (bleOtaHead - bleOtaTail + payloadLen > BLELINK_RING_BYTES) {
    bleLinkOtaExpect();   // 环满：让主机等 drain 腾地方
    return;
  }
  uint32_t pos = bleOtaHead % BLELINK_RING_BYTES;
  const uint32_t first = BLELINK_RING_BYTES - pos;
  const uint32_t n1 = payloadLen < first ? (uint32_t)payloadLen : first;
  memcpy(&bleOtaRing[pos], payload, n1);
  if (payloadLen > n1) memcpy(&bleOtaRing[0], payload + n1, payloadLen - n1);
  bleOtaHead += payloadLen;
  bleOtaAccepted += payloadLen;
}

// ═══════════════════════════════════════════════════════════════
// 命令执行（在 bleLinkTask 里跑，不在 BLE host 任务里）
// ═══════════════════════════════════════════════════════════════
static bool bleLinkParseBool01(const BleLinkField &f, bool *out) {
  uint32_t v = 0;
  if (!bleLinkParseU32(f.val, f.valLen, &v) || v > 1u) return false;
  *out = v != 0u;
  return true;
}

static void bleLinkExecSet(const BleLinkField *fields, uint8_t count) {
  portENTER_CRITICAL(&ffLightMux);
  bool perm = ffLightAp;
  bool hs = ffLightStrobe;
  bool fog = ffLightRearFog;
  uint8_t mode = ffLightBrakeMode;
  bool amb = ffLightAmbEnabled;
  uint8_t ambPreset = ffLightAmbPreset;
  portEXIT_CRITICAL(&ffLightMux);
  bool touchedLight = false, touchedAmb = false, touchedAsh = false;
  bool ash = false;
  portENTER_CRITICAL(&gearShiftMux);
  ash = gearShiftConfig.enabled;
  portEXIT_CRITICAL(&gearShiftMux);

  for (uint8_t i = 0; i < count; ++i) {
    const BleLinkField &f = fields[i];
    bool value = false;
    if (bleLinkTokenEq(f.key, f.keyLen, "perm")) {
      if (!bleLinkParseBool01(f, &value)) { bleLinkReplyErr("bad-arg", "perm"); return; }
      perm = value; touchedLight = true;
    } else if (bleLinkTokenEq(f.key, f.keyLen, "hs")) {
      if (!bleLinkParseBool01(f, &value)) { bleLinkReplyErr("bad-arg", "hs"); return; }
      hs = value; touchedLight = true;
    } else if (bleLinkTokenEq(f.key, f.keyLen, "fog")) {
      if (!bleLinkParseBool01(f, &value)) { bleLinkReplyErr("bad-arg", "fog"); return; }
      fog = value; touchedLight = true;
    } else if (bleLinkTokenEq(f.key, f.keyLen, "amb")) {
      if (!bleLinkParseBool01(f, &value)) { bleLinkReplyErr("bad-arg", "amb"); return; }
      amb = value; touchedAmb = true;
    } else if (bleLinkTokenEq(f.key, f.keyLen, "ambp")) {
      uint32_t p = 0;
      if (!bleLinkParseU32(f.val, f.valLen, &p) || p < 1u || p > 7u) {
        bleLinkReplyErr("bad-arg", "ambp");
        return;
      }
      ambPreset = (uint8_t)p; touchedAmb = true;
    } else if (bleLinkTokenEq(f.key, f.keyLen, "ash")) {
      if (!bleLinkParseBool01(f, &value)) { bleLinkReplyErr("bad-arg", "ash"); return; }
      ash = value; touchedAsh = true;
    } else {
      bleLinkReplyErr("unknown-key");
      return;
    }
  }

  if (touchedLight) {
    if ((perm || hs) && activeTurnSignalVariant != TURN_SIGNAL_STALK) {
      bleLinkReplyErr("stalk-required");
      return;
    }
    portENTER_CRITICAL(&ffLightMux);
    ffLightAp = perm; ffLightStrobe = hs; ffLightRearFog = fog; ffLightBrakeMode = mode;
    portEXIT_CRITICAL(&ffLightMux);
    if (!ffLightSave()) {
      bleLinkReplyErr("save-failed", "lighting");
      return;
    }
  }

  if (touchedAmb && !ffLightAmbientSave(amb, ambPreset)) {
    bleLinkReplyErr("save-failed", "ambient");
    return;
  }

  if (touchedAsh) {
    gearshift::Config cfg;
    portENTER_CRITICAL(&gearShiftMux);
    cfg = gearShiftConfig;
    portEXIT_CRITICAL(&gearShiftMux);
    cfg.enabled = ash;
    if (!gearShiftConfigSave(cfg)) {
      bleLinkReplyErr("save-failed", "gearshift");
      return;
    }
  }

  portENTER_CRITICAL(&ffLightMux);
  const bool pNow = ffLightAp, hNow = ffLightStrobe, fNow = ffLightRearFog;
  const bool aNow = ffLightAmbEnabled;
  const uint8_t apNow = ffLightAmbPreset;
  portEXIT_CRITICAL(&ffLightMux);
  char buf[72];
  snprintf(buf, sizeof(buf), "ok set perm=%u hs=%u fog=%u amb=%u ambp=%u ash=%u",
           pNow ? 1u : 0u, hNow ? 1u : 0u, fNow ? 1u : 0u,
           aNow ? 1u : 0u, (unsigned)apNow, ash ? 1u : 0u);
  bleLinkReply(buf);
}

static void bleLinkExec(const char *line, uint8_t len) {
  const char *cmd = nullptr;
  uint8_t cmdLen = 0;
  BleLinkField fields[6];
  const uint8_t count = bleLinkSplit(line, len, &cmd, &cmdLen, fields, 6);
  if (!cmd || cmdLen == 0) {
    bleLinkReplyErr("empty");
    return;
  }
  ++bleLinkCmdCount;
  if(!p4BleAllowed()&&!bleLinkTokenEq(cmd,cmdLen,"ping")&&!bleLinkTokenEq(cmd,cmdLen,"who")&&
      !bleLinkTokenEq(cmd,cmdLen,"st")&&!bleLinkTokenEq(cmd,cmdLen,"api")&&
      !bleLinkTokenEq(cmd,cmdLen,"apib")&&!bleLinkTokenEq(cmd,cmdLen,"apie")&&!bleLinkTokenEq(cmd,cmdLen,"apic")){
    bleLinkReplyErr("auth-required");return;
  }

  if (bleLinkTokenEq(cmd, cmdLen, "ping")) {
    char buf[72];
    snprintf(buf, sizeof(buf), "ok ping fw=%s proto=%u up=%lus",
             FW_VERSION, (unsigned)BLELINK_PROTO, (unsigned long)(millis() / 1000UL));
    bleLinkReply(buf);
  } else if (bleLinkTokenEq(cmd, cmdLen, "who")) {
    char buf[128];
    snprintf(buf, sizeof(buf), "ok who api=1 mtu=%u fw=%s proto=%u name=P4-CAN chunk=%u ota=%u",
             (unsigned)bleLinkMtu, FW_VERSION, (unsigned)BLELINK_PROTO,
             (unsigned)BLELINK_TX_MAX, bleOtaActive ? 1u : 0u);
    ble_gap_conn_desc security{};
    const bool encrypted = ble_gap_conn_find(bleLinkConnId, &security) == 0 && security.sec_state.encrypted;
    const bool ready = bleLinkConnected && bleLinkRspSubscribed;
    const uint32_t dropsBefore = bleLinkTxDrops;
    bleLinkReply(buf);
    P4CAN_SERIAL_PRINTF("[BLE] who: encryption=%u subscription=%u notify-attempt=%u mtu=%u\n",
                        unsigned(encrypted), unsigned(ready),
                        unsigned(ready && bleLinkTxDrops == dropsBefore), unsigned(bleLinkMtu));
  } else if (bleLinkTokenEq(cmd, cmdLen, "st")) {
    bleLinkSendStatus();
  } else if (bleLinkTokenEq(cmd, cmdLen, "set")) {
    bleLinkExecSet(fields, count);
  } else if (bleLinkTokenEq(cmd, cmdLen, "ota")) {
    if (count < 1) { bleLinkReplyErr("bad-arg", "ota"); return; }
    const BleLinkField &sub = fields[0];
    if (bleLinkTokenEq(sub.key, sub.keyLen, "begin")) {
      uint32_t total = 0, crc = 0;
      if (count < 2 || !bleLinkParseU32(fields[1].val, fields[1].valLen, &total)) {
        bleLinkReplyErr("bad-arg", "size");
        return;
      }
      if (count >= 3 && !bleLinkParseHex32(fields[2].val, fields[2].valLen, &crc)) {
        bleLinkReplyErr("bad-arg", "crc");
        return;
      }
      bleOtaBegin(total, crc);
    } else if (bleLinkTokenEq(sub.key, sub.keyLen, "abort")) {
      if (bleOtaActive) {
        Update.abort();
        bleOtaReset();
        otaCancelMaintenance();
      }
      bleLinkReply("ok ota abort");
    } else if (bleLinkTokenEq(sub.key, sub.keyLen, "status")) {
      char buf[96];
      snprintf(buf, sizeof(buf), "ok ota status active=%u %lu/%lu crc=%08lX",
               bleOtaActive ? 1u : 0u, (unsigned long)bleOtaWritten,
               (unsigned long)bleOtaTotal, (unsigned long)bleOtaCrcRun);
      bleLinkReply(buf);
    } else {
      bleLinkReplyErr("unknown-arg", "ota");
    }
  } else if (bleLinkTokenEq(cmd, cmdLen, "reboot")) {
    bleLinkReply("ok reboot");
    bleOtaRebootPending = true;
    bleOtaRebootAtMs = millis() + 500;
  } else if (bleLinkTokenEq(cmd, cmdLen, "api")) {
    bleApiBegin(fields, count);
  } else if (bleLinkTokenEq(cmd, cmdLen, "apib")) {
    // body 分片要保留原始空格，不能走已切好的 fields
    bleApiChunk(line, len);
  } else if (bleLinkTokenEq(cmd, cmdLen, "apie")) {
    bleApiEnd(fields, count);
  } else if (bleLinkTokenEq(cmd, cmdLen, "apic")) {
    bleApiAbort(fields, count);
  } else {
    bleLinkReplyErr("unknown-cmd");
  }
}

// ═══════════════════════════════════════════════════════════════
// 连接角色管理：主链路 / 候补链路
// ═══════════════════════════════════════════════════════════════
// 把 h 设为当前主链路。调用方负责先排队踢掉需要让位的老链路。
static void bleLinkSetPrimary(uint16_t h, const ble_gap_conn_desc *od, uint32_t now) {
  ble_gap_conn_desc d = {};
  const ble_gap_conn_desc *desc = od;
  if (!desc) {
    if (ble_gap_conn_find(h, &d) == 0) desc = &d;
  }
  __atomic_store_n(&p4BleAuthorizedEpoch, 0, __ATOMIC_RELEASE);
  ++bleLinkEpoch;
  // 新连接先保守回到 23，等 onMtuChanged 协商到更大的值；避免沿用上一条
  // 连接的 517 在 MTU 交换完成前发出超限 notify 而被截断。
  bleLinkMtu = 23;
  bleLinkConnected = true;
  bleLinkConnId = h;
  bleLinkPeerValid = (desc != nullptr);
  if (desc) bleLinkPeerAddr = desc->peer_id_addr;
  bleLinkLastActiveMs = now;
  bleLinkConnectMs = now;
  bleLinkRspSubscribed = bleLinkSubValueFor(h) != 0;
  if (bleLinkAuxHandle == h) { bleLinkAuxHandle = 0xFFFF; bleLinkAuxValid = false; }
  ++bleLinkConnects;
  p4BleLinkNoteStateChange(now);
  if (!bleOtaActive) BLEDevice::startAdvertising();
}

// 候补连接扶正：主链路已经空闲（或已断开）。给它一个冷静期防止短时间反抢。
static bool bleLinkPromoteAux(uint32_t now, const char *why) {
  if (bleLinkAuxHandle == 0xFFFF) return false;
  ble_gap_conn_desc d;
  if (ble_gap_conn_find(bleLinkAuxHandle, &d) != 0) {
    bleLinkAuxHandle = 0xFFFF;
    bleLinkAuxValid = false;
    return false;
  }
  const uint16_t nh = bleLinkAuxHandle;
  const uint16_t old = bleLinkConnId;
  ++bleLinkTakeovers;
  ++bleLinkAuxPromotions;
  if (old != 0xFFFF && old != nh) bleLinkQueueKick(old, BLELINK_KICK_COOLDOWN_MS);
  P4CAN_SERIAL_PRINTF("[BLE] takeover (%s): handle=%u -> %u\n",
                      why ? why : "aux", unsigned(old), unsigned(nh));
  bleLinkSetPrimary(nh, &d, now);
  if (bleLinkRspSubscribed) bleLinkReply("hello name=P4-CAN proto=1");
  return true;
}

// 写特征只有主链路（或可以立刻扶正的候补）能进来。
// 候补写入时如果主链路上还在活跃使用，先不接受它的命令，等主链路空闲
// 或断开后由健康检查扶正；这样既不会抢走正在用的链路，也不会永久挡住 F50。
static bool bleLinkAcceptWrite(uint16_t h, uint32_t now) {
  if (h == 0xFFFF) h = bleLinkConnId;
  if (!bleLinkConnected || bleLinkConnId == 0xFFFF) return false;
  if (h != bleLinkConnId) {
    if (h != bleLinkAuxHandle || bleOtaActive) return false;
    bleLinkAuxLastActiveMs = now;
    if ((uint32_t)(now - bleLinkLastActiveMs) < BLELINK_PROMOTE_IDLE_MS) {
      P4CAN_SERIAL_PRINTF("[BLE] waiting handle=%u write deferred; primary=%u still active\n",
                          unsigned(h), unsigned(bleLinkConnId));
      return false;
    }
    if (!bleLinkPromoteAux(now, "write")) return false;
  }
  bleLinkLastActiveMs = now;
  p4BleLinkNoteWrite(now);
  return true;
}

static void bleLinkCmdOnWrite(BLECharacteristic *c, uint16_t h) {
  const uint8_t *d = c->getData();
  const size_t n = c->getLength();
  if (!d || n == 0) return;
  if (!bleLinkAcceptWrite(h, millis())) return;
  size_t len = n;
  // apib 分片体必须原样保留尾部空格/tab（JSON body 里合法），只裁行尾
  // \r\n；其余命令才裁全部行尾空白，避免把正文末尾空格裁掉导致声明长度不符。
  size_t p0 = 0;
  while (p0 < n && (d[p0] == ' ' || d[p0] == '\t')) ++p0;
  const bool isBodyChunk = (n - p0 >= 4) &&
      d[p0] == 'a' && d[p0 + 1] == 'p' && d[p0 + 2] == 'i' && d[p0 + 3] == 'b';
  while (len && (d[len - 1] == '\n' || d[len - 1] == '\r' ||
                 (!isBodyChunk && (d[len - 1] == ' ' || d[len - 1] == '\t')))) --len;
  BleLinkCmdMsg msg;
  msg.len = (uint8_t)(len > BLELINK_CMD_MAX ? BLELINK_CMD_MAX : len);
  memcpy(msg.text, d, msg.len);
  msg.text[msg.len] = '\0';
  if (bleLinkCmdQ) {
    // 队列满就丢最旧的一条：控制命令都是幂等的，丢旧的比卡住调用方安全。
    if (xQueueSend(bleLinkCmdQ, &msg, 0) != pdTRUE) {
      BleLinkCmdMsg drop;
      (void)xQueueReceive(bleLinkCmdQ, &drop, 0);
      (void)xQueueSend(bleLinkCmdQ, &msg, 0);
    }
  }
}

// ═══════════════════════════════════════════════════════════════
// GATT 回调：只做拷贝/应答，重活留给任务
// ═══════════════════════════════════════════════════════════════
class BleLinkCmdCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    bleLinkCmdOnWrite(c, bleLinkConnId);
  }
#if defined(CONFIG_NIMBLE_ENABLED)
  void onWrite(BLECharacteristic *c, ble_gap_conn_desc *desc) override {
    bleLinkCmdOnWrite(c, desc ? desc->conn_handle : 0xFFFF);
  }
#endif
};

class BleLinkOtaCallbacks : public BLECharacteristicCallbacks {
  void bleLinkOtaOnWrite(BLECharacteristic *c, uint16_t h) {
    if (!p4BleAllowed()) return;
    const uint32_t now = millis();
    if (!bleLinkAcceptWrite(h, now)) return;
    bleLinkOtaWrite(c->getData(), c->getLength());
  }
  void onWrite(BLECharacteristic *c) override {
    bleLinkOtaOnWrite(c, bleLinkConnId);
  }
#if defined(CONFIG_NIMBLE_ENABLED)
  void onWrite(BLECharacteristic *c, ble_gap_conn_desc *desc) override {
    bleLinkOtaOnWrite(c, desc ? desc->conn_handle : 0xFFFF);
  }
#endif
};

class BleLinkRspCallbacks : public BLECharacteristicCallbacks {
  void onSubscribe(BLECharacteristic *c, ble_gap_conn_desc *desc, uint16_t subValue) override {
    (void)c;
    const uint32_t now = millis();
    const uint16_t h = desc ? desc->conn_handle : 0xFFFF;
    bleLinkSubSet(h, subValue != 0 ? 1u : 0u);
    if (h != 0xFFFF && h != bleLinkConnId) {
      if (h == bleLinkAuxHandle) {
        bleLinkAuxLastActiveMs = now;
        P4CAN_SERIAL_PRINTF("[BLE] waiting handle=%u notifications=%u\n",
                            unsigned(h), unsigned(subValue != 0));
        if (!bleOtaActive &&
            (uint32_t)(now - bleLinkLastActiveMs) >= BLELINK_PROMOTE_IDLE_MS)
          bleLinkPromoteAux(now, "subscribe");
      }
      return;
    }
    bleLinkRspSubscribed = subValue != 0;
    p4BleLinkNoteWrite(now);
    P4CAN_SERIAL_PRINTF("[BLE] control notifications=%u\n", unsigned(bleLinkRspSubscribed));
    if (bleLinkRspSubscribed) bleLinkReply("hello name=P4-CAN proto=1");
  }
};

class BleLinkServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *s, ble_gap_conn_desc *desc) override {
    (void)s;
    const uint32_t now = millis();
    const uint16_t h = desc ? desc->conn_handle : 0xFFFF;
    if (h == 0xFFFF) return;
    // 刚被踢掉的客户端在冷静期内再连：直接再踢一次，不进任何状态。
    if (desc && (int32_t)(now - bleLinkKickUntilMs) < 0 &&
        memcmp(desc->peer_id_addr.val, bleLinkKickAddr, 6) == 0) {
      ++bleLinkKicks;
      bleLinkQueueKick(h, 0);
      P4CAN_SERIAL_PRINTF("[BLE] rejected cooling-down peer handle=%u\n", unsigned(h));
      return;
    }
    if (!bleLinkConnected || bleLinkConnId == 0xFFFF || bleLinkConnId == h) {
      bleLinkSetPrimary(h, desc, now);
      P4CAN_SERIAL_PRINTF("[BLE] control connected handle=%u\n", unsigned(h));
      return;
    }
    // 已有主链路又来新连接：
    //  · 升级中：谁都不许打断刷写，踢掉新连接；
    //  · 老链路已经静默超过 takeover 门槛：直接让新连接接管（踢老链路）；
    //  · 老链路仍活跃：不再当场拒绝新连接（拒绝会让 F50 在 BlueZ 侧拿到
    //    ATT 0x0e 且旧手机半死链路会永久挡路），而是把新连接留在 NimBLE 的
    //    空闲连接槽里当候补；老链路一空闲/断开，2 s 内自动扶正。
    if (bleOtaActive) {
      ++bleLinkKicks;
      bleLinkQueueKick(h, BLELINK_KICK_COOLDOWN_MS / 2u);
      P4CAN_SERIAL_PRINTF("[BLE] busy (ota); reject extra handle=%u\n", unsigned(h));
      return;
    }
    const uint32_t idle = (uint32_t)(now - bleLinkLastActiveMs);
    if (idle >= BLELINK_TAKEOVER_IDLE_MS) {
      ++bleLinkTakeovers;
      P4CAN_SERIAL_PRINTF("[BLE] takeover: kick stale handle=%u for new handle=%u\n",
                          unsigned(bleLinkConnId), unsigned(h));
      bleLinkQueueKick(bleLinkConnId, BLELINK_KICK_COOLDOWN_MS);
      __atomic_store_n(&p4BleAuthorizedEpoch, 0, __ATOMIC_RELEASE);
      bleLinkSetPrimary(h, desc, now);
      return;
    }
    if (bleLinkAuxHandle != 0xFFFF && bleLinkAuxHandle != h)
      bleLinkQueueKick(bleLinkAuxHandle, 0);
    bleLinkAuxHandle = h;
    bleLinkAuxValid = (desc != nullptr);
    if (desc) bleLinkAuxAddr = desc->peer_id_addr;
    bleLinkAuxLastActiveMs = now;
    if (!bleOtaActive) BLEDevice::startAdvertising();
    P4CAN_SERIAL_PRINTF("[BLE] primary=%u active; hold new handle=%u as takeover candidate\n",
                        unsigned(bleLinkConnId), unsigned(h));
  }
  // 用带 desc 的版本：踢旧链路时新链路已经是当前链路，迟到的断开事件
  // 绝不能把新链路状态清掉（旧版只有单参回调，一踢就整体复位）。
  void onDisconnect(BLEServer *s, ble_gap_conn_desc *desc) override {
    (void)s;
    const uint32_t now = millis();
    const uint16_t h = desc ? desc->conn_handle : 0xFFFF;
    if (h != 0xFFFF) bleLinkSubClear(h);
    if (h != 0xFFFF && h == bleLinkAuxHandle) {
      bleLinkAuxHandle = 0xFFFF;
      bleLinkAuxValid = false;
      P4CAN_SERIAL_PRINTF("[BLE] waiting client handle=%u disconnected\n", unsigned(h));
      BLEDevice::startAdvertising();
      return;
    }
    if (h != 0xFFFF && bleLinkConnected && bleLinkConnId != 0xFFFF && h != bleLinkConnId) {
      BLEDevice::startAdvertising();
      return;
    }
    __atomic_store_n(&p4BleAuthorizedEpoch, 0, __ATOMIC_RELEASE);
    // 主链路断开时，如果已有候补（F50/新客户端），立刻扶正，不再等下一轮连接。
    if (bleLinkAuxHandle != 0xFFFF) {
      const uint16_t nh = bleLinkAuxHandle;
      bleLinkAuxHandle = 0xFFFF;
      bleLinkAuxValid = false;
      ++bleLinkTakeovers;
      ++bleLinkAuxPromotions;
      bleLinkSetPrimary(nh, nullptr, now);
      ++bleLinkDisconnects;
      __atomic_store_n(&bleOtaDisconnectPending, true, __ATOMIC_RELEASE);
      bleApiReset();
      P4CAN_SERIAL_PRINTF("[BLE] primary disconnected; promoted waiting handle=%u\n", unsigned(nh));
      if (bleLinkRspSubscribed) bleLinkReply("hello name=P4-CAN proto=1");
      return;
    }
    ++bleLinkEpoch;
    bleLinkConnected = false;
    bleLinkRspSubscribed = false;
    bleLinkConnId = 0xFFFF;
    bleLinkPeerValid = false;
    ++bleLinkDisconnects;
    p4BleLinkNoteStateChange(now);
    // 断开时正在 OTA 就放弃本次升级，避免半个固件留在分区里被误判成功。
    __atomic_store_n(&bleOtaDisconnectPending, true, __ATOMIC_RELEASE);
    bleApiReset();   // 悬挂的 API 事务跟着连接一起作废
    BLEDevice::startAdvertising();   // 必须重开，否则只可连一次
  }
  void onMtuChanged(BLEServer *s, ble_gap_conn_desc *desc, uint16_t mtu) override {
    (void)s; (void)desc;
    bleLinkMtu = mtu;
  }
};

// ═══════════════════════════════════════════════════════════════
// 启动 / 任务
// ═══════════════════════════════════════════════════════════════
static bool bleLinkStart() {
  if (bleLinkStarted) return true;
  if (!p4BleHostAcquire("P4-CAN")) return false;
  bleLinkHostHeld = true;
  p4BleSecurityConfigure();

  BLEDevice::setMTU(BLELINK_MTU_WANT);   // 广播前设置才生效

  bleLinkServer = BLEDevice::createServer();
  if (!bleLinkServer) { bleLinkHostHeld = false; p4BleHostRelease(); return false; }
  bleLinkServer->setCallbacks(new BleLinkServerCallbacks());

  bleLinkSvc = bleLinkServer->createService(BLELINK_SVC_UUID);
  if (!bleLinkSvc) { bleLinkHostHeld = false; p4BleHostRelease(); return false; }

  // 命令特征绝不能标 WRITE_ENC：那会让 iOS 走 SMP 配对，配对成功后系统把它当
  // 「已配对配件」留在 设置 > 蓝牙 里（显示 P4-CAN 已连接），并可能后台自己占住
  // 链路，第三方 App 扫描扫不到、写特征只回 ATT 0x0F —— 表现就是 App 连不上、
  // 也不弹密码。访问控制放在应用层：p4BleAllowed() + /api/access/login 口令。
  bleLinkCmdChr = bleLinkSvc->createCharacteristic(
      BLELINK_CMD_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  bleLinkCmdChr->setCallbacks(new BleLinkCmdCallbacks());

  bleLinkRspChr = bleLinkSvc->createCharacteristic(
      BLELINK_RSP_UUID, BLECharacteristic::PROPERTY_NOTIFY | BLECharacteristic::PROPERTY_READ);
  bleLinkRspChr->setCallbacks(new BleLinkRspCallbacks());

  bleLinkOtaChr = bleLinkSvc->createCharacteristic(
      BLELINK_OTA_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  bleLinkOtaChr->setCallbacks(new BleLinkOtaCallbacks());

  bleLinkInfoChr = bleLinkSvc->createCharacteristic(
      BLELINK_INFO_UUID, BLECharacteristic::PROPERTY_READ);
  char info[96];
  snprintf(info, sizeof(info), "P4-CAN|%s|proto=%u", FW_VERSION, (unsigned)BLELINK_PROTO);
  bleLinkInfoChr->setValue((const uint8_t *)info, strlen(info));

  bleLinkSvc->start();

  BLEAdvertising *adv = BLEDevice::getAdvertising();
  if (adv) {
    adv->addServiceUUID(BLELINK_SVC_UUID);
    adv->setScanResponse(true);
    adv->setMinPreferred(0x06);
    // 显式给快广播间隔（20–40 ms）：手机/F50 一开扫描就能在几十毫秒内看到 P4-CAN。
    adv->setMinInterval(0x20);
    adv->setMaxInterval(0x40);
    adv->setName("P4-CAN");
  }
  BLEDevice::startAdvertising();

  bleLinkStartMs = millis();
  bleLinkStarted = true;
  p4BleLinkServerStarted = true;
  p4BleLinkNoteStateChange(bleLinkStartMs);
  P4CAN_SERIAL_PRINTF("[BLE] control link up (fw=%s)\n", FW_VERSION);
  return true;
}

static void bleLinkStop() {
  if (!bleLinkStarted) return;
  if (bleOtaActive) {
    Update.abort();
    otaCancelMaintenance();
  }
  bleOtaReset();
  bleLinkStarted = false;
  ++bleLinkEpoch;
  bleLinkConnected = false;
  bleLinkRspSubscribed = false;
  bleLinkConnId = 0xFFFF;
  bleLinkPeerValid = false;
  bleLinkAuxHandle = 0xFFFF;
  bleLinkAuxValid = false;
  bleLinkClearKicks();
  for (unsigned i = 0; i < 4; ++i) { bleLinkSubs[i].handle = 0xFFFF; bleLinkSubs[i].sub = 0; }
  // 绝不直接 BLEDevice::deinit()：S3XY 按钮 / TSL 模块共用同一套 NimBLE 主机，
  // 以前这里一拆就把在用的蓝牙按键一起断了。交给引用计数，
  // 最后一个使用者释放时才真正关蓝牙。
  if (bleLinkHostHeld) { bleLinkHostHeld = false; p4BleHostRelease(); }
}

// 主机被别的通路（S3XY 客户端 / TSL）deinit 掉时，我们的 server 对象已经失效，
// 但 bleLinkStarted 还留在 true —— 任务就不再走「重新广播」那条分支，
// 表现就是「刚还能连，过一会儿连不上了，扫也扫不到」。这里把对象忘掉，
// 让上面的启动分支重新 acquire + 建服务 + 广播。
static void bleLinkForgetObjects() {
  ++bleLinkEpoch;
  bleLinkConnected = false;
  bleLinkRspSubscribed = false;
  bleLinkConnId = 0xFFFF;
  bleLinkServer = nullptr;
  bleLinkSvc = nullptr;
  bleLinkCmdChr = nullptr;
  bleLinkRspChr = nullptr;
  bleLinkOtaChr = nullptr;
  bleLinkInfoChr = nullptr;
  bleLinkStarted = false;
  bleLinkPeerValid = false;
  bleLinkAuxHandle = 0xFFFF;
  bleLinkAuxValid = false;
  bleLinkClearKicks();
  for (unsigned i = 0; i < 4; ++i) { bleLinkSubs[i].handle = 0xFFFF; bleLinkSubs[i].sub = 0; }
  // 走到这里说明主机已经被别人拆了（refs 已归零）。这里再 release 会把
  // 刚 acquire 成功的 S3XY 那一路减掉，等于把在用的蓝牙按键拆了 —— 不动它。
  bleLinkHostHeld = false;
}

// 踢链路统一在这里做（任务上下文），不让 NimBLE 回调里重入 disconnect。
static void bleLinkExecuteKick() {
  if (!bleLinkServer) { bleLinkClearKicks(); return; }
  for (;;) {
    BleLinkKickReq req = {};
    bool have = false;
    portENTER_CRITICAL(&bleLinkKickMux);
    if (bleLinkKickCount > 0) {
      req = bleLinkKickQ[0];
      for (uint8_t i = 1; i < bleLinkKickCount; ++i) bleLinkKickQ[i - 1] = bleLinkKickQ[i];
      --bleLinkKickCount;
      have = true;
    }
    portEXIT_CRITICAL(&bleLinkKickMux);
    if (!have) break;
    if (req.handle == 0xFFFF) continue;
    ++bleLinkKicks;
    ble_gap_conn_desc d;
    if (req.coolMs && ble_gap_conn_find(req.handle, &d) == 0) {
      // 被踢的那一方先冷静一会儿，否则两个客户端会来回抢。
      memcpy(bleLinkKickAddr, d.peer_id_addr.val, 6);
      bleLinkKickUntilMs = millis() + req.coolMs;
    }
    P4CAN_SERIAL_PRINTF("[BLE] kick handle=%u\n", unsigned(req.handle));
    bleLinkServer->disconnect(req.handle);
  }
  BLEDevice::startAdvertising();
}

// 周期性自愈：广播停了就重开；链路假活（对端没了但没收到断开事件）就踢掉；
// 主机被拆了就重建。以前这些状态全靠一次 onDisconnect 收尾，漏一次就永久失联。
static void bleLinkHealthTick() {
  const uint32_t now = millis();
  if ((uint32_t)(now - bleLinkHealthMs) < BLELINK_HEALTH_MS) return;
  bleLinkHealthMs = now;

  if (!p4BleHostIsUp()) {
    P4CAN_SERIAL_PRINTLN("[BLE] host dropped by another feature; re-create control link");
    __atomic_store_n(&bleOtaDisconnectPending, true, __ATOMIC_RELEASE);
    bleLinkForgetObjects();
    return;
  }
  if (!bleLinkConnected) {
    if (bleLinkAuxHandle != 0xFFFF) {
      // 主链路状态丢了但候补还在：直接扶正，别让连接被闲置直到断开。
      if (bleLinkPromoteAux(now, "recover")) return;
      bleLinkAuxHandle = 0xFFFF;
      bleLinkAuxValid = false;
    }
    BLEAdvertising *adv = BLEDevice::getAdvertising();
    if (adv && !adv->isAdvertising()) {
      ++bleLinkAdvRestarts;
      P4CAN_SERIAL_PRINTLN("[BLE] advertising stalled; restart");
    }
    // 不论 isAdvertising() 报什么，都让底层再确认一次（已广播时 start 会直接返回）。
    BLEDevice::startAdvertising();
    return;
  }
  // 连接期间也要保证「还能被扫到」，否则旧链路一假死就没法被接管。
  // 升级中不开广播：避免第二个客户端连进来把刷写打断。
  if (!bleOtaActive) {
    BLEAdvertising *adv = BLEDevice::getAdvertising();
    if (adv && !adv->isAdvertising()) {
      ++bleLinkAdvRestarts;
      P4CAN_SERIAL_PRINTF("[BLE] adv lost while connected (handle=%u); restart\n",
                          unsigned(bleLinkConnId));
      BLEDevice::startAdvertising();
    }
  }
  // 候补连接（F50 等）：确认它还在，并在主链路空闲时扶正。
  // 旧手机离开后即使断开事件丢了，主链路静默 2 s 后也会立刻让位。
  if (bleLinkAuxHandle != 0xFFFF) {
    ble_gap_conn_desc ad;
    bool auxAlive = bleLinkAuxValid && ble_gap_conn_find(bleLinkAuxHandle, &ad) == 0 &&
        (memcmp(ad.peer_id_addr.val, bleLinkAuxAddr.val, 6) == 0 ||
         memcmp(ad.peer_ota_addr.val, bleLinkAuxAddr.val, 6) == 0);
    if (!auxAlive) {
      bleLinkAuxHandle = 0xFFFF;
      bleLinkAuxValid = false;
      P4CAN_SERIAL_PRINTLN("[BLE] waiting client gone; clear candidate");
    } else if (!bleOtaActive &&
               (uint32_t)(now - bleLinkLastActiveMs) >= BLELINK_PROMOTE_IDLE_MS) {
      if (bleLinkPromoteAux(now, "idle")) return;
    }
  }
  // 连上之后既不订阅也不写 = 半开链路：客户端以为断了、我们这头还占着槽位。
  if (!bleLinkRspSubscribed && (uint32_t)(now - bleLinkLastActiveMs) > BLELINK_WARMUP_MS &&
      bleLinkConnId != 0xFFFF && bleLinkServer) {
    ++bleLinkZombieKicks;
    P4CAN_SERIAL_PRINTF("[BLE] half-open link (handle=%u) never subscribed/wrote; kick\n",
                        unsigned(bleLinkConnId));
    bleLinkServer->disconnect(bleLinkConnId);
    BLEDevice::startAdvertising();
    return;
  }
  if ((uint32_t)(now - bleLinkLastActiveMs) > BLELINK_IDLE_DISCONNECT_MS) {
    bleLinkLastActiveMs = now;
    // handle 可能已被回收并分给 S3XY 按钮的中心连接。只有对端地址对得上，
    // 才敢相信这个 handle 还是我们自己的链路。
    ble_gap_conn_desc d;
    bool ours = false;
    if (bleLinkPeerValid && bleLinkServer && bleLinkConnId != 0xFFFF &&
        ble_gap_conn_find(bleLinkConnId, &d) == 0) {
      ours = memcmp(d.peer_id_addr.val, bleLinkPeerAddr.val, 6) == 0 ||
             memcmp(d.peer_ota_addr.val, bleLinkPeerAddr.val, 6) == 0;
    }
    if (ours) {
      ++bleLinkZombieKicks;
      P4CAN_SERIAL_PRINTF("[BLE] idle link %u s without any command; kick to re-advertise\n",
                          unsigned(BLELINK_IDLE_DISCONNECT_MS / 1000u));
      bleLinkServer->disconnect(bleLinkConnId);
    } else {
      // 不是我们的链路：只清自己的假活状态，绝不碰别人（S3XY/TSL）的连接。
      P4CAN_SERIAL_PRINTLN("[BLE] stale link state; reset only our own state");
      bleLinkSubClear(bleLinkConnId);
      ++bleLinkEpoch;
      bleLinkConnected = false;
      bleLinkRspSubscribed = false;
      bleLinkConnId = 0xFFFF;
      bleLinkPeerValid = false;
      __atomic_store_n(&bleOtaDisconnectPending, true, __ATOMIC_RELEASE);
      BLEDevice::startAdvertising();
    }
  }
}

static void bleLinkTask(void *) {
  for (;;) {
    if (__atomic_exchange_n(&bleOtaDisconnectPending, false, __ATOMIC_ACQ_REL) && bleOtaActive) {
      Update.abort();
      bleOtaReset();
      ++bleOtaAborts;
      otaCancelMaintenance();
    }
    if (bleOtaRebootPending && (int32_t)(millis() - bleOtaRebootAtMs) >= 0) {
      bleOtaRebootPending = false;
      restartAfterCanMaintenance();
    }
    if (!bleLinkEnabled) {
      if (bleLinkStarted) bleLinkStop();
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!bleLinkStarted) {
      // Wait for AP startup when Wi-Fi is enabled. BLE initializes Hosted itself in radio-off mode.
      if (p4NetworkPinsReady && (!p4RadioPowered() || p4NetworkAllowsBle()) &&
          millis() - bleLinkLastAttemptMs >= BLELINK_RETRY_MS) {
        bleLinkLastAttemptMs = millis();
        if (!bleLinkStart())
          P4CAN_SERIAL_PRINTLN("[BLE] start failed; retry in 2 s");
      }
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    BleLinkCmdMsg msg;
    while (bleLinkCmdQ && xQueueReceive(bleLinkCmdQ, &msg, 0) == pdTRUE)
      bleLinkExec(msg.text, msg.len);

    // 先 drain：OTA 期间 flash 写是主路径，别被 API 超时清理挡住。
    bleLinkOtaDrain();
    bleApiHousekeep();
    bleLinkExecuteKick();

    bleLinkHealthTick();

    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

static bool bleLinkBootStart() {
  bleLinkSettingsLoad();
  if (!bleLinkTxMutex) bleLinkTxMutex = xSemaphoreCreateMutex();
  // 8 槽：一次 POST 会被拆成 apia + 多片 apib + apie，4 槽在 App 突发
  // 请求时容易丢旧命令；8 槽给分片事务留足缓冲，内存增加可忽略。
  if (!bleLinkCmdQ) bleLinkCmdQ = xQueueCreate(8, sizeof(BleLinkCmdMsg));
  if (!bleApiTaskHandle &&
      xTaskCreatePinnedToCore(bleApiTask, "bleApi", 8192, nullptr, 2, &bleApiTaskHandle, 0) != pdPASS)
    return false;
  if (!bleLinkCmdQ) return false;
  // HTTPClient + String 比纯命令通道吃栈，给足 10 KB（P4 内部 RAM 够）
  return xTaskCreatePinnedToCore(bleLinkTask, "bleLink", 10240, nullptr, 1, nullptr, 0) == pdPASS;
}
