#pragma once
// ═══════════════════════════════════════════════════════════════════════════
// 上游 Wi-Fi 中继（AP + STA + NAPT）
// ═══════════════════════════════════════════════════════════════════════════
//
// 现象：手机连 P4 热点（192.168.4.1）后就没网了 —— 因为 P4 只是个 AP。
//
// 做法：把 Wi-Fi 切到 AP+STA，STA 连家里的路由器，再用 lwIP 的 NAPT
// （IP 转发 + 端口映射）把 AP 侧客户端的流量转出去。
//
//   · 本机编译用的 sdkconfig 里 CONFIG_LWIP_IP_FORWARD / IPV4_NAPT 都是 y，
//     所以 esp_netif_napt_enable() 可以直接用；
//   · AP 的 DHCP 要把 DNS 改成上游的 DNS，否则客户端「有 IP 但解析不了域名」，
//     看起来还是没网 —— 这一步最容易漏；
//   · 连不上时不阻塞：WiFi.begin() 只是发起，真正的状态由 p4UpLoop() 每秒轮询，
//     失败每 15 s 重试一次，不重启任何总线。
//
// 注意：不要调 WiFi.disconnect(true) / WiFi.mode(WIFI_OFF)。本机 Wi-Fi 是
// esp-hosted（P4 + C6），关掉 Wi-Fi 会把 Hosted 传输一起拆掉，页面上就再也
// 连不回来了。
// ═══════════════════════════════════════════════════════════════════════════

#include <esp_netif.h>
#include <Preferences.h>

#define P4_UP_NS "wifi"
#define P4_UP_SSID "up_ssid"
#define P4_UP_PASS "up_pass"
#define P4_UP_ON "up_on"
#define P4_UP_RADIO_ON "radio_on"      // Wi-Fi 总开关（关掉后下一轮上电也不起 AP）
#define P4_UP_SLEEP_EN "ap_sleep_en"   // 热点休眠开关：开机后 N 分钟无连接自动关
#define P4_UP_SLEEP_MIN "ap_sleep_min" // 休眠分钟数（1-120，默认 5）
#define P4_UP_BOOT_ON "boot_on"        // 上电恢复 Wi-Fi：无论手动/自动关，下次上电强制开（默认开）
#define P4_UP_RETRY_MS 15000u
#define P4_UP_RADIO_OFF_MS 30000u      // 下发关闭后的可撤销窗口

static String p4UpSsid;
static String p4UpPass;
static bool p4UpEnabled = false;      // 用户打开过中继
static bool p4UpHaveCfg = false;
static bool p4UpPending = false;      // 需要重新发起连接
static bool p4UpConnected = false;
static bool p4UpNapt = false;
static uint32_t p4UpLastTryMs = 0;
static uint32_t p4UpAttempts = 0;
static uint32_t p4UpConnectedMs = 0;
static char p4UpLastErr[40] = "";

// Wi-Fi 总开关：关闭前给 30 秒可撤销窗口，真正关闭后写 NVS。
// 上电恢复：boot_on 默认开，覆盖持久化的关态 —— 无论上次是手动关还是休眠自动关，
// 下次上电都强制重新开启 Wi-Fi。关掉 boot_on 才恢复"关掉后重启仍关"的旧行为。
static bool p4RadioOn = true;              // 当前（或本轮上电）射频状态
static bool p4RadioLoaded = false;
static bool p4RadioPendingFromSleep = false;
static bool p4RadioPending = false;        // 已预约关闭，尚未真正执行
static uint32_t p4RadioOffAtMs = 0;
static bool p4BootOn = true;               // 上电恢复 Wi-Fi（默认开）
static bool p4SleepEn = false;             // 热点休眠（默认关，用户可选开）
static uint8_t p4SleepMin = 5;             // 无连接休眠分钟数（1-120）
static bool p4SleepEverConnected = false;  // 本轮上电是否曾有过 AP 客户端（有过则不再休眠）

static bool p4RadioPowered() { return p4RadioOn; }
static void p4UpDisable();  // 定义在下方；关射频时先停中继

