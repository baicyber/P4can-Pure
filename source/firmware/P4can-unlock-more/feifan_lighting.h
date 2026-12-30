// ─────────────────────────────────────────────────────────────
// 灯光功能（Lighting）—— 作者 v3.35.6「设置 → 灯光功能」整页移植
//
// 这一份是权威实现：算法全部来自作者的 lighting_reference_pure.h
// （逐字拷贝，未改动），适配层按本工程的 TX 闸门 / CAN 路由接线。
// 页面上的四项都在这里：
//
//   1) 自动驾驶时手动开远光  apForcedHighBeam
//      AP 中向前推一次杆开启，再推一次关闭。走 BODY 0x3E9 DAS 决策位，
//      不发 0x249 —— 发 0x249 会被灯光模块判成持续拨杆进而切近光。
//   2) 远光爆闪              highBeamStrobe
//      触发方式三选一（highTrig）：
//        0 = 三连（默认）：3 s 内快拉三次启动，再拉一次立即停；
//        1 = 长按（按住档）：拉住拨杆起闪，松手即停（不受时长档限制）；
//        2 = 二合一：短拉计入三连，按住超过 220 ms 转按住模式、松手停。
//      时长（highSec）：三连/二合一的三连档到点自动停；0 = 手动停止不限时。
//      频率（highHalf）：半周期 ms，40–250 可调，默认 70 ms（≈7.1 Hz）；60 ms = 8.3 Hz。
//   3) 后雾灯爆闪            rearFogStrobe
//      双击左滚轮（0x3C2 MUX1 d0 bit5-6 按压位）启动，再双击立即停。
//      时长（fogSec）：2–15 s，按 100 ms 半周期换算边沿数（秒数 × 10）。
//   4) 动态刹车灯            dynamicBrakeMode 0/1/2
//      0x145 / 0x39D 两路踏板信号，写 BODY 0x3E9 d2 bit6。
//
// 安全约束
//   · 所有发送都过 canTxBarrierMutex + epoch + 管理员挂起 + USB 被动 +
//     p4CanAllRunning，跟其他注入共用同一把闸门，不另开后门。
//   · 0x249 归有多主：爆闪占用时转向灯让位，用 lighting249OwnerPure 裁定。
//   · NVS 命名空间 features：lighting（作者位域）、lightingSec、highTrig、highHalf。
//     断电保持；新键缺省时回落到旧行为兼容值。
//   · 观察路径只读，不发任何帧；关闭时热路径只有一次 bool 判断。
// ─────────────────────────────────────────────────────────────
#pragma once
#include <Preferences.h>
#include "lighting_reference_pure.h"
#include "lighting_ambient_pure.h"
#include "ff_lab.h"
#include "text_format_pure.h"   // parseHttpBoolPure / HttpBoolPolicy（HTTP 参数解析）

// 盲区常亮模式下，信号触发后保持的时长：0x399 目标信号本身约 500ms TTL，
// 有时会出现帧间隙，保持 1.5s 可覆盖间隙，做到「警告期间常亮到结束」。
#define BLIND_ALERT_HOLD_MS 1500u

// 本文件在 web_api.h 顶部被包含，早于 web_api.h 里的 httpBoolArg 定义，
// 所以这里自己解析布尔参数，语义与 httpBoolArg 一致（严格别名）。
static inline bool ffLightHttpBool(const char *name, bool &out) {
  if (!server.hasArg(name)) return false;
  const String value = server.arg(name);
  return parseHttpBoolPure(value.c_str(), value.length(), out,
                           HttpBoolPolicy::StrictAliases);
}
static inline String ffLightHex2(uint8_t v) {
  const char *d = "0123456789ABCDEF";
  String s; s.reserve(2); s += d[(v >> 4) & 0xFu]; s += d[v & 0xFu]; return s;
}

// ── 可调参数范围与默认值 ─────────────────────────────────────
static constexpr uint8_t FF_LIGHT_TRIG_TRIPLE = 0u;   // 三连快拉（默认）
static constexpr uint8_t FF_LIGHT_TRIG_HOLD   = 1u;   // 长按（按住闪、松手停）
static constexpr uint8_t FF_LIGHT_TRIG_BOTH   = 2u;   // 二合一
static constexpr uint8_t FF_LIGHT_TRIG_MAX    = 2u;

static constexpr uint8_t FF_LIGHT_SEC_MIN    = 2u;
static constexpr uint8_t FF_LIGHT_SEC_MAX    = 15u;
static constexpr uint8_t FF_LIGHT_SEC_MANUAL = 0u;    // 仅远光：手动停止，不限时
static constexpr uint8_t FF_LIGHT_SEC_DEFAULT = 6u;

static constexpr uint32_t FF_LIGHT_HALF_MIN_MS     = 40u;   // ≈12.5 Hz
static constexpr uint32_t FF_LIGHT_HALF_MAX_MS     = 250u;  // 2.0 Hz
static constexpr uint32_t FF_LIGHT_HALF_DEFAULT_MS = 70u;   // ≈7.1 Hz
// 远光请求/释放占比（与 App 灯光页 highShare 字段一致，20-80，默认 50）
static constexpr uint8_t FF_LIGHT_SHARE_MIN = 20u;
static constexpr uint8_t FF_LIGHT_SHARE_MAX = 80u;

// 二合一档：按住多久才从「三连短拉」转成「按住模式」
static constexpr uint32_t FF_LIGHT_HOLD_ARM_MS = 220u;
// 后雾灯左滚轮双击：两次按压窗口 / 抖动间隔 / 需要次数
static constexpr uint32_t FF_LIGHT_FOG_PRESS_WINDOW_MS = 1000u;
static constexpr uint32_t FF_LIGHT_FOG_PRESS_GUARD_MS  = 90u;
static constexpr uint8_t  FF_LIGHT_FOG_PRESS_REQUIRED  = 2u;
// 后雾灯模板新鲜度与无模板放弃时限
static constexpr uint32_t FF_LIGHT_FOG_TEMPLATE_FRESH_MS = 1500u;
static constexpr uint32_t FF_LIGHT_FOG_STALL_MS          = 5000u;
// 0x249 模板新鲜度
static constexpr uint32_t FF_LIGHT_STALK_FRESH_MS = 300u;
// 后雾灯半周期固定 100 ms（时长换算：秒数 × 10 个边沿）
static constexpr uint32_t FF_LIGHT_FOG_HALF_MS = LIGHTING_REAR_FOG_HALF_PERIOD_MS;
// 远光爆闪同一电平的保活重发间隔
static constexpr uint32_t FF_LIGHT_HIGH_HOLD_RESEND_MS = 20u;
// 0x3C2 左滚轮按压位（d0 bit5-6）：idle=1，按下=2
static constexpr uint8_t FF_LIGHT_3C2_LEFT_PRESS_SHIFT = 5u;
static constexpr uint8_t FF_LIGHT_3C2_LEFT_PRESS_ON    = 2u;

// ── 运行态 ───────────────────────────────────────────────────
struct FfLightingTemplate {
  bool valid = false, sent = false;
  uint32_t ms = 0, sentMs = 0;
  uint8_t data[8] = {}, last[8] = {}, counter = 0;
};

struct FfLightingState {
  uint32_t epoch = 0;
  FfLightingTemplate stalk, body, vehicle;   // 0x249 / 0x3E9 / 0x273
  LightingAp1RunPure run = {};
  LightingAp1PushPure train = {};
  LightingDynHighPure dynamic = {};
  LightingBrakeSignalPure brake[2] = {};
  bool brakeSeen[2] = {}; uint32_t brakeMs[2] = {};
  uint8_t prevPush = 0;
  uint32_t carPushMs = 0, beam5Ms = 0, beam6Ms = 0;
  uint8_t beam5 = 0, beamD4 = 0, beam6 = 3;
  bool dynSent = false;
  uint32_t lastBodyAttempt = 0, lastStalkAttempt = 0, lastFogAttempt = 0;
  // AP 强制远光在线诊断（字段名对齐 Lx / Pure / No-Reboot /api/lighting）
  uint32_t ap3e9TxOk = 0;       // 0x3E9 强制远光决策帧成功发出次数
  uint32_t hbEdgeCount = 0;     // 识别到的远光拨杆 PUSH 边沿数
  uint32_t rearmCount = 0;      // 真实拨杆重新武装补发配额的次数
  uint32_t rearmFailCount = 0;  // 一轮补发配额用尽的次数
  uint32_t lastHbEdgeMs = 0;
  bool beamLitNow = false;      // 最近一次 0x3F5/0x3F6 报的灯态

  // 远光爆闪（三连 / 按住 / 二合一 + 可调时长与频率）
  LightingHs2Pure hs2 = {};
  LightingHsTriplePullPure hsGesture = {};
  uint8_t prevStalkDir = 0;
  uint32_t hs2LastTxMs = 0;
  bool highSent = false;      // 已发过至少一帧（用于 release 收尾）
  bool highLevel = false;     // 上一帧发的电平：true = PULL（亮）
  bool highRelease = false;   // 停闪后还欠一帧 IDLE 收尾
  bool highHeld = false;      // 当前处于「按住模式」（松手停、无视时长）
  bool holdPending = false;   // 二合一：按下未满按住阈值
  uint32_t holdPendingMs = 0;
  uint32_t highStartMs = 0;   // 本轮起闪时刻（时长到点停）

  // 后雾灯爆闪（双击左滚轮）
  bool fogBurst = false;      // 闪动进行中（fogEdges > 0）
  uint8_t fogEdges = 0;       // 剩余半周期边沿数
  bool fogOn = false;         // 上一帧电平：true = 后雾灯点亮
  bool fogRelease = false;    // 提前停止后还欠一帧灭灯收尾
  uint32_t fogNextMs = 0;
  uint32_t fogStallMs = 0;
  bool prevFogPress = false;  // 左滚轮按压状态（用于上升沿）
  uint8_t fogPressCount = 0;  // 双击进度
  uint32_t fogPressFirstMs = 0, fogPressLastMs = 0;
  bool fogPressWasActive = false;  // 这一串双击开始时是否正在闪（决定关还是开）

  // 转向氛围灯（0x679 模板 / 转向灯相位 / 回显过滤 / 接管状态）
  bool ambCarValid = false;
  uint32_t ambCarMs = 0;
  uint8_t ambCar[7] = {};
  LightingAmbientPhasePure ambPhase2 = {}, ambPhase3 = {};
  bool ambLastValid = false;
  uint32_t ambLastMs = 0, ambTxMs = 0;
  uint8_t ambLast[7] = {};
  bool ambPrevValid = false;
  uint8_t ambPrev[7] = {};
  bool ambCarPending = false;
  uint8_t ambCarSig[5] = {};
  bool ambCarSigValid = false;
  bool ambOverride = false;
  uint8_t ambFrozen[7] = {};
  uint8_t ambRestore[7] = {};
  bool ambRestoreValid = false;
  uint32_t ambCarEventMs = 0, ambCarHandledMs = 0;
  uint32_t ambRxAnyMs = 0, ambRxIntervalMs = 0;
  uint32_t blindAlertUntilMs = 0;  // 盲区警告保持到（常亮模式下信号消失后继续亮到警告结束）
  uint8_t ambBrightPeak = 200, ambCarD4 = 0;
};

static portMUX_TYPE ffLightMux = portMUX_INITIALIZER_UNLOCKED;
static FfLightingState ffLight;

