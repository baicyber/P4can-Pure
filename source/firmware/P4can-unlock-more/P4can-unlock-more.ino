// P4-CAN Universal v3.29.3 - Model 3/Y / Model YL firmware

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <nvs_flash.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <freertos/semphr.h>
#include <Update.h>
#include <BLEDevice.h>
#include <BLEUtils.h>
#include <BLEScan.h>
#include <BLEAdvertisedDevice.h>
#include <BLEClient.h>
#include <BLESecurity.h>
#if defined(CONFIG_BLUEDROID_ENABLED)
#include <esp_gap_ble_api.h>
#elif defined(CONFIG_NIMBLE_ENABLED)
#include <host/ble_gap.h>
#include <host/ble_store.h>
#include <nimble/nimble_port.h>
#endif
#include "driver/twai.h"
#include "pin_config.h"

#ifndef P4CAN_SERIAL_DIAGNOSTICS
#define P4CAN_SERIAL_DIAGNOSTICS 0
#endif
#include "serial_diag.h"
#if P4CAN_SERIAL_DIAGNOSTICS
#error "USB CAN logger requires diagnostics disabled to preserve protocol framing"
#endif
#if !ARDUINO_USB_MODE || !ARDUINO_USB_CDC_ON_BOOT
#error "USB CAN logger requires Hardware CDC and JTAG with CDC on boot"
#endif
#include "index_html.h"
#include "lab_fonts.h"
#include "dashboard_icon.h"
#include "vehicle_profile.h"
#include "p4_can.h"
#include "esp32-hal-hosted.h"
#include "p4_network.h"
#include "p4_uplink.h"
#include "summon_state_pure.h"
#include "auto_blinker_pure.h"
#include "runtime_gate_pure.h"
#include "can_task_diagnostics_pure.h"
#include "can_research_capture_pure.h"
#include "das_status_pure.h"
#include "ap_display_hold_pure.h"
#include "mode_h_pure.h"
#include "pedal_map_session_pure.h"
#include "ulc_compositor_pure.h"
#include "feature_config_migration_pure.h"
#include "can_busoff_persistence_pure.h"
#include "auto_lane_change_enable_pure.h"
#include "country_override_pure.h"
#include "nvs_keep_ble_reset_pure.h"
#include "tsl9_input_scheduler_pure.h"
#include "driver_window_lab_pure.h"
#include "preheat_pure.h"
#include "driver_monitor_capture_pure.h"
#include "r79_fixed_policy_pure.h"
#include "r79_dms_composition_pure.h"
#include "tsl9_hands_on_0x399_pure.h"
#include "fixed_point_pure.h"
#include "text_format_arduino.h"
#include "json_writer_arduino.h"
#include "board_temp.h"     // P4-CAN 板载芯片温度（/api/system/chip-temp，App/F50 读取）

#define FW_VERSION "v3.29.3"

#include "continuous_ap_fsm_pure.h"
#include "p4can_core_state.h"
#include "p4_run_crumb.h"   // 崩溃面包屑 + RTC 保留区自检（OTA 可上，不动分区表）
#include "p4can_forward.h"
#include "can_gpio_runtime.h"
#include "can_usb_logger.h"
#include "can_research_capture.h"
#include "driver_monitor_capture.h"
#include "ff_lab.h"        // 非凡遥测：电量 / 续航 / 胎压，/api/fflab 给 App 码表
#include "tpms_decode.h"   // 四轮胎压 0x31F / 0x219 只读解码（/api/feifan/gauge 与 /api/fflab 同源）
#include "ble_host.h"      // 共享 NimBLE 主机引用计数（S3XY / TSL / BLE 控制通道）
#include "s3xy_ble.h"
#include "can_core.h"
#include "can_busoff_persistence.h"
#include "vehicle_logic.h"
#include "continuous_ap_runtime.h"
#include "automatic_shift/gear_shift_runtime.h"
#include "fsd_ui_hide.h"   // 隐藏 FSD 界面 / 权益等级：0x7FF mux2 tier + 0x331 等级（默认全关）
#include "preheat_runtime.h"
#include "web_api.h"
#include "can_runtime.h"
// BLE 控制通道（App / F50 蓝牙网关）：放最后，直接复用 web_api / 灯光 / OTA 的运行时与保存函数。
#include "ble_link.h"
#include "can_usb_logger_task.h"

