#pragma once
#include "p4_connection_password.h"
#include "p4_connection_token.h"

static P4ConnectionPassword p4AccessPassword;
static P4ConnectionToken::Digest p4WebDigest;
struct P4TrustRecord {
  uint8_t salt[16];
  uint8_t next;
  P4ConnectionToken::Digest peers[6];
};
static P4TrustRecord p4Trust{};
static String p4BridgeSecret;
static uint32_t p4WebIssued = 0;
static uint32_t p4AuthAttempt = 0;
static bool p4WebIssuedValid = false;

static uint32_t p4AuthEpoch = 1;
static uint32_t p4BleAuthorizedEpoch = 0;

static bool p4AccessConfigured = false;
static bool p4AccessActive() { return __atomic_load_n(&p4AccessConfigured,__ATOMIC_ACQUIRE); }
static bool p4ResumeToken(const String &token){
  for(const auto &peer:p4Trust.peers)if(P4ConnectionToken::matches(token,peer))return true;
  return false;
}
static bool p4BleAllowed() {
  return !p4AccessActive() ||
    __atomic_load_n(&p4BleAuthorizedEpoch, __ATOMIC_ACQUIRE) == __atomic_load_n(&p4AuthEpoch, __ATOMIC_ACQUIRE);
}
static bool p4BridgeRequest() {
  // 蓝牙隧道：只可能来自本机回环。X-P4-Internal 带与固件同生共死的 64 位随机
  // secret；万一某个 HTTPClient 版本把自定义头吞掉，X-P4-BLE:1 也能认出是隧道。
  // 两者都要求 remoteIP=127.0.0.1，WiFi 客户端无法伪造。
  const auto ip = server.client().remoteIP();
  if (ip[0] != 127 || ip[1] != 0 || ip[2] != 0 || ip[3] != 1) return false;
  if (p4BridgeSecret.length() == 64 && server.header("X-P4-Internal") == p4BridgeSecret) return true;
  return server.header("X-P4-BLE") == "1";
}
static bool p4WebAllowed() {
  if (!p4AccessActive()) return true;
  if (p4BridgeRequest()) return p4BleAllowed();
  if (!p4WebIssuedValid || uint32_t(millis()-p4WebIssued)>12UL*60*60*1000) return false;
  const String cookies=server.header("Cookie");
  const int start=cookies.indexOf("p4_session=");
  if(start<0||(start>0&&cookies[start-1]!=' '&&cookies[start-1]!=';'))return false;
  const unsigned valueStart=start+11;
  const int end=cookies.indexOf(';',valueStart);
  return P4ConnectionToken::matches(cookies.substring(valueStart,end<0?cookies.length():unsigned(end)),p4WebDigest);
}
static void p4AccessReply(int status,const String &message) {
  server.sendHeader("Cache-Control","no-store");
  server.send(status,"application/json",message);
}
static bool p4AccessSameOrigin() {
  const String origin=server.header("Origin");
  const String host=server.header("Host");
  return host.length() && (origin=="http://"+host || origin=="https://"+host);
}
static void p4AccessAuth() {
  const bool ble=p4BridgeRequest();
  const String path=server.uri();
  if(server.method()==HTTP_GET){
    p4AccessReply(200,String("{\"ok\":true,\"configured\":")+(p4AccessActive()?"true":"false")+
      ",\"board\":\""+String((uint32_t)ESP.getEfuseMac(),HEX)+String((uint32_t)(ESP.getEfuseMac()>>32),HEX)+"\",\"authorized\":"+((ble?p4BleAllowed():p4WebAllowed())?"true":"false")+"}");
    return;
  }
  if(!ble&&!p4AccessSameOrigin()){p4AccessReply(403,"{\"ok\":false,\"error\":\"origin\"}");return;}
  if(path=="/api/access/resume"){
    // 网关（F50）转发时可能把 body 吃掉，允许把 token 放 query。
    String token=server.arg("plain");
    if(!token.length())token=server.arg("token");
    if(!ble||!p4ResumeToken(token)){
      p4AccessReply(401,"{\"ok\":false,\"error\":\"invalid-token\"}");return;
    }
    __atomic_store_n(&p4BleAuthorizedEpoch,__atomic_load_n(&p4AuthEpoch,__ATOMIC_ACQUIRE),__ATOMIC_RELEASE);
    p4AccessReply(200,"{\"ok\":true}");return;
  }
  if(p4AuthAttempt&&uint32_t(millis()-p4AuthAttempt)<2000){
    p4AccessReply(429,"{\"ok\":false,\"error\":\"try-later\"}");return;
  }
  p4AuthAttempt=millis();
  if(path=="/api/access/change"){
    if(!p4AccessActive()){
      const auto ip=server.client().remoteIP();
      const auto ap=WiFi.softAPIP();
      if(ble||ap==IPAddress(0,0,0,0)||ip[0]!=ap[0]||ip[1]!=ap[1]||ip[2]!=ap[2]){
        p4AccessReply(403,"{\"ok\":false,\"error\":\"setup-on-device-hotspot\"}");return;
      }
    }else if(!p4WebAllowed()||
             (server.hasArg("current")&&server.arg("current").length()&&
              !p4AccessPassword.check(server.arg("current")))){
      // 已持有有效会话（Web Cookie / BLE 已授权）即可修改或清空口令，不再强制
      // 重输旧口令。这样「只提交新密码」和「清空密码」都能生效；匿名客户端
      // 依旧被 p4WebAllowed() 拦下。若调用方带了 current，仍顺带校验（纵深防御）。
      p4AccessReply(401,"{\"ok\":false,\"error\":\"invalid-password\"}");return;
    }
    // password 留空 = 清空连接口令，恢复为无口令状态。未持有效会话者已在上面
    // p4WebAllowed() / 设备热点限制处被拒，因此不会给旁的客户端开后门。
    const String next=server.arg("password");
    const bool clearing=next.length()==0;
    Preferences storage;
    if(!storage.begin("p4-access",false)){
      p4AccessReply(400,"{\"ok\":false,\"error\":\"password-save-failed\"}");return;
    }
    if(clearing?!p4AccessPassword.clear(storage):!p4AccessPassword.replace(storage,next)){
      p4AccessReply(400,"{\"ok\":false,\"error\":\"password-save-failed\"}");return;
    }
    // 旧 token / Cookie / BLE 授权一律作废，避免「口令已清空但仍被旧会话放行」。
    p4Trust={};
    p4WebIssuedValid=false;
    __atomic_add_fetch(&p4AuthEpoch,1,__ATOMIC_ACQ_REL);
    if(clearing){
      storage.remove("trusted");
      __atomic_store_n(&p4AccessConfigured,false,__ATOMIC_RELEASE);
      server.sendHeader("Set-Cookie","p4_session=; Path=/; HttpOnly; Max-Age=0");
      p4AccessReply(200,"{\"ok\":true,\"cleared\":true}");
      return;  // 不要再往下签发新 token
    }
    memcpy(p4Trust.salt,p4AccessPassword.revisionSalt(),sizeof(p4Trust.salt));
    __atomic_store_n(&p4AccessConfigured,true,__ATOMIC_RELEASE);
  }else if(path!="/api/access/login"||!p4AccessPassword.check(
      server.arg("plain").length()?server.arg("plain"):server.arg("password"))){
    p4AccessReply(401,"{\"ok\":false,\"error\":\"invalid-password\"}");return;
  }
  P4ConnectionToken::Digest digest;
  const String token=P4ConnectionToken::issue(digest);
  if(token.length()!=64){p4AccessReply(503,"{\"ok\":false,\"error\":\"token-failed\"}");return;}
  if(ble){
    Preferences storage;
    P4TrustRecord updated=p4Trust;
    updated.peers[updated.next]=digest;
    updated.next=(updated.next+1)%6;
    if(!storage.begin("p4-access",false)||storage.putBytes("trusted",&updated,sizeof(updated))!=sizeof(updated)){
      p4AccessReply(503,"{\"ok\":false,\"error\":\"token-save-failed\"}");return;
    }
    p4Trust=updated;
    __atomic_store_n(&p4BleAuthorizedEpoch,__atomic_load_n(&p4AuthEpoch,__ATOMIC_ACQUIRE),__ATOMIC_RELEASE);
    p4AccessReply(200,"{\"ok\":true,\"token\":\""+token+"\"}");
  }else{
    p4WebDigest=digest;
    p4WebIssued=millis();
    p4WebIssuedValid=true;
    server.sendHeader("Set-Cookie","p4_session="+token+"; Path=/; HttpOnly; SameSite=Strict; Max-Age=43200");
    p4AccessReply(200,"{\"ok\":true}");
  }
}
static void p4AccessRegister() {
  Preferences storage;
  if(storage.begin("p4-access",true)){
    const bool configured=p4AccessPassword.load(storage);
    if(configured){
      const bool valid=storage.getBytesLength("trusted")==sizeof(p4Trust)&&
        storage.getBytes("trusted",&p4Trust,sizeof(p4Trust))==sizeof(p4Trust)&&p4Trust.next<6&&
        memcmp(p4Trust.salt,p4AccessPassword.revisionSalt(),sizeof(p4Trust.salt))==0;
      if(!valid){p4Trust={};memcpy(p4Trust.salt,p4AccessPassword.revisionSalt(),sizeof(p4Trust.salt));}
    }
    __atomic_store_n(&p4AccessConfigured,configured,__ATOMIC_RELEASE);
  }
  P4ConnectionToken::Digest temporary;
  p4BridgeSecret=P4ConnectionToken::issue(temporary);
  // If-None-Match 必须登记：WebServer::header() 只回已 collect 的头，
  // 不登记的话静态资源的条件请求永远读不到，304 分支形同虚设。
  const char *headers[]={"Cookie","Origin","Host","X-P4-Internal","If-None-Match"};
  server.collectHeaders(headers,5);
  server.on("/api/access/status",HTTP_GET,p4AccessAuth);
  server.on("/api/access/login",HTTP_POST,p4AccessAuth);
  server.on("/api/access/resume",HTTP_POST,p4AccessAuth);
  server.on("/api/access/change",HTTP_POST,p4AccessAuth);
  server.addMiddleware([](WebServer &request,Middleware::Callback next){
    const String path=request.uri();
    if(path=="/"||path=="/apple-touch-icon.png"||path.startsWith("/fonts/")||
       path.startsWith("/api/access/")||p4WebAllowed())return next();
    p4AccessReply(401,"{\"ok\":false,\"error\":\"auth-required\"}");return false;
  });
}
