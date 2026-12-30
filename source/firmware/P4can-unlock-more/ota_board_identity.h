#pragma once
#include <esp_chip_info.h>
#include <esp_flash.h>
#include <esp_ota_ops.h>

#ifndef P4_OTA_IMAGE_TARGET
#define P4_OTA_IMAGE_TARGET "unconfigured"
#endif

// The build records its target in the image. The running identity comes from hardware and partitions.
static const char p4OtaImageStamp[] = "P4-OTA-TARGET:" P4_OTA_IMAGE_TARGET ";";

static const char *p4OtaBoardTarget() {
  esp_chip_info_t chip{};
  esp_chip_info(&chip);
  uint32_t flash = 0;
  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  if (chip.model != CHIP_ESP32P4 || esp_flash_get_physical_size(nullptr, &flash) != ESP_OK ||
      !running || !next || running->size != next->size) return "";
  const bool rev3 = chip.revision >= 300;
  if (flash == 0x02000000 && next->size == 0x480000) return rev3 ? "rev3-32m" : "rev1-32m";
  if (flash == 0x01000000 && next->size == 0x300000) return rev3 ? "rev3-16m" : "rev1-16m";
  return "";
}

// 板型上报 + 包内标记。
// 2026-12-12 起固件端撤销「包内标记对不上就拒刷」的强制策略，
// P4OtaTargetCheck 整块删除，只保留：
//   1) p4OtaBoardTarget() —— 供 GET /api/system/ota-identity 上报板型（App 用它挑资产）
//   2) p4OtaImageStamp     —— 编译进镜像的标记串（App 下载后会搜它，缺了 App 不放行）
// 想恢复强校验：把 P4OtaTargetCheck 加回来，并在 httpOtaUpload / bleOtaBegin 里调用。

static void httpP4OtaIdentity() {
  // Including the compiled stamp in the response keeps it in the linked image.
  String body = "{\"ok\":true,\"target\":\"";
  body += p4OtaBoardTarget();
  body += "\",\"buildStamp\":\"";
  body += p4OtaImageStamp;
  body += "\"}";
  server.send(200, "application/json", body);
}
