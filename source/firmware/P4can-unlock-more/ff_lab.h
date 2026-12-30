#pragma once
// 非凡遥测（只读旁听）：为 App 码表 / 非凡页提供电量、续航、胎压、体电压等字段。
// 纯逻辑在 ff_lab_pure.h；这里只做 NVS 配置加载与三路 CAN RX 入口。
#include "ff_lab_pure.h"

static portMUX_TYPE ffLabMux = portMUX_INITIALIZER_UNLOCKED;
static ffl::State ffLive;
static bool ffLabReady = false;

static void ffLabLoad() {
  Preferences n;
  if (n.begin("fflab", true)) {
    String c = n.getString("v1", "0");
    n.end();
    if (ffl::State::valid(c.c_str())) strcpy(ffLive.config, c.c_str());
  }
  ffLabReady = true;
}

static bool ffLabBlind(uint32_t now) {
  portENTER_CRITICAL(&ffLabMux);
  const bool on = ffLive.blind(now);
  portEXIT_CRITICAL(&ffLabMux);
  return on;
}

static inline void ffLabRx(uint8_t bus, uint32_t id, uint8_t dlc, const uint8_t *d) {
  switch (id) {
    case 0x102: case 0x103: case 0x399: case 0x31f: case 0x332: case 0x33a: case 0x292:
    case 0x266: case 0x2e5: case 0x132: break;
    default: return;
  }
  const uint32_t now = (uint32_t)millis();
  portENTER_CRITICAL(&ffLabMux);
  ffLive.ingest(bus, id, dlc, d, now);
  portEXIT_CRITICAL(&ffLabMux);
}
