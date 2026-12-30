#pragma once
// BLE ⇄ 本机 Web API 隧道（给 F50 网关用）
//
// 为什么要有这个文件：ble_link.h 原来只暴露 status 读取、6 个开关和 OTA，
// 而 dashboard 有 40+ 个路由（features / preheat / summon / nag / blinkA /
// seat / s3xy / wifi / smartshift …）。逐条在 BLE 上重写命令，等于把
// web_api.h 的语义抄一遍，两边必然漂移。
//
// 这里的做法是把固件**自己的** HTTP 服务当成后端：BLE 收到请求 → 本机
// loopback HTTP → 把响应原样分帧回传。于是 WiFi dashboard 有的功能，
// F50 通过蓝牙全都有，固件以后加接口也不需要再改 BLE 协议。
//
// 代价是这条通路的带宽（约 10–30 KB/s），所以只适合 JSON 状态/配置这类
// 小包；固件二进制仍走 ble_link.h 的 OTA 通道（绝对偏移 + 环形缓冲）。
//
// 协议（CMD 特征，文本行）：
//   api <id> <METHOD> <path> [<bodyLen>]   GET/无 body 直接执行；给了 bodyLen 则等分片
//   apib <id> <chunk>                      追加 body（原始行剩余部分，含空格也安全）
//   apie <id>                              强制执行（bodyLen 未达时用）
//   apic <id>                              放弃当前事务
// 响应（RSP 特征）：
//   j <id> <code> <len>                    头部
//   <原始 body 字节，按 MTU 切片>           恰 len 字节
//   j <id> end                             结束
//   失败：err api <reason>（busy / ota-active / bad-txn / begin / timeout）
//
// 单事务：BLE 任务是串行的，主机侧也串行调用，因此同一时刻只有一个 id 在飞。
// 万一主机断了没发 end，超过 BLEAPI_IDLE_RESET_MS 自动释放，避免通道卡死。

#include <HTTPClient.h>
#include <WiFi.h>

static constexpr uint32_t BLEAPI_TIMEOUT_MS     = 6000;   // 单请求 HTTP 超时
// 访问口令的 PBKDF2 是 120000 轮，在 C3 上单次校验要 7~10 秒，超过 6 秒的
// 通用超时就会在 WebServer 还没回包时先报 HTTPC_ERROR_READ_TIMEOUT (-11)。
// 只对这两个口令接口放宽，其余接口仍保持 6 秒，避免把慢接口拖成全隧道卡死。
static constexpr uint32_t BLEAPI_SLOW_TIMEOUT_MS = 20000; // 口令 login/change
static constexpr uint32_t BLEAPI_IDLE_RESET_MS  = 15000;  // 事务悬挂自动回收
static constexpr uint16_t BLEAPI_BODY_MAX       = 8192;   // POST body 上限
static constexpr uint32_t BLEAPI_RSP_MAX        = 65536;  // 单次响应上限
static constexpr uint16_t BLEAPI_PATH_MAX       = 200;
static constexpr uint32_t BLEAPI_RSP_WARN_MAX   = 32768;  // 声明体超过就直接拒，不进缓冲
static constexpr uint32_t BLEAPI_CHUNK_GAP_MS   = 1;      // 分帧之间喘口气（发送失败会等缓冲重试，不会丢片）

struct BleApiTxn {
  bool active;
  volatile bool pending;
  char id[10];
  char method[6];
  char path[BLEAPI_PATH_MAX];
  uint32_t expectBody;
  uint32_t startedMs;
};

static BleApiTxn bleApi = {};
static String bleApiBody;
static TaskHandle_t bleApiTaskHandle = nullptr;

// 真正的 HTTP 请求放到独立任务里做，bleLinkTask 立刻回去处理其它命令
// （who 握手、st、踢链、重开广播），不再被单次最长 6 秒的 HTTP 阻塞。
static void bleApiRunRequest() {
  bleApi.pending = true;
  if (bleApiTaskHandle) xTaskNotifyGive(bleApiTaskHandle);
}