static void p4RadioLoad() {
  if (p4RadioLoaded) return;
  Preferences p;
  if (p.begin(P4_UP_NS, true)) {
    const bool stored = p.getBool(P4_UP_RADIO_ON, true);
    p4BootOn = p.getBool(P4_UP_BOOT_ON, true);
    p4SleepEn = p.getBool(P4_UP_SLEEP_EN, false);
    const uint8_t mn = (uint8_t)p.getUInt(P4_UP_SLEEP_MIN, 5u);
    p4SleepMin = (mn >= 1u && mn <= 120u) ? mn : 5u;
    p.end();
    // boot_on 开：本轮强制起 Wi-Fi，忽略持久化的关态。
    p4RadioOn = p4BootOn ? true : stored;
  }
  p4RadioLoaded = true;
}

// 保存新增的两个 Wi-Fi 策略（上电恢复 / 热点休眠），只读 radio 状态不动。
static bool p4RadioSavePolicy() {
  Preferences p;
  if (!p.begin(P4_UP_NS, false)) return false;
  const bool ok = p.putBool(P4_UP_BOOT_ON, p4BootOn) == sizeof(bool) &&
                  p.putBool(P4_UP_SLEEP_EN, p4SleepEn) == sizeof(bool) &&
                  p.putUInt(P4_UP_SLEEP_MIN, p4SleepMin) == sizeof(uint32_t);
  p.end();
  return ok;
}

static bool p4RadioSave() {
  Preferences p;
  if (!p.begin(P4_UP_NS, false)) return false;
  const bool ok = p.putBool(P4_UP_RADIO_ON, p4RadioOn);
  p.end();
  return ok;
}

static bool p4RadioScheduleOff(uint32_t windowMs, bool fromSleep = false) {
  p4RadioLoad();
  if (!p4RadioOn) return true;             // 已经是关的，幂等
  if (p4RadioPending) return true;         // 已有预约，不叠加
  p4RadioPendingFromSleep = fromSleep;
  p4RadioPending = true;
  p4RadioOffAtMs = (uint32_t)millis() + windowMs;
  return true;
}

static bool p4SleepSuppressed = false;

static bool p4RadioCancelOff() {
  if (!p4RadioPending) return false;
  if (p4RadioPendingFromSleep) p4SleepSuppressed = true;
  p4RadioPending = false;
  p4RadioOffAtMs = 0;
  return true;
}

// 真正关射频：先停中继，再关 Wi-Fi。AP / Web / OTA 会一起消失，
// 因此只在 30 秒撤销窗口结束后由 loop() 调用，绝不在 HTTP 请求里做。
static void p4RadioExecuteOff() {
  p4RadioPending = false;
  p4RadioOffAtMs = 0;
  p4UpDisable();
  p4RadioOn = false;
  p4RadioSave();
  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_OFF);
}

static void p4RadioTick() {
  if (!p4RadioOn || !p4RadioPending) return;
  if ((int32_t)((uint32_t)millis() - p4RadioOffAtMs) >= 0) p4RadioExecuteOff();
}

// 热点休眠：开机后 p4SleepMin 分钟内若从未有 AP 客户端连上，则预约关闭 Wi-Fi
//（走 30 秒可撤销窗口，和手动关闭同一路径）。一旦本轮上电有客户端连过就永久放弃休眠，
// 直到下次上电重新计时。boot_on 打开时休眠关掉 Wi-Fi 后下次上电会自动恢复。
static uint32_t p4SleepBootMs = 0;  // 0 = 尚未开始计时
static void p4SleepTick() {
  if (!p4RadioOn) return;
  if (p4SleepBootMs == 0u) p4SleepBootMs = (uint32_t)millis();
  if (!p4SleepEverConnected && WiFi.softAPgetStationNum() > 0) p4SleepEverConnected = true;
  if (p4RadioPending && p4RadioPendingFromSleep && (!p4SleepEn || p4SleepEverConnected))
    p4RadioCancelOff();
  if (!p4SleepEn || p4SleepSuppressed || p4SleepEverConnected || p4RadioPending) return;
  // 页面卡死修复（2026-12-12）：关 WiFi 前必须确认当前没有任何 AP 客户端。
  // 否则手机刚连上/正在连接时被休眠计时踢掉，表现就是「192.168.4.1 进不去、
  // 要重启」。有客户端时重置计时器，等人走了再重新算 p4SleepMin 分钟。
  if (WiFi.softAPgetStationNum() > 0) {
    p4SleepBootMs = (uint32_t)millis();
    return;
  }
  const uint32_t limit = (uint32_t)p4SleepMin * 60000UL;
  if ((uint32_t)((uint32_t)millis() - p4SleepBootMs) >= limit) {
    p4RadioScheduleOff(P4_UP_RADIO_OFF_MS, true);
  }
}

