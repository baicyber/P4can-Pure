#pragma once
#include "gear_hint_display_pure.h"
#include "gear_hint_v12_raw_pure.h"
#include "gear_hint_v12_live_pure.h"
#include "gear_shift_pure.h"
#include "../vehicle_profile.h"

#define P4CAN_GEAR_HINT_DISPLAY 1

static gearhint::DisplayHintObserver gearHintDisplayObserver;
static gearhint::DisplayHintObserver gearHintPrearmVisionObserver = [] {
  gearhint::DisplayHintObserver observer;
  observer.brakeGated = false;
  return observer;
}();
static portMUX_TYPE gearHintDisplayMux = portMUX_INITIALIZER_UNLOCKED;
static gearhintv12::RawObserver gearHintV12RawObserver;
static gearhintv12live::Observer gearHintV12LiveObserver;
static uint8_t gearHintStalkLastReq = 0;
static gearshift::TemplateObserver gearShiftTemplateObserver;

struct BrakeLightObserver {
  uint8_t status = 0;  // 0 = LIGHT_OFF, 1 = LIGHT_ON, 2 = LIGHT_FAULT, 3 = LIGHT_SNA
  uint32_t observedMs = 0;
  bool seen = false;
  void reset() {
    status = 0;
    observedMs = 0;
    seen = false;
  }
  void observe(uint8_t bus, uint32_t id, uint8_t dlc, const uint8_t *data, uint32_t now) {
    if (bus == 0 && (id == 0x3E2 || id == 0x3E3) && dlc >= 1 && data) {
      status = data[0] & 3;
      observedMs = now;
      seen = true;
    }
  }
};
static BrakeLightObserver gearShiftBrakeLightObserver;

// 物理 CAN 口 → 引擎逻辑总线（0 = VEH/BODY，1 = CHASSIS，2 = PARTY）。
// 这套引擎用固定逻辑号，而本项目有三套物理布线：
//   标准 TRIPLE：BODY(0) = VEH，CHASSIS(1) = 底盘，PARTY(2) = 智驾
//   YL      TRIPLE：BODY(0) = VEH，CHASSIS(1) = 备用，PARTY(2) = 底盘 + 智驾
// 「哪条物理口是底盘」随车型变，而每条报文的功能归属是固定的，所以这里按
// 报文 ID 分派；底盘类帧再加一道来源校验，避免 0x129（VEH 与 CH 各发一份）
// 被另一路覆盖，导致方向盘角度来回跳。
static inline bool gearHintChassisPort(uint8_t physicalBus) {
  return activeProfileIsYl() ? physicalBus == 2 : physicalBus == 1;
}
static inline int gearHintLogicalBus(uint8_t physicalBus, uint32_t id) {
  switch (id) {
    case 0x118:  // VCLEFT 档位
    case 0x145:  // ESP_status（踏板）
    case 0x20E:  // PARK_sdiFront
    case 0x22E:  // PARK_sdiRear
    case 0x257:  // DI_speed
    case 0x129:  // SCCM_steeringAngleSensor
      return gearHintChassisPort(physicalBus) ? 1 : -1;
    case 0x3C2:  // VCLEFT_switchStatus（安全带 mux0）
    case 0x102:  // VCLEFT_doorStatus
    case 0x103:  // VCRIGHT_doorStatus
    case 0x229:  // V12 SCCM_rightStalk 换挡模板
    case 0x678:  // V13/V14 换挡模板
    case 0x3E2:  // VCLEFT_brakeLightStatus
    case 0x3E3:  // VCRIGHT_brakeLightStatus
      return 0;
    case 0x255:  // V13/V14 档位建议
    case 0x12B:  // V13/V14 方向
    case 0x30A:
      return 2;
    default:
      return -1;
  }
}

// 物理身份独立于功能 A/B 路由。这里只读，从不改写接收缓冲。
static inline void gearHintDisplayObserveRaw(uint8_t bus, uint32_t id, uint8_t dlc,
                                             bool extended, bool remote, const uint8_t *data) {
  const int logical = gearHintLogicalBus(bus, id);
  if (logical < 0) return;
  if (extended || remote || dlc > 8 || (dlc && !data)) return;
  const uint8_t engineBus = static_cast<uint8_t>(logical);
  const uint32_t now = static_cast<uint32_t>(millis());
  // 0x229 拨杆换挡边沿：记录最近一次驾驶员拨杆时间，SmartShift 8 s 内让位。
  if (id == 0x229u && dlc >= 3u) {
    const uint8_t code = (uint8_t)((data[1] >> 4) & 0x07u);
    const uint8_t req = code ? code : ((data[2] & 0x01u) ? 3u : 0u);
    if (req != 0u && req != gearHintStalkLastReq) {
      gearHintStalkLastReq = req;
      gearStalkActionMs = now ? now : 1u;
    }
  }
  portENTER_CRITICAL(&gearHintDisplayMux);
  if (id == 0x229 || id == 0x678) {
    gearShiftTemplateObserver.observe(engineBus, id, dlc, extended, remote, data, now);
  } else if (id == 0x3E2 || id == 0x3E3) {
    gearShiftBrakeLightObserver.observe(engineBus, id, dlc, data, now);
  } else {
    if (id == 0x118 || id == 0x145 || id == 0x255 || id == 0x12B) {
      gearHintDisplayObserver.observe(engineBus, id, dlc, extended, remote, data, now);
      gearHintPrearmVisionObserver.observe(engineBus, id, dlc, extended, remote, data, now);
    }
    gearHintV12RawObserver.observe(engineBus, id, dlc, extended, remote, data, now);
    gearHintV12LiveObserver.observe(engineBus, id, dlc, extended, remote, data, now);
  }
  portEXIT_CRITICAL(&gearHintDisplayMux);
}

static inline void gearHintDisplayInvalidateBus(uint8_t bus) {
  if (bus >= gearhintv12::kBusCount) return;
  portENTER_CRITICAL(&gearHintDisplayMux);
  if (bus == 1 || bus == 2) {
    gearHintDisplayObserver = {};
    gearHintPrearmVisionObserver = {};
    gearHintPrearmVisionObserver.brakeGated = false;
  }
  if (bus == 0) {
    gearShiftTemplateObserver.reset();
    gearShiftBrakeLightObserver.reset();
  }
  gearHintV12RawObserver.reset();
  gearHintV12LiveObserver.reset();
  portEXIT_CRITICAL(&gearHintDisplayMux);
}