// ── 小工具：跳过 n 个 token，返回剩余原始切片（不拷贝，允许内含空格）──
static bool bleApiRest(const char *line, uint8_t lineLen, uint8_t skip,
                       const char **out, uint8_t *outLen) {
  uint16_t i = 0;
  uint8_t seen = 0;
  while (i < lineLen && seen < skip) {
    while (i < lineLen && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) ++i;
    if (i >= lineLen) return false;
    while (i < lineLen && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') ++i;
    ++seen;
  }
  while (i < lineLen && (line[i] == ' ' || line[i] == '\t')) ++i;
  *out = line + i;
  *outLen = (uint8_t)(lineLen - i);
  return true;
}

static void bleApiReset(const char *why = nullptr) {
  if (why) bleLinkReplyErr("api", why);
  bleApi.active = false;
  bleApi.pending = false;
  bleApi.id[0] = '\0';
  bleApi.method[0] = '\0';
  bleApi.path[0] = '\0';
  bleApi.expectBody = 0;
  bleApiBody = "";
}

// ── 分帧发送：头部一行 + 裸字节 + 结束行 ─────────────────────────
// bleLinkReplyRaw 在任务上下文里会等缓冲并重试；任何一片发不出去（断链 / 超时）
// 就停止本事务，绝不再往下发残帧，避免主机拿到半截响应卡到超时。
static void bleApiSend(const char *id, int code, const String &payload) {
  char head[72];
  snprintf(head, sizeof(head), "j %s %d %lu", id, code, (unsigned long)payload.length());
  if (!bleLinkReplyRaw((const uint8_t *)head, strlen(head))) return;

  const uint32_t chunk = bleLinkMtuPayload();
  const uint32_t total = payload.length();
  const char *p = payload.c_str();
  uint32_t off = 0;
  while (off < total) {
    uint32_t n = total - off;
    if (n > chunk) n = chunk;
    if (!bleLinkReplyRaw((const uint8_t *)p + off, n)) return;
    off += n;
    if (off < total) vTaskDelay(pdMS_TO_TICKS(BLEAPI_CHUNK_GAP_MS));
  }
  snprintf(head, sizeof(head), "j %s end", id);
  bleLinkReplyRaw((const uint8_t *)head, strlen(head));
}

// ── 真正发请求 ────────────────────────────────────────────────
// 打的是固件自己的 WebServer（同步实现，由 loop() 里的 handleClient 处理）。
// 先走 127.0.0.1：不依赖 WiFi 是否连上（蓝牙单独也能用）；失败再用 STA 地址
// 试一次，覆盖极少数 loopback netif 没编进固件的构建。
static int bleApiFetch(const String &url, const String &method,
                       const String &body, String *payload) {
  HTTPClient http;
  http.setConnectTimeout(1500);
  const bool slowAuth = url.indexOf("/api/access/login") >= 0 ||
                        url.indexOf("/api/access/change") >= 0;
  http.setTimeout(slowAuth ? BLEAPI_SLOW_TIMEOUT_MS : BLEAPI_TIMEOUT_MS);
  http.setReuse(false);
  if (!http.begin(url)) return -2;
  http.addHeader("Connection", "close");
  http.addHeader("X-P4-BLE", "1");
  if(p4BridgeSecret.length()==64)http.addHeader("X-P4-Internal",p4BridgeSecret);

  int code = -1;
  if (method == "POST") {
    if (body.length()) {
      http.addHeader("Content-Type", url.indexOf("/api/access/change")>=0 ? "application/x-www-form-urlencoded" : "application/json");
      code = http.POST((uint8_t *)body.c_str(), body.length());
    } else {
      code = http.POST((uint8_t *)"", 0);
    }
  } else if (method == "PUT") {
    http.addHeader("Content-Type", "application/json");
    code = http.PUT((uint8_t *)body.c_str(), body.length());
  } else {
    code = http.GET();
  }

  if (code > 0) {
    // 先把「声明体大小」看一遍：整页 / CSV 这类几百 KB 的响应如果先 getString()
    // 再截断，等于让固件把整包缓进内存（还会把唯一的 HTTP 连接占住），
    // 蓝牙隧道（10–30 KB/s）也永远拉不完。直接 -3 让上层回 too-large。
    const int declared = http.getSize();
    if (declared > (int)BLEAPI_RSP_WARN_MAX) { http.end(); return -3; }
    *payload = http.getString();   // chunked 由 HTTPClient 自己解码
    if (payload->length() > BLEAPI_RSP_MAX) payload->remove(BLEAPI_RSP_MAX);
  }
  http.end();
  return code;
}

static void bleApiRun() {
  const String id = bleApi.id;
  const String method = bleApi.method;
  const String path = bleApi.path;
  String body = bleApiBody;       // ESP32 的 String 没有 swap，直接拷一份
  const uint32_t epoch = bleLinkEpoch;
  bleApi.active = false;          // 先放开，HTTP 期间允许下一个事务排进来
  bleApiBody = "";

  const bool access=path.startsWith("/api/access/");
  // 口令接口一律不再要求链路加密。命令特征去掉 WRITE_ENC 之后链路必然是明文
  // （那是为了避免 iOS 把板子当成「已配对配件」常驻 设置>蓝牙 并抢走链路），
  // 这里再卡一次加密就成死锁：读认证状态回 403 → App 永远不弹密码 → 其余接口
  // 全部 401 → 表现就是「连上了不让输密码，CAN 也读不到」。请求只可能来自本机
  // loopback 隧道（X-P4-Internal / X-P4-BLE 头），口令仍由 p4AccessPassword
  // 与 token 校验，安全边界没有放宽。
  if (!access && !p4BleAllowed()) {
    bleApiSend(id.c_str(),401,"{\"ok\":false,\"error\":\"auth-required\"}");return;
  }
  // Local BLE endpoint. Keep vehicle commands off the Wi-Fi HTTP server.
  const bool turnSupported = activeTurnSignalVariant != TURN_SIGNAL_UNSET;
  if (path == "/api/s3xy/turn-signal" && method == "GET") {
    bleApiSend(id.c_str(), 200, turnSupported
        ? "{\"ok\":true,\"supported\":true}"
        : "{\"ok\":true,\"supported\":false}");
    return;
  }
  if (path == "/api/s3xy/turn-signal" || path.startsWith("/api/s3xy/turn-signal?")) {
    if (method != "POST") {
      bleApiSend(id.c_str(), 405, "{\"ok\":false,\"error\":\"POST required\"}");
      return;
    }
    const uint8_t direction = path == "/api/s3xy/turn-signal?direction=left" ? 1
        : path == "/api/s3xy/turn-signal?direction=right" ? 2 : 0;
    if (!direction || body.length() != 0) {
      bleApiSend(id.c_str(), 400, "{\"ok\":false,\"error\":\"invalid turn signal request\"}");
      return;
    }
    if (!turnSupported || vehicleProfileSetupMode || canTxAdministrativeHold ||
        !requestTurnSignalPulseFromButton(direction)) {
      bleApiSend(id.c_str(), 409, "{\"ok\":false,\"error\":\"turn signal unavailable\"}");
      return;
    }
    bleApiSend(id.c_str(), 202, "{\"ok\":true,\"accepted\":true}");
    return;
  }

  // 整页 / 字体 / 图标 / CSV 一律不走蓝牙：隧道只有 10–30 KB/s，816 KB 的页面
  // 永远拉不完，拉的过程中还会把固件那一条 HTTP 连接占死——这是「后台打不开、
  // 刷新转圈」的一个真实来源。这类资源由 F50 本地（/dash/、/web/）自己提供。
  if (path == "/" || path == "/index.html" || path.startsWith("/index.html?") ||
      path.startsWith("/fonts/") || path.startsWith("/apple-touch-icon") ||
      path.endsWith(".csv") || path.endsWith(".bin") || path.endsWith(".png") ||
      path.endsWith(".woff2")) {   // 研究抓包 CSV 可能好几 MB，别从蓝牙拖
    bleLinkReplyErr("api", "not-over-ble");
    return;
  }

  // webTask 可能还在重试网络初始化，此时 HTTPClient 也不能创建 socket。
  if (!__atomic_load_n(&p4WebLoopbackReady, __ATOMIC_ACQUIRE)) {
    bleApiSend(id.c_str(), 503, "{\"ok\":false,\"error\":\"network-not-ready\"}");
    return;
  }
  String payload;
  int code = bleApiFetch("http://127.0.0.1" + path, method, body, &payload);
  if (code == -3) {   // 声明体太大：快速失败，不进缓冲、不占连接
    bleLinkReplyErr("api", "too-large");
    return;
  }
  if (code <= 0) {
    const IPAddress host = WiFi.localIP();
    if (host != IPAddress(0, 0, 0, 0)) {
      payload = "";
      code = bleApiFetch("http://" + host.toString() + path, method, body, &payload);
    }
  }

  if (code <= 0) {
    char detail[24];
    snprintf(detail, sizeof(detail), "code=%d", code);
    bleLinkReplyErr("api", detail);
    return;
  }
  // HTTP 期间链路被新客户端接管/断开：这份响应属于旧链路，不能再发给新连接。
  if (!bleLinkConnected || bleLinkEpoch != epoch) return;
  bleApiSend(id.c_str(), code, payload);
}

static void bleApiTask(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    while (bleApi.pending) {
      bleApi.pending = false;
      if (!bleApi.active) continue;
      bleApiRun();
    }
  }
}