static String p4RadioStatusJson() {
  p4RadioLoad();
  String j = "{";
  j += "\"on\":"; j += p4RadioOn ? "true" : "false";
  j += ",\"pending\":"; j += p4RadioPending ? "true" : "false";
  if (p4RadioPending) {
    const int32_t leftMs = (int32_t)(p4RadioOffAtMs - (uint32_t)millis());
    j += ",\"offInSec\":"; j += String(leftMs > 0 ? (uint32_t)((leftMs + 999) / 1000) : 0);
  } else {
    j += ",\"offInSec\":0";
  }
  j += ",\"windowSec\":"; j += String(P4_UP_RADIO_OFF_MS / 1000UL);
  j += ",\"bootOn\":"; j += p4BootOn ? "true" : "false";
  j += ",\"sleepEn\":"; j += p4SleepEn ? "true" : "false";
  j += ",\"sleepMin\":"; j += String((unsigned)p4SleepMin);
  j += ",\"sleepEverConnected\":"; j += p4SleepEverConnected ? "true" : "false";
  j += ",\"sleepSuppressed\":"; j += p4SleepSuppressed ? "true" : "false";
  j += ",\"sleepLeftSec\":";
  if (p4SleepEn && !p4SleepSuppressed && !p4SleepEverConnected && p4SleepBootMs != 0u) {
    const uint32_t limit = (uint32_t)p4SleepMin * 60000UL;
    const uint32_t elapsed = (uint32_t)((uint32_t)millis() - p4SleepBootMs);
    j += String(elapsed < limit ? (limit - elapsed + 999UL) / 1000UL : 0UL);
  } else {
    j += "0";
  }
  j += "}";
  return j;
}

static bool p4UplinkWanted() { return p4RadioOn && p4UpEnabled && p4UpHaveCfg; }

static void p4UpLoad() {
  Preferences p;
  if (!p.begin(P4_UP_NS, true)) return;
  p4UpSsid = p.getString(P4_UP_SSID, "");
  p4UpPass = p.getString(P4_UP_PASS, "");
  p4UpEnabled = p.getBool(P4_UP_ON, false);
  p.end();
  p4UpHaveCfg = p4UpSsid.length() > 0;
  if (p4UplinkWanted()) p4UpPending = true;
}

static bool p4UpSave() {
  Preferences p;
  if (!p.begin(P4_UP_NS, false)) return false;
  const bool ok = p.putString(P4_UP_SSID, p4UpSsid) == p4UpSsid.length() &&
                  p.putString(P4_UP_PASS, p4UpPass) == p4UpPass.length() &&
                  p.putBool(P4_UP_ON, p4UpEnabled);
  p.end();
  return ok;
}

// 打开 / 更新上游：只存配置并把连接排进队列，真正 begin() 在 loop 里做，
// 这样 HTTP 请求不会被扫描+关联的几秒钟卡住。
static bool p4UpApply(const String &ssid, const String &pass) {
  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 63) return false;
  p4UpSsid = ssid;
  p4UpPass = pass;
  p4UpHaveCfg = true;
  p4UpEnabled = true;
  p4UpPending = true;
  p4UpConnectedMs = 0;
  p4UpLastErr[0] = '\0';
  return p4UpSave();
}

// 关闭中继：断开 STA，把 Wi-Fi 退回纯 AP。不动 AP 本身，页面不会掉线。
static void p4UpDisable() {
  p4UpEnabled = false;
  p4UpPending = false;
  p4UpConnected = false;
  p4UpNapt = false;
  p4UpConnectedMs = 0;
  p4UpSave();
  WiFi.disconnect(false, false);
  if (WiFi.getMode() != WIFI_AP) WiFi.mode(WIFI_AP);
}