static bool ffLightAp = false;          // apForcedHighBeam
static bool ffLightStrobe = false;      // highBeamStrobe（授权开关）
static bool ffLightRearFog = false;     // rearFogStrobe（授权开关）
static uint8_t ffLightBrakeMode = 0;    // 0/1/2
static uint8_t ffLightHighTrig = FF_LIGHT_TRIG_TRIPLE;
static uint8_t ffLightHighSec = FF_LIGHT_SEC_DEFAULT;
static uint8_t ffLightFogSec = FF_LIGHT_SEC_DEFAULT;
static uint32_t ffLightHighHalfMs = FF_LIGHT_HALF_DEFAULT_MS;
static uint32_t ffLightTxOk = 0, ffLightTxFail = 0, ffLightTxSkip = 0;

// 转向氛围灯设置（独立 NVS 键 ambBlink / ambTune / ambAlt，布局与 no-reboot 相同）
static bool ffLightAmbEnabled = false;
static uint8_t ffLightAmbPreset = 5u;      // 1-7，默认红
static uint8_t ffLightAmbMode = 0u;        // 0=单色呼吸 1=双色交替
static uint8_t ffLightAmbColor2 = 0u;      // 交替色2：0=车机当前色 1-7=预设
static uint8_t ffLightAmbHi = 255u, ffLightAmbLo = 0u, ffLightAmbRate = 100u;
static uint32_t ffLightAmbTxOk = 0, ffLightAmbTxFail = 0;
static uint8_t ffLightHighShare = 50u;
// 盲区提醒氛围灯颜色：默认原琥珀色 (255,104,8)，可由 App 灯光页自定义。
// 独立 NVS key「ambBlind」，不动 ambBlink/ambAlt/ambTune 位域。
static uint8_t ffLightBlindR = 255u, ffLightBlindG = 104u, ffLightBlindB = 8u;
// 盲区提醒亮度（32-255，默认 255 = App 滑块拉满最亮）与常亮开关。
// 关键：0x679 d4 直接写 255 可能被当成 SNA 降级成暗光/不亮，所以写帧时仍做帧级
// 钳制，但钳到「车机已验证上限 ambBrightPeak」——它会跟随车机真帧学到的真实最亮
// 值（缺省 200、上限 254，排除 255=SNA），不再把亮度压死在 160/200。
// 独立 NVS key「ambBlindCfg」，与 ambBlind(颜色) 分开，互不影响。
static uint8_t ffLightBlindLevel = 255u;
static bool ffLightBlindSteady = true;

// ── AP 门控：和作者一样，缺 DAS 时间戳一律关闭 ──────────────
static bool ffLightApGate(uint32_t now) {
  portENTER_CRITICAL(&stateMux);
  const bool ap = gateAPActive, valid = dasAutopilotStateValid;
  const uint8_t state = dasAutopilotState4;
  const uint32_t ms = lastDASStatusMillis;
  portEXIT_CRITICAL(&stateMux);
  return lightingApGateActivePure(ap, valid, state, ms, now);
}

// ── NVS：features ───────────────────────────────────────────
// 位分配沿用作者 config：bit0 AP 远光，bit1..2 动态刹车档位，
// bit6 后雾灯（cfg7 bit6），bit7 频闪标记位（我们自己留的）。
static void ffLightLoad() {
  Preferences p;
  uint32_t raw = 0, secs = 0, trig = FF_LIGHT_TRIG_TRIPLE;
  uint32_t half = FF_LIGHT_HALF_DEFAULT_MS;
  uint32_t amb = 0, tune = 0, alt = 0, share = 50, blind = 0, blindCfg = 0;
  if (p.begin("features", true)) {
    raw = p.getUInt("lighting", 0);
    secs = p.getUInt("lightingSec", 0);
    trig = p.getUInt("highTrig", FF_LIGHT_TRIG_TRIPLE);
    half = p.getUInt("highHalf", FF_LIGHT_HALF_DEFAULT_MS);
    amb = p.getUInt("ambBlink", 0);
    tune = p.getUInt("ambTune", 0);
    alt = p.getUInt("ambAlt", 0);
    share = p.getUInt("highShare", 50);
    blind = p.getUInt("ambBlind", 0);
    blindCfg = p.getUInt("ambBlindCfg", 0);
    p.end();
  }
  ffLightAp        = (raw & 0x01u) != 0u;
  ffLightBrakeMode = (uint8_t)((raw >> 1) & 0x03u);
  if (ffLightBrakeMode > 2u) ffLightBrakeMode = 0;
  ffLightRearFog   = (raw & 0x40u) != 0u;
  ffLightStrobe    = (raw & 0x80u) != 0u;

  ffLightHighSec = FF_LIGHT_SEC_DEFAULT;
  ffLightFogSec  = FF_LIGHT_SEC_DEFAULT;
  if (secs != 0u) {
    const uint8_t h = (uint8_t)(secs & 0xFFu);
    const uint8_t f = (uint8_t)((secs >> 8) & 0xFFu);
    if (h == FF_LIGHT_SEC_MANUAL || (h >= FF_LIGHT_SEC_MIN && h <= FF_LIGHT_SEC_MAX))
      ffLightHighSec = h;
    if (f >= FF_LIGHT_SEC_MIN && f <= FF_LIGHT_SEC_MAX) ffLightFogSec = f;
  }
  ffLightHighTrig = (trig <= FF_LIGHT_TRIG_MAX) ? (uint8_t)trig : FF_LIGHT_TRIG_TRIPLE;
  ffLightHighHalfMs = (half >= FF_LIGHT_HALF_MIN_MS && half <= FF_LIGHT_HALF_MAX_MS)
      ? half : FF_LIGHT_HALF_DEFAULT_MS;

  // 氛围灯：独立键，缺省关 / 红色 / 单色呼吸
  ffLightAmbEnabled = false; ffLightAmbPreset = 5u;
  if ((amb & ~0x11Fu) == 0u && (amb & 0x100u) != 0u) {
    ffLightAmbEnabled = (amb & 1u) != 0u;
    const uint8_t preset = (uint8_t)((amb >> 1) & 7u);
    ffLightAmbPreset = lightingAmbientPresetValidPure(preset) ? preset : 5u;
  }
  ffLightAmbHi = 255u; ffLightAmbLo = 0u; ffLightAmbRate = 100u;
  if ((tune & 0x1000000u) != 0u) {
    const uint8_t hi = (uint8_t)(tune & 0xFFu);
    const uint8_t lo = (uint8_t)((tune >> 8) & 0xFFu);
    const uint8_t rate = (uint8_t)((tune >> 16) & 0xFFu);
    if (hi > lo && lo <= 128u &&
        rate >= LIGHTING_AMBIENT_RATE_MIN && rate <= LIGHTING_AMBIENT_RATE_MAX) {
      ffLightAmbHi = hi; ffLightAmbLo = lo; ffLightAmbRate = rate;
    }
  }
  bool altValid = false;
  ffLightAmbMode = 0u; ffLightAmbColor2 = 0u;
  if ((alt & 0x100u) != 0u) {
    altValid = true;
    ffLightAmbMode = (alt & 1u) ? 1u : 0u;
    const uint8_t color2 = (uint8_t)((alt >> 1) & 7u);
    ffLightAmbColor2 = color2 <= LIGHTING_AMBIENT_PRESET_COUNT ? color2 : 0u;
  }
  if (!altValid) ffLightAmbMode = (amb & 0x10u) ? 1u : 0u;
  ffLightHighShare = (share >= FF_LIGHT_SHARE_MIN && share <= FF_LIGHT_SHARE_MAX)
      ? (uint8_t)share : 50u;
  // 盲区提醒颜色：独立 key ambBlind，0x1000000 标记有效；缺省琥珀 255,104,8。
  ffLightBlindR = 255u; ffLightBlindG = 104u; ffLightBlindB = 8u;
  if ((blind & 0x1000000u) != 0u) {
    ffLightBlindR = (uint8_t)(blind & 0xFFu);
    ffLightBlindG = (uint8_t)((blind >> 8) & 0xFFu);
    ffLightBlindB = (uint8_t)((blind >> 16) & 0xFFu);
  }
  // 盲区亮度/常亮：独立 key ambBlindCfg，高 24 位=有效标记，低 8 位=亮度，bit8=常亮。
  // 缺省亮度 255（滑块拉满，写帧时钳到车机真实上限）、常亮开；老设备无此 key 保持最亮档。
  ffLightBlindLevel = 255u; ffLightBlindSteady = true;
  if ((blindCfg & 0x1000000u) != 0u) {
    const uint8_t lv = (uint8_t)(blindCfg & 0xFFu);
    ffLightBlindLevel = (lv < 32u) ? 255u : lv;
    ffLightBlindSteady = (blindCfg & 0x100u) != 0u;
  }
}

// P0-5：灯光配置 NVS 写盘（Flash 擦写 + 回读）不得持有 canTxBarrierMutex。
// 用独立互斥量串行化配置写盘，仅在更新内存态时短暂获取 canTxBarrierMutex，
// 避免慢速 flash 操作卡住 CAN 发送屏障（0x331 补发 / 灯光 / BUS OFF 恢复）。
static SemaphoreHandle_t ffLightNvsMutex = nullptr;
static inline bool ffLightNvsTake(TickType_t wait) {
  if (!ffLightNvsMutex) ffLightNvsMutex = xSemaphoreCreateMutex();
  return ffLightNvsMutex && xSemaphoreTake(ffLightNvsMutex, wait) == pdTRUE;
}
static inline void ffLightNvsGive() {
  if (ffLightNvsMutex) xSemaphoreGive(ffLightNvsMutex);
}

// 只写一个独立 NVS 键（features 命名空间），成功返回 true。
static bool ffLightPutUInt(const char *key, uint32_t value) {
  if (!ffLightNvsTake(pdMS_TO_TICKS(1000))) return false;
  Preferences p;
  bool saved = false;
  if (p.begin("features", false)) {
    saved = p.putUInt(key, value) == sizeof(uint32_t) && p.getUInt(key, 0) == value;
    p.end();
  }
  ffLightNvsGive();
  return saved;
}

// 只写氛围灯开关/预设（ambBlink）。模式唯一真源是 ambAlt，不写进这里。
static bool ffLightAmbientSave(bool enabled, uint8_t preset) {
  if (!lightingAmbientPresetValidPure(preset)) return false;
  if (!ffLightNvsTake(pdMS_TO_TICKS(1000))) return false;
  Preferences p; bool saved = false;
  const uint32_t value = 0x100u | (enabled ? 1u : 0u) | ((uint32_t)preset << 1);
  if (p.begin("features", false)) {
    saved = p.putUInt("ambBlink", value) == sizeof(uint32_t) &&
            p.getUInt("ambBlink", 0u) == value;
    p.end();
  }
  if (saved && canTxBarrierMutex &&
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    portENTER_CRITICAL(&ffLightMux);
    ffLightAmbEnabled = enabled; ffLightAmbPreset = preset;
    if (!enabled) {
      ffLight.ambPhase2.timing = false;
      ffLight.ambPhase3.timing = false;
      ffLight.ambCarPending = false;
    }
    portEXIT_CRITICAL(&ffLightMux);
    xSemaphoreGive(canTxBarrierMutex);
  } else saved = false;
  ffLightNvsGive();
  return saved;
}