// ── 命令入口 ──────────────────────────────────────────────────
static void bleApiBegin(const BleLinkField *fields, uint8_t count) {
  if (count < 3) { bleLinkReplyErr("bad-arg", "api"); return; }
  if (bleApi.active) { bleLinkReplyErr("api", "busy"); return; }
  if (bleOtaActive) { bleLinkReplyErr("api", "ota-active"); return; }

  const BleLinkField &fid = fields[0];
  const BleLinkField &fm = fields[1];
  const BleLinkField &fp = fields[2];
  if (fid.keyLen == 0 || fid.keyLen >= sizeof(bleApi.id)) { bleLinkReplyErr("bad-arg", "id"); return; }
  if (fp.keyLen == 0 || fp.keyLen >= BLEAPI_PATH_MAX) { bleLinkReplyErr("bad-arg", "path"); return; }
  if (fp.key[0] != '/') { bleLinkReplyErr("bad-arg", "path"); return; }
  // bleLinkSplit() 会把每个 token 在第一个 '=' 处拆成 key/val。带 query 的
  // 路径（/api/foo?a=1&b=2）因此不能只取 key，否则固件收到的是 /api/foo?a，
  // 参数全丢——表现就是 POST 全都返回 no-setting / invalid enabled。
  // val 指向第一个 '=' 之后、直到 token 结尾的原文，把 key + '=' + val 拼回去
  // 才是完整路径；后续 '=' / '&' 都还在 val 里，不会被二次拆开。
  const uint16_t pathLen = (uint16_t)fp.keyLen + (fp.valLen ? (uint16_t)fp.valLen + 1u : 0u);
  if (pathLen >= BLEAPI_PATH_MAX) { bleLinkReplyErr("bad-arg", "path"); return; }

  uint32_t bodyLen = 0;
  if (count >= 4 && !bleLinkParseU32(fields[3].key, fields[3].keyLen, &bodyLen)) {
    bleLinkReplyErr("bad-arg", "len");
    return;
  }
  if (bodyLen > BLEAPI_BODY_MAX) { bleLinkReplyErr("bad-arg", "len-big"); return; }

  memcpy(bleApi.id, fid.key, fid.keyLen);
  bleApi.id[fid.keyLen] = '\0';
  const uint8_t mLen = fm.keyLen > 5 ? 5 : fm.keyLen;
  memcpy(bleApi.method, fm.key, mLen);
  bleApi.method[mLen] = '\0';
  memcpy(bleApi.path, fp.key, fp.keyLen);
  if (fp.valLen) {
    bleApi.path[fp.keyLen] = '=';
    memcpy(bleApi.path + fp.keyLen + 1u, fp.val, fp.valLen);
  }
  bleApi.path[pathLen] = '\0';
  bleApi.expectBody = bodyLen;
  bleApi.startedMs = millis();
  bleApiBody = "";
  if (bodyLen) bleApiBody.reserve(bodyLen);
  bleApi.active = true;
  bleApi.pending = false;

  if (bodyLen == 0) bleApiRunRequest();
}

