#pragma once
// P4-CAN 板载芯片温度：读取 ESP32-P4 内部温度传感器的裸片温度。
// 与车辆的电池/AP/车机温度无关，仅反映这块板子本身的热状态。
//
// 用独立的 IDF temperature_sensor 句柄（不占用 Arduino temperatureRead() 的
// 全局句柄，避免和别处潜在调用互相干扰）。启用后每秒采样一次，做指数平滑
// 滤掉瞬时抖动。
//
// 注意：ESP32-P4 的 TSENS 是分档窄量程，只有 5 个合法档位：
//   [50,125] [20,100] [-10,80] [-30,50] [-40,20]。
// 不能像 S3/C3 那样请求 [-40,125] —— 没有任何一档能覆盖，install 会返回
// ESP_ERR_INVALID_ARG，导致句柄永远为空、顶栏一直显示 “—”。
// 这里按实用优先级逐个尝试 install，成功即止：-10~80 覆盖车内常温且
// err_max 最小(1)，其余档位作为兜底。
//
// 资源占用：一个 tsens 句柄 + 一个 ~8 字节状态，无任务、无 NVS 写入。
// 采样失败（句柄缺失/读取错误）时 seen=false，前端显示 “—”，不影响任何功能。

#include <Arduino.h>
#include <math.h>
#include "driver/temperature_sensor.h"

static temperature_sensor_handle_t p4BoardTempSensor = nullptr;
static bool p4BoardTempReady = false;
static bool p4BoardTempValid = false;
static float p4BoardTempC = NAN;       // 平滑后的摄氏度
static uint32_t p4BoardTempLastMs = 0; // 上次采样时刻

static void p4BoardTempInit() {
  if (p4BoardTempReady) return;
  // ESP32-P4 TSENS 合法量程档位，按实用优先级排列（见文件头说明）。
  static const int ranges[5][2] = {
    {-10, 80},   // 车内常温，err_max 最小
    {-40, 20},   // 低温兜底
    {20, 100},   // 高温段
    {-30, 50},
    {50, 125},   // 暴晒极限
  };
  for (size_t i = 0; i < 5; ++i) {
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(ranges[i][0], ranges[i][1]);
    temperature_sensor_handle_t h = nullptr;
    if (temperature_sensor_install(&cfg, &h) != ESP_OK) continue;
    if (temperature_sensor_enable(h) != ESP_OK) {
      temperature_sensor_uninstall(h);
      continue;
    }
    p4BoardTempSensor = h;
    p4BoardTempReady = true;
    return;
  }
  p4BoardTempSensor = nullptr;
}

// 由主 loop 每秒调用一次；内部再按 1 Hz 节流。
static void p4BoardTempSample() {
  const uint32_t now = millis();
  if (p4BoardTempLastMs && (now - p4BoardTempLastMs) < 1000u) return;
  p4BoardTempLastMs = now;
  p4BoardTempInit();
  if (!p4BoardTempReady) return;
  float t = NAN;
  p4BoardTempValid = temperature_sensor_get_celsius(p4BoardTempSensor, &t) == ESP_OK && isfinite(t);
  if (!p4BoardTempValid) {
    p4BoardTempC = NAN;
    return;
  }
  if (isnan(p4BoardTempC)) p4BoardTempC = t;          // 首个样本直接采用
  else p4BoardTempC += 0.25f * (t - p4BoardTempC);    // α=0.25 平滑
}

static bool p4BoardTempSnapshot(float &celsius) {
  celsius = p4BoardTempC;
  return p4BoardTempValid;
}
