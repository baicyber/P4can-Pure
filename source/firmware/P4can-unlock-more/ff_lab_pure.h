#pragma once
#include <stdint.h>
#include <string.h>
// Passive Model 3 telemetry. Source: https://github.com/joshwardell/model3dbc/blob/master/Model3CAN.dbc
// Verify signal availability on each vehicle. Unseen/expired signals never become zero.
namespace ffl {
struct Sample {
  int value=0; uint32_t time=0; bool valid=false;
  void set(int x,uint32_t now,bool ok=true){ value=x; time=now; valid=ok; }
  bool fresh(uint32_t now,uint32_t limit) const {return valid && uint32_t(now-time)<=limit;}
};
enum Key {SOC,RANGE,FRONT,REAR,FL,FR,RL,RR,VOLT,AMP,CELL_LOW,CELL_HIGH,TMIN,TMAX,LEFT,RIGHT,SOC_BMS,COUNT};
static constexpr const char *keys[]={"soc","km","front","rear","fl","fr","rl","rr","volt","amp","low","high","tmin","tmax","left","right","socBms"};
static constexpr uint32_t ttl[]={15000,15000,3000,3000,60000,60000,60000,60000,4000,4000,15000,15000,15000,15000,500,500,15000};
inline int word(const uint8_t*d){return d[0]|(int(d[1])<<8);}
inline int power(const uint8_t*d){return ((word(d)&2047)^1024)-1024;}
struct State {
  Sample v[COUNT],doors[4];
  uint32_t seq=0,learnAt=0,hitAt=0;
  bool learn=false;
  int captured=0,lastEvent=0,lastAction=0;
  char config[66]="0";
  bool learning(uint32_t now)const{return learn && uint32_t(now-learnAt)<20000;}
  bool blind(uint32_t now)const{
    return config[0]=='1' && ((v[LEFT].fresh(now,500)&&v[LEFT].value>0)||(v[RIGHT].fresh(now,500)&&v[RIGHT].value>0));
  }
  // One action per source. 1 log, 2 battery card, 3 car card, 4 banner.
  // 与内嵌页面 / App 仪表盘的 /^([01])([A-Q][1-4]){0,17}$/ 严格对齐：
  // 页面只提供 A-Q 共 17 个事件、动作 1-4；若固件接受更宽范围，页面遇到
  // 合法但不认识的 cfg 会抛错并清空整块车辆/电池数据。
  static bool valid(const char*c){
    if(!c || (*c!='0'&&*c!='1'))return false;
    bool used[17]={};
    for(int i=1;c[i];i+=2){
      int e=c[i]-'A';
      if(i>35||e<0||e>=17||used[e]||c[i+1]<'1'||c[i+1]>'4')return false;
      used[e]=true;
    }
    return true;
  }
  bool fire(int e,uint32_t now){
    if(seq&&uint32_t(now-hitAt)<900)return false;
    for(int i=1;config[i];i+=2)if(config[i]-'A'==e){
      lastEvent=e;lastAction=config[i+1]-'0';hitAt=now;++seq;return true;
    }
    return false;
  }
  bool remote(int slot,int key,uint32_t now){
    if(slot<0||slot>=3||key<0||key>=3)return false;
    int e=8+slot*3+key;
    if(learning(now)){captured=e;return true;}
    return fire(e,now);
  }
  void door(int i,int raw,uint32_t now){
    Sample &s=doors[i];
    if(raw==3||raw==4||raw==5)return;
    if(raw!=1&&raw!=2){s.valid=false;return;}
    bool edge=s.fresh(now,1200)&&s.value!=raw;
    s.set(raw,now);
    if(edge)fire(2*i+(raw==2),now);
  }
  void ingest(int bus,int id,int len,const uint8_t*d,uint32_t now){
    if(!d||len>8||len<1)return;
    if(bus==0&&len==8&&(id==0x102||id==0x103)){
      int j=id-0x102;door(j,d[0]&15,now);door(j+2,d[0]>>4,now);return;
    }
    if(bus==1&&len==8&&id==0x399){
      int l=(d[0]>>4)&3,r=d[0]>>6;
      if(v[LEFT].fresh(now,500)&&v[LEFT].value==0&&(l==1||l==2))fire(17,now);
      if(v[RIGHT].fresh(now,500)&&v[RIGHT].value==0&&(r==1||r==2))fire(18,now);
      v[LEFT].set(l,now,l!=3);v[RIGHT].set(r,now,r!=3);
    }
    // 胎压（0x31F / 0x219）已收敛到 tpms_decode.h 单一权威解码源：
    // /api/fflab 的 fl/fr/rl/rr 与规则引擎「胎压低于」均从 tpms::wheelMillibar 取数，
    // 本模块不再重复解码，避免两套口径打架。
    if((bus==0||bus==1)&&len==8&&id==0x292){
      int tenth=(word(d+1)>>2)&1023;
      v[SOC_BMS].set(tenth,now,tenth<=1000);
    }
    if(bus!=0)return;
    if(id==0x332&&len==6){
      if((d[0]&3)==1){
        int hi=((word(d)>>2)&4095)*2,lo=(word(d+2)&4095)*2;
        bool ok=lo>=1000&&lo<=hi&&hi<=5000;
        v[CELL_LOW].set(lo,now,ok);v[CELL_HIGH].set(hi,now,ok);
      }else if((d[0]&3)==0){
        bool ok=d[2]!=255&&d[3]<=d[2];
        v[TMIN].set(d[3]-80,now,ok);v[TMAX].set(d[2]-80,now,ok);
      }
    }
    if(len!=8)return;
    if(id==0x33a){
      int soc=d[6]&127,mi=word(d)&1023;
      v[SOC].set(soc,now,soc<=100);v[RANGE].set((mi*1609344+500000)/1000000,now,mi<1023);
    }
    if(id==0x266||id==0x2e5){int kw2=power(d);v[id==0x266?REAR:FRONT].set(kw2,now,kw2>=-1000&&kw2<=1000);}
    if(id==0x132){
      int u=word(d),i=-int(int16_t(word(d+2)));
      v[VOLT].set(u,now,u>0&&u<65535);v[AMP].set(i,now,i>-32767&&i<32767);
    }
  }
};
}