static void bleApiChunk(const char *line, uint8_t len) {
  // 这里不能走 bleLinkSplit：它的第一个出参是**命令名**（apib），不是事务 id。
  // 之前直接拿它当 id 比对，任何带 body 的请求都会被判 bad-txn —— 也就是
  // 「GET 全正常、POST 一条都发不出去」。改成手工按位置切：
  //   apib <id> <chunk 原样>
  uint16_t i = 0;
  while (i < len && line[i] != ' ' && line[i] != '\t') ++i;      // 跳过 "apib"
  while (i < len && (line[i] == ' ' || line[i] == '\t')) ++i;
  const uint16_t idStart = i;
  while (i < len && line[i] != ' ' && line[i] != '\t') ++i;
  const uint8_t idLen = (uint8_t)(i - idStart);
  if (!idLen) { bleLinkReplyErr("bad-arg", "apib"); return; }
  if (i < len) ++i;                                              // 只吃一个分隔空格
  const char *chunk = line + i;
  uint8_t chunkLen = (uint8_t)(len - i);
  // 主机若带了行尾，别把它算进 body —— 差 2 字节会让 expect 永远对不上。
  while (chunkLen && (chunk[chunkLen - 1] == '\r' || chunk[chunkLen - 1] == '\n')) --chunkLen;

  if (!bleApi.active) { bleLinkReplyErr("api", "no-txn"); return; }
  if (!bleLinkTokenEq(line + idStart, idLen, bleApi.id)) { bleLinkReplyErr("api", "bad-txn"); return; }
  if (bleApiBody.length() + chunkLen > BLEAPI_BODY_MAX) { bleApiReset("body-big"); return; }

  bleApiBody.concat(chunk, chunkLen);
  // 分片超过声明长度直接作废，避免把残缺/越界请求提交给 WebServer。
  if (bleApi.expectBody && bleApiBody.length() > bleApi.expectBody) {
    bleApiReset("len-mismatch");
    return;
  }
  if (bleApi.expectBody && bleApiBody.length() == bleApi.expectBody) bleApiRunRequest();
}

