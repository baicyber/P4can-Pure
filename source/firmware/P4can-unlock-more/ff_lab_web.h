#pragma once
#include "tpms_decode.h"   // 四轮胎压单一权威解码源，供 /api/fflab 的 fl/fr/rl/rr
static void ffLabHttp(){
  server.sendHeader("Cache-Control","no-store");
  auto error=[](int code,const char*msg){server.send(code,"application/json",String("{\"ok\":false,\"error\":\"")+msg+"\"}");};
  if(!ffLabReady)return error(503,"starting");
  if(server.method()==HTTP_POST){
    if(server.hasArg("cfg")){
      String c=server.arg("cfg");
      if(c.length()>39||strlen(c.c_str())!=c.length()||!ffl::State::valid(c.c_str()))return error(400,"invalid-config");
      if(server.arg("prev")!=ffLive.config)return error(409,"reload-config");
      if(c!=ffLive.config){
        Preferences n;
        if(!n.begin("fflab",false))return error(503,"storage");
        bool ok=n.putString("v1",c)==c.length()&&n.getString("v1","")==c;n.end();
        if(!ok)return error(503,"save-failed");
        portENTER_CRITICAL(&ffLabMux);
        strcpy(ffLive.config,c.c_str());
        ffLive.learn=false;ffLive.captured=0;
        portEXIT_CRITICAL(&ffLabMux);
      }
    }else if(server.arg("learn")=="1"||server.arg("learn")=="0"){
      bool start=server.arg("learn")=="1";auto now=(uint32_t)millis();
      portENTER_CRITICAL(&ffLabMux);
      ffLive.learn=start;ffLive.learnAt=now;ffLive.captured=0;
      portEXIT_CRITICAL(&ffLabMux);
    }else return error(400,"bad-request");
  }
  portENTER_CRITICAL(&ffLabMux);
  ffl::State s=ffLive;
  portEXIT_CRITICAL(&ffLabMux);
  uint32_t now=millis();
  String j;j.reserve(650);
  j="{\"ok\":true,\"schema\":1,\"cfg\":\"";j+=s.config;
  j+="\",\"seq\":";j+=s.seq;j+=",\"event\":";j+=s.lastEvent;
  j+=",\"action\":";j+=s.lastAction;j+=",\"age\":";j+=uint32_t(now-s.hitAt);
  j+=",\"learning\":";j+=s.learning(now)?1:0;
  j+=",\"learned\":";j+=s.learning(now)?s.captured:0;
  int tireMillibar[tpms::WHEEL_N];
  tpms::wheelMillibars(tireMillibar);
  for(int i=0;i<ffl::COUNT;i++){
    j+=",\"";j+=ffl::keys[i];j+="\":";
    bool fresh=s.v[i].fresh(now,ffl::ttl[i]);
    int value=s.v[i].value;
    // 电量：BMS 0x292(SOCUI/10) 是权威值。部分车型 0x33A 的 UI_SOC 恒为伪值
    // （例如固定 17 但续航准），旧逻辑只在 soc 不 fresh 时才用 BMS，导致伪值
    // 因为 <=100 通过校验而永远盖住真值。改为：只要 BMS 新鲜就用 BMS，
    // 仅当 BMS 不可用时才退回 0x33A 的 UI_SOC。
    if(i==ffl::SOC){
      const bool bmsFresh=s.v[ffl::SOC_BMS].fresh(now,ffl::ttl[ffl::SOC_BMS]);
      if(bmsFresh){fresh=true;value=s.v[ffl::SOC_BMS].value/10;}
    }
    // 四轮胎压统一由 tpms_decode.h 准值提供（raw*25 = 1/1000 bar），
    // 与 /api/feifan/gauge 的 tpms[] 同源，App 的 applyLab 换算无需改动。
    if(i>=ffl::FL&&i<=ffl::RR){
      const int mb=tireMillibar[i-ffl::FL];
      fresh=mb>=0;value=mb;
    }
    if(fresh)j+=value;else j+="null";
  }
  j+="}";server.send(200,"application/json",j);
}