// 只写呼吸三参数（最亮 / 熄灭亮度 / 频率百分比），独立键 ambTune。
static bool ffLightAmbientTuneSave(uint8_t hi, uint8_t lo, uint8_t rate) {
  if (lo > 128u || rate < LIGHTING_AMBIENT_RATE_MIN ||
      rate > LIGHTING_AMBIENT_RATE_MAX || hi <= lo) return false;
  if (!ffLightNvsTake(pdMS_TO_TICKS(1000))) return false;
  Preferences p; bool saved = false;
  const uint32_t value = 0x1000000u | (uint32_t)hi |
      ((uint32_t)lo << 8) | ((uint32_t)rate << 16);
  if (p.begin("features", false)) {
    saved = p.putUInt("ambTune", value) == sizeof(uint32_t) &&
            p.getUInt("ambTune", 0u) == value;
    p.end();
  }
  if (saved && canTxBarrierMutex &&
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    portENTER_CRITICAL(&ffLightMux);
    ffLightAmbHi = hi; ffLightAmbLo = lo; ffLightAmbRate = rate;
    portEXIT_CRITICAL(&ffLightMux);
    xSemaphoreGive(canTxBarrierMutex);
  } else saved = false;
  ffLightNvsGive();
  return saved;
}

// 只写交替模式与颜色2（0=车机当前色 1-7=预设），独立键 ambAlt。
static bool ffLightAmbientAltSave(uint8_t mode, uint8_t color2) {
  if (mode > 1u || color2 > LIGHTING_AMBIENT_PRESET_COUNT) return false;
  if (!ffLightNvsTake(pdMS_TO_TICKS(1000))) return false;
  Preferences p; bool saved = false;
  const uint32_t value = 0x100u | (mode ? 1u : 0u) | ((uint32_t)color2 << 1);
  if (p.begin("features", false)) {
    saved = p.putUInt("ambAlt", value) == sizeof(uint32_t) &&
            p.getUInt("ambAlt", 0u) == value;
    p.end();
  }
  if (saved && canTxBarrierMutex &&
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    portENTER_CRITICAL(&ffLightMux);
    ffLightAmbMode = mode; ffLightAmbColor2 = color2;
    // 模式/颜色2 变化后强制下一帧带 announce=1，执行器才会锁存新颜色。
    ffLight.ambLastValid = false; ffLight.ambPrevValid = false;
    ffLight.ambCarPending = false;
    portEXIT_CRITICAL(&ffLightMux);
    xSemaphoreGive(canTxBarrierMutex);
  } else saved = false;
  ffLightNvsGive();
  return saved;
}

