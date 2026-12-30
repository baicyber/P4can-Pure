// ─────────────────────────────────────────────────────────────
// 0x331 免重启（TLSSC anti-restart）—— 「更多功能」里的独立开关
//
// 车机（MCU）只在自己启动时读一次 0x331 DAS_autopilotConfig 并锁存：
// 那一刻总线上若没有改过的 0x331（byte0 低 6 位 = SELF_DRIVING），车机
// 就把 DAS 配置锁成「封禁」并自行重启。原逻辑「车发一帧、我们改一帧」
// 是纯跟随，车机启动瞬间车端还没发帧时必然漏掉 → 每轮上电重启一次。
//
// 本模块做的事
// ------------
//   1) 把上一次补丁过的 0x331 载荷 + 精确 DLC（6 或 8 字节）缓存进 NVS。
//   2) 只在「车辆刚醒来 / 车机可能刚重启」时开 60 s 窗口，主动以 20 Hz
//      （前 5 s）→ 10 Hz 补发缓存帧，不等车先发。
//   3) 车端 0x331 在发且读改回显成功时立刻让位；回显失败则由补发接管。
//   4) 窗口内总线安静 ≥1 s（车睡着了）立即停发，绝不向休眠总线灌帧。
//   5) 车端 0x331 静默 ≥6 s 后重新出现（车机重启）→ 重开窗口。
//   6) 上电头 2 s 其它注入全部延迟，补发前 5 s 独占 TX 屏障并临时提高
//      CAN B 任务优先级到 6（高于 CAN A 的 5）。
//
// 上电不重启是仓库最基本要求：本文件所有改动都以「车机每次启动都能在
// 总线上看到 SELF_DRIVING 的 0x331」为第一目标。
//
// 边界
// ----
//   · 只在「被封车辆 + TLSSC 恢复」都开且车型为 Standard 3/Y（CAN B 是
//     CHASSIS，Model Y L 已明确排除）时动作。
//   · CAN 任务绝不写 flash：缓存落盘只由 Web 任务或 loop() 的
//     feifanEapNrService() 做，每轮上电最多一次。
//   · 所有失败只计数，不阻断 CAN 任务。
// ─────────────────────────────────────────────────────────────
#pragma once
#include <esp_system.h>

#define FEIFAN_EAP_NR_NS      "feifan"   // 与 feifan_api.h 同一个命名空间
// 开关本身（跨上电保持）。key 不能改名：老设备 NVS 里存的就是 "eapNrOn"。
#define FEIFAN_EAP_NR_KEY_ON  "eapNrOn"
// 早期 Pure 使用过的键，与分叉版旧键都只作回退。
#define FEIFAN_EAP_NR_KEY_V2  "eapNrV2"
// 分叉版（play4 / trig4）误用的 key：只读继承，写入只用正式 key。
#define FEIFAN_EAP_NR_KEY_ON_ALT "eapNr"
#define FEIFAN_EAP_NR_KEY_HEX "eapHex"   // 缓存的 0x331 载荷（12 或 16 字符 hex）
#define FEIFAN_EAP_NR_KEY_LEN "eapLen"   // 缓存帧精确 DLC（6 或 8）；旧记录没有此 key
#define FEIFAN_EAP_NR_KEY_DLC_LEGACY 8u

#define FEIFAN_EAP_NR_WINDOW_MS       60000u  // 单个窗口最长 60 s
#define FEIFAN_EAP_NR_PERIOD_MS         100u  // 稳态补发 10 Hz
#define FEIFAN_EAP_NR_FAST_PERIOD_MS     50u  // 窗口前 5 s 20 Hz 抢发
#define FEIFAN_EAP_NR_FAST_WINDOW_MS   5000u
// 开窗后前 15 s 是车机启动/读 DAS 配置的关键时段：即使车端 0x331 正在发且
// 回显成功，也继续保底补发（不再一看到 stock 就把总线交回 1 Hz 原车帧+回显，
// 否则两次 0x331 之间绝大部分时间总线上没有 SELF_DRIVING，车机晚几秒才读
// 配置时仍会锁存封禁并重启）。覆盖期结束后才回到「车端在发且回显正常就让位」。
#define FEIFAN_EAP_NR_BOOT_COVER_MS   15000u
#define FEIFAN_EAP_NR_MAX_FRAMES        600u  // 单窗口最多 600 帧
#define FEIFAN_EAP_NR_STOCK_FRESH_MS   2000u  // 车端 0x331 在这个时间内视为「正在发」
#define FEIFAN_EAP_NR_STOCK_GAP_MS     6000u  // 0x331 静默 ≥6 s 后回来 = 车机重启过 → 重开窗
#define FEIFAN_EAP_NR_SLEEP_QUIET_MS  10000u  // 总线静默 ≥10 s 视为车休眠
#define FEIFAN_EAP_NR_BUS_QUIET_END_MS 1500u  // 窗口内总线安静 ≥1.5 s → 停发（车睡着）
#define FEIFAN_EAP_NR_BUS_ALIVE_MS     1500u  // 下一帧在这么久内到过才算总线活跃
#define FEIFAN_EAP_NR_REARM_MIN_MS     1500u  // 两次开窗之间的最小冷却
#define FEIFAN_EAP_NR_WAKE_GAP_MS  FEIFAN_EAP_NR_STOCK_GAP_MS  // 兼容旧诊断名

// 换挡让位只在真实换挡动作（R/N/D 边沿）之后的 8 s 生效；P 档不算动作。
#define FEIFAN_EAP_NR_STALK_YIELD_MS  8000u

// 对齐作者 v3.35.8 rebootfix 行为（单次持锁 + YL 排除），保留开关做 A/B。
static constexpr bool FEIFAN_EAP_NR_REBOOTFIX = true;

enum : uint8_t {
  EAP_NR_ARM_NONE = 0,
  EAP_NR_ARM_POWERON = 1,
  EAP_NR_ARM_WAKE = 2,
  EAP_NR_ARM_REARM = 3,
  EAP_NR_ARM_USER = 4,
};
enum : uint8_t {
  EAP_NR_END_NONE = 0,
  EAP_NR_END_TIMEOUT = 2,
  EAP_NR_END_MAX = 3,
  EAP_NR_END_DISABLED = 4,
  EAP_NR_END_BUS_QUIET = 5,
};

// CAN 任务写缓存、Web/loop 任务读缓存并落盘；用短临界区取快照。
static portMUX_TYPE eapNrMux = portMUX_INITIALIZER_UNLOCKED;

static volatile bool eapNrEnabled = true;
static uint8_t eapNrFrame[8] = {};
static volatile uint8_t eapNrFrameLen = 0;
static volatile bool eapNrFrameValid = false;
static volatile bool eapNrPersisted = false;       // 本轮上电是否已落盘
static volatile bool eapNrPersistPending = false;  // 有新缓存等待非 CAN 任务落盘