// AP 的 DHCP 下发上游 DNS。不做这一步，客户端能 ping IP 却解析不了域名。
static void p4UpSyncDns() {
  esp_netif_t *sta = WiFi.STA.netif();
  esp_netif_t *ap = WiFi.AP.netif();
  if (!sta || !ap) return;
  esp_netif_dns_info_t dns = {};
  if (esp_netif_get_dns_info(sta, ESP_NETIF_DNS_MAIN, &dns) != ESP_OK ||
      dns.ip.type != ESP_IPADDR_TYPE_V4 || dns.ip.u_addr.ip4.addr == 0) {
    dns = {};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = htonl(0x08080808u);  // 8.8.8.8 兜底
  }
  esp_netif_dhcps_stop(ap);
  esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER,
                         &dns.ip.u_addr.ip4, sizeof(esp_ip4_addr_t));
  esp_netif_dhcps_start(ap);
}

static bool p4UpEnableNapt() {
  esp_netif_t *ap = WiFi.AP.netif();
  if (!ap) return false;
  return esp_netif_napt_enable(ap) == ESP_OK;
}

// 每秒调一次（loop()）。
static void p4UpLoop() {
  p4RadioLoad();
  p4SleepTick();
  p4RadioTick();
  const uint32_t now = (uint32_t)millis();

  if (!p4RadioOn) {
    p4UpConnected = false;
    p4UpNapt = false;
    return;
  }
  if (!p4UplinkWanted()) {
    p4UpConnected = false;
    return;
  }

  if (p4UpPending) {
    p4UpPending = false;
    p4UpAttempts++;
    p4UpLastTryMs = now;
    if (WiFi.getMode() != WIFI_AP_STA) {
      if (!WiFi.mode(WIFI_AP_STA)) {
        snprintf(p4UpLastErr, sizeof(p4UpLastErr), "mode-failed");
        return;
      }
    }
    WiFi.begin(p4UpSsid.c_str(), p4UpPass.c_str());
    return;
  }

  const bool linked = (WiFi.status() == WL_CONNECTED);
  if (linked) {
    if (!p4UpConnected) {
      p4UpConnected = true;
      p4UpConnectedMs = now;
      p4UpLastErr[0] = '\0';
      // 先开转发，再改 DHCP 的 DNS：顺序反了会让已连上的客户端拿到旧 DNS。
      p4UpNapt = p4UpEnableNapt();
      p4UpSyncDns();
    } else if (!p4UpNapt) {
      p4UpNapt = p4UpEnableNapt();
    }
    return;
  }

  p4UpConnected = false;
  p4UpNapt = false;
  if ((uint32_t)(now - p4UpLastTryMs) >= P4_UP_RETRY_MS) {
    p4UpAttempts++;
    p4UpLastTryMs = now;
    WiFi.begin(p4UpSsid.c_str(), p4UpPass.c_str());
  }
}

static String p4UpStatusJson() {
  String j = "{";
  j += "\"enabled\":"; j += p4UpEnabled ? "true" : "false";
  j += ",\"haveCfg\":"; j += p4UpHaveCfg ? "true" : "false";
  j += ",\"ssid\":\""; j += p4UpSsid; j += "\"";
  j += ",\"connected\":"; j += p4UpConnected ? "true" : "false";
  j += ",\"napt\":"; j += p4UpNapt ? "true" : "false";
  j += ",\"ip\":\""; j += p4UpConnected ? WiFi.localIP().toString() : String(""); j += "\"";
  j += ",\"rssi\":"; j += p4UpConnected ? String((int)WiFi.RSSI()) : String("0");
  j += ",\"attempts\":"; j += (unsigned long)p4UpAttempts;
  j += ",\"upSec\":"; j += p4UpConnected ? (unsigned long)((millis() - p4UpConnectedMs) / 1000UL) : 0UL;
  j += ",\"stations\":"; j += String((int)WiFi.softAPgetStationNum());
  j += ",\"error\":\""; j += p4UpLastErr; j += "\"";
  j += ",\"radio\":"; j += p4RadioStatusJson();
  j += "}";
  return j;
}