extern "C" bool verifyRollbackLater() { return true; }

// 串口/USB 枚举等待 + ESP-Hosted 引脚准备。原来插在 CAN 初始化之前，白白
// 占掉上电头 ~400 ms —— 正好盖住车机读 DAS 配置的窗口。现在只在 CAN 任务
// 已启动（或纯 Web 恢复分支）之后调用，只影响 WiFi/Web/日志，不挡 0x331。
static void p4BootNetworkPrepare() {
  delay(300);
  p4CrumbStage(P4_CRUMB_NET_PREPARE);
  // hostedSetPins 是幂等的，偶发失败会让 WiFi/BLE 整块不可用（页面进不去、
  // 蓝牙也连不上，只剩 CAN）。失败后再试一次，成本 200 ms，无副作用。
  bool netReady = p4NetworkPrepare();
  if (!netReady) {
    delay(200);
    netReady = p4NetworkPrepare();
  }
  if (!netReady)
    Serial.println("[P4-CAN WiFi] HOSTED_PINS_FAILED: WiFi/BLE initialization blocked");
}

void setup() {
  bootTime = millis();
  p4RtcPersistSanitize();
  const auto resetReason = esp_reset_reason();
  rtcBootCount++;
  p4CrumbRtcCheck(rtcBootCount);
  lastResetReasonRaw = (uint32_t)resetReason;
  // 真掉电后没有「上一次运行」，冷启动不推一条 UNKNOWN·0s 噪声。
  if (!p4RtcColdBoot) {
    rtcResetRing[rtcResetRingHead] = {lastResetReasonRaw, rtcUptimeSec};
    rtcResetRingHead = (uint8_t)((rtcResetRingHead + 1u) % RTC_RESET_RING_LEN);
    if (rtcResetRingCount < RTC_RESET_RING_LEN) rtcResetRingCount++;
  }
  rtcUptimeSec = 0;
  bootDiagLoad();
  Serial.begin(115200);
  p4CrumbStage(P4_CRUMB_NVS_INIT);
#if P4CAN_SERIAL_DIAGNOSTICS
  esp_reset_reason_t reset_reason = esp_reset_reason();
  Serial.printf("\n=== P4-CAN Unified BOOT ===\n");
  Serial.printf("Reset reason: %d (%s)\n", reset_reason, resetReasonName(reset_reason));
  Serial.printf("RTC boot count: %lu\n", (unsigned long)rtcBootCount);
  if (reset_reason == ESP_RST_BROWNOUT) {
    Serial.println("WARNING: Brownout detected!");
  }
  Serial.printf("IDF version: %s\n", esp_get_idf_version());
#endif

  // NVS init. Universal v3.x never auto-erases a configured profile because of an
  // initialization error. An explicit first-Universal migration or Factory
  // Reset is the only path that erases the full NVS partition.
  esp_err_t err = nvs_flash_init();
  if (err != ESP_OK) {
    vehicleProfileNvsError = true;
    vehicleProfileSetupMode = true;
    P4CAN_SERIAL_PRINTF("NVS: Init failed %d (%s) -> SAFE SETUP MODE, no CAN/BLE\n",
                  (int)err, esp_err_to_name(err));
  } else {
    bool keepBleResetGuardActive = false;
    const bool keepBleResetGuardReadOk =
        resetNvsKeepBleGuardRead(keepBleResetGuardActive);
    const NvsKeepBleGuardBootActionPure keepBleBootAction =
        nvsKeepBleGuardBootActionPure(
            keepBleResetGuardReadOk, keepBleResetGuardActive);
    if (keepBleBootAction == NVS_KEEP_BLE_GUARD_SAFE_ERROR_PURE) {
      vehicleProfileNvsError = true;
      vehicleProfileSetupMode = true;
      P4CAN_SERIAL_PRINTLN("BLE-preserving reset guard unreadable -> SAFE SETUP MODE");
    } else if (keepBleBootAction == NVS_KEEP_BLE_GUARD_RECOVER_PURE) {
      if (!resetNvsKeepBleRecoverIfNeeded()) {
        vehicleProfileNvsError = true;
        P4CAN_SERIAL_PRINTLN("BLE-preserving reset recovery failed -> SAFE SETUP MODE");
      } else {
        P4CAN_SERIAL_PRINTLN("BLE-preserving reset recovered after interrupted reset");
      }
      vehicleProfileSetupMode = true;
    } else {
      CheckedPreferences profileProbe;
      bool universalInitialized = false;
      uint8_t storedProfile = VEHICLE_PROFILE_NONE;
      const bool profileProbeOpened =
          profileProbe.begin(VEHICLE_PROFILE_NAMESPACE, true);
      if (profileProbeOpened) {
        universalInitialized = profileProbe.getBool(VEHICLE_UNIVERSAL_INIT_KEY, false);
        storedProfile = profileProbe.getUChar(VEHICLE_PROFILE_KEY, VEHICLE_PROFILE_NONE);
        vehicleProfileMigrationNotice = profileProbe.getBool(VEHICLE_MIGRATION_NOTICE_KEY, false);
      }
      const bool profileProbeReadOk = profileProbeOpened && profileProbe.ok();
      profileProbe.end();

      if (!profileProbeReadOk) {
        vehicleProfileNvsError = true;
        vehicleProfileSetupMode = true;
        P4CAN_SERIAL_PRINTLN("Vehicle profile read failed -> SAFE SETUP MODE, preserving NVS");
      } else if (!vehicleProfileValid(storedProfile)) {
        if (!universalInitialized) {
          P4CAN_SERIAL_PRINTLN("Universal first boot: erasing previous NVS configuration...");
          if (nvs_flash_erase() == ESP_OK && nvs_flash_init() == ESP_OK &&
              vehicleProfileWriteBootstrapMarker(true)) {
            vehicleProfileMigrationNotice = true;
          } else {
            vehicleProfileNvsError = true;
            P4CAN_SERIAL_PRINTLN("Universal migration erase/re-init failed -> SAFE SETUP MODE");
          }
        }
        vehicleProfileSetupMode = true;
      } else if (!vehicleProfileLoadFromNvs()) {
        vehicleProfileSetupMode = true;
        P4CAN_SERIAL_PRINTLN("Vehicle profile invalid/incomplete -> SAFE SETUP MODE");
      }
    }
  }

  canTxBarrierMutex = xSemaphoreCreateMutex();
  if (!canTxBarrierMutex) {
    P4CAN_SERIAL_PRINTLN("CAN TX recovery barrier allocation failed! Rebooting...");
    restartP4CanSafely();
  }
  // 顺序不能反：先读出「上一次运行」的落盘现场，再由下面的阶段切换覆盖它。
  p4CrumbLoadPrev(rtcBootCount);
  p4RadioLoad();
  canUsbLoadMode();
  setCanTxAdministrativeHold(false);
  p4CrumbStage(P4_CRUMB_PROFILE);
  // No valid profile means fail-closed setup mode: Wi-Fi/Web/OTA/profile
  // selection only. CAN controllers, CAN tasks, recovery supervisor and BLE
  // are not initialized.
  if (vehicleProfileSetupMode || vehicleProfileNvsError) {
    P4CAN_SERIAL_PRINTF("PROFILE SETUP MODE profile=%u nvsError=%s migrationNotice=%s\n",
                  (unsigned)activeVehicleProfile, vehicleProfileNvsError ? "YES" : "NO",
                  vehicleProfileMigrationNotice ? "YES" : "NO");
    p4BootNetworkPrepare();
    if (p4RadioPowered()) wifiApBootStart();
    BaseType_t retWeb = xTaskCreatePinnedToCore(webTask, "web", 12288, nullptr, 3, &webTaskHandle, 1);
    if (retWeb != pdPASS) {
      P4CAN_SERIAL_PRINTF("Web task creation failed in setup mode: %d\n", retWeb);
      restartP4CanSafely();
    }
    P4CAN_SERIAL_PRINTLN("BOOT SAFE SETUP MODE");
    return;
  }

  // CAN GPIO mapping is loaded once before any TWAI install. A corrupt record
  // falls back to the compiled default wiring instead of disabling CAN, and is
  // reported in More features > CAN GPIO so it can be repaired safely.
  (void)p4CanGpioLoadAtBoot();
  if (*p4CanGpioLastError)
    P4CAN_SERIAL_PRINTF("[P4-CAN] %s\n", p4CanGpioLastError);

  P4CAN_SERIAL_PRINTF("Vehicle Profile=%s CAN A=%s CAN B=%s Turn=%s\n",
                vehicleProfileName(activeVehicleProfile),
                activeProfileCanAName(),
                activeProfileCanBName(),
                turnSignalVariantName(activeTurnSignalVariant));

  // Load configs. Universal v3.x starts from a full fresh NVS on first Universal boot,
  // so only the Universal schema/default interpretation is required here.
  p4CrumbStage(P4_CRUMB_CONFIG);
  nvsSchemaRead();
  (void)(featureConfigMigrateToSchema2() && featureConfigMigrateToSchema3());
  featureCfgLoad();
  ffLabLoad();
  // EAP 防重启：在 CAN 初始化之前把开关和缓存的 0x331 读回来。
  // 顺序很重要 —— 开关必须在第一帧 0x331 到达前就位，否则本上电周期
  // 的补发窗口等于没开（这也是「每轮上电都要重启车机」的根因之一）。
  feifanEapNrLoad();
  // 灯光功能（作者 v3.35.6 整页）：AP 远光 / 频闪 / 后雾灯 / 动态刹车灯。
  ffLightLoad();
  gearShiftConfigLoad();   // 自动换挡（SmartShift）：默认关闭，CAN 初始化前读回
  fsdHideConfigLoad();     // 隐藏 FSD 界面 / 权益等级：默认关闭且等级 3（原行为）
  preheatMenuLoad();
  sruLoad();
  continuousApControlLoad();
  nagCfgLoad();
  summonCfgLoad();
  ulcCfgLoadAndMigrate();
  retiredLabSpeedSettingsCleanup();
  visionControlCfgLoad();
  autoLaneChangeLabCfgLoadAndMigrate();
  countryOverrideCfgLoad();
  r79CfgLoad();
  s3xyAutoLoadConfig();
  nvsSchemaFinalize();
  canBusOffPersistenceLoad();
  if (labMenuEnabled) {
    researchCaptureInit();
    driverMonitorCaptureInit();
  } else {
    P4CAN_SERIAL_PRINTLN("CAN Research Capture: LAB OFF · resources not allocated");
    P4CAN_SERIAL_PRINTLN("Driver Monitoring Capture: LAB OFF · resources not allocated");
  }

  P4CAN_SERIAL_PRINTF("Nag mode=%u id=0x%03X torqueCount=%u enabled=%u\n",
    nagCfg.mode, nagCfg.targetId, nagCfg.torqueCount, nagCfg.enabled);
  P4CAN_SERIAL_PRINTLN("Summon Monitor=ALWAYS_ON (state/capture/priority only)");
  P4CAN_SERIAL_PRINTF("TLSSC enabled=%s highwayGate=%s (0x3FD mux0 bit38/39)\n",
                tlsscEnabled ? "true" : "false",
                tlsscHighwayGateEnabled ? "true" : "false");
  P4CAN_SERIAL_PRINTF("LAB enabled=%s ULC alcOff=%u blind=%u ulcOff=%u confirmTiming=%u legacyGate=AUTOSTEER policyGate=AP_ACTIVE\n",
                labMenuEnabled ? "ON" : "OFF",
                (unsigned)lab3f8AlcMode, (unsigned)lab3f8UlcBlindMode,
                (unsigned)lab3f8UlcOffHighwayMode, (unsigned)ulcNoConfirmTimingMode);
  P4CAN_SERIAL_PRINTF("R79 mode=%u bit19=0 bit47=%s bit18Mode=%u mode1WaitMode=%u mode1DelayMs=%u mode2Reinject=%u mode2DelayMs=%u policy=DEFAULT_ON_MANUAL_DR_SUSPEND\n",
                (unsigned)r79TransportMode, r79Hw3Active() ? "STOCK" : "1",
                (unsigned)r79Bit18Policy,
                (unsigned)r79Mode1TxWaitMode, (unsigned)r79Mode1DelayMs,
                r79Mode2ReinjectEnabled ? 1u : 0u,
                (unsigned)r79Mode2DelayMs);
  P4CAN_SERIAL_PRINTF("S3XY bluetooth=%s auto-connect=%s registry=%u/%u\n",
                s3xyBluetoothEnabled ? "ON" : "OFF",
                s3xyAutoEnabled ? "true" : "false",
                (unsigned)s3xyRegisteredCount(), (unsigned)S3XY_MAX_DEVICES);

  // Board power-on is treated as the wake signal for RX.
  // Existing per-feature validity gates still control every injection/TX path.
  P4CAN_SERIAL_PRINTLN("Driver-wake power detected. Starting CAN init immediately...");

  // Match the reference's physical controller order, regardless of profile.
  p4CrumbStage(P4_CRUMB_CAN_INSTALL);
  bool allCanReady = true;
  for (uint8_t bus = 0; bus < P4_CAN_COUNT; ++bus) {
    const bool ready = p4CanInstall(bus, canUsbPassive(),
        bus == p4CanBusB() ? TWAI_TX_QUEUE_LEN : 32);
    allCanReady = ready && allCanReady;
    Serial.printf("[P4-CAN] CAN%u %s TWAI%u TX%d RX%d %s: %s\n", bus + 1,
        p4CanNames[bus], bus, p4CanTxPins[bus], p4CanRxPins[bus],
        canUsbPassive() ? "LISTEN_ONLY" : "NORMAL", esp_err_to_name(p4CanInitError[bus]));
  }
  // P 档随机重启修复：上电/唤醒瞬间 TWAI 可能还处在 BUS-OFF / RECOVERING，
  // twai_start_v2() 偶发失败 → allCanReady=false。旧逻辑在这里直接
  // restartP4CanSafely() 整机重启；由于成功启动后 canBootFailClear() 会把
  // 预算清零，每次失败都是「单次」重启，永远到不了降级阈值。
  // 新逻辑：先就地卸载重装重试（p4CanReinstall 会等 recovering 结束），
  // 仍失败则进降级模式保住 Web/OTA/配置入口，不再整机重启。
  if (!allCanReady) {
    p4CrumbStage(P4_CRUMB_CAN_RETRY);
    for (uint8_t attempt = 0; attempt < 3 && !allCanReady; ++attempt) {
      vTaskDelay(pdMS_TO_TICKS(250));
      allCanReady = true;
      for (uint8_t bus = 0; bus < P4_CAN_COUNT; ++bus) {
        if (p4CanOnline[bus]) continue;
        const bool ok = p4CanReinstall(bus, canUsbPassive(),
                            bus == p4CanBusB() ? TWAI_TX_QUEUE_LEN : 32u);
        allCanReady = ok && allCanReady;
      }
      if (!allCanReady)
        P4CAN_SERIAL_PRINTF("[BOOT] CAN install retry %u/3 (P-gear transient)\n",
                            (unsigned)(attempt + 1));
    }
  }
  nativeAReady = p4CanOnline[p4CanBusA()];
  twaiReady = p4CanOnline[p4CanBusB()];
  if (!allCanReady) {
    // 重试仍失败：降级而不是重启。重启既修不好物理层，又制造 P 档随机重启。
    rtcCanBootFailCount++;
    canBootDegradedMode = true;
    P4CAN_SERIAL_PRINTLN("[BOOT] CAN install failed after retries -> degraded mode (no reboot)");
  }
  // 降级模式：CAN 起不来就不再起任何 CAN 任务（再起也只会失败），
  // 但必须继续往下走把网络与 Web 拉起来 —— 否则用户连改配置的入口都没有。
  p4CrumbStage(P4_CRUMB_TASKS);
  if (!canBootDegradedMode && !canBootStartSubsystems())
    P4CAN_SERIAL_PRINTLN("[BOOT] degraded: CAN subsystems not started, web only");
  if (canBootDegradedMode) {
    setCanTxAdministrativeHold(true);
    if (recoveryStopCanTasks()) (void)p4CanStopAll();
    // 没有 RX 任务就别在页面上报「CAN 就绪」。
    nativeAReady = false;
    twaiReady = false;
    canInitTime = millis();
  }

  P4CAN_SERIAL_PRINTF("[BOOT] CAN RX tasks started at %lu ms\n", (unsigned long)(millis() - bootTime));

  // CAN 任务已经在跑（0x331 补发优先），这里才做串口等待与 WiFi 引脚准备。
  p4BootNetworkPrepare();
  // The web task also serves the BLE bridge over loopback when the AP is off.
  // WiFi 页面卡死修复：Web 任务原来优先级 1、绑 core0，和 BLE 扫描 / autoShift /
  // canSup 抢同一个核；BLE 扫描窗口阻塞时 handleClient() 长时间得不到调度，
  // 192.168.4.1 表现为完全进不去、需重启。改到 core1、优先级提到 3。
  if (p4RadioPowered()) wifiApBootStart();
  p4CrumbStage(P4_CRUMB_WEB_TASK);
  BaseType_t retWeb = xTaskCreatePinnedToCore(webTask, "web", 12288, nullptr, 3, &webTaskHandle, 1);
  if (retWeb != pdPASS) {
    P4CAN_SERIAL_PRINTF("Web task creation failed: %d\n", retWeb);
    // 降级模式下不再重启：先把页面拉起来，否则重启后又是同一个循环。
    if (!canBootDegradedMode) restartP4CanSafely();
  }

  // S3XY BLE task runs independently on core 0. If Bluetooth Master is OFF it
  // never initializes BLEDevice at all. If ON, the mapper remains lazy with no
  // saved target and auto-initializes for saved targets or explicit commands.
  if (s3xyBluetoothEnabled) {
    BaseType_t retS3xy = xTaskCreatePinnedToCore(s3xyMapperTask, "s3xyMap", 8192, nullptr, 1, &s3xyTaskHandle, 0);
    if (retS3xy != pdPASS) {
      P4CAN_SERIAL_PRINTF("S3XY mapper task creation failed: %d\n", retS3xy);
      // Mapping is diagnostic only; do not reboot or disturb proven CAN logic.
    }
  } else {
    s3xyTaskHandle = nullptr;
    P4CAN_SERIAL_PRINTLN("S3XY: OFF · BLE task not started");
  }

  // 灯光功能：独立 5 ms 任务，统一走 TX 屏障（与作者固件一致）。
  BaseType_t retLight = xTaskCreatePinnedToCore(ffLightingTask, "lighting", 5120,
                                                nullptr, 1, &lightingTaskHandle, 0);
  if (retLight != pdPASS)
    P4CAN_SERIAL_PRINTF("Lighting task creation failed: %d\n", retLight);

  // 无限距离召唤：20 ms 任务里按 10 Hz 心跳补发改写后的 0x3DB（只在开关打开且门控放行时发）。
  BaseType_t retSru = xTaskCreatePinnedToCore(sruTask, "summon", 4096,
                                              nullptr, 1, &summonTaskHandle, 0);
  if (retSru != pdPASS)
    P4CAN_SERIAL_PRINTF("Summon range task creation failed: %d\n", retSru);

  // App / F50 蓝牙控制通道：任务自己等 WiFi(esp-hosted) 就绪再 init BLE，失败不影响 CAN。
  if (!bleLinkBootStart())
    P4CAN_SERIAL_PRINTF("[BLE] control task creation failed\n");

  p4CrumbStage(P4_CRUMB_READY);
  P4CAN_SERIAL_PRINTLN("BOOT OK");
  // OTA 回滚保护（与 No-Reboot 对齐）：工程开了 CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE，
  // Update.end() 会把新镜像标为 PENDING_VERIFY；必须在这次 setup 完成时就确认。
  // 旧逻辑推迟到 loop 里 20 s 后 + webHealthy/canHealthy 才确认，radio-off 下用户
  // 关 WiFi 后很快断电重启，镜像尚未确认就被 bootloader 回滚到旧分区——旧分区在
  // radio-off 下 BLE 起不来，于是「关 WiFi 当时没事，重新上电全失效、什么都搜不到」。
  {
    const esp_partition_t *runPart = esp_ota_get_running_partition();
    esp_ota_img_states_t partState = ESP_OTA_IMG_UNDEFINED;
    if (runPart && esp_ota_get_state_partition(runPart, &partState) == ESP_OK &&
        partState == ESP_OTA_IMG_PENDING_VERIFY) {
      const esp_err_t mk = esp_ota_mark_app_valid_cancel_rollback();
      P4CAN_SERIAL_PRINTF("OTA image verified, rollback cancelled: %d\n", (int)mk);
    }
  }
  // 走到这里说明本次上电没有倒在 CAN bring-up 上：清掉启动失败预算。
  canBootFailClear();
  canUsbStartTask();
  __atomic_fetch_add(&canUsbControllerEpoch, 1U, __ATOMIC_RELAXED);
}