static volatile uint32_t eapNrStockRx = 0;
static volatile uint32_t eapNrStockMs = 0;
static volatile uint32_t eapNrReplayOk = 0;
static volatile uint32_t eapNrReplayFail = 0;
static volatile uint32_t eapNrReplayBusy = 0;      // 屏障锁被占（让位，非真失败）
static volatile uint32_t eapNrReplaySkip = 0;
static volatile uint32_t eapNrGateReject = 0;
static volatile uint32_t eapNrQueueBusy = 0;
static volatile uint32_t eapNrYielded = 0;         // 因车端 0x331 新鲜且回显成功而让位
static volatile uint32_t eapNrFirstReplayMs = 0;   // 本轮首次真正发出补发的绝对时刻
static volatile uint32_t eapNrLastReplayMs = 0;
static volatile int16_t eapNrLastErr = 0;

// 窗口状态机
static volatile uint32_t eapNrArmedMs = 0;         // 当前窗口起点（绝对 ms）
static volatile uint32_t eapNrLastArmMs = 0;
static volatile uint16_t eapNrBurst = 0;
static volatile bool eapNrWindowActive = false;
static volatile bool eapNrWindowDone = false;
static volatile uint8_t eapNrArmReason = EAP_NR_ARM_NONE;
static volatile uint8_t eapNrEndReason = EAP_NR_END_NONE;
static volatile uint32_t eapNrWindows = 0;         // 本轮上电开窗次数
static volatile uint32_t eapNrWakeRearms = 0;      // 休眠/重启重开窗次数（诊断）
static volatile bool eapNrArmRequest = false;      // 用户刚打开开关：尽快开窗

// 总线/唤醒观测
static volatile bool eapNrAsleep = true;
static volatile bool eapNrPowerOnBoot = false;
static volatile uint8_t eapNrResetReason = 0;
static volatile uint32_t eapNrWakeCount = 0;
static volatile uint32_t eapNrLastTickMs = 0;
static volatile uint32_t eapNrLastRxCount = 0;
static volatile uint32_t eapNrLastBusRxMs = 0;
static volatile bool eapNrTaskStarted = false;
static volatile uint32_t eapNrTaskStartMs = 0;
static volatile bool eapNrCanBBoosted = false;
static volatile uint8_t eapNrCanBSavedPrio = 0;
static volatile TaskHandle_t eapNrCanBTask = nullptr;

// 换挡让位状态
static volatile uint32_t eapNrStalkCount = 0;
static volatile uint32_t eapNrStalkYield = 0;
static volatile uint32_t eapNrDriveSkip = 0;
static volatile uint32_t eapNrStalkMs = 0;
static volatile uint8_t eapNrStalkLastReq = 0;
static volatile bool eapNrDriveSeen = false;

// ── 动作日志（RAM 环形缓冲，最新覆盖最旧）──────────────────────
// 只记状态变化与关键动作，不逐帧记；写入只在极短临界区写一条 8 字节记录，
// 不碰 flash、不分配内存、不等待其它锁 —— 对补发时序零影响。
// CAN 任务与 Web/loop 都会写；读取只在 Web 任务里做快照后序列化。
// 日志码/阻塞码与 dashboard_source.html 的 eapLgDesc() 文案一一对应，改这里
// 必须同步改页面。
#define FEIFAN_EAP_NR_LOG_CAP 64u
enum : uint8_t {
  EAP_LOG_BOOT = 1,       // a=resetReason b=powerOnBoot c=cacheValid
  EAP_LOG_CACHE_LOAD,     // a=hasRecord b=loadedLen(0=invalid) c=persisted
  EAP_LOG_CACHE_UPDATE,   // a=len b=byte0 c=persistPending
  EAP_LOG_CACHE_SAVED,    // a=len b=ok
  EAP_LOG_TASK_START,     // 首次 CAN B tick
  EAP_LOG_WAKE,           // a=wakeCount b=windows
  EAP_LOG_ASLEEP,         // 总线安静 ≥10 s
  EAP_LOG_ARM,            // a=armReason b=windows
  EAP_LOG_WINDOW_END,     // a=endReason b=burst c=windowOk(frames OK)
  EAP_LOG_FIRST_TX,       // a=len b=burst
  EAP_LOG_TX_BLOCK,       // a=blockKind b=burst c=detail
  EAP_LOG_TX_RESUME,      // a=prevBlockKind b=burst
  EAP_LOG_TX_FAIL,        // a=errLow b=burst
  EAP_LOG_ECHO_FAIL,      // a=missStreak b=burst
  EAP_LOG_ECHO_RECOVER,   // a=echoOk(capped) b=burst
  EAP_LOG_STALK_YIELD,    // a=req(2=R,4=D) b=burst c=prevReq
  EAP_LOG_DRIVE_SEEN,     // a=req b=burst
  EAP_LOG_DRIVE_CLEAR,    // 回到 P 清除行驶标记
  EAP_LOG_ENABLE,         // a=on b=frameValid
  EAP_LOG_QUIESCE,        // CAN B 维护/暂停
};
enum : uint8_t {
  EAP_BLK_TX_MUTEX = 1,   // TX 屏障锁被其它任务占用
  EAP_BLK_GATE = 2,       // 屏障未放行
  EAP_BLK_QUEUE = 3,      // 发送队列满 / 超时
  EAP_BLK_DRIVE = 4,      // 本轮已进入行驶（driveSeen）
  EAP_BLK_STALK = 5,      // 换挡动作让位 8 s
  EAP_BLK_ECHO = 6,       // 车端回显正常，主动让位
  EAP_BLK_NOFRAME = 7,    // 无有效缓存帧
  EAP_BLK_NOTREADY = 8,   // twai/维护/被动等未就绪
  EAP_BLK_TXFAIL = 9,     // 发送返回其它错误（c=err 低字节）
};
struct FeifanEapNrLogEntry {
  uint32_t ms;
  uint8_t code, a, b, c;
};
static FeifanEapNrLogEntry eapNrLog[FEIFAN_EAP_NR_LOG_CAP];
static volatile uint8_t eapNrLogHead = 0;
static volatile uint8_t eapNrLogCount = 0;
static portMUX_TYPE eapNrLogMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t eapNrBlockLogged = 0;   // 0=可发；其它=上次登记的受阻类型
static volatile bool eapNrEchoFailLogged = false;
static volatile bool eapNrSaveFailLogged = false;
static volatile uint16_t eapNrWindowOk = 0;
static volatile bool eapNrWindowFirstLogged = false;

