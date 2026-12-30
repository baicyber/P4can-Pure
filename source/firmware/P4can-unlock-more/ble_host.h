#pragma once
// 共享 NimBLE 主机（C6 经 esp-hosted 只有一套 HCI）。
//
// 两种角色现在同时存在：
//   - central：S3XY 按钮 / TSL 模块（s3xy_ble.h、tsl_ble.h）
//   - peripheral：F50 蓝牙网关的控制通道（ble_link.h）
// 谁都不再直接 BLEDevice::init()/deinit()，统一引用计数：
// 最后一个使用者释放时才真正拆主机。否则 S3XY 关闭会把控制通道一起带走。

#include <BLEDevice.h>

static portMUX_TYPE p4BleHostMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t p4BleHostRefs = 0;
static bool p4BleHostUp = false;
static bool p4BleHostClaiming = false;
static uint32_t p4BleHostInits = 0;
static uint32_t p4BleHostReleases = 0;
static char p4BleHostName[24] = "P4-CAN";

// 手机 App / F50 网关这条控制链路的状态时间戳。它只做「让路窗口」判断：
// 控制链路刚启动/刚连接/刚断开后的几秒里、以及正在写命令时，S3XY
// 的后台扫描暂停，把射频和 core0 让给 App 的连接与握手，避免刚打开 App 时
// 被主动扫描拖慢；控制链路稳定后自动恢复扫描，不影响遥控器。
static volatile bool p4BleLinkServerStarted = false;
static volatile uint32_t p4BleLinkStateChangeMs = 0;
static volatile uint32_t p4BleLinkWriteMs = 0;

static inline void p4BleLinkNoteStateChange(uint32_t nowMs) {
  p4BleLinkStateChangeMs = nowMs ? nowMs : 1u;
}

static inline void p4BleLinkNoteWrite(uint32_t nowMs) {
  p4BleLinkWriteMs = nowMs ? nowMs : 1u;
}

static inline bool p4BleLinkShouldYieldRadio(uint32_t nowMs) {
  if (!p4BleLinkServerStarted) return false;
  const uint32_t state = p4BleLinkStateChangeMs;
  if (state == 0u || (uint32_t)(nowMs - state) < 6000u) return true;
  const uint32_t wr = p4BleLinkWriteMs;
  return wr != 0u && (uint32_t)(nowMs - wr) < 500u;
}

// Arduino exposes a single BLEScan instance for both central features.
enum P4BleCentralOwner : uint8_t { P4_BLE_CENTRAL_NONE, P4_BLE_CENTRAL_S3XY, P4_BLE_CENTRAL_TSL };
static uint8_t p4BleCentralOwner = P4_BLE_CENTRAL_NONE;
static bool p4BleCentralClaim(P4BleCentralOwner owner) {
  uint8_t expected = P4_BLE_CENTRAL_NONE;
  return __atomic_compare_exchange_n(&p4BleCentralOwner, &expected, owner,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void p4BleCentralRelease() {
  __atomic_store_n(&p4BleCentralOwner, P4_BLE_CENTRAL_NONE, __ATOMIC_RELEASE);
}

// 主机名只在第一次 init 时生效；后续 acquire 忽略参数。
static bool p4BleHostAcquire(const char *name) {
  for (;;) {
    portENTER_CRITICAL(&p4BleHostMux);
    if (p4BleHostUp) {
      p4BleHostRefs++;
      portEXIT_CRITICAL(&p4BleHostMux);
      return true;
    }
    if (!p4BleHostClaiming) {
      p4BleHostClaiming = true;
      if (name && name[0]) {
        strncpy(p4BleHostName, name, sizeof(p4BleHostName) - 1);
        p4BleHostName[sizeof(p4BleHostName) - 1] = '\0';
      }
      portEXIT_CRITICAL(&p4BleHostMux);
      break;
    }
    portEXIT_CRITICAL(&p4BleHostMux);
    vTaskDelay(pdMS_TO_TICKS(20));
  }

  const bool ok = BLEDevice::init(String(p4BleHostName));
  portENTER_CRITICAL(&p4BleHostMux);
  p4BleHostClaiming = false;
  p4BleHostUp = ok;
  if (ok) {
    p4BleHostRefs = 1;
    ++p4BleHostInits;
  }
  portEXIT_CRITICAL(&p4BleHostMux);
  return ok;
}

static void p4BleHostRelease() {
  bool drop = false;
  portENTER_CRITICAL(&p4BleHostMux);
  if (p4BleHostRefs > 0) --p4BleHostRefs;
  if (p4BleHostRefs == 0 && p4BleHostUp) {
    p4BleHostUp = false;
    p4BleHostClaiming = true;
    ++p4BleHostReleases;
    drop = true;
  }
  portEXIT_CRITICAL(&p4BleHostMux);
  // false 必须保留：释放 BT 内存会让同一次开机无法再 init。
  if (!drop) return;
  BLEDevice::deinit(false);
  portENTER_CRITICAL(&p4BleHostMux);
  p4BleHostClaiming = false;
  portEXIT_CRITICAL(&p4BleHostMux);
}

static bool p4BleHostIsUp() {
  portENTER_CRITICAL(&p4BleHostMux);
  const bool up = p4BleHostUp;
  portEXIT_CRITICAL(&p4BleHostMux);
  return up;
}