static void p4BootHealthTick() {
  const uint32_t elapsed = (uint32_t)millis() - bootTime;
  if (elapsed < P4_BOOT_STABLE_MS) return;
  if (!canBootDegradedMode) canBootFailClear();
}

void loop() {
  feifanEapNrService();                // 0x331 缓存落盘（非 CAN 任务，每轮上电最多一次）
#if P4CAN_SERIAL_DIAGNOSTICS
  static unsigned long lastBeatLog = 0;
  static uint32_t loopBeat = 0;
  loopBeat++;
  const unsigned long now = millis();

  if (now - lastBeatLog >= 5000) {
    lastBeatLog = now;
    const unsigned long canAgeMs = (lastCanFrameMs == 0) ? 999999 : (now - lastCanFrameMs);
    Serial.printf(
      "[BEAT] uptime=%lu loop=%lu canBeat=%lu canRxTotal=%lu webBeat=%lu canFrames=%lu canAgeMs=%lu nativeATxOk=%lu nativeATxFail=%lu sumTxOk=%lu sumTxFail=%lu heap=%u\n",
      now / 1000,
      (unsigned long)loopBeat,
      (unsigned long)canBeat,
      (unsigned long)canRxTotal(),
      (unsigned long)webBeat,
      (unsigned long)canRxTotal(),
      canAgeMs,
      (unsigned long)nativeATxOk,
      (unsigned long)nativeATxFail,
      (unsigned long)sumTxOk,
      (unsigned long)sumTxFail,
      ESP.getFreeHeap()
    );
  }
#endif
  // P4-CAN 板载芯片温度：每秒采样一次，供 /api/system/chip-temp 读取。
  p4BoardTempSample();
  // 运行时长落 RTC（每 10 s 一次，纯内存写，不碰 flash）：复位历史里用它
  // 区分「刚启动就挂」和「跑很久才挂」。WDT/panic 复位前没有机会写。
  {
    static unsigned long lastUptimeSyncMs = 0;
    const unsigned long upMs = millis();
    if (upMs - lastUptimeSyncMs >= 10000UL) {
      lastUptimeSyncMs = upMs;
      rtcUptimeSec = (uint32_t)(upMs / 1000UL);
    }
  }
  // 崩溃面包屑：RTC 每 5 s 更新（纯内存，零磨损）；NVS 由内部限速
  // （阶段变化或 ≥60 s 才落盘），崩溃后重启能看到死在哪一步、跑了多久。
  {
    static unsigned long lastCrumbMs = 0;
    const unsigned long crumbMs = millis();
    if (crumbMs - lastCrumbMs >= 5000UL) {
      lastCrumbMs = crumbMs;
      p4CrumbStage(P4_CRUMB_RUN);
      p4CrumbTick();
    }
  }
  p4BootHealthTick();
  // 上游 Wi-Fi 中继：每秒轮询 STA 状态 / 重试 / 补开 NAFT。
  // 只动 Wi-Fi，不碰 CAN/BLE，失败也不重启任何东西。
  p4UpLoop();
  vTaskDelay(pdMS_TO_TICKS(1000));
}