static inline uint8_t feifanEapNrClamp255(uint32_t v) {
  return (uint8_t)(v > 254u ? 254u : v);
}
static void feifanEapNrLogAt(uint32_t now, uint8_t code, uint8_t a,
                             uint8_t b, uint8_t c) {
  portENTER_CRITICAL(&eapNrLogMux);
  FeifanEapNrLogEntry &e = eapNrLog[eapNrLogHead];
  e.ms = now;
  e.code = code;
  e.a = a;
  e.b = b;
  e.c = c;
  eapNrLogHead = (uint8_t)((eapNrLogHead + 1u) % FEIFAN_EAP_NR_LOG_CAP);
  if (eapNrLogCount < FEIFAN_EAP_NR_LOG_CAP) eapNrLogCount++;
  portEXIT_CRITICAL(&eapNrLogMux);
}
static inline void feifanEapNrLog(uint8_t code, uint8_t a, uint8_t b, uint8_t c) {
  feifanEapNrLogAt((uint32_t)millis(), code, a, b, c);
}
// 只在「受阻原因变化」时记一条：窗口里每 50 ms 都被挡也不会刷屏。
static inline void feifanEapNrNoteBlock(uint32_t now, uint8_t kind, uint8_t detail) {
  if (eapNrBlockLogged == kind) return;
  eapNrBlockLogged = kind;
  feifanEapNrLogAt(now, EAP_LOG_TX_BLOCK, kind, feifanEapNrClamp255(eapNrBurst), detail);
}
// 真正发出一帧（OK）时：先记一次「从受阻恢复」，窗口首帧再记一条。
static inline void feifanEapNrNoteSent(uint32_t now, uint8_t len) {
  if (eapNrBlockLogged != 0u) {
    const uint8_t prev = eapNrBlockLogged;
    eapNrBlockLogged = 0;
    feifanEapNrLogAt(now, EAP_LOG_TX_RESUME, prev, feifanEapNrClamp255(eapNrBurst), 0);
  }
  if (!eapNrWindowFirstLogged) {
    eapNrWindowFirstLogged = true;
    // b = 本窗口成功帧序号（首帧恒为 1）；旧版传 burst 会把失败重试也算进去，
    // 页面就显示成「第 2 帧成功」。
    feifanEapNrLogAt(now, EAP_LOG_FIRST_TX, len,
                     feifanEapNrClamp255(eapNrWindowOk), 0);
  }
}

static inline bool feifanEapNrProfileOk() {
  return activeCanBIsChassis() && !activeProfileIsYl();
}
static inline bool feifanEapNrPrereqOk() {
  return eapNrEnabled && bannedCar && tlsscRestoreEnabled && feifanEapNrProfileOk();
}

static const char *feifanEapNrArmName(uint8_t r) {
  switch (r) {
    case EAP_NR_ARM_POWERON: return "poweron";
    case EAP_NR_ARM_WAKE: return "wake";
    case EAP_NR_ARM_REARM: return "rearm";
    case EAP_NR_ARM_USER: return "user";
    default: return "none";
  }
}
static const char *feifanEapNrEndName(uint8_t r) {
  switch (r) {
    case EAP_NR_END_TIMEOUT: return "timeout";
    case EAP_NR_END_MAX: return "max-frames";
    case EAP_NR_END_DISABLED: return "disabled";
    case EAP_NR_END_BUS_QUIET: return "bus-quiet";
    default: return "";
  }
}

// 0x229 SCCM_gearControl 校验（与 automatic_shift/gear_shift_pure.h 同一张表）：
// d[0] = v12Checksum(档位码, 计数器)，d[1] 高 4 位档位码 / 低 4 位计数器。
// 只信校验通过的 stock 帧，避免把 0x229 上的其它变体/噪声当成换挡动作。
static inline uint8_t feifanEapNrCrc229(uint8_t code, uint8_t counter) {
  static const uint8_t gearTable[8] = {0x00, 0xE0, 0xEF, 0x0F, 0xF1, 0xE9, 0x00, 0x00};
  static const uint8_t countTable[16] = {
      0x46, 0x44, 0x52, 0x6D, 0x43, 0x41, 0xDD, 0xF9,
      0x4C, 0xA5, 0xF6, 0x8C, 0x49, 0x2F, 0x31, 0x3B};
  return (uint8_t)(gearTable[code & 7u] ^ countTable[counter & 15u]);
}

// 0x229 换挡杆观察：只在「档位请求从 0 变成非 0」的边沿记一次动作。
// 修正：P 码（3）是驻车档/杆在中位后的常态，不是驾驶员在换挡；只有 R/N/D
// 的边沿才算真实换挡动作并进入 8 s 让位。首次出现的 P 帧也不会再误触发。
// 另：0x229 出现过校验合法但档位码未定义的 code 5（不是 N/R/P/D），一律忽略，
// 不再让它白停 8 s 补发（上电头几秒里那 8 s 正是车机读配置的窗口）。
static void feifanEapNrNoteGearStalk(const uint8_t *d, uint8_t n) {
  if (!d || (n != 3u && n != 8u)) return;
  const uint8_t code = (uint8_t)((d[1] >> 4) & 0x07u);
  if (d[0] != feifanEapNrCrc229(code, (uint8_t)(d[1] & 0x0Fu))) return;
  const uint8_t req = (code != 0u) ? code : ((d[2] & 0x01u) ? 3u : 0u);
  if (req > 4u) return;   // 1=N 2=R 3=P 4=D；0=中位；5..7 未定义，忽略
  const uint8_t prev = eapNrStalkLastReq;
  eapNrStalkLastReq = req;
  if (req == 0u) return;
  if (req == 3u) {
    // P 档：不触发让位；同时清掉「本轮在驾驶」标记，回到 P 后若车机再次
    // 重启仍允许 0x331 补发覆盖（旧实现一挂过 D 就整轮永久停发）。
    if (prev != 3u && eapNrDriveSeen) {
      eapNrDriveSeen = false;
      feifanEapNrLog(EAP_LOG_DRIVE_CLEAR, 0, 0, 0);
    }
    return;
  }
  if (req != prev) {
    const uint32_t now = (uint32_t)millis();
    eapNrStalkMs = now ? now : 1u;
    gearStalkActionMs = eapNrStalkMs;
    if (eapNrStalkCount != UINT32_MAX) eapNrStalkCount++;
    feifanEapNrLogAt(now, EAP_LOG_STALK_YIELD, req,
                     feifanEapNrClamp255(eapNrBurst), prev);
  }
  if (req == 2u || req == 4u) {
    if (!eapNrDriveSeen)
      feifanEapNrLog(EAP_LOG_DRIVE_SEEN, req, feifanEapNrClamp255(eapNrBurst), 0);
    eapNrDriveSeen = true;
  }
}

// ── NVS ───────────────────────────────────────────────────────
static bool feifanEapNrReadEnabled(Preferences &p) {
  // feifanEapNrSet 只写 eapNrOn。即使新值为 false，也不能让旧键覆盖它。
  // 有键但读不到有效布尔值时保持关闭，只有全新配置沿用默认开启。
  if (p.isKey(FEIFAN_EAP_NR_KEY_ON)) return p.getBool(FEIFAN_EAP_NR_KEY_ON, false);
  if (p.isKey(FEIFAN_EAP_NR_KEY_V2)) return p.getBool(FEIFAN_EAP_NR_KEY_V2, false);
  if (p.isKey(FEIFAN_EAP_NR_KEY_ON_ALT)) return p.getBool(FEIFAN_EAP_NR_KEY_ON_ALT, false);
  return true;
}