// 只写盲区提醒颜色（RGB），独立 key ambBlind。
static bool ffLightBlindColorSave(uint8_t r, uint8_t g, uint8_t b) {
  const uint32_t value = 0x1000000u | (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
  if (!ffLightPutUInt("ambBlind", value)) return false;
  if (!canTxBarrierMutex ||
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  portENTER_CRITICAL(&ffLightMux);
  ffLightBlindR = r; ffLightBlindG = g; ffLightBlindB = b;
  portEXIT_CRITICAL(&ffLightMux);
  xSemaphoreGive(canTxBarrierMutex);
  return true;
}
// 只写盲区亮度/常亮（独立 key ambBlindCfg）。
static bool ffLightBlindCfgSave(uint8_t level, bool steady) {
  if (level < 32u) level = 32u;
  const uint32_t value = 0x1000000u | ((steady ? 1u : 0u) << 8) | (uint32_t)level;
  if (!ffLightPutUInt("ambBlindCfg", value)) return false;
  if (!canTxBarrierMutex ||
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  portENTER_CRITICAL(&ffLightMux);
  ffLightBlindLevel = level; ffLightBlindSteady = steady;
  portEXIT_CRITICAL(&ffLightMux);
  xSemaphoreGive(canTxBarrierMutex);
  return true;
}

static bool ffLightHighShareSave(uint8_t share) {
  if (share < FF_LIGHT_SHARE_MIN || share > FF_LIGHT_SHARE_MAX) return false;
  if (!ffLightNvsTake(pdMS_TO_TICKS(1000))) return false;
  Preferences p; bool saved = false;
  if (p.begin("features", false)) {
    saved = p.putUInt("highShare", share) == sizeof(uint32_t) &&
            p.getUInt("highShare", 0u) == share;
    p.end();
  }
  if (saved && canTxBarrierMutex &&
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    portENTER_CRITICAL(&ffLightMux);
    ffLightHighShare = share;
    portEXIT_CRITICAL(&ffLightMux);
    xSemaphoreGive(canTxBarrierMutex);
  } else saved = false;
  ffLightNvsGive();
  return saved;
}

// 以下 *Locked 助手要求调用方已持有 ffLightMux。
static void ffLightStopHighLocked(FfLightingState &s, bool oweRelease) {
  if (oweRelease && s.highSent && s.highLevel) s.highRelease = true;
  lightingHs2DisarmPure(s.hs2);
  lightingHsTriplePullResetPure(s.hsGesture);
  s.highHeld = false;
  s.holdPending = false;
  s.highStartMs = 0;
}

static void ffLightClearHighLocked(FfLightingState &s) {
  lightingHs2DisarmPure(s.hs2);
  lightingHsTriplePullResetPure(s.hsGesture);
  s.highHeld = false;
  s.holdPending = false;
  s.highRelease = false;
  s.highSent = false;
  s.highLevel = false;
  s.highStartMs = 0;
}

static void ffLightArmHighLocked(FfLightingState &s, uint32_t now, bool hold) {
  lightingHs2ArmAtPure(s.hs2, now ? now : 1u);
  s.highRelease = false;
  s.highSent = false;
  s.highLevel = false;
  s.highHeld = hold;
  s.holdPending = false;
  s.highStartMs = now ? now : 1u;
  if (hold) lightingHsTriplePullResetPure(s.hsGesture);
  s.hs2LastTxMs = 0u;
}

static void ffLightStopFogLocked(FfLightingState &s, uint32_t now) {
  s.fogEdges = 0;
  s.fogBurst = false;
  s.fogStallMs = 0;
  if (s.fogOn) { s.fogRelease = true; s.fogNextMs = now; }
}

static void ffLightFireFogLocked(FfLightingState &s, uint32_t now) {
  if (!ffLightRearFog) return;
  // 100 ms 半周期 => 每秒 10 个边沿；2–15 s => 20–150 个边沿
  const uint32_t edges = (uint32_t)ffLightFogSec * 10u;
  s.fogEdges = (uint8_t)(edges > 250u ? 250u : edges);
  s.fogBurst = true;
  s.fogRelease = false;
  s.fogOn = false;
  s.fogNextMs = now;
  s.fogStallMs = 0;
}

static bool ffLightSave() {
  if (!ffLightNvsTake(pdMS_TO_TICKS(1000))) return false;
  const uint32_t value = 0x100u
      | (ffLightAp ? 0x01u : 0u)
      | ((uint32_t)ffLightBrakeMode << 1)
      | (ffLightRearFog ? 0x40u : 0u)
      | (ffLightStrobe ? 0x80u : 0u);
  Preferences p; bool saved = false;
  if (p.begin("features", false)) {
    saved = p.putUInt("lighting", value) == sizeof(uint32_t)
         && p.getUInt("lighting", 0) == value;
    p.end();
  }
  if (saved && canTxBarrierMutex &&
      xSemaphoreTake(canTxBarrierMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    portENTER_CRITICAL(&ffLightMux);
    if (!ffLightAp) { ffLight.run = {}; ffLight.train = {}; }
    if (!ffLightStrobe) ffLightClearHighLocked(ffLight);
    if (!ffLightRearFog) {
      ffLight.fogBurst = false; ffLight.fogEdges = 0; ffLight.fogRelease = false;
      ffLight.fogOn = false; ffLight.fogStallMs = 0;
      ffLight.fogPressCount = 0; ffLight.fogPressWasActive = false;
    }
    lightingDynHighResetPure(ffLight.dynamic);
    portEXIT_CRITICAL(&ffLightMux);
    xSemaphoreGive(canTxBarrierMutex);
  } else saved = false;
  ffLightNvsGive();
  return saved;
}

// ── 观察：三路 CAN 都喂进来 ─────────────────────────────────
static void ffLightingObserve(uint8_t bus, uint16_t id, uint8_t dlc,
                              const uint8_t *data, uint32_t epoch, uint32_t ms) {
  if (!data || dlc > 8u || id > 0x7FFu || epoch == 0u) return;
  const bool ap = ffLightApGate(ms);
  portENTER_CRITICAL(&ffLightMux);
  auto &s = ffLight;
  if (s.epoch != epoch) { s = FfLightingState{}; s.epoch = epoch; }

  // 刹车：两路 CHASSIS，分别锁存再合并
  if (bus == P4_CHASSIS && ((id == LIGHTING_ID_ESP_STATUS && dlc == 8u) ||
                            (id == LIGHTING_ID_IBST_STATUS && dlc == 5u))) {
    const uint8_t i = (id == LIGHTING_ID_ESP_STATUS) ? 0u : 1u;
    s.brake[i] = (i == 0) ? lightingDecodeBrake145Pure(data, dlc)
                          : lightingDecodeBrake39DPure(data, dlc);
    s.brakeMs[i] = ms; s.brakeSeen[i] = true;
  }

  if (bus == P4_BODY) {
    // 转向灯两组灯：抓包无法证明哪个 ID 对应哪一侧，两个相位都独立喂。
    if (id == 0x3E2u && dlc >= 1u)
      lightingAmbientPhaseObservePure(s.ambPhase2, (data[0] & 0x10u) != 0u, ms);
    if (id == 0x3E3u && dlc >= 1u)
      lightingAmbientPhaseObservePure(s.ambPhase3, (data[0] & 0x10u) != 0u, ms);

    // 车机氛围灯 0x679：自己发的帧会回环，回显判定比较 d1-d5（RGB+亮度+模式）。
    if (id == 0x679u && dlc == 7u) {
      // 车机在不在推：把「我们自己发出去的回环」排除掉（逐字节等于上一帧发出的内容）。
      if (!(s.ambLastValid && memcmp(data + 1, s.ambLast + 1, 6) == 0)) {
        if (s.ambRxAnyMs != 0u) s.ambRxIntervalMs = ms - s.ambRxAnyMs;
        s.ambRxAnyMs = ms;
      }
      const bool recentLast = s.ambLastValid &&
          uint32_t(ms - s.ambLastMs) < LIGHTING_AMBIENT_ECHO_WINDOW_MS &&
          memcmp(data + 1, s.ambLast + 1, 5) == 0;
      const bool recentPrev = s.ambPrevValid &&
          uint32_t(ms - s.ambLastMs) < LIGHTING_AMBIENT_ECHO_WINDOW_MS &&
          memcmp(data + 1, s.ambPrev + 1, 5) == 0;
      const bool echo = recentLast || recentPrev;
      if (!echo) {
        // 记录车机实际用过的亮度范围，作为我们写入 d4 的安全上限。
        // 上限 254（排除 255=SNA），不再人为压死在 200：车机推过 220/240 等更亮
        // 档位时，盲区提醒的钳制上限也跟着顶上去，避免「调到最亮还比车机暗」。
        s.ambCarD4 = data[4];
        if (data[4] > s.ambBrightPeak && data[4] <= 254u) s.ambBrightPeak = data[4];
        // 始终记下最近的车机原色：闪烁结束要还这一帧。
        memcpy(s.ambRestore, data, 7); s.ambRestoreValid = true;
        // 接管期间模板冻结，不再跟着车机的音乐节奏改结构/亮度上限。
        if (!s.ambOverride) {
          memcpy(s.ambCar, data, 7); s.ambCarMs = ms; s.ambCarValid = true;
        }
        s.ambCarEventMs = ms;
        // 只有车机 0x679 的内容真正变化才算新事件，避免音潮律动下 10 ms 泛洪。
        const bool sigChanged = !s.ambCarSigValid || memcmp(data + 1, s.ambCarSig, 5) != 0;
        if (sigChanged) {
          memcpy(s.ambCarSig, data + 1, 5); s.ambCarSigValid = true;
          if (s.ambOverride) s.ambCarPending = true;
        }
      }
    }

    // 远光反馈（只读）
    if (id == 0x3F5u && dlc >= 5u) {
      s.beam5 = lightingHighBeamControlStatePure(data);
      s.beamD4 = data[4]; s.beam5Ms = ms;
    }
    if (id == 0x3F6u && dlc >= 1u) {
      s.beam6 = lightingHighBeamLeftStatusPure(data); s.beam6Ms = ms;
    }

    // 0x249：AP 远光 + 爆闪共用。先判自回波，再喂手势状态机。
    if (id == LIGHTING_ID_LEFTSTALK && dlc == 4u) {
      auto &t = s.stalk;
      const bool echo = t.sent && (uint32_t)(ms - t.sentMs) < LIGHTING_249_SELF_ECHO_MS
          && ((data[1] & 0xF0u) == (t.last[1] & 0xF0u))
          && data[2] == t.last[2] && data[3] == t.last[3];
      const bool checksum = data[0] == leftStalkChecksumPure(data, data[1] & 15u);
      if (!echo && checksum) {
        t.valid = true; t.ms = ms;
        memcpy(t.data, data, dlc);
        if (s.train.left == 0u) t.counter = data[1] & 15u;

        const uint8_t dir = lightingStalkDirPure(data);
        const bool wasPull = (s.prevStalkDir == LIGHTING_249_HIGH_BEAM_PULL);
        const bool pullEdge = (dir == LIGHTING_249_HIGH_BEAM_PULL) && !wasPull;
        const bool releaseEdge = wasPull && (dir != LIGHTING_249_HIGH_BEAM_PULL);
        s.prevStalkDir = dir;

        // 远光爆闪：按所选触发方式喂手势
        if (ffLightStrobe && dir == LIGHTING_249_HIGH_BEAM_PUSH) {
          // 往外推（PUSH）立即让位，安全路径（作者原行为）
          ffLightStopHighLocked(s, true);
        } else if (ffLightStrobe) {
          const bool armed = lightingHs2RunningPure(s.hs2);
          if (ffLightHighTrig == FF_LIGHT_TRIG_HOLD) {
            // 长按档：按住起闪，松手即停
            if (pullEdge) ffLightArmHighLocked(s, ms, true);
            else if (releaseEdge && armed) ffLightStopHighLocked(s, true);
          } else {
            // 三连 / 二合一：短拉计入三连
            if (ffLightHighTrig == FF_LIGHT_TRIG_BOTH) {
              if (pullEdge) { s.holdPending = true; s.holdPendingMs = ms; }
              if (releaseEdge) {
                s.holdPending = false;
                if (s.highHeld && armed) ffLightStopHighLocked(s, true);
              }
            }
            if (!(ffLightHighTrig == FF_LIGHT_TRIG_BOTH && s.highHeld && armed)) {
              const int8_t act = lightingHsGestureFeedPure(
                  s.hsGesture, ms, pullEdge, armed, s.hs2.armedAtMs);
              if (act == LIGHTING_HS_ACTION_ARM) ffLightArmHighLocked(s, ms, false);
              else if (act == LIGHTING_HS_ACTION_DISARM) ffLightStopHighLocked(s, true);
            }
          }
        }

        // AP 远光：PUSH 上升沿切换
        const bool pushEdge = (dir == LIGHTING_249_HIGH_BEAM_PUSH)
                           && (s.prevPush != LIGHTING_249_HIGH_BEAM_PUSH);
        // quiet 只挡「我们自己的补发列车还在总线上」那段回显雾霾。
        // 旧写法用最后一次发送时刻算长窗口，而补发每 300 ms 就重启一轮 ——
        // 窗口永远不会过期，用户每一次真实拨杆都被吞掉，表现就是
        // 「能开、关不掉，想再开也没反应」。改成按列车起点算：
        // 4 帧 × 10 ms + 100 ms 沉降，之后立刻把拨杆交还给车主。
        const bool quiet = s.train.lastTrainMs == 0u ||
            uint32_t(ms - s.train.lastTrainMs) >=
                ((uint32_t)LIGHTING_AP1_PUSH_FRAMES * LIGHTING_AP1_PUSH_SPACING_MS +
                 LIGHTING_AP1_CAR_PUSH_SETTLE_MS);
        if (pushEdge) { s.hbEdgeCount++; s.lastHbEdgeMs = ms ? ms : 1u; }
        const bool wasRunning = s.run.running;
        const bool nowRunning = lightingAp1RunStepPure(s.run, ffLightAp && ap &&
            activeTurnSignalVariant == TURN_SIGNAL_STALK, pushEdge, quiet, ms);
        // 一次真实拨杆把灯拉起来，就把补发配额重新给满。旧 spent 一旦置位
        // 只能等灯亮复位，灯本来就不亮时等于永久放弃 —— 搬 Lx 的 rearm 到这里。
        if (pushEdge && nowRunning && !wasRunning) {
          s.train.spent = false; s.train.attempts = 0u; s.train.lastTrainMs = 0u;
          s.rearmCount++;
        }
        s.prevPush = dir;
        if (dir == LIGHTING_249_HIGH_BEAM_PUSH) s.carPushMs = ms;
      }
    }

    // 0x3E9：AP 远光/动态刹车灯模板
    if (id == LIGHTING_ID_DAS_BODY && dlc == 8u) {
      auto &t = s.body;
      const bool echo = t.sent && (uint32_t)(ms - t.sentMs) < LIGHTING_3E9_SELF_ECHO_MS
          && memcmp(data, t.last, 6) == 0;
      if (!echo && data[7] == teslaAdditiveChecksumPure(LIGHTING_ID_DAS_BODY, data)) {
        t.valid = true; t.ms = ms; memcpy(t.data, data, 8);
        t.counter = data[6] >> 4;
      }
    }

    // 0x3C2 MUX1：后雾灯左滚轮双击 + 左滚轮按压位观察
    if (id == LIGHTING_ID_VCLEFT_SWITCH && dlc >= 8u &&
        (uint8_t)(data[LIGHTING_3C2_MUX_BYTE] & 0x03u) == LIGHTING_3C2_MUX1) {
      const uint8_t btn = (uint8_t)((data[0] >> FF_LIGHT_3C2_LEFT_PRESS_SHIFT) & 0x03u);
      const bool pressed = (btn == FF_LIGHT_3C2_LEFT_PRESS_ON);
      const bool rise = pressed && !s.prevFogPress;
      s.prevFogPress = pressed;
      if (!ffLightRearFog) {
        s.fogPressCount = 0;
        s.fogPressWasActive = false;
      } else if (rise) {
        if (s.fogPressCount > 0u &&
            (uint32_t)(ms - s.fogPressLastMs) < FF_LIGHT_FOG_PRESS_GUARD_MS) {
          // 连击抖动：忽略
        } else {
          if (s.fogPressCount == 0u ||
              (uint32_t)(ms - s.fogPressFirstMs) > FF_LIGHT_FOG_PRESS_WINDOW_MS) {
            s.fogPressCount = 1u;
            s.fogPressFirstMs = ms;
            // 双击串起点快照：起点就在闪 → 这一串意图是「停」
            s.fogPressWasActive = s.fogBurst || s.fogRelease;
          } else {
            ++s.fogPressCount;
          }
          s.fogPressLastMs = ms;
          if (s.fogPressCount >= FF_LIGHT_FOG_PRESS_REQUIRED) {
            s.fogPressCount = 0;
            const bool activeNow = s.fogBurst || s.fogRelease;
            if (activeNow) ffLightStopFogLocked(s, ms);
            else if (!s.fogPressWasActive) ffLightFireFogLocked(s, ms);
            s.fogPressWasActive = false;
          }
        }
      }
    }

    // 0x273：后雾灯爆闪模板（车身发，500 ms 周期）
    if (id == LIGHTING_ID_VEHICLE_CONTROL && dlc >= 3u) {
      auto &t = s.vehicle;
      t.valid = true; t.ms = ms; memcpy(t.data, data, dlc);
    }
  }
  portEXIT_CRITICAL(&ffLightMux);
}


// 兼容旧 /api/feifan/config 的 q1a/q1b：转发到新灯光开关。
static bool ffLightingSetStrobe(bool on) {
  ffLightStrobe = on;
  if (!on) {
    portENTER_CRITICAL(&ffLightMux);
    ffLightClearHighLocked(ffLight);
    portEXIT_CRITICAL(&ffLightMux);
  }
  return ffLightSave();
}
static bool ffLightingSetHighBeam(bool on) {
  ffLightAp = on;
  if (!on) { portENTER_CRITICAL(&ffLightMux);
             ffLight.run = {}; ffLight.train = {};
             portEXIT_CRITICAL(&ffLightMux); }
  return ffLightSave();
}

// 判断 0x249 当前归谁：爆闪 > AP 远光补发 > 无
static inline uint8_t ffLight249Owner(const FfLightingState &s) {
  return lighting249OwnerPure(lightingHs2RunningPure(s.hs2) || s.highRelease, false,
                              s.train.left != 0u);
}

// 给自动转向灯让位用：爆闪/AP 补发正在占用 0x249 时为 true。
// 加锁读，供 CAN 接收任务跨任务安全调用。
static inline bool ffLightStrobeOwns249() {
  portENTER_CRITICAL(&ffLightMux);
  const uint8_t owner = ffLight249Owner(ffLight);
  portEXIT_CRITICAL(&ffLightMux);
  return owner == LIGHTING_249_OWNER_STROBE || owner == LIGHTING_249_OWNER_AP1;
}

// 方波电平：按墙钟翻转 + 相位对齐（不累积漂移、漏拍能补回来），
// 半周期取可调的 ffLightHighHalfMs（40–250 ms），不再写死 70 ms。
// 必须传真实引用（会推进 s 的状态）。
static inline bool ffLightHs2Level(LightingHs2Pure &s, uint32_t now) {
  if (!s.armed) return false;
  if (s.lastEdgeMs == 0u) {
    s.lastEdgeMs = now ? now : 1u;
    s.pull = true;
    return true;
  }
  const uint32_t half = ffLightHighHalfMs ? ffLightHighHalfMs : FF_LIGHT_HALF_DEFAULT_MS;
  const uint32_t elapsed = (uint32_t)(now - s.lastEdgeMs);
  if (elapsed >= half) {
    const uint32_t steps = elapsed / half;
    if (steps & 1u) s.pull = !s.pull;          // 跳了奇数拍才真正换电平
    s.lastEdgeMs = now - (elapsed % half);     // 对齐真实相位，不累积漂移
  }
  return s.pull;
}


// 生成下一帧氛围闪（0x679）。调用方持有 ffLightMux 与 TX 屏障；帧在解锁后发送。
// 单色呼吸：RGB 永远是要选的颜色，只有亮度随转向灯周期起伏；
// 车机每次推 0x679（音潮律动）都在下一 tick 回发，防止原色漏出来；
// 退出时只还一帧最近的车机原色，之后完全交还车机。
// 盲区提醒（alert）是独立安全功能，可自定义颜色/亮度/常亮，且优先于车机高速流。
static bool ffLightAmbientStepLocked(FfLightingState &s, uint32_t now, CanFrame &out, bool alert) {
  const bool templateFresh = s.ambCarValid &&
      uint32_t(now - s.ambCarMs) <= LIGHTING_AMBIENT_TEMPLATE_MAX_AGE_MS;
  bool active = false;
  if (ffLightAmbEnabled && (s.ambOverride || templateFresh)) {
    active = lightingAmbientPhaseActivePure(s.ambPhase2, now) ||
             lightingAmbientPhaseActivePure(s.ambPhase3, now);
  }
  uint8_t frame[7];
  // 常亮模式：盲区信号触发后保持 BLIND_ALERT_HOLD_MS，期间即使 0x399 目标信号
  // 间歇丢失也继续亮，直到警告结束，避免氛围灯随雷达帧忽明忽暗。
  const bool rawAlert = alert;
  if (rawAlert) s.blindAlertUntilMs = now + BLIND_ALERT_HOLD_MS;
  if (ffLightBlindSteady) alert = rawAlert ||
      (s.blindAlertUntilMs != 0u && (int32_t)(now - s.blindAlertUntilMs) < 0);
  // 盲区提醒是独立安全功能：只要拿到过一次车机 0x679 模板（ambOverride /
  // templateFresh / ambRestoreValid）就能构造帧，不必要求 30 s 内新鲜。
  // 车机停在 500 ms 周期或短暂静默时，0x399 盲区目标依然要点亮氛围灯；
  // 只有完全没见过 0x679 模板时才不注入，避免盲发破坏 d0/d6 语义。
  const bool alertHasTemplate = alert && (s.ambOverride || templateFresh || s.ambRestoreValid);
  if (alert && !alertHasTemplate) return false;
  alert = alertHasTemplate;
  if (!active && !alert) {
    if (!s.ambOverride) return false;
    // 转向灯结束或功能关闭：还一帧最近的车机原色，交还控制权。
    if (uint32_t(now - s.ambTxMs) < LIGHTING_AMBIENT_TX_MIN_GAP_MS) return false;
    s.ambOverride = false;
    if (!s.ambRestoreValid) return false;
    memcpy(frame, s.ambRestore, 7);
    frame[0] = (uint8_t)((frame[0] & 0xF7u) | 0x08u);  // 让执行器重新应用原色
  } else {
    // 进入接管：冻结车机模板，后面不再跟车机的音乐节奏走。
    if (!s.ambOverride) {
      memcpy(s.ambFrozen, s.ambCar, 7);
      s.ambOverride = true;
      s.ambCarHandledMs = s.ambCarEventMs;
    }
    // 两组灯相位同源，取边沿更新的一组。
    const LightingAmbientPhasePure &phase =
        (s.ambPhase2.timing && (!s.ambPhase3.timing || s.ambPhase2.lastOnMs >= s.ambPhase3.lastOnMs))
            ? s.ambPhase2 : s.ambPhase3;
    uint8_t r, g, b, level;
    // 亮度严格按滑块写：峰值=最亮亮度、谷底=熄灭亮度，不加任何「车机已验证
    // 亮度」钳制；复原到原版 Universal 的语义——d4 亮度由我们全权决定。
    uint8_t ceiling = ffLightAmbHi;
    uint8_t floorLevel = ffLightAmbLo;
    if (floorLevel > ceiling) floorLevel = ceiling;
    // 盲区提醒亮度用独立可调值 ffLightBlindLevel（默认 255 = 滑块拉满），帧级钳到
    // 车机已验证上限 ambBrightPeak（缺省 200、跟随车机真帧可到 254）：0x679 d4 写
    // 255 可能被当成 SNA 降级/不亮，故不直接落 255；但上限跟随车机真实最亮值，
    // 滑块拉满即达到车机原来氛围灯的亮度，真正起到盲区提醒作用。常亮模式保持固定亮度。
    if (alert) {
      r = ffLightBlindR; g = ffLightBlindG; b = ffLightBlindB;
      level = ffLightBlindLevel;
      if (level > s.ambBrightPeak) level = s.ambBrightPeak;
    } else if (ffLightAmbMode == 1u) {
      // 双色交替：跟随转向灯的真实亮/灭相位（亮=颜色1 灭=颜色2），与转向灯同频。
      const bool high = lightingAmbientPhaseOnPure(phase, now);
      const uint8_t preset = high ? ffLightAmbPreset : ffLightAmbColor2;
      if (preset == 0u) {
        // 车机当前色取最近一次非回显帧，音潮律动下会跟着变。
        r = s.ambRestoreValid ? s.ambRestore[1] : s.ambFrozen[1];
        g = s.ambRestoreValid ? s.ambRestore[2] : s.ambFrozen[2];
        b = s.ambRestoreValid ? s.ambRestore[3] : s.ambFrozen[3];
      } else {
        const LightingAmbientColorPure &c =
            LIGHTING_AMBIENT_PRESETS[lightingAmbientPresetIndexPure(preset)];
        r = c.r; g = c.g; b = c.b;
      }
      level = ceiling;
    } else {
      const LightingAmbientColorPure &c =
          LIGHTING_AMBIENT_PRESETS[lightingAmbientPresetIndexPure(ffLightAmbPreset)];
      r = c.r; g = c.g; b = c.b;
      level = lightingAmbientBreathPure(phase, now, floorLevel, ceiling, ffLightAmbRate);
    }
    memcpy(frame, s.ambFrozen, 7);
    // d4/d5 显式写我们的亮度与 0xF9；其余未知字段保留车机模板。
    frame[1] = r; frame[2] = g; frame[3] = b; frame[4] = level; frame[5] = 0xF9u;
    // bit3=value-changed 必须每帧置 1：执行器只在该位为 1 时应用 d4 亮度。
    frame[0] = (uint8_t)((frame[0] & 0xF7u) | 0x08u);
    // 注入节拍：车机在高速推（音潮律动/音乐）时转向灯氛围闪完全让位，避免同 ID
    // 同步起步引起位错误累积到 BUS OFF；车机安静时按 21 ms 保活；车机慢速在推时跟发。
    // 盲区安全提醒优先：即便车机正在推 0x679，也按低频保底注入盲区帧（≥120 ms
    // 一帧，且只在告警期），否则「有车经过也不亮」。120 ms 远慢于车机 ~20 ms 节拍，
    // 不会与其同起始位对齐，避免重演位错误 → BUS OFF；转向灯氛围闪（!alert）仍完全让车机。
    const bool carStreaming = s.ambRxAnyMs != 0u && uint32_t(now - s.ambRxAnyMs) <= 40u;
    const bool carLive = s.ambRxAnyMs != 0u && uint32_t(now - s.ambRxAnyMs) <= 240u;
    const bool carBusy = carLive && s.ambRxIntervalMs != 0u &&
        s.ambRxIntervalMs <= LIGHTING_AMBIENT_CAR_BUSY_MS;
    if (carBusy) {
      if (!alert || uint32_t(now - s.ambTxMs) < 120u) return false;
    } else if (carStreaming) {
      const uint32_t since = uint32_t(now - s.ambRxAnyMs);
      if (since < LIGHTING_AMBIENT_FOLLOW_MIN_MS || since > LIGHTING_AMBIENT_FOLLOW_MAX_MS) return false;
      // 这一帧车机帧已经回过了（我们上一次发送晚于它）→ 等下一帧，别连发。
      if ((int32_t)(s.ambTxMs - s.ambRxAnyMs) >= 0) return false;
    } else {
      const bool urgent = s.ambCarPending;
      if (!urgent && uint32_t(now - s.ambTxMs) < LIGHTING_AMBIENT_TX_INTERVAL_MS) return false;
    }
    if (uint32_t(now - s.ambTxMs) < LIGHTING_AMBIENT_TX_MIN_GAP_MS) return false;
    s.ambCarHandledMs = s.ambCarEventMs;
    s.ambCarPending = false;
  }
  if (s.ambLastValid) {
    memcpy(s.ambPrev, s.ambLast, 7); s.ambPrevValid = true;
  }
  s.ambTxMs = now;
  s.ambLastValid = true; s.ambLastMs = now; memcpy(s.ambLast, frame, 7);
  out.can_id = 0x679u; out.can_dlc = 7; memcpy(out.data, frame, 7);
  return true;
}

// ── 5 ms 周期发送调度 ───────────────────────────────────────
static void ffLightingService() {
  if (feifanEapNrTxDeferActive()) return;
  const uint32_t now = millis();
  if (!canTxBarrierMutex || xSemaphoreTake(canTxBarrierMutex, 0) != pdTRUE) return;
  const uint32_t epoch = canTxBarrierState.epoch;
  const bool transport = !canTxAdministrativeHold && !canUsbPassive()
      && p4CanAllRunning() && epoch != 0u
      && (P4_BODY != p4CanBusB() || twaiNonSummonAdmissionOpen());
  const bool ap = ffLightApGate(now);
  const bool blindAlert = transport && ffLabBlind(now);

  portENTER_CRITICAL(&stateMux);
  const uint8_t gear = gear118Raw; const uint32_t gearMs = gear118Ms;
  portEXIT_CRITICAL(&stateMux);
  portENTER_CRITICAL(&nagCtxMux);
  const bool speedValid = nagCtx.vehicleSpeedValid
      && (uint32_t)(now - nagCtx.lastVehicleSpeedMs) <= 500u;
  const int32_t speed = nagPartySpeedKphX100Pure(nagCtx.vehicleSpeedRaw);
  portEXIT_CRITICAL(&nagCtxMux);
  portENTER_CRITICAL(&blinkAMux);
  const bool blinkerBusy = activeTurn != STALK_IDLE
      || blinkerTxRequestState.pendingDir != 0u;
  portEXIT_CRITICAL(&blinkAMux);

  CanFrame out = {}; out.bus = P4_BODY;
  CanFrame ambOut = {}; ambOut.bus = P4_BODY;
  bool ambSend = false;
  bool send = false, stalkSend = false, fogSend = false, strobeSend = false;
  bool fogSendLevel = false;
  uint8_t counter = 0;
  // 0x3E9 强制远光决策独立成帧：不能和爆闪/补发列车共用 out 的 else-if 链，
  // 否则列车期间整拍不发 0x3E9，车机 decision=OFF 趁空窗把灯拉回近光。
  CanFrame bodyOut = {}; bodyOut.bus = P4_BODY;
  bool bodySend = false, bodyBeam = false, bodyRequested = false;
  uint8_t bodyCounter = 0;

  portENTER_CRITICAL(&ffLightMux);
  auto &s = ffLight;
  if (s.epoch != epoch) { s = FfLightingState{}; s.epoch = epoch; }
  if (!transport) {
    s.run = {}; s.train = {}; s.dynamic = {}; s.dynSent = false;
    ffLightClearHighLocked(s);
    s.fogBurst = false; s.fogEdges = 0; s.fogRelease = false; s.fogOn = false;
    s.fogStallMs = 0;
    s.ambPhase2.timing = false; s.ambPhase3.timing = false;
  } else {
    ambSend = ffLightAmbientStepLocked(s, now, ambOut, blindAlert);
    // 二合一：按住超过阈值 → 进入按住模式（松手停）
    if (ffLightStrobe && ffLightHighTrig == FF_LIGHT_TRIG_BOTH && s.holdPending &&
        s.prevStalkDir == LIGHTING_249_HIGH_BEAM_PULL &&
        (uint32_t)(now - s.holdPendingMs) >= FF_LIGHT_HOLD_ARM_MS) {
      s.holdPending = false;
      if (!lightingHs2RunningPure(s.hs2)) ffLightArmHighLocked(s, now, true);
    }
    // 时长到点自动停：只作用于三连档（按住模式与手动档不受限）
    if (ffLightStrobe && lightingHs2RunningPure(s.hs2) && !s.highHeld &&
        ffLightHighSec != FF_LIGHT_SEC_MANUAL && s.highStartMs != 0u &&
        (uint32_t)(now - s.highStartMs) >= (uint32_t)ffLightHighSec * 1000u) {
      ffLightStopHighLocked(s, true);
    }

    // AP 远光：推进补发状态机
    lightingAp1RunStepPure(s.run, ffLightAp && ap &&
        activeTurnSignalVariant == TURN_SIGNAL_STALK, false, true, now);
    const bool beam = ffLightAp && ap && s.run.running &&
        !(lightingHs2RunningPure(s.hs2) || s.highRelease);

    // 动态刹车灯
    LightingBrakeSignalPure a = {}, b = {};
    if (s.brakeSeen[0] && (uint32_t)(now - s.brakeMs[0]) <= 300u) a = s.brake[0];
    if (s.brakeSeen[1] && (uint32_t)(now - s.brakeMs[1]) <= 300u) b = s.brake[1];
    const auto brake = lightingMergeBrakePure(a, b);
    const bool driveFresh = gearMs != 0u && (uint32_t)(now - gearMs) <= 500u && speedValid;
    lightingDynHighStepPure(s.dynamic, driveFresh ? ffLightBrakeMode : 0u,
        brake.brake, brake.hard, gear, driveFresh ? speed : 0);
    const bool requested = s.dynamic.requested;

    bool fresh = false, lit = false, cancel = false;
    lightingBeamReportPure(now, s.beam6Ms, s.beam6, s.beam5Ms, s.beam5,
        fresh, lit, cancel, s.beamD4, s.beam5Ms != 0u);
    if (fresh) s.beamLitNow = lit;

    // AP 远光补发串（四连 PUSH）
    LightingAp1TopupEventPure event = {};
    bool train = false;
    if (!beam) lightingAp1PushResetPure(s.train);
    else if (fresh || s.train.left != 0u) {
      const bool wasSpent = s.train.spent;
      train = lightingAp1TopupDuePure(s.train, beam, fresh, lit,
          s.carPushMs != 0u && (uint32_t)(now - s.carPushMs) < 120u,
          s.carPushMs, now, LIGHTING_TOPUP_PROFILE_RETRY, &event);
      if (!wasSpent && s.train.spent) s.rearmFailCount++;
    }

    // 远光爆闪：方波电平每 tick 都推进（只要 armed），不依赖这一拍能不能发送；
    // 缺模板 / 转向灯忙时相位照走，恢复后不会补拍跳变。
    const bool hsRunning = lightingHs2RunningPure(s.hs2);
    const bool hsOwns = hsRunning || s.highRelease;
    const bool hsLevel = hsRunning ? ffLightHs2Level(s.hs2, now) : false;
    const bool hsFresh = s.stalk.valid &&
        (uint32_t)(now - s.stalk.ms) <= FF_LIGHT_STALK_FRESH_MS;
    const bool hsDue = hsOwns && hsFresh && ((s.stalk.data[2] & 15u) == 0u) &&
        (!s.highSent || hsLevel != s.highLevel ||
         (uint32_t)(now - s.hs2LastTxMs) >= FF_LIGHT_HIGH_HOLD_RESEND_MS);

    // 后雾灯：到期且模板新鲜才发；模板一直不来则 5 s 后放弃
    const bool fogOwns = s.fogBurst || s.fogRelease;
    const bool fogDue = fogOwns && (int32_t)(now - s.fogNextMs) >= 0;

    // 优先级：爆闪方波 > 后雾灯爆闪 > AP 补发串 > 常规覆盖。
    // 爆闪和后雾灯都要 0x249 / 0x273，不能同时发。
    if (hsDue && !blinkerBusy) {
      send = stalkSend = strobeSend = true;
      out.can_id = LIGHTING_ID_LEFTSTALK; out.can_dlc = 4;
      memcpy(out.data, s.stalk.data, 4);
      counter = (s.stalk.counter + 1u) & 15u;
      out.data[1] = (uint8_t)((out.data[1] & 0xC0u)
          | (hsLevel ? LIGHTING_249_PULL_BIT : 0u) | counter);
      out.data[0] = leftStalkChecksumPure(out.data, counter);
    } else if (fogDue) {
      if (s.vehicle.valid &&
          (uint32_t)(now - s.vehicle.ms) <= FF_LIGHT_FOG_TEMPLATE_FRESH_MS) {
        send = fogSend = true;
        fogSendLevel = !s.fogRelease && !s.fogOn;
        out.can_id = LIGHTING_ID_VEHICLE_CONTROL; out.can_dlc = 8;
        memcpy(out.data, s.vehicle.data, 8);
        // 只动 d2 bit7，byte0 原样透传：作者实测写 byte0 会误触发
        // 「附件上电 + 灯开关 ON」，导致驾驶员档案被重置。
        if (fogSendLevel) out.data[LIGHTING_273_D2] |= LIGHTING_273_REAR_FOG_MASK;
        else out.data[LIGHTING_273_D2] &= (uint8_t)~LIGHTING_273_REAR_FOG_MASK;
        out.data[LIGHTING_273_D0] = s.vehicle.data[LIGHTING_273_D0];
      } else {
        if (s.fogStallMs == 0u) s.fogStallMs = now;
        else if ((uint32_t)(now - s.fogStallMs) > FF_LIGHT_FOG_STALL_MS) {
          s.fogBurst = false; s.fogEdges = 0; s.fogRelease = false; s.fogOn = false;
          s.fogStallMs = 0;
        }
      }
    } else if (train && !ffLightStrobeOwns249() && !blinkerBusy && s.stalk.valid
        && (uint32_t)(now - s.stalk.ms) <= 200u
        && (uint32_t)(now - s.lastStalkAttempt) >= 10u
        && ((s.stalk.data[1] >> 4) & 3u) == 0u
        && (s.stalk.data[2] & 15u) == 0u) {
      send = stalkSend = true;
      out.can_id = LIGHTING_ID_LEFTSTALK; out.can_dlc = 4;
      memcpy(out.data, s.stalk.data, 4);
      counter = (s.stalk.counter + 1u) & 15u;
      out.data[1] = (uint8_t)((out.data[1] & 0xC0u) | 0x20u | counter);
      out.data[0] = leftStalkChecksumPure(out.data, counter);
      s.lastStalkAttempt = now;
    }
    // 0x3E9 独立发送：即使这一拍有爆闪/补发列车占用 out，也能同时发决策帧。
    if (s.body.valid && (uint32_t)(now - s.body.ms) <= 1500u
        && (uint32_t)(now - s.lastBodyAttempt) >= 20u
        && (beam || requested || s.dynSent)) {
      bodySend = true;
      bodyRequested = requested;
      bodyOut.can_id = LIGHTING_ID_DAS_BODY; bodyOut.can_dlc = 8;
      memcpy(bodyOut.data, s.body.data, 8);
      if (requested) lightingApplyDynamicBrakePure(bodyOut.data, true);
      // 2026-12-07: keep AHLB override=1 + clear OffReason while forcing beam,
      // matching P4can-universal-noreboot-plus. Clearing the override bit let
      // AHB take the lamp back within 10 ms on lit roads (the "打架" fight).
      if (beam) { bodyBeam = true; lightingApplyApForcedHighBeamPure(bodyOut.data, true, false); }
      bodyCounter = (s.body.counter + 1u) & 15u;
      bodyOut.data[6] = (uint8_t)((bodyOut.data[6] & 0x0Fu) | (bodyCounter << 4));
      bodyOut.data[7] = teslaAdditiveChecksumPure(LIGHTING_ID_DAS_BODY, bodyOut.data);
    }
  }
  portEXIT_CRITICAL(&ffLightMux);

  if (send) {
    const esp_err_t result = p4CanSendFrame(&out);
    const uint32_t doneMs = millis();
    portENTER_CRITICAL(&ffLightMux);
    if (result == ESP_OK) {
      ffLightTxOk++;
      if (strobeSend) {
        auto &t = ffLight.stalk;
        t.counter = counter; t.sent = true; t.sentMs = doneMs;
        memcpy(t.last, out.data, 4);
        ffLight.hs2LastTxMs = doneMs;
        ffLight.highSent = true;
        ffLight.highLevel = (out.data[1] & 0x30u) == 0x10u;
        if (!lightingHs2RunningPure(ffLight.hs2)) {
          // release 收尾帧已经发出：清零欠账，不再抢 0x249
          ffLight.highRelease = false;
          ffLight.highSent = false;
          ffLight.highLevel = false;
        }
      } else if (fogSend) {
        auto &t = ffLight.vehicle;
        t.sent = true; t.sentMs = doneMs;
        memcpy(t.last, out.data, out.can_dlc);
        ffLight.fogOn = fogSendLevel;
        if (ffLight.fogRelease) {
          ffLight.fogRelease = false;
        } else if (ffLight.fogEdges > 0u) {
          --ffLight.fogEdges;
        }
        if (ffLight.fogEdges == 0u && !ffLight.fogOn) ffLight.fogBurst = false;
        ffLight.fogNextMs = doneMs + FF_LIGHT_FOG_HALF_MS;
        ffLight.fogStallMs = 0;
      } else {
        auto &t = stalkSend ? ffLight.stalk : ffLight.body;
        t.counter = counter; t.sent = true; t.sentMs = doneMs;
        memcpy(t.last, out.data, out.can_dlc);
        if (stalkSend) lightingAp1PushSentPure(ffLight.train);
        else ffLight.dynSent = ffLight.dynamic.requested;
      }
    } else {
      ffLightTxFail++;
    }
    portEXIT_CRITICAL(&ffLightMux);
  } else ffLightTxSkip++;
  if (bodySend) {
    const esp_err_t bodyResult = p4CanSendFrame(&bodyOut);
    const uint32_t bodyDoneMs = millis();
    portENTER_CRITICAL(&ffLightMux);
    if (bodyResult == ESP_OK) {
      ffLightTxOk++;
      if (bodyBeam) ffLight.ap3e9TxOk++;
      ffLight.body.counter = bodyCounter; ffLight.body.sent = true;
      ffLight.body.sentMs = bodyDoneMs;
      memcpy(ffLight.body.last, bodyOut.data, 8);
      ffLight.lastBodyAttempt = bodyDoneMs; ffLight.dynSent = bodyRequested;
    } else ffLightTxFail++;
    portEXIT_CRITICAL(&ffLightMux);
  }
  // 氛围闪是独立帧（0x679），与爆闪/AP 不共用 out，可在同一 tick 各发一帧。
  if (ambSend) {
    const esp_err_t ambResult = p4CanSendFrame(&ambOut);
    portENTER_CRITICAL(&ffLightMux);
    if (ambResult == ESP_OK) ffLightAmbTxOk++; else ffLightAmbTxFail++;
    portEXIT_CRITICAL(&ffLightMux);
  }
  xSemaphoreGive(canTxBarrierMutex);
}

static void ffLightingTask(void *) {
  for (;;) { ffLightingService(); vTaskDelay(pdMS_TO_TICKS(5)); }
}

// ── 状态回读（给页面） ──────────────────────────────────────
static String ffLightingConfigJson() {
  const uint32_t cfgNow = millis();
  portENTER_CRITICAL(&stateMux);
  const bool rawApGate = gateAPActive, rawDasValid = dasAutopilotStateValid;
  const uint8_t rawDasState = dasAutopilotState4;
  const uint32_t rawDasMs = lastDASStatusMillis;
  portEXIT_CRITICAL(&stateMux);
  portENTER_CRITICAL(&ffLightMux);
  const bool ap = ffLightAp, strobe = ffLightStrobe, fog = ffLightRearFog;
  const uint8_t mode = ffLightBrakeMode;
  const uint8_t highTrig = ffLightHighTrig;
  const uint8_t highSec = ffLightHighSec, fogSec = ffLightFogSec;
  const uint32_t highHalf = ffLightHighHalfMs;
  const bool running = lightingHs2RunningPure(ffLight.hs2);
  const bool apRun = ffLight.run.running;
  const bool fogBurst = ffLight.fogBurst || ffLight.fogRelease;
  const uint8_t fogEdge = ffLight.fogEdges;
  const uint8_t fogPress = ffLight.fogPressCount;
  const uint32_t ok = ffLightTxOk, fail = ffLightTxFail;
  const uint8_t owner = ffLight249Owner(ffLight);
  const bool ambEnabled = ffLightAmbEnabled;
  const uint8_t ambPreset = ffLightAmbPreset, ambMode = ffLightAmbMode;
  const uint8_t ambColor2 = ffLightAmbColor2;
  const uint8_t ambHi = ffLightAmbHi, ambLo = ffLightAmbLo, ambRate = ffLightAmbRate;
  const uint8_t ambCarD4 = ffLight.ambCarD4, ambBrightPeak = ffLight.ambBrightPeak;
  const uint8_t blindR = ffLightBlindR, blindG = ffLightBlindG, blindB = ffLightBlindB;
  const uint8_t blindLevel = ffLightBlindLevel; const bool blindSteady = ffLightBlindSteady;
  const bool ambCar = ffLight.ambCarValid;
  const uint32_t ambNow = millis();
  const bool ambActive = ambEnabled &&
      (lightingAmbientPhaseActivePure(ffLight.ambPhase2, ambNow) ||
       lightingAmbientPhaseActivePure(ffLight.ambPhase3, ambNow));
  const uint32_t ambOk = ffLightAmbTxOk, ambFail = ffLightAmbTxFail;
  const uint8_t highShare = ffLightHighShare;
  const bool beamBodyValid = ffLight.body.valid &&
      (uint32_t)(cfgNow - ffLight.body.ms) <= 1500u;
  const bool beamTplReady = ffLight.beam5Ms != 0u &&
      (uint32_t)(cfgNow - ffLight.beam5Ms) <= LIGHTING_3F5_FRESH_MS;
  const bool beamLit = ffLight.beamLitNow;
  const uint8_t beam5 = ffLight.beam5, beamD4 = ffLight.beamD4;
  const uint8_t bodyD2 = ffLight.body.valid ? ffLight.body.data[2] : 0u;
  const uint32_t ap3e9Ok = ffLight.ap3e9TxOk, hbEdge = ffLight.hbEdgeCount;
  const uint32_t rearmCnt = ffLight.rearmCount, rearmTo = ffLight.rearmFailCount;
  const bool rearmAct = ffLight.train.left != 0u;
  portEXIT_CRITICAL(&ffLightMux);
  // 盲区提醒总开关与规则配置串：唯一真源是 ffLive.config[0]（与 App 一致），
  // 灯光板块据此显示开关状态，写总开关时把 blindCfg 作为 prev 传给 /api/fflab 防并发冲突。
  char blindCfgBuf[sizeof(ffLive.config) + 1];
  portENTER_CRITICAL(&ffLabMux);
  strncpy(blindCfgBuf, ffLive.config, sizeof(blindCfgBuf) - 1);
  blindCfgBuf[sizeof(blindCfgBuf) - 1] = '\0';
  portEXIT_CRITICAL(&ffLabMux);

  String j = "{";
  j += "\"apForcedHighBeam\":"; j += ap ? "true" : "false";
  j += ",\"highBeamStrobe\":"; j += strobe ? "true" : "false";
  j += ",\"rearFogStrobe\":"; j += fog ? "true" : "false";
  j += ",\"dynamicBrakeMode\":"; j += String((unsigned)mode);
  j += ",\"running\":"; j += (running || apRun || fogBurst) ? "true" : "false";
  j += ",\"apActive\":"; j += ffLightApGate(millis()) ? "true" : "false";
  j += ",\"stalkSupported\":";
  j += (activeTurnSignalVariant == TURN_SIGNAL_STALK) ? "true" : "false";
  j += ",\"strobeRunning\":"; j += running ? "true" : "false";
  j += ",\"apRunning\":"; j += apRun ? "true" : "false";
  j += ",\"fogRunning\":"; j += fogBurst ? "true" : "false";
  j += ",\"fogEdge\":"; j += String((unsigned)fogEdge);
  j += ",\"fogPress\":"; j += String((unsigned)fogPress);
  // 能力与输入源（App 灯光页据此启用控件 / 显示远光占比）
  j += ",\"highStrobeSupported\":";
  j += (activeTurnSignalVariant == TURN_SIGNAL_STALK) ? "true" : "false";
  j += ",\"fogStrobeSupported\":true";
  j += ",\"highSource\":\"";
  j += (activeTurnSignalVariant == TURN_SIGNAL_STALK) ? "stalk" : "button";
  j += "\"";
  j += ",\"highStrobeRunning\":"; j += running ? "true" : "false";
  j += ",\"fogStrobeRunning\":"; j += fogBurst ? "true" : "false";
  j += ",\"highShare\":"; j += String((unsigned)highShare);
  // 后雾灯触发方式：本固件固定为左滚轮双击（1），旧版 0 手势未启用
  j += ",\"fogTrig\":1";
  // 转向氛围灯（与 App /api/lighting/stats 字段一一对应）
  j += ",\"ambientBlink\":"; j += ambEnabled ? "true" : "false";
  j += ",\"ambientPreset\":"; j += String((unsigned)ambPreset);
  j += ",\"ambientMode\":"; j += String((unsigned)ambMode);
  j += ",\"ambientHi\":"; j += String((unsigned)ambHi);
  j += ",\"ambientLo\":"; j += String((unsigned)ambLo);
  j += ",\"ambientRate\":"; j += String((unsigned)ambRate);
  j += ",\"ambientColor2\":"; j += String((unsigned)ambColor2);
  j += ",\"blindColor\":\""; j += ffLightHex2(blindR); j += ffLightHex2(blindG); j += ffLightHex2(blindB); j += "\"";
  j += ",\"blindLevel\":"; j += String((unsigned)blindLevel);
  j += ",\"blindSteady\":"; j += blindSteady ? "true" : "false";
  j += ",\"blindOn\":"; j += blindCfgBuf[0] == '1' ? "true" : "false";
  j += ",\"blindCfg\":\""; j += blindCfgBuf; j += "\"";
  j += ",\"ambientActive\":"; j += ambActive ? "true" : "false";
  j += ",\"ambientTemplate\":"; j += ambCar ? "true" : "false";
  j += ",\"ambientCarD4\":"; j += String((unsigned)ambCarD4);
  j += ",\"ambientBrightPeak\":"; j += String((unsigned)ambBrightPeak);
  j += ",\"ambientTxOk\":"; j += String((unsigned long)ambOk);
  j += ",\"ambientTxFail\":"; j += String((unsigned long)ambFail);
  // 可调参数（与固件同一套范围，页面下拉/滑块据此渲染）
  j += ",\"highTrig\":"; j += String((unsigned)highTrig);
  j += ",\"highTrigMax\":"; j += String((unsigned)FF_LIGHT_TRIG_MAX);
  j += ",\"highSec\":"; j += String((unsigned)highSec);
  j += ",\"fogSec\":"; j += String((unsigned)fogSec);
  j += ",\"secMin\":"; j += String((unsigned)FF_LIGHT_SEC_MIN);
  j += ",\"secMax\":"; j += String((unsigned)FF_LIGHT_SEC_MAX);
  j += ",\"highHalf\":"; j += String((unsigned)highHalf);
  j += ",\"halfMin\":"; j += String((unsigned)FF_LIGHT_HALF_MIN_MS);
  j += ",\"halfMax\":"; j += String((unsigned)FF_LIGHT_HALF_MAX_MS);
  j += ",\"owner\":"; j += String((unsigned)owner);
  j += ",\"ownerName\":\""; j += lighting249OwnerNamePure(owner); j += "\"";
  // --- AP 强制远光诊断（字段名对齐 Lx / Pure 固件 /api/lighting）---
  j += ",\"rawApGate\":"; j += rawApGate ? "true" : "false";
  j += ",\"rawDasValid\":"; j += rawDasValid ? "true" : "false";
  j += ",\"rawDasState\":"; j += String((unsigned)rawDasState);
  j += ",\"rawDasMs\":"; j += String((unsigned long)rawDasMs);
  j += ",\"bodyValid\":"; j += beamBodyValid ? "true" : "false";
  j += ",\"highBeamTemplateReady\":"; j += beamTplReady ? "true" : "false";
  j += ",\"beamLit\":"; j += beamLit ? "true" : "false";
  j += ",\"beam5\":"; j += String((unsigned)beam5);
  j += ",\"beamD4\":"; j += String((unsigned)beamD4);
  j += ",\"bodyD2\":"; j += String((unsigned)bodyD2);
  j += ",\"ap3e9TxOk\":"; j += String((unsigned long)ap3e9Ok);
  j += ",\"hbEdge\":"; j += String((unsigned long)hbEdge);
  j += ",\"rearmCount\":"; j += String((unsigned long)rearmCnt);
  j += ",\"rearmTimeout\":"; j += String((unsigned long)rearmTo);
  j += ",\"rearmActive\":"; j += rearmAct ? "true" : "false";
  j += ",\"txOk\":"; j += String((unsigned long)ok);
  j += ",\"txFail\":"; j += String((unsigned long)fail);
  j += "}";
  return j;
}

// ── HTTP：/api/lighting/stats + /api/lighting/update ────────
static void httpFfLightingStats() {
  server.send(200, "application/json", "{\"ok\":true," +
      ffLightingConfigJson().substring(1));
}

static bool ffLightUIntArg(const char *name, uint32_t &out) {
  if (!server.hasArg(name)) return false;
  const String v = server.arg(name);
  if (v.length() == 0u || v.length() > 4u) return false;
  for (size_t i = 0; i < v.length(); ++i)
    if (v[i] < '0' || v[i] > '9') return false;
  out = (uint32_t)v.toInt();
  return true;
}

static void httpFfLightingUpdate() {
  bool ap = ffLightAp, strobe = ffLightStrobe, fog = ffLightRearFog;
  uint8_t mode = ffLightBrakeMode;
  const bool hasAp = server.hasArg("apForcedHighBeam");
  const bool hasStrobe = server.hasArg("highBeamStrobe");
  const bool hasFog = server.hasArg("rearFogStrobe");
  const bool hasBrake = server.hasArg("dynamicBrakeMode");
  const bool hasTrig = server.hasArg("highTrig");
  const bool hasHighSec = server.hasArg("highSec");
  const bool hasFogSec = server.hasArg("fogSec");
  const bool hasHalf = server.hasArg("highHalf");
  // 氛围灯：开关 / 颜色预设(1-7) / 模式 / 呼吸三参数 / 交替第二色
  const bool hasAmbBlink = server.hasArg("ambientBlink");
  const bool hasAmbPreset = server.hasArg("ambientPreset");
  const bool hasAmbMode = server.hasArg("ambientMode");
  const bool hasAmbHi = server.hasArg("ambientHi");
  const bool hasAmbLo = server.hasArg("ambientLo");
  const bool hasAmbRate = server.hasArg("ambientRate");
  const bool hasAmbColor2 = server.hasArg("ambientColor2");
  const bool hasShare = server.hasArg("highShare");
  // 盲区提醒颜色 / 亮度 / 常亮
  const bool hasBlindColor = server.hasArg("blindColor");
  const bool hasBlindLevel = server.hasArg("blindLevel");
  const bool hasBlindSteady = server.hasArg("blindSteady");
  if (!hasAp && !hasStrobe && !hasFog && !hasBrake && !hasTrig &&
      !hasHighSec && !hasFogSec && !hasHalf && !hasAmbBlink && !hasAmbPreset &&
      !hasAmbMode && !hasAmbHi && !hasAmbLo && !hasAmbRate && !hasAmbColor2 &&
      !hasShare && !hasBlindColor && !hasBlindLevel && !hasBlindSteady) {
    server.send(400, "application/json", "{\"error\":\"no-setting\"}"); return;
  }
  portENTER_CRITICAL(&ffLightMux);
  bool ambEnabled = ffLightAmbEnabled;
  uint8_t ambPreset = ffLightAmbPreset, ambMode = ffLightAmbMode;
  uint8_t ambHi = ffLightAmbHi, ambLo = ffLightAmbLo, ambRate = ffLightAmbRate;
  uint8_t ambColor2 = ffLightAmbColor2;
  uint8_t share = ffLightHighShare;
  uint8_t blindR = ffLightBlindR, blindG = ffLightBlindG, blindB = ffLightBlindB;
  uint8_t blindLevel = ffLightBlindLevel; bool blindSteady = ffLightBlindSteady;
  portEXIT_CRITICAL(&ffLightMux);
  if (hasAmbBlink && !ffLightHttpBool("ambientBlink", ambEnabled)) {
    server.send(400, "application/json", "{\"error\":\"invalid-ambient-blink\"}"); return;
  }
  if (hasAmbPreset) {
    const String v = server.arg("ambientPreset");
    const long n = v.toInt();
    if (v.length() == 0 || n < 1 || n > (long)LIGHTING_AMBIENT_PRESET_COUNT) {
      server.send(400, "application/json", "{\"error\":\"invalid-ambient-preset\"}"); return;
    }
    ambPreset = (uint8_t)n;
  }
  if (hasAmbMode) {
    const String v = server.arg("ambientMode");
    if (v != "0" && v != "1") {
      server.send(400, "application/json", "{\"error\":\"invalid-ambient-mode\"}"); return;
    }
    ambMode = (uint8_t)v.toInt();
  }
  if (hasAmbHi) {
    const String v = server.arg("ambientHi");
    const long n = v.toInt();
    if (v.length() == 0 || n < 32 || n > 255) {
      server.send(400, "application/json", "{\"error\":\"invalid-ambient-hi\"}"); return;
    }
    ambHi = (uint8_t)n;
  }
  if (hasAmbLo) {
    const String v = server.arg("ambientLo");
    const long n = v.toInt();
    if (v.length() == 0 || n < 0 || n > 128) {
      server.send(400, "application/json", "{\"error\":\"invalid-ambient-lo\"}"); return;
    }
    ambLo = (uint8_t)n;
  }
  if (hasAmbRate) {
    const String v = server.arg("ambientRate");
    const long n = v.toInt();
    if (v.length() == 0 || n < (long)LIGHTING_AMBIENT_RATE_MIN ||
        n > (long)LIGHTING_AMBIENT_RATE_MAX) {
      server.send(400, "application/json", "{\"error\":\"invalid-ambient-rate\"}"); return;
    }
    ambRate = (uint8_t)n;
  }
  if (hasAmbColor2) {
    const String v = server.arg("ambientColor2");
    const long n = v.toInt();
    if (v.length() == 0 || n < 0 || n > (long)LIGHTING_AMBIENT_PRESET_COUNT) {
      server.send(400, "application/json", "{\"error\":\"invalid-ambient-color2\"}"); return;
    }
    ambColor2 = (uint8_t)n;
  }
  if (hasShare) {
    const String v = server.arg("highShare");
    const long n = v.toInt();
    if (v.length() == 0 || n < (long)FF_LIGHT_SHARE_MIN || n > (long)FF_LIGHT_SHARE_MAX) {
      server.send(400, "application/json", "{\"error\":\"invalid-high-share\"}"); return;
    }
    share = (uint8_t)n;
  }
  // 盲区提醒颜色：blindColor=RRGGBB（6 位十六进制），0/default 保留原色。
  bool vIsColor = false;
  uint8_t reqBlindR = blindR, reqBlindG = blindG, reqBlindB = blindB;
  if (hasBlindColor) {
    const String v = server.arg("blindColor");
    if (v.length() == 6) {
      vIsColor = true;
      auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
      };
      int n[6];
      for (uint8_t i = 0; i < 6; ++i) { n[i] = nib(v[i]); if (n[i] < 0) break; }
      if (n[0] < 0 || n[1] < 0 || n[2] < 0 || n[3] < 0 || n[4] < 0 || n[5] < 0) {
        server.send(400, "application/json", "{\"error\":\"invalid-blind-color\"}"); return;
      }
      reqBlindR = (uint8_t)((n[0] << 4) | n[1]);
      reqBlindG = (uint8_t)((n[2] << 4) | n[3]);
      reqBlindB = (uint8_t)((n[4] << 4) | n[5]);
    } else if (v != "0" && v != "default") {
      server.send(400, "application/json", "{\"error\":\"invalid-blind-color\"}"); return;
    }
  }
  // 盲区亮度/常亮：blindLevel=32..255，blindSteady=0/1（1=常亮到警告结束）。
  if (hasBlindLevel) {
    const String v = server.arg("blindLevel");
    const long n = v.toInt();
    if (v.length() == 0 || n < 32 || n > 255) {
      server.send(400, "application/json", "{\"error\":\"invalid-blind-level\"}"); return;
    }
    blindLevel = (uint8_t)n;
  }
  if (hasBlindSteady && !ffLightHttpBool("blindSteady", blindSteady)) {
    server.send(400, "application/json", "{\"error\":\"invalid-blind-steady\"}"); return;
  }
  if (hasAp && !ffLightHttpBool("apForcedHighBeam", ap)) {
    server.send(400, "application/json", "{\"error\":\"invalid-ap\"}"); return;
  }
  if (hasStrobe && !ffLightHttpBool("highBeamStrobe", strobe)) {
    server.send(400, "application/json", "{\"error\":\"invalid-strobe\"}"); return;
  }
  if (hasFog && !ffLightHttpBool("rearFogStrobe", fog)) {
    server.send(400, "application/json", "{\"error\":\"invalid-fog\"}"); return;
  }
  if (hasBrake) {
    const String v = server.arg("dynamicBrakeMode");
    if (v != "0" && v != "1" && v != "2") {
      server.send(400, "application/json", "{\"error\":\"invalid-brake-mode\"}"); return;
    }
    mode = (uint8_t)v.toInt();
  }
  uint32_t trig = ffLightHighTrig, highSec = ffLightHighSec;
  uint32_t fogSec = ffLightFogSec, half = ffLightHighHalfMs;
  if (hasTrig) {
    if (!ffLightUIntArg("highTrig", trig) || trig > FF_LIGHT_TRIG_MAX) {
      server.send(400, "application/json", "{\"error\":\"invalid-high-trig\"}"); return;
    }
  }
  if (hasHighSec) {
    if (!ffLightUIntArg("highSec", highSec) ||
        !(highSec == FF_LIGHT_SEC_MANUAL ||
          (highSec >= FF_LIGHT_SEC_MIN && highSec <= FF_LIGHT_SEC_MAX))) {
      server.send(400, "application/json", "{\"error\":\"invalid-high-sec\"}"); return;
    }
  }
  if (hasFogSec) {
    if (!ffLightUIntArg("fogSec", fogSec) ||
        fogSec < FF_LIGHT_SEC_MIN || fogSec > FF_LIGHT_SEC_MAX) {
      server.send(400, "application/json", "{\"error\":\"invalid-fog-sec\"}"); return;
    }
  }
  if (hasHalf) {
    if (!ffLightUIntArg("highHalf", half) ||
        half < FF_LIGHT_HALF_MIN_MS || half > FF_LIGHT_HALF_MAX_MS) {
      server.send(400, "application/json", "{\"error\":\"invalid-high-half\"}"); return;
    }
  }
  if ((ap || strobe) && activeTurnSignalVariant != TURN_SIGNAL_STALK) {
    server.send(409, "application/json", "{\"error\":\"stalk-required\"}"); return;
  }

  const bool boolArgs = hasAp || hasStrobe || hasFog || hasBrake;
  if (boolArgs) {
    ffLightAp = ap; ffLightStrobe = strobe; ffLightRearFog = fog;
    ffLightBrakeMode = mode;
    if (!ffLightSave()) {
      server.send(503, "application/json", "{\"error\":\"save-failed-or-busy\"}"); return;
    }
  }
  if (hasTrig) {
    if (trig != ffLightHighTrig) {
      portENTER_CRITICAL(&ffLightMux);
      ffLightStopHighLocked(ffLight, true);
      portEXIT_CRITICAL(&ffLightMux);
    }
    if (!ffLightPutUInt("highTrig", trig)) {
      server.send(503, "application/json", "{\"error\":\"save-failed-or-busy\"}"); return;
    }
    portENTER_CRITICAL(&ffLightMux);
    ffLightHighTrig = (uint8_t)trig;
    portEXIT_CRITICAL(&ffLightMux);
  }
  if (hasHighSec || hasFogSec) {
    const uint32_t packed = (uint32_t)highSec | ((uint32_t)fogSec << 8);
    if (!ffLightPutUInt("lightingSec", packed)) {
      server.send(503, "application/json", "{\"error\":\"save-failed-or-busy\"}"); return;
    }
    portENTER_CRITICAL(&ffLightMux);
    ffLightHighSec = (uint8_t)highSec;
    ffLightFogSec = (uint8_t)fogSec;
    portEXIT_CRITICAL(&ffLightMux);
  }
  if (hasHalf) {
    if (!ffLightPutUInt("highHalf", half)) {
      server.send(503, "application/json", "{\"error\":\"save-failed-or-busy\"}"); return;
    }
    portENTER_CRITICAL(&ffLightMux);
    ffLightHighHalfMs = half;
    portEXIT_CRITICAL(&ffLightMux);
  }
  if ((hasAmbBlink || hasAmbPreset || hasAmbMode) &&
      !ffLightAmbientSave(ambEnabled, ambPreset)) {
    server.send(503, "application/json", "{\"error\":\"ambient-save-failed-or-busy\"}"); return;
  }
  if ((hasAmbHi || hasAmbLo || hasAmbRate) &&
      !ffLightAmbientTuneSave(ambHi, ambLo, ambRate)) {
    server.send(503, "application/json", "{\"error\":\"ambient-tune-save-failed-or-busy\"}"); return;
  }
  if ((hasAmbMode || hasAmbColor2) &&
      !ffLightAmbientAltSave(ambMode, ambColor2)) {
    server.send(503, "application/json", "{\"error\":\"ambient-alt-save-failed-or-busy\"}"); return;
  }
  if (hasShare && !ffLightHighShareSave(share)) {
    server.send(503, "application/json", "{\"error\":\"high-share-save-failed-or-busy\"}"); return;
  }
  if (hasBlindColor && vIsColor && !ffLightBlindColorSave(reqBlindR, reqBlindG, reqBlindB)) {
    server.send(503, "application/json", "{\"error\":\"blind-color-save-failed-or-busy\"}"); return;
  }
  if ((hasBlindLevel || hasBlindSteady) && !ffLightBlindCfgSave(blindLevel, blindSteady)) {
    server.send(503, "application/json", "{\"error\":\"blind-cfg-save-failed-or-busy\"}"); return;
  }
  httpFfLightingStats();
}