static void bleApiEnd(const BleLinkField *fields, uint8_t count) {
  if (count < 1) { bleLinkReplyErr("bad-arg", "apie"); return; }
  if (!bleApi.active) { bleLinkReplyErr("api", "no-txn"); return; }
  const BleLinkField &f = fields[0];
  if (!bleLinkTokenEq(f.key, f.keyLen, bleApi.id)) { bleLinkReplyErr("api", "bad-txn"); return; }
  // 严格核对声明长度：少片/多片都不提交残缺 body，避免配置被静默截断。
  if (bleApi.expectBody && bleApiBody.length() != bleApi.expectBody) {
    bleApiReset("len-mismatch");
    return;
  }
  bleApiRunRequest();
}

static void bleApiAbort(const BleLinkField *fields, uint8_t count) {
  if (count >= 1 && bleApi.active &&
      !bleLinkTokenEq(fields[0].key, fields[0].keyLen, bleApi.id)) {
    bleLinkReplyErr("api", "bad-txn");
    return;
  }
  bleApiReset();
  bleLinkReply("ok api abort");
}

// 挂在 bleLinkTask 的循环里：主机断开/超时后别把通道锁死
static void bleApiHousekeep() {
  if (bleApi.active && millis() - bleApi.startedMs > BLEAPI_IDLE_RESET_MS) bleApiReset();
}