static void feifanEapNrLoad() {
  const esp_reset_reason_t rr = esp_reset_reason();
  eapNrResetReason = (uint8_t)rr;
  eapNrPowerOnBoot = (rr == ESP_RST_POWERON || rr == ESP_RST_BROWNOUT);
  // 冷启动/掉电：先当作车还在睡，等总线第一帧活跃时才开窗（不再对着
  // 休眠总线连发 60 s）。软复位/OTA/看门狗：等检测到真正的休眠→唤醒。
  eapNrAsleep = eapNrPowerOnBoot;
  eapNrTaskStarted = false;
  eapNrLastTickMs = 0;
  eapNrLastRxCount = 0;
  eapNrLastBusRxMs = 0;
  eapNrWakeCount = 0;
  eapNrWindows = 0;
  eapNrWakeRearms = 0;
  eapNrWindowActive = false;
  eapNrWindowDone = false;
  eapNrArmedMs = 0;
  eapNrLastArmMs = 0;
  eapNrBurst = 0;
  eapNrLastReplayMs = 0;
  eapNrFirstReplayMs = 0;
  eapNrArmRequest = false;
  eapNrDriveSeen = false;
  eapNrStalkMs = 0;
  eapNrStalkLastReq = 0;

  bool on = true;
  String hex = "";
  bool hasLen = false;
  uint8_t savedLen = 0;
  Preferences p;
  if (p.begin(FEIFAN_EAP_NR_NS, true)) {
    on = feifanEapNrReadEnabled(p);
    hex = p.getString(FEIFAN_EAP_NR_KEY_HEX, "");
    hasLen = p.isKey(FEIFAN_EAP_NR_KEY_LEN);
    if (hasLen) savedLen = p.getUChar(FEIFAN_EAP_NR_KEY_LEN, 0);
    p.end();
  }
  eapNrEnabled = on;
  eapNrPersisted = false;
  eapNrPersistPending = false;
  eapNrFrameValid = false;
  eapNrFrameLen = 0;
  memset(eapNrFrame, 0, sizeof(eapNrFrame));

  // 兼容 12 字符（6 字节，旧版能存但读不回来的记录）与 16 字符（8 字节）。
  if (hex.length() >= 2u && hex.length() <= 16u && (hex.length() % 2u) == 0u) {
    uint8_t tmp[8] = {};
    const uint8_t bytes = (uint8_t)(hex.length() / 2u);
    bool ok = true;
    for (uint8_t i = 0; i < bytes; i++) {
      auto nib = [](char c) -> int8_t {
        if (c >= '0' && c <= '9') return (int8_t)(c - '0');
        if (c >= 'a' && c <= 'f') return (int8_t)(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return (int8_t)(c - 'A' + 10);
        return -1;
      };
      const int8_t a = nib(hex[i * 2]), b = nib(hex[i * 2 + 1]);
      if (a < 0 || b < 0) { ok = false; break; }
      tmp[i] = (uint8_t)((a << 4) | b);
    }
    // 只接受打过 SELF_DRIVING 补丁的载荷（与作者 eapNrRecordValid 对齐）。
    if (ok && (tmp[0] & 0x3FU) == fsdHideGradeRaw()) {
      uint8_t len = bytes;
      if (hasLen && (savedLen == 6u || savedLen == 8u) && savedLen <= bytes) {
        len = savedLen;
      } else if (!hasLen && bytes == FEIFAN_EAP_NR_KEY_DLC_LEGACY) {
        // 旧固件把 6 字节帧按 8 字节补零存成 16 字符：末尾两个 0 判为 6。
        if (tmp[6] == 0u && tmp[7] == 0u) len = 6u;
      }
      if (len >= 1u && len <= 8u) {
        memcpy(eapNrFrame, tmp, len);
        eapNrFrameLen = len;
        eapNrFrameValid = true;
        // 旧记录没有 eapLen：下一轮上电前由 loop()/Web 补写一次，带精确长度。
        eapNrPersisted = hasLen;
        if (!hasLen) eapNrPersistPending = true;
      }
    }
  }
  eapNrBlockLogged = 0;
  eapNrEchoFailLogged = false;
  eapNrSaveFailLogged = false;
  eapNrWindowOk = 0;
  eapNrWindowFirstLogged = false;
  feifanEapNrLog(EAP_LOG_BOOT, eapNrResetReason,
                 eapNrPowerOnBoot ? 1u : 0u, eapNrFrameValid ? 1u : 0u);
  feifanEapNrLog(EAP_LOG_CACHE_LOAD, hex.length() > 0u ? 1u : 0u,
                 eapNrFrameValid ? eapNrFrameLen : 0u,
                 (eapNrFrameValid && eapNrPersisted) ? 1u : 0u);
}

// 每个上电周期最多成功写一次 NVS（0x331 计数器每帧都变，逐帧写会磨坏 flash）。
// 只允许非 CAN 任务调用（Web 请求或 loop）。
static void feifanEapNrPersistFrame() {
  if (eapNrPersisted || !eapNrFrameValid) return;
  uint8_t frame[8] = {};
  uint8_t len = 0;
  portENTER_CRITICAL(&eapNrMux);
  if (eapNrPersisted || !eapNrFrameValid) { portEXIT_CRITICAL(&eapNrMux); return; }
  len = eapNrFrameLen > 8 ? 8 : eapNrFrameLen;
  memcpy(frame, eapNrFrame, 8);
  portEXIT_CRITICAL(&eapNrMux);
  if (len == 0) return;
  char hex[17];
  for (uint8_t i = 0; i < len; i++)
    snprintf(hex + i * 2, 3, "%02X", frame[i]);
  hex[len * 2] = '\0';
  Preferences p;
  if (!p.begin(FEIFAN_EAP_NR_NS, false)) {
    if (!eapNrSaveFailLogged) {
      eapNrSaveFailLogged = true;
      feifanEapNrLog(EAP_LOG_CACHE_SAVED, len, 0, 0);
    }
    return;
  }
  const size_t n = p.putString(FEIFAN_EAP_NR_KEY_HEX, hex);
  const size_t nl = p.putUChar(FEIFAN_EAP_NR_KEY_LEN, len);
  p.end();
  if (n > 0 && nl > 0) {
    eapNrPersisted = true;
    eapNrPersistPending = false;
    eapNrSaveFailLogged = false;
    feifanEapNrLog(EAP_LOG_CACHE_SAVED, len, 1, 0);
  } else if (!eapNrSaveFailLogged) {
    eapNrSaveFailLogged = true;
    feifanEapNrLog(EAP_LOG_CACHE_SAVED, len, 0, 0);
  }
}

// loop()/Web 任务调用：把 CAN 任务新缓存的帧落盘。
static void feifanEapNrService() {
  if (!eapNrPersistPending || eapNrPersisted) return;
  if (!eapNrEnabled || !eapNrFrameValid) return;
  feifanEapNrPersistFrame();
}

// ── 开关写入：落 NVS，重启后仍是用户选的状态 ────────────────
static bool feifanEapNrSet(bool on, const char *&note) {
  note = "applied";
  Preferences p;
  if (!p.begin(FEIFAN_EAP_NR_NS, false)) {
    note = "nvs-open-failed";
    return false;
  }
  const size_t n = p.putBool(FEIFAN_EAP_NR_KEY_ON, on);
  p.end();
  if (n == 0) {
    note = "nvs-write-failed";
    return false;
  }
  eapNrEnabled = on;
  if (on) {
    if (eapNrFrameValid && !eapNrPersisted) feifanEapNrPersistFrame();
    // 刚打开：要求 tick 在总线活跃时立刻开窗，不用等下一轮上电。
    eapNrArmRequest = true;
    eapNrWindowDone = false;
  } else {
    // 关闭立刻结束窗口；其它模块的让路也会在下一个 tick 自动解除。
    eapNrWindowActive = false;
    eapNrArmRequest = false;
    eapNrWindowDone = true;
    eapNrEndReason = EAP_NR_END_DISABLED;
  }
  feifanEapNrLog(EAP_LOG_ENABLE, on ? 1u : 0u, eapNrFrameValid ? 1u : 0u, 0);
  return true;
}

// ── 窗口控制 ─────────────────────────────────────────────────
static void feifanEapNrEnd(uint8_t reason) {
  if (!eapNrWindowActive) return;
  eapNrWindowActive = false;
  eapNrWindowDone = true;
  eapNrEndReason = reason;
  eapNrBlockLogged = 0;
  feifanEapNrLog(EAP_LOG_WINDOW_END, reason,
                 feifanEapNrClamp255(eapNrBurst),
                 feifanEapNrClamp255(eapNrWindowOk));
}

static void feifanEapNrArm(uint8_t reason, uint32_t now, bool resetDrive) {
  const uint32_t stamp = now ? now : 1u;
  eapNrArmReason = reason;
  eapNrWindowActive = true;
  eapNrWindowDone = false;
  eapNrEndReason = EAP_NR_END_NONE;
  eapNrBurst = 0;
  eapNrLastReplayMs = 0;
  eapNrArmedMs = stamp;
  eapNrLastArmMs = stamp;
  eapNrArmRequest = false;
  if (eapNrWindows != UINT32_MAX) eapNrWindows++;
  // 上电开窗是每轮必有的首窗，不算「休眠/重启后重开」。
  if (reason == EAP_NR_ARM_WAKE || reason == EAP_NR_ARM_REARM) {
    if (eapNrWakeRearms != UINT32_MAX) eapNrWakeRearms++;
  }
  if (resetDrive) eapNrDriveSeen = false;
  eapNrWindowOk = 0;
  eapNrWindowFirstLogged = false;
  eapNrBlockLogged = 0;
  feifanEapNrLogAt(stamp, EAP_LOG_ARM, reason,
                   feifanEapNrClamp255(eapNrWindows), 0);
}

// ── 车端 0x331 观察：缓存载荷 + 检测车机重启（0x331 静默 ≥6 s 后回来） ──
static void feifanEapNrObserve331(const twai_message_t &f) {
  if (f.extd || f.rtr || f.data_length_code < 1) return;
  // Model Y L 的 0x331 路由/字段语义未验证：不缓存也不补发。
  if (FEIFAN_EAP_NR_REBOOTFIX && activeProfileIsYl()) return;
  const uint32_t now = (uint32_t)millis();
  const uint32_t prevStockMs = eapNrStockMs;
  eapNrStockRx++;
  eapNrStockMs = now ? now : 1u;

  // 车端 0x331 静默一段时间后又出现 = 车机休眠唤醒 / 车机重启。重开窗口
  // （带上冷却，避免间歇帧反复开关窗口）。
  if (eapNrEnabled && bannedCar && tlsscRestoreEnabled && eapNrFrameValid &&
      feifanEapNrProfileOk() && prevStockMs != 0u &&
      (uint32_t)(now - prevStockMs) >= FEIFAN_EAP_NR_STOCK_GAP_MS &&
      (eapNrLastArmMs == 0u ||
       (uint32_t)(now - eapNrLastArmMs) >= FEIFAN_EAP_NR_REARM_MIN_MS)) {
    feifanEapNrArm(EAP_NR_ARM_REARM, now, true);
    eapNrAsleep = false;
  }

  // 只缓存车端真实形状：Model 3/Y 原车 0x331 是 6 字节，也有 8 字节变体。
  if (f.data_length_code != 6 && f.data_length_code != 8) return;
  const uint8_t n = f.data_length_code;
  uint8_t patched[8] = {};
  for (uint8_t i = 0; i < n; i++) patched[i] = f.data[i];
  patched[0] = (uint8_t)((patched[0] & 0xC0U) | fsdHideGradeRaw());

  bool changed = (eapNrFrameLen != n) || !eapNrFrameValid;
  for (uint8_t i = 0; i < n && !changed; i++)
    if (eapNrFrame[i] != patched[i]) changed = true;
  if (changed) {
    portENTER_CRITICAL(&eapNrMux);
    memset(eapNrFrame, 0, sizeof(eapNrFrame));
    memcpy(eapNrFrame, patched, n);
    eapNrFrameLen = n;
    eapNrFrameValid = true;
    if (!eapNrPersisted) eapNrPersistPending = true;
    portEXIT_CRITICAL(&eapNrMux);
    feifanEapNrLogAt(now, EAP_LOG_CACHE_UPDATE, n, patched[0],
                     eapNrPersistPending ? 1u : 0u);
    // 这个函数运行在 CAN B RX 热路径上，绝不写 flash；落盘由 loop()/Web 完成。
  }
}

// 上电补发首 5 s：临时把当前 CAN B 任务提到 CAN A 之上，保证 0x331 回显/
// 补发与 RX 处理拿到 CPU；窗口让路结束后恢复原优先级。
static void feifanEapNrApplyCanBPriority(bool boost) {
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  if (eapNrCanBTask != self) {
    eapNrCanBTask = self;
    eapNrCanBBoosted = false;
  }
  if (boost == eapNrCanBBoosted) return;
  if (boost) {
    const UBaseType_t cur = uxTaskPriorityGet(self);
    eapNrCanBSavedPrio = (uint8_t)cur;
    if (cur < FEIFAN_EAP_NR_CANB_BOOST_PRIO)
      vTaskPrioritySet(self, FEIFAN_EAP_NR_CANB_BOOST_PRIO);
    eapNrCanBBoosted = true;
  } else {
    vTaskPrioritySet(self, (UBaseType_t)eapNrCanBSavedPrio);
    eapNrCanBBoosted = false;
  }
}

// CAN B 任务进入维护/暂停前调用：必须解除让路与优先级提升，避免维护期间
// tick 停跑后标志一直挂住、恢复后其它功能仍被永久挡掉。
static void feifanEapNrQuiesce() {
  __atomic_store_n(&eapNrPriorityHold, false, __ATOMIC_RELEASE);
  feifanEapNrApplyCanBPriority(false);
  eapNrLastTickMs = 0;
  eapNrLastBusRxMs = 0;
  eapNrBlockLogged = 0;
  feifanEapNrLog(EAP_LOG_QUIESCE, 0, 0, 0);
}

// ── 周期性补发：由 CAN B 任务 service 段最前面调用 ─────────────
static void feifanEapNrTick() {
  const uint32_t now = (uint32_t)millis();
  if (!eapNrTaskStarted) {
    eapNrTaskStarted = true;
    eapNrTaskStartMs = (uint32_t)(now - (uint32_t)bootTime);
    feifanEapNrLogAt(now, EAP_LOG_TASK_START, 0, 0, 0);
  }

  // 1) 总线活跃观测（用 CAN B 的 RX 计数增量，不依赖具体帧内容）。
  const uint8_t busB = p4CanBusB();
  const uint32_t rxCount = __atomic_load_n(&p4CanRxCount[busB], __ATOMIC_RELAXED);
  bool busFrameNow = false;
  if (eapNrLastTickMs == 0) {
    // 第一次 tick：若刚收到的帧还新鲜（同一次 loop 的 RX 段处理的），
    // 直接当成本轮总线活跃，别把唤醒帧当成基线白白吞掉。
    const uint32_t lastRxMs =
        __atomic_load_n(&p4CanLastRxMs[busB], __ATOMIC_RELAXED);
    const bool rxRecent = lastRxMs != 0u &&
        (uint32_t)(now - lastRxMs) <= 5u;
    eapNrLastRxCount = rxCount;
    eapNrLastTickMs = now ? now : 1u;
    if (rxRecent && rxCount > 0u) {
      eapNrLastBusRxMs = now ? now : 1u;
      busFrameNow = true;
    }
  } else {
    const bool tickGap = (uint32_t)(now - eapNrLastTickMs) > 500u;
    eapNrLastTickMs = now ? now : 1u;
    if (tickGap) {
      // CAN 任务被暂停/恢复过：安静计时重新开始，别把暂停误当车休眠。
      eapNrLastRxCount = rxCount;
      eapNrLastBusRxMs = 0;
    } else if (rxCount != eapNrLastRxCount) {
      eapNrLastRxCount = rxCount;
      eapNrLastBusRxMs = now ? now : 1u;
      busFrameNow = true;
    }
  }
  const bool busAlive = eapNrLastBusRxMs != 0u &&
      (uint32_t)(now - eapNrLastBusRxMs) <= FEIFAN_EAP_NR_BUS_ALIVE_MS;

  // 2) 休眠→唤醒：第一帧主动补发（不等 100 ms 轮询，本 tick 就当拍发）。
  if (busFrameNow) {
    const bool woke = eapNrAsleep;
    eapNrAsleep = false;
    if (woke) {
      if (eapNrWakeCount != UINT32_MAX) eapNrWakeCount++;
      feifanEapNrLogAt(now, EAP_LOG_WAKE,
                       feifanEapNrClamp255(eapNrWakeCount),
                       feifanEapNrClamp255(eapNrWindows), 0);
      if (!eapNrWindowActive && eapNrFrameValid && feifanEapNrPrereqOk()) {
        const uint8_t why =
            (eapNrPowerOnBoot && eapNrWakeCount == 1u && eapNrWindows == 0u)
                ? EAP_NR_ARM_POWERON : EAP_NR_ARM_WAKE;
        feifanEapNrArm(why, now, true);
        eapNrAsleep = false;
      }
    }
  } else if (eapNrLastBusRxMs != 0u &&
             (uint32_t)(now - eapNrLastBusRxMs) >= FEIFAN_EAP_NR_SLEEP_QUIET_MS) {
    if (!eapNrAsleep) {
      eapNrAsleep = true;
      feifanEapNrLogAt(now, EAP_LOG_ASLEEP, 0, 0, 0);
    }
  }

  // 用户刚打开开关：总线活跃就立刻开一窗。
  if (eapNrArmRequest) {
    if (!eapNrEnabled) eapNrArmRequest = false;
    else if (feifanEapNrPrereqOk() && eapNrFrameValid && busAlive)
      feifanEapNrArm(EAP_NR_ARM_USER, now, true);
  }

  // 回显健康变化（不受窗口限制：窗口外 1 Hz 回显仍是免重启的主路径）。
  // 只在「正常↔异常」切换时记一条日志，不逐拍刷屏。
  {
    const bool stockFreshNow = eapNrStockMs != 0u &&
        (uint32_t)(now - eapNrStockMs) < FEIFAN_EAP_NR_STOCK_FRESH_MS;
    const bool echoOkNow = tlsscEchoLastOkMs != 0u &&
        (uint32_t)(now - tlsscEchoLastOkMs) < FEIFAN_EAP_NR_STOCK_FRESH_MS &&
        tlsscEchoMissStreak == 0u;
    if (stockFreshNow && !echoOkNow) {
      if (!eapNrEchoFailLogged) {
        eapNrEchoFailLogged = true;
        feifanEapNrLogAt(now, EAP_LOG_ECHO_FAIL,
                         feifanEapNrClamp255((uint32_t)tlsscEchoMissStreak),
                         feifanEapNrClamp255(eapNrBurst), 0);
      }
    } else if (echoOkNow) {
      if (eapNrEchoFailLogged) {
        eapNrEchoFailLogged = false;
        feifanEapNrLogAt(now, EAP_LOG_ECHO_RECOVER,
                         feifanEapNrClamp255(tlsscEchoOk),
                         feifanEapNrClamp255(eapNrBurst), 0);
      }
    } else {
      eapNrEchoFailLogged = false;  // 车端静默不算回显失败
    }
  }

  // 3) 让路标志：补发窗口前 5 s + 仍是有效 prerequisite 时，其它注入全部停手。
  const bool eapReady = feifanEapNrPrereqOk() && twaiReady &&
                        !canTxAdministrativeHold && !canUsbPassive();
  const bool hold = FEIFAN_EAP_NR_PRIORITY_HOLD && eapReady && eapNrWindowActive &&
                    eapNrArmedMs != 0u &&
                    (uint32_t)(now - eapNrArmedMs) < FEIFAN_EAP_NR_PRIORITY_HOLD_MS &&
                    eapNrBurst < FEIFAN_EAP_NR_MAX_FRAMES;
  __atomic_store_n(&eapNrPriorityHold, hold, __ATOMIC_RELEASE);
  feifanEapNrApplyCanBPriority(hold);

  // 4) 窗口有效性/结束条件。
  if (eapNrWindowActive) {
    if (!feifanEapNrPrereqOk()) {
      feifanEapNrEnd(EAP_NR_END_DISABLED);
    } else if ((uint32_t)(now - eapNrArmedMs) > FEIFAN_EAP_NR_WINDOW_MS) {
      feifanEapNrEnd(EAP_NR_END_TIMEOUT);
    } else if (eapNrBurst >= FEIFAN_EAP_NR_MAX_FRAMES) {
      feifanEapNrEnd(EAP_NR_END_MAX);
    } else if (eapNrLastBusRxMs != 0u &&
               (uint32_t)(now - eapNrLastBusRxMs) >=
                   FEIFAN_EAP_NR_BUS_QUIET_END_MS) {
      // 窗口内总线安静 ≥1 s：车睡着了，停发，不再向休眠总线灌帧。
      feifanEapNrEnd(EAP_NR_END_BUS_QUIET);
    }
  }
  if (!eapNrWindowActive) return;
  if (!eapReady) {
    feifanEapNrNoteBlock(now, EAP_BLK_NOTREADY, 0);
    return;
  }

  // 5) 让位规则。
  if (eapNrDriveSeen) {
    eapNrDriveSkip++;
    feifanEapNrNoteBlock(now, EAP_BLK_DRIVE, 0);
    return;
  }
  if (eapNrStalkMs != 0u &&
      (uint32_t)(now - eapNrStalkMs) < FEIFAN_EAP_NR_STALK_YIELD_MS) {
    eapNrStalkYield++;
    feifanEapNrNoteBlock(now, EAP_BLK_STALK, eapNrStalkLastReq);
    return;
  }
  if (!eapNrFrameValid) {
    eapNrReplaySkip++;
    feifanEapNrNoteBlock(now, EAP_BLK_NOFRAME, 0);
    return;
  }

  // 车端 0x331 新鲜且读改回显确实成功 → 让位（不结束窗口，等它再次静默）。
  // 若回显失败（队列满/被挡），补发立刻接管，避免车机漏读。
  // 例外：开窗后前 BOOT_COVER_MS（15 s）内不让位 —— 车机是过几秒才启动
  // 读 DAS 配置的，那之前若把总线交回 1 Hz 原车帧+回显，两次 0x331 之间
  // 绝大部分时间总线上没有 SELF_DRIVING，车机一读就锁存封禁并重启。
  if (eapNrStockMs != 0u &&
      (uint32_t)(now - eapNrStockMs) < FEIFAN_EAP_NR_STOCK_FRESH_MS) {
    const bool echoOk = tlsscEchoLastOkMs != 0u &&
        (uint32_t)(now - tlsscEchoLastOkMs) < FEIFAN_EAP_NR_STOCK_FRESH_MS &&
        tlsscEchoMissStreak == 0u;
    const bool cover =
        (uint32_t)(now - eapNrArmedMs) < FEIFAN_EAP_NR_BOOT_COVER_MS;
    if (echoOk && !cover) {
      if (eapNrBlockLogged != EAP_BLK_ECHO) {
        if (eapNrYielded != UINT32_MAX) eapNrYielded++;
        feifanEapNrNoteBlock(now, EAP_BLK_ECHO, 0);
      }
      return;
    }
  }

  const bool fastPhase =
      (uint32_t)(now - eapNrArmedMs) < FEIFAN_EAP_NR_FAST_WINDOW_MS;
  const uint32_t period = fastPhase ? FEIFAN_EAP_NR_FAST_PERIOD_MS
                                    : FEIFAN_EAP_NR_PERIOD_MS;
  if (eapNrLastReplayMs != 0u &&
      (uint32_t)(now - eapNrLastReplayMs) < period) return;

  // 模型门控（与作者 rebootfix 一致）。
  if (FEIFAN_EAP_NR_REBOOTFIX && activeProfileIsYl()) {
    eapNrReplaySkip++;
    return;
  }

  uint8_t len = 0;
  uint8_t data[8] = {};
  portENTER_CRITICAL(&eapNrMux);
  len = eapNrFrameLen > 8 ? 8 : eapNrFrameLen;
  memcpy(data, eapNrFrame, 8);
  const bool validNow = eapNrFrameValid;
  portEXIT_CRITICAL(&eapNrMux);
  if (!validNow || len == 0 || len > 8) {
    eapNrReplaySkip++;
    feifanEapNrNoteBlock(now, EAP_BLK_NOFRAME, 0);
    return;
  }

  twai_message_t out = {};
  out.identifier = 0x331;
  out.extd = 0;
  out.rtr = 0;
  out.data_length_code = len;
  memcpy(out.data, data, len);

  esp_err_t err;
  bool gateReject = false;
  if (FEIFAN_EAP_NR_REBOOTFIX) {
    // 单次持锁：读 epoch → 判屏障 → 发送。持锁期间不再调自取锁的 snapshot。
    if (!canTxBarrierMutex || xSemaphoreTake(canTxBarrierMutex, 0) != pdTRUE) {
      eapNrReplayBusy++;
      eapNrLastErr = (int16_t)ESP_ERR_TIMEOUT;
      feifanEapNrNoteBlock(now, EAP_BLK_TX_MUTEX, 0);
      return;
    }
    const uint32_t epoch = canTxBarrierState.epoch;
    const bool barrierFresh = canTxBarrierAllowsMaskedPure(
        canTxBarrierState, epoch, FEIFAN_EAP_NR_TX_MASK);
    if (!barrierFresh || !twaiReady) {
      eapNrGateReject++;
      err = ESP_ERR_INVALID_STATE;
      gateReject = true;
    } else {
      err = p4CanSendBReady(&out, 0);
    }
    xSemaphoreGive(canTxBarrierMutex);
  } else {
    const uint32_t epoch = canTxEpochSnapshot();
    err = canTxTwaiTransmit(&out, epoch);
  }
  eapNrLastErr = (int16_t)err;
  if (gateReject) {
    // 屏障未放行/未就绪：不是发送失败，不计失败、不占帧数、不写首帧；
    // 下一拍再试（节流到周期，避免空转）。
    eapNrLastReplayMs = now ? now : 1u;
    feifanEapNrNoteBlock(now, EAP_BLK_GATE, 0);
    return;
  }
  if (err == ESP_ERR_TIMEOUT) {
    eapNrReplayBusy++;
    eapNrQueueBusy++;
    feifanEapNrNoteBlock(now, EAP_BLK_QUEUE, 0);
    return;
  }
  if (err == ESP_ERR_INVALID_STATE) {
    // CAN B 尚未 running / 模块暂停 / driver 未就绪：按「未就绪」处理，
    // 不计失败也不占帧数（旧版把它记成 0x03 发送失败并烧掉第 1 次尝试）。
    eapNrLastReplayMs = now ? now : 1u;
    feifanEapNrNoteBlock(now, EAP_BLK_NOTREADY, 0);
    return;
  }
  eapNrLastReplayMs = now ? now : 1u;
  eapNrBurst++;
  if (err == ESP_OK) {
    eapNrReplayOk++;
    if (eapNrWindowOk != UINT16_MAX) eapNrWindowOk++;
    if (eapNrFirstReplayMs == 0u) eapNrFirstReplayMs = eapNrLastReplayMs;
    feifanEapNrNoteSent(now, len);
  } else {
    eapNrReplayFail++;
    feifanEapNrNoteBlock(now, EAP_BLK_TXFAIL,
                         (uint8_t)((uint16_t)err & 0xFFu));
  }
}

static String feifanEapNrConfigJson() {
  // 只在 Web 任务里被调用：把 CAN RX 路径上缓存的新 0x331 落盘。
  feifanEapNrPersistFrame();
  String j = "{";
  j += "\"enabled\":"; j += eapNrEnabled ? "true" : "false";
  j += ",\"prereq\":";
  j += (bannedCar && tlsscRestoreEnabled && feifanEapNrProfileOk()) ? "true" : "false";
  j += ",\"banned\":"; j += bannedCar ? "true" : "false";
  j += ",\"restore\":"; j += tlsscRestoreEnabled ? "true" : "false";
  j += ",\"cacheValid\":"; j += eapNrFrameValid ? "true" : "false";
  j += ",\"cacheLen\":"; j += String((unsigned)eapNrFrameLen);
  j += ",\"cacheHex\":\"";
  if (eapNrFrameValid) {
    const uint8_t len = eapNrFrameLen > 8 ? 8 : eapNrFrameLen;
    for (uint8_t i = 0; i < len; i++) {
      char b[3];
      snprintf(b, sizeof(b), "%02X", eapNrFrame[i]);
      j += b;
    }
  }
  j += "\",\"persisted\":"; j += eapNrPersisted ? "true" : "false";
  j += ",\"stockRx\":"; j += String((unsigned long)eapNrStockRx);
  j += ",\"stockMs\":"; j += String((unsigned long)eapNrStockMs);
  j += ",\"replayOk\":"; j += String((unsigned long)eapNrReplayOk);
  j += ",\"replayFail\":"; j += String((unsigned long)eapNrReplayFail);
  j += ",\"replayBusy\":"; j += String((unsigned long)eapNrReplayBusy);
  j += ",\"replaySkip\":"; j += String((unsigned long)eapNrReplaySkip);
  j += ",\"gateReject\":"; j += String((unsigned long)eapNrGateReject);
  j += ",\"queueBusy\":"; j += String((unsigned long)eapNrQueueBusy);
  j += ",\"yielded\":"; j += String((unsigned long)eapNrYielded);
  j += ",\"firstReplayMs\":"; j += String((unsigned long)eapNrFirstReplayMs);
  j += ",\"txMask\":"; j += String((unsigned)FEIFAN_EAP_NR_TX_MASK);
  j += ",\"priorityHold\":";
  j += __atomic_load_n(&eapNrPriorityHold, __ATOMIC_ACQUIRE) ? "true" : "false";
  j += ",\"priorityHoldEnabled\":"; j += FEIFAN_EAP_NR_PRIORITY_HOLD ? "true" : "false";
  j += ",\"burst\":"; j += String((unsigned)eapNrBurst);
  j += ",\"wakeRearms\":"; j += String((unsigned long)eapNrWakeRearms);
  j += ",\"stalkCount\":"; j += String((unsigned long)eapNrStalkCount);
  j += ",\"stalkYield\":"; j += String((unsigned long)eapNrStalkYield);
  j += ",\"driveSkip\":"; j += String((unsigned long)eapNrDriveSkip);
  j += ",\"driveSeen\":"; j += eapNrDriveSeen ? "true" : "false";
  // 窗口状态机诊断（新增字段，页面旧字段保持兼容）。
  j += ",\"windowActive\":"; j += eapNrWindowActive ? "true" : "false";
  j += ",\"windowDone\":"; j += eapNrWindowDone ? "true" : "false";
  j += ",\"armReason\":\""; j += feifanEapNrArmName(eapNrArmReason);
  j += "\",\"endReason\":\""; j += feifanEapNrEndName(eapNrEndReason);
  j += "\",\"asleep\":"; j += eapNrAsleep ? "true" : "false";
  j += ",\"wakeCount\":"; j += String((unsigned long)eapNrWakeCount);
  j += ",\"windows\":"; j += String((unsigned long)eapNrWindows);
  j += ",\"powerOnBoot\":"; j += eapNrPowerOnBoot ? "true" : "false";
  j += ",\"resetReason\":"; j += String((unsigned)eapNrResetReason);
  j += ",\"taskStartMs\":"; j += String((unsigned long)eapNrTaskStartMs);
  j += ",\"bootDeferMs\":"; j += String((unsigned long)FEIFAN_BOOT_TX_DEFER_MS);
  j += ",\"bootCoverMs\":"; j += String((unsigned long)FEIFAN_EAP_NR_BOOT_COVER_MS);
  j += ",\"canBBoosted\":"; j += eapNrCanBBoosted ? "true" : "false";
  // 回显（读改重发）计数。真正决定车机是否重启的是这条 1 Hz 路径。
  j += ",\"echoOk\":"; j += String((unsigned long)tlsscEchoOk);
  j += ",\"echoStockSkip\":"; j += String((unsigned long)tlsscEchoStockSkip);
  j += ",\"echoMissStreak\":"; j += String((unsigned long)tlsscEchoMissStreak);
  j += ",\"echoMutexBusy\":"; j += String((unsigned long)tlsscEchoMutexBusy);
  j += ",\"echoGateReject\":"; j += String((unsigned long)tlsscEchoGateReject);
  j += ",\"echoShed\":"; j += String((unsigned long)tlsscEchoShed);
  j += ",\"echoQueueFull\":"; j += String((unsigned long)tlsscEchoQueueFull);
  j += ",\"echoFail\":"; j += String((unsigned long)tlsscEchoFail);
  j += ",\"echoAgeMs\":";
  {
    const uint32_t nowMs = (uint32_t)millis();
    const uint32_t lastOk = tlsscEchoLastOkMs;
    j += String((unsigned long)(lastOk ? (uint32_t)(nowMs - lastOk) : 0xFFFFFFFFu));
  }
  j += ",\"lastMs\":"; j += String((unsigned long)eapNrLastReplayMs);
  j += ",\"lastErr\":"; j += String((int)eapNrLastErr);
  j += ",\"lastErrName\":\"";
  switch ((uint16_t)eapNrLastErr) {
    case 0: j += "OK"; break;
    case 0x107: j += "TX-busy"; break;
    case 0x103: j += "gate-closed"; break;
    case 0x10B: j += "send-failed"; break;
    default: j += "other"; break;
  }
  j += "\",\"epoch\":\""; j += canTxEpochSnapshot() ? "live" : "boot";
  j += "\"}";
  return j;
}

// ── Web 端点：GET /api/eap-nr/stats ──────────────────────────────
// 给「免重启动作日志」二级面板用：一次返回当前状态 + 环形动作日志
// （[ms, code, a, b, c]，最新在前）。读取先在临界区拷一份快照，再到
// 临界区外拼字符串；只在 Web 任务执行，CAN 任务不参与任何序列化。
static void httpEapNrStats() {
  String j;
  j.reserve(3072);
  j = "{\"ok\":true,\"nowMs\":";
  j += String((unsigned long)(uint32_t)millis());
  j += ",\"eapNr\":";
  j += feifanEapNrConfigJson();
  j += ",\"logCap\":";
  j += String((unsigned)FEIFAN_EAP_NR_LOG_CAP);
  j += ",\"log\":[";
  static FeifanEapNrLogEntry snap[FEIFAN_EAP_NR_LOG_CAP];
  uint8_t head = 0;
  uint8_t count = 0;
  portENTER_CRITICAL(&eapNrLogMux);
  head = eapNrLogHead;
  count = eapNrLogCount;
  memcpy(snap, eapNrLog, sizeof(snap));
  portEXIT_CRITICAL(&eapNrLogMux);
  for (uint8_t i = 0; i < count; i++) {
    const uint8_t idx = (uint8_t)((head + FEIFAN_EAP_NR_LOG_CAP - 1u - i) %
                                  FEIFAN_EAP_NR_LOG_CAP);
    const FeifanEapNrLogEntry &e = snap[idx];
    if (i != 0u) j += ',';
    j += '[';
    j += String((unsigned long)e.ms);
    j += ',';
    j += String((unsigned)e.code);
    j += ',';
    j += String((unsigned)e.a);
    j += ',';
    j += String((unsigned)e.b);
    j += ',';
    j += String((unsigned)e.c);
    j += ']';
  }
  j += "]}";
  server.send(200, "application/json", j);
}
