#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include "wifi_config.h"
extern "C" {
extern const uint8_t netlink_bin_start[];
extern const uint8_t netlink_bin_end[];
}
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <driver/gpio.h>
#include "libssh_esp32.h"
#include <libssh/libssh.h>

// TI92-NetLink v1.18.1: unified OLED/WebUI fork of transport test + retained Web UI uploader.
// Original v32 source is not modified.
static volatile bool rawProbeEnabled=true;
// Experimental SSH bridge: only the worker owns libssh session/channel.
static ssh_session sshSession=nullptr;
static ssh_channel sshChannel=nullptr;
static TaskHandle_t sshWorkerHandle=nullptr;
static portMUX_TYPE sshMux=portMUX_INITIALIZER_UNLOCKED;
static uint8_t sshRx[2048],sshTx[256];
static uint16_t sshRxHead=0,sshRxTail=0,sshTxHead=0,sshTxTail=0;
static volatile bool sshConnected=false,sshStop=false;
/* Manager NLTP control plane. Profiles use a separate NVS namespace. */
static volatile int requestedProfile=-1;
static String transientHost,transientUser,transientPort,transientPassword;
static volatile int hostDecision=0;
static String pendingFingerprint;
static volatile uint8_t sshManagerState=0; /* 0 idle, 1 connecting, 2 live, 3 serial authentication, 4 error */
static String profileKey(char field,uint8_t slot){return String(field)+String(slot);}
static String readProfileField(uint8_t slot,char field){
  Preferences p; if(!p.begin("sshprof",true))return "";
  String value=p.getString(profileKey(field,slot).c_str(),"");p.end();return value;
}
static bool writeProfileField(uint8_t slot,char field,const String &value){
  Preferences p;if(!p.begin("sshprof",false))return false;
  size_t written=p.putString(profileKey(field,slot).c_str(),value);p.end();
  return value.length()==0 || written>0;
}

static String sshIdentity="";
static uint32_t sshRxDrops=0,sshTxDrops=0;
static bool sshPushRx(uint8_t c){
  bool ok=false;
  portENTER_CRITICAL(&sshMux);
  uint16_t next=(sshRxHead+1)%sizeof(sshRx);
  if(next!=sshRxTail){sshRx[sshRxHead]=c;sshRxHead=next;ok=true;}else sshRxDrops++;
  portEXIT_CRITICAL(&sshMux);return ok;
}
// Return available capacity, leaving one slot unused in the circular queue.
// The SSH worker must never read more bytes than this capacity.
static size_t sshRxFree(){
  size_t freeBytes;
  portENTER_CRITICAL(&sshMux);
  freeBytes=(sshRxTail+sizeof(sshRx)-sshRxHead-1)%sizeof(sshRx);
  portEXIT_CRITICAL(&sshMux);
  return freeBytes;
}
static size_t sshPopRx(uint8_t *dst,size_t cap){
  size_t n=0;
  portENTER_CRITICAL(&sshMux);
  while(n<cap && sshRxTail!=sshRxHead){dst[n++]=sshRx[sshRxTail];sshRxTail=(sshRxTail+1)%sizeof(sshRx);}
  portEXIT_CRITICAL(&sshMux);return n;
}
static void sshPushTx(const uint8_t *p,size_t len){
  portENTER_CRITICAL(&sshMux);
  for(size_t i=0;i<len;i++){
    uint16_t next=(sshTxHead+1)%sizeof(sshTx);
    if(next==sshTxTail){sshTxDrops++;break;}
    sshTx[sshTxHead]=p[i];sshTxHead=next;
  }
  portEXIT_CRITICAL(&sshMux);
}
static size_t sshPopTx(uint8_t *dst,size_t cap){
  size_t n=0;
  portENTER_CRITICAL(&sshMux);
  while(n<cap && sshTxTail!=sshTxHead){dst[n++]=sshTx[sshTxTail];sshTxTail=(sshTxTail+1)%sizeof(sshTx);}
  portEXIT_CRITICAL(&sshMux);return n;
}
static void sshClearQueues(){
  portENTER_CRITICAL(&sshMux);
  sshRxHead=sshRxTail=sshTxHead=sshTxTail=0;
  portEXIT_CRITICAL(&sshMux);
}
static bool sshSkipNextLF=false;
static bool sshReadLine(const char *label,String &out,bool echo=true){
  Serial.print(label);out="";uint32_t start=millis();
  while(millis()-start<120000UL){
    if(sshStop){Serial.println("[SSH] Serial approval cancelled by stop request");return false;}
    while(Serial.available()){
      char c=(char)Serial.read();
      if(sshSkipNextLF){
        sshSkipNextLF=false;
        if(c=='\n')continue;
      }
      if(c=='\r'){sshSkipNextLF=true;Serial.println();out.trim();if(out.isEmpty()){Serial.print(label);continue;}return true;}
      if(c=='\n'){Serial.println();out.trim();if(out.isEmpty()){Serial.print(label);continue;}return true;}
      if(c==8||c==127){if(out.length()){out.remove(out.length()-1);if(echo)Serial.print("\b \b");}}
      else if((unsigned char)c>=32 && out.length()<255){out+=c;if(echo)Serial.write(c);}
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  Serial.println("SSH prompt timeout");return false;
}
static void sshCleanup(){
  sshConnected=false;
  if(sshChannel){ssh_channel_close(sshChannel);ssh_channel_free(sshChannel);sshChannel=nullptr;}
  if(sshSession){ssh_disconnect(sshSession);ssh_free(sshSession);sshSession=nullptr;}
  sshIdentity="";sshClearQueues();sshManagerState=0;
}
static void sshWorker(void *){
  Serial.println("SSH worker: started");
  for(;;){
    if(WiFi.status()!=WL_CONNECTED || !rawProbeEnabled){
      if(!sshConnected)sshStop=false;
      vTaskDelay(pdMS_TO_TICKS(250));continue;
    }
    if(!sshConnected)sshStop=false;
    Serial.println("[SSH] Waiting for calculator Manager request");
    while(requestedProfile==-1 && rawProbeEnabled && WiFi.status()==WL_CONNECTED)
      vTaskDelay(pdMS_TO_TICKS(100));
    if(!rawProbeEnabled)continue;
    int slot=requestedProfile;
    requestedProfile=-1;
    Serial.printf("[SSH] Worker accepted request slot=%d\n",slot);
    String host,portText,user,password,answer;
    if(slot==-2){
      host=transientHost;user=transientUser;portText=transientPort;password=transientPassword;
      transientPassword="";
    }else if(slot>=0 && slot<8){
      host=readProfileField(slot,'h');portText=readProfileField(slot,'t');
      user=readProfileField(slot,'u');password=readProfileField(slot,'p');
      if(host.isEmpty()||user.isEmpty()){sshManagerState=4;continue;}
      sshManagerState=1;
      Serial.printf("Manager SSH slot F%d: %s@%s\n",slot+1,user.c_str(),host.c_str());
    }else{
      continue; /* Serial Monitor no longer initiates SSH. */
    }
    sshManagerState=1;
    Serial.printf("[SSH] Calculator request host=%s port=%s user=%s password=%s length=%u\n",
      host.c_str(),portText.c_str(),user.c_str(),password.isEmpty()?"absent":"supplied",(unsigned)password.length());
    unsigned long pn=portText.isEmpty()?22:portText.toInt();
    if(pn<1||pn>65535){Serial.println("Invalid SSH port");sshManagerState=4;continue;}
    sshSession=ssh_new();if(!sshSession){Serial.println("SSH allocation failed");continue;}
    unsigned int port=(unsigned int)pn;long timeout=12;
    ssh_options_set(sshSession,SSH_OPTIONS_HOST,host.c_str());
    ssh_options_set(sshSession,SSH_OPTIONS_PORT,&port);
    ssh_options_set(sshSession,SSH_OPTIONS_USER,user.c_str());
    ssh_options_set(sshSession,SSH_OPTIONS_TIMEOUT,&timeout);
    Serial.println("[SSH] TCP/SSH handshake starting");
    if(ssh_connect(sshSession)!=SSH_OK){Serial.printf("SSH connect: %s\n",ssh_get_error(sshSession));sshCleanup();continue;}
    ssh_key key=nullptr;unsigned char *hash=nullptr;size_t hashLen=0;bool trusted=false;
    if(ssh_get_server_publickey(sshSession,&key)==SSH_OK && key){
      if(ssh_get_publickey_hash(key,SSH_PUBLICKEY_HASH_SHA256,&hash,&hashLen)==SSH_OK){
        char *fp=ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256,hash,hashLen);
        if(fp){
          pendingFingerprint=String(fp);hostDecision=0;sshManagerState=3;
          Serial.printf("[SSH] Awaiting calculator trust decision for %s\n",fp);
          uint32_t started=millis();
          while(hostDecision==0 && rawProbeEnabled && millis()-started<120000UL)
            vTaskDelay(pdMS_TO_TICKS(20));
          trusted=(hostDecision==1);
          sshManagerState=trusted?1:4;
          if(!trusted)Serial.println("[SSH] Calculator rejected host key or approval timed out");
          pendingFingerprint="";hostDecision=0;
          ssh_string_free_char(fp);
        }
      }
    }
    if(hash)ssh_clean_pubkey_hash(&hash);
    if(key)ssh_key_free(key);
    if(!trusted){Serial.println("[SSH] Host key not approved");sshCleanup();sshManagerState=4;continue;}
    if(password.isEmpty()){
      Serial.println("Authentication required through Serial Monitor (115200).");
      sshManagerState=3;
      if(!sshReadLine("SSH password: ",password,false)){sshCleanup();sshManagerState=4;continue;}
    }
    int auth=ssh_userauth_password(sshSession,nullptr,password.c_str());
    for(size_t i=0;i<password.length();i++)password.setCharAt(i,'\0');password="";
    if(auth!=SSH_AUTH_SUCCESS){sshManagerState=4;Serial.printf("SSH auth: %s\n",ssh_get_error(sshSession));sshCleanup();continue;}
    sshChannel=ssh_channel_new(sshSession);
    if(!sshChannel || ssh_channel_open_session(sshChannel)!=SSH_OK ||
       ssh_channel_request_pty_size(sshChannel,"xterm",56,16)!=SSH_OK ||
       ssh_channel_request_shell(sshChannel)!=SSH_OK){
      Serial.printf("SSH PTY: %s\n",ssh_get_error(sshSession));sshCleanup();continue;
    }
    sshClearQueues();
    portENTER_CRITICAL(&sshMux);
    sshRxDrops=0;sshTxDrops=0; // Per-session diagnostics, not lifetime totals.
    portEXIT_CRITICAL(&sshMux);
    sshIdentity=user+"@"+host;sshConnected=true;sshStop=false;sshManagerState=2;
    Serial.printf("[SSH] LIVE %s (56x16 PTY). Calculator is input/output.\n",sshIdentity.c_str());
    uint8_t buf[128];
    while(rawProbeEnabled && !sshStop && WiFi.status()==WL_CONNECTED &&
          ssh_channel_is_open(sshChannel) && !ssh_channel_is_eof(sshChannel)){
      size_t n=sshPopTx(buf,sizeof(buf));
      if(n && ssh_channel_write(sshChannel,buf,n)<0)break;
      // Backpressure: stop consuming the SSH channel when the calculator
      // has not drained the RX queue. TCP/SSH will throttle the sender.
      const size_t freeBytes=sshRxFree();
      if(freeBytes){
        const size_t readCap=freeBytes<sizeof(buf)?freeBytes:sizeof(buf);
        int r=ssh_channel_read_nonblocking(sshChannel,buf,readCap,0);
        if(r<0)break;
        for(int i=0;i<r;i++)sshPushRx(buf[i]);
      }
      vTaskDelay(pdMS_TO_TICKS(10));
    }
    Serial.printf("[SSH] Ended. RX drops=%lu TX drops=%lu\n",(unsigned long)sshRxDrops,(unsigned long)sshTxDrops);
    sshCleanup();sshStop=false;
  }
}
static bool streamLive=false;
  static bool terminalSession=false;
  static uint8_t terminalPending[3]={0};
  static uint8_t terminalPendingLen=0;
static uint32_t lastStreamActivity=0;
static uint32_t streamLiveUntil=0;
static uint8_t menuIndex=0;
static bool menuOpen=false,detailsScreen=false;
static const char* const menuLabels[]={"Install NetLink","Network Details","About","Back"};
static constexpr uint8_t MENU_COUNT=sizeof(menuLabels)/sizeof(menuLabels[0]);
static void markStreamActivity(){lastStreamActivity=millis();}

// TI92-NetLink v32: corrected VAR receiver handshake.
// Link bit-handshake adapted from fgalliat/XtsTiLink_gh tilink.h;
// packet sequence follows TI-92 VAR/ACK/CTS/DATA/EOT exchange.
// Production read-only directory, verified upload/download and installer.
constexpr int TIP=4, RING=5, BTN=6, SDA_PIN=8, SCL_PIN=9;
constexpr uint32_t FIRST_TIMEOUT=10000000UL, BIT_TIMEOUT=1500000UL;
// Interim 32 KiB contiguous transfer capacity. Full streaming remains future work.
// The TI-link DATA frame remains a single packet, sent byte-by-byte.
constexpr size_t MAX_PAYLOAD=32768;
Adafruit_SSD1306 oled(128,64,&Wire,-1);
bool oledOK=false;
String state="Ready";
uint8_t packet[MAX_PAYLOAD+2];
void releaseBus();
enum class Mode { INSTALL };
Mode mode=Mode::INSTALL;
// ESP-IDF: input-enabled open drain. Set once, then change output latch only.
void configureBus(){
  gpio_config_t cfg={};
  cfg.pin_bit_mask=(1ULL<<TIP)|(1ULL<<RING);
  cfg.mode=GPIO_MODE_INPUT_OUTPUT_OD;
  cfg.pull_up_en=GPIO_PULLUP_DISABLE;
  cfg.pull_down_en=GPIO_PULLDOWN_DISABLE;
  cfg.intr_type=GPIO_INTR_DISABLE;
  gpio_config(&cfg);
  gpio_set_level((gpio_num_t)TIP,1);
  gpio_set_level((gpio_num_t)RING,1);
}
void releaseBus(){
  gpio_set_level((gpio_num_t)TIP,1);
  gpio_set_level((gpio_num_t)RING,1);
}
void releaseLine(int p){gpio_set_level((gpio_num_t)p,1);}
void low(int p){gpio_set_level((gpio_num_t)p,0);}
void status(const String &s){
  state=s;Serial.println(s);
  if(!oledOK)return;
  oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
  oled.setCursor(0,0);oled.println("TI92-NetLink v1.18.1");
  oled.drawLine(0,11,127,11,SSD1306_WHITE);
  oled.setCursor(0,19);oled.println("Calculator link");
  oled.setCursor(0,32);oled.println(s.substring(0,21));
  if(s.length()>21){oled.setCursor(0,45);oled.println(s.substring(21,42));}
  oled.setCursor(0,56);oled.println("Returning to home...");
  oled.display();
}

// Wait for a line to reach a level, with an actual elapsed-time timeout.
bool waitLine(int pin,int level,uint32_t timeout){
  uint32_t start=micros();
  while(gpio_get_level((gpio_num_t)pin)!=level){
    if((uint32_t)(micros()-start)>=timeout)return false;
    // Tight polling is intentional: TI DBus handshake is timing-sensitive.
  }
  return true;
}

// TI two-wire handshake: 1 starts by pulling RING low, 0 starts on TIP.
// On receiving, acknowledge by pulling the opposite line low.
int recvByte(uint8_t &result,uint32_t firstTimeout){
  result=0;
  for(int bit=0;bit<8;bit++){
    uint32_t start=micros();
    int tip,ring;
    do{
      tip=gpio_get_level((gpio_num_t)TIP);ring=gpio_get_level((gpio_num_t)RING);
      if(tip==LOW && ring==LOW){
        // Both LOW may be a brief handover; only report a persistent abort.
        uint32_t bothStart=micros();
        while(gpio_get_level((gpio_num_t)TIP)==LOW && gpio_get_level((gpio_num_t)RING)==LOW){
          if((uint32_t)(micros()-bothStart)>=300)return -5;
        }
        continue;
      }
      if(tip!=ring)break;
      if((uint32_t)(micros()-start)>=(bit==0?firstTimeout:BIT_TIMEOUT))return -4;
    }while(true);
    bool one=(ring==LOW);
    int peer=one?RING:TIP, ack=one?TIP:RING;
    low(ack);
    if(!waitLine(peer,HIGH,BIT_TIMEOUT)){releaseBus();return -6;}
    // XtsTiLink releases ACK and immediately proceeds to the next bit.
    // Waiting for ACK to read HIGH here can misread the sender's next bit.
    releaseLine(ack);
    result|=(uint8_t(one)<<bit);
  }
  return 0;
}
int sendByte(uint8_t value){
  for(int bit=0;bit<8;bit++){
    if(!waitLine(TIP,HIGH,BIT_TIMEOUT)||!waitLine(RING,HIGH,BIT_TIMEOUT))return -10;
    bool one=(value>>bit)&1;
    int own=one?RING:TIP,other=one?TIP:RING;
    low(own);
    if(!waitLine(other,LOW,BIT_TIMEOUT)){releaseBus();return -11;}
    releaseLine(own);
    if(!waitLine(other,HIGH,BIT_TIMEOUT)){releaseBus();return -12;}
  }
  delayMicroseconds(6); // XtsTiLink inter-byte settling interval
  return 0;
}
int recvBytes(uint8_t *buf,size_t count,uint32_t firstTimeout){
  for(size_t i=0;i<count;i++){
    int err=recvByte(buf[i],i==0?firstTimeout:BIT_TIMEOUT);
    if(err){Serial.printf("RX error %d at byte %u/%u\n",err,(unsigned)i,(unsigned)count);return err;}
  }
  return 0;
}
int sendControl(uint8_t command){
  const uint8_t b[4]={0x08,command,0,0};
  for(uint8_t v:b){int err=sendByte(v);if(err)return err;}
  return 0;
}
uint16_t checksum(const uint8_t *p,size_t n){uint16_t s=0;for(size_t i=0;i<n;i++)s+=p[i];return s;}
struct Header{uint8_t id,cmd;uint16_t len;};
int receivePacket(Header &h,uint32_t timeout){
  uint8_t hdr[4];int err=recvBytes(hdr,4,timeout);if(err)return err;
  h={hdr[0],hdr[1],uint16_t(hdr[2]|(uint16_t(hdr[3])<<8))};
  Serial.printf("RX ID=%02X CMD=%02X LEN=%u\n",h.id,h.cmd,h.len);
  if(h.len>MAX_PAYLOAD)return -20;
  if(h.len){
    err=recvBytes(packet,h.len+2,BIT_TIMEOUT);if(err)return err;
    uint16_t got=packet[h.len]|(uint16_t(packet[h.len+1])<<8);
    uint16_t calc=checksum(packet,h.len);
    Serial.printf("Checksum: calculated=%04X received=%04X %s\n",calc,got,calc==got?"MATCH":"MISMATCH");
    if(calc!=got)return -21;
  }
  return 0;
}


// Packet sender and safe passive link monitor.
int sendPacket(uint8_t cmd,const uint8_t *payload,uint16_t len){
  uint8_t header[4]={0x08,cmd,uint8_t(len),uint8_t(len>>8)};
  for(uint8_t b:header){int e=sendByte(b);if(e)return e;}
  if(len){
    for(uint16_t i=0;i<len;i++){int e=sendByte(payload[i]);if(e)return e;}
    uint16_t sum=checksum(payload,len);
    int e=sendByte(uint8_t(sum));if(e)return e;
    return sendByte(uint8_t(sum>>8));
  }
  return 0;
}
// The test expression is deliberately unchanged from v13: the calculator
// displayed 13, despite our earlier "12" label. No guessing about encoding.
// Production read-only directory scanner and smart installer.
bool netlinkPresent=false;
bool directoryScanValid=false;
bool directoryLayoutValid=false;
uint8_t netlinkType=0xFF, netlinkAttr=0xFF;
// Snapshot is populated only by a completed, layout-validated directory scan.
struct WebDirEntry {char name[9];uint8_t type,attr;uint32_t size;};
static WebDirEntry webDir[64];
static uint16_t webDirCount=0;
static bool webDirReady=false;
static uint32_t webDirScannedAt=0;
static bool webDirOverflow=false;
static WebDirEntry folders[64];
static uint16_t folderCount=0;
static bool foldersReady=false,foldersOverflow=false;
static String currentFolder="main";
bool validFolder(const String &folder){
  if(folder.length()<1||folder.length()>8)return false;
  for(size_t i=0;i<folder.length();i++){
    char c=folder[i];if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'))return false;
  }
  return true;
}
bool folderKnown(const String &folder){
  if(!foldersReady)return false;
  for(uint16_t i=0;i<folderCount;i++)if(folder.equalsIgnoreCase(folders[i].name))return true;
  return false;
}
// Based on the TI-89/92+ silent linking directory protocol.
bool runDirectory(bool local,const String &folder="main"){
  directoryScanValid=false;directoryLayoutValid=false;netlinkPresent=false;netlinkType=0xFF;netlinkAttr=0xFF;
  if(local){webDirReady=false;webDirCount=0;webDirOverflow=false;}
  else{foldersReady=false;folderCount=0;foldersOverflow=false;}
  if(local && !validFolder(folder))return false;
  releaseBus();
  if(gpio_get_level((gpio_num_t)TIP)!=HIGH||gpio_get_level((gpio_num_t)RING)!=HIGH){status("DIR bus busy");return false;}
  status(local?String("Scanning ")+folder+"...":"Scanning folders...");
  const uint8_t globalReq[]={0,0,0,0x1F,0x1A,0};
  uint8_t localReq[14]={0,0,0,0x1B,0x1A,0};
  localReq[5]=(uint8_t)folder.length();
  if(local)memcpy(localReq+6,folder.c_str(),folder.length());
  const uint8_t *req=local?localReq:globalReq;
  const uint16_t reqLen=local?6+folder.length():sizeof(globalReq);
  Serial.printf("DIR %s: read-only request 08 A2 len=%u\n",local?folder.c_str():"global folders",reqLen);
  Header h;int e=0;
  e=sendPacket(0xA2,req,reqLen);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-60;goto fail;}
  Serial.println("DIR ACK received");
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x06||h.len<6){e=-61;goto fail;}
  Serial.print("DIR VAR HEX:");
  for(uint16_t i=0;i<h.len;i++)Serial.printf(" %02X",packet[i]);
  Serial.println();
  e=sendControl(0x56);if(e)goto fail;
  {
    const uint8_t cts[]={0x08,0x09,0xFF,0xFF};
    for(uint8_t v:cts){e=sendByte(v);if(e)goto fail;}
  }
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-62;goto fail;}
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x15||h.len<4){e=-63;goto fail;}
  // ACK immediately, then parse before receiving EOT.
  {
    uint16_t dataLen=h.len;
    e=sendControl(0x56);if(e)goto fail;
    Serial.printf("DIR DATA len=%u checksum=%04X\n",dataLen,checksum(packet,dataLen));
    Serial.print("DIR DATA HEX:");
    for(uint16_t i=0;i<dataLen;i++)Serial.printf(" %02X",packet[i]);
    Serial.println();
    if((dataLen-4)%14==0){
      directoryLayoutValid=true;
      unsigned count=(dataLen-4)/14;
      if(count>64){if(local)webDirOverflow=true;else foldersOverflow=true;}
      Serial.printf("DIR entries=%u\n",count);
      bool found=false;
      for(unsigned n=0;n<count;n++){
        const uint8_t *p=packet+4+n*14;
        char name[9]={0};memcpy(name,p,8);
        uint32_t rawSize=uint32_t(p[10])|(uint32_t(p[11])<<8)|(uint32_t(p[12])<<16)|(uint32_t(p[13])<<24);
        uint32_t sz=rawSize;
        // TI-68k directory entries carry a 16-bit size plus two metadata bytes.
        // The previous 0x030002C4 result is 708 bytes plus metadata 0x0300.
        if(rawSize>65535UL){Serial.printf("DIR SIZE metadata: raw=%08lX, size16=%u\n",(unsigned long)rawSize,(unsigned)(rawSize&0xffff));sz=rawSize&0xffff;}
        Serial.printf("DIR ENTRY %u name=%s type=%02X attr=%02X size=%lu\n",n,name,p[8],p[9],(unsigned long)sz);
        if(local && webDirCount<64){
          WebDirEntry &entry=webDir[webDirCount++];
          memcpy(entry.name,name,sizeof(entry.name));
          entry.type=p[8];entry.attr=p[9];entry.size=sz;
        }
        if(!local && p[8]==0x1F && folderCount<64){
          WebDirEntry &entry=folders[folderCount++];memcpy(entry.name,name,sizeof(entry.name));
          entry.type=p[8];entry.attr=p[9];entry.size=sz;
        }
        if(local && folder=="main" && strcmp(name,"netlink")==0){found=true;netlinkPresent=true;netlinkType=p[8];netlinkAttr=p[9];
          Serial.printf("NETLINK NAME OCCUPIED type=%02X attr=%02X; version UNKNOWN; no overwrite\n",p[8],p[9]);
        }
      }
      if(local && !found)Serial.println("NETLINK NOT FOUND in main (read-only)");
    }else Serial.println("DIR unknown DATA layout; inspect HEX, no install attempted");
  }
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x92||h.len!=0){e=-64;goto fail;}
  e=sendControl(0x56);if(e)goto fail;
  releaseBus();status(local?"Main scan complete":"Folder scan complete");
  Serial.println("DIR COMPLETE (read-only)");directoryScanValid=true;
  if(local && directoryLayoutValid){webDirReady=true;webDirScannedAt=millis();currentFolder=folder;}
  if(!local && directoryLayoutValid){foldersReady=true;}
  return true;
fail:
  releaseBus();status(String("DIR FAILED ")+e);
  Serial.printf("Final TIP=%d RING=%d\n",gpio_get_level((gpio_num_t)TIP),gpio_get_level((gpio_num_t)RING));
  return false;
}


WebServer web(80);
static uint8_t downloaded[MAX_PAYLOAD];
static uint16_t downloadedSize=0;
static int downloadError=0;
// Only one request runs at a time in Arduino WebServer's synchronous loop.
bool fetchVariable(const char *name,uint8_t expectedType,uint32_t listedSize,const String &folder="main"){
  downloadedSize=0;downloadError=0;
  size_t nameLen=strlen(name);
  if(!validFolder(folder)||nameLen==0||nameLen>8||listedSize>MAX_PAYLOAD-4){downloadError=-100;return false;}
  uint8_t req[14]={0,0,0,0,expectedType,0};
  // Calculator directory uses 8-byte names; request uses main\<name>.
  size_t pathLen=folder.length()+1+nameLen;
  if(pathLen>17){downloadError=-101;return false;}
  uint8_t request[24]={0};memcpy(request,req,6);
  request[5]=(uint8_t)pathLen;
  memcpy(request+6,folder.c_str(),folder.length());
  request[6+folder.length()]='\\';
  memcpy(request+7+folder.length(),name,nameLen);
  Header h;int e=0;
  releaseBus();
  if(gpio_get_level((gpio_num_t)TIP)!=HIGH||gpio_get_level((gpio_num_t)RING)!=HIGH){e=-102;goto fail;}
  e=sendPacket(0xA2,request,6+pathLen);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-103;goto fail;}
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x06||h.len<6){e=-104;goto fail;}
  {
    uint32_t advertised=(uint32_t)packet[0]|((uint32_t)packet[1]<<8)|((uint32_t)packet[2]<<16)|((uint32_t)packet[3]<<24);
    if(packet[4]!=expectedType || advertised>MAX_PAYLOAD-4 || advertised!=listedSize){e=-105;goto fail;}
  }
  e=sendControl(0x56);if(e)goto fail;
  e=sendControl(0x09);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-106;goto fail;}
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x15||h.len<4){e=-107;goto fail;}
  {
    uint16_t n=h.len;
    if(n-4!=listedSize){e=-108;goto fail;}
    memcpy(downloaded,packet+4,n-4);
    downloadedSize=n-4;
  }
  e=sendControl(0x56);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x92||h.len!=0){e=-109;goto fail;}
  e=sendControl(0x56);if(e)goto fail;
  releaseBus();return true;
fail:
  releaseBus();downloadedSize=0;downloadError=e;
  Serial.printf("WEB DOWNLOAD FAILED code=%d\n",e);return false;
}
void sendTiFile(const WebDirEntry &entry,const String &folder){
  // Single-variable TI-92 Plus file layout validated against hello.9xz.
  uint8_t header[86]={0};
  memcpy(header,"**TI92P*",8);
  header[8]=1;header[9]=0;
  memcpy(header+10,folder.c_str(),folder.length());
  header[58]=1; // one variable
  header[60]=0x52; // variable data offset in this single-entry format
  memcpy(header+64,entry.name,strlen(entry.name));
  header[72]=entry.type;
  uint32_t fileLen=(uint32_t)86+downloadedSize+2;
  for(int i=0;i<4;i++)header[76+i]=(uint8_t)(fileLen>>(i*8));
  header[80]=0xA5;header[81]=0x5A;
  // File checksum covers the variable data only.
  uint16_t sum=checksum(downloaded,downloadedSize);
  const char *ext="9xv";
  switch(entry.type){
    case 0x00:ext="9xe";break;case 0x04:ext="9xl";break;
    case 0x06:ext="9xm";break;case 0x0A:ext="9xc";break;
    case 0x0B:ext="9xt";break;case 0x0C:ext="9xs";break;
    case 0x0D:ext="9xd";break;case 0x0E:ext="9xa";break;
    case 0x10:ext="9xi";break;case 0x12:ext="9xp";break;
    case 0x13:ext="9xf";break;case 0x14:ext="9xx";break;
    case 0x21:ext="9xz";break;
  }
  String filename=String(entry.name)+"."+ext;
  web.sendHeader("Content-Disposition","attachment; filename=\""+filename+"\"");
  web.setContentLength(fileLen);
  web.send(200,"application/octet-stream","");
  WiFiClient client=web.client();
  client.write(header,sizeof(header));
  client.write(downloaded,downloadedSize);
  uint8_t tail[2]={(uint8_t)sum,(uint8_t)(sum>>8)};
  client.write(tail,2);
  Serial.printf("WEB DOWNLOAD SENT: %s %u bytes\n",filename.c_str(),(unsigned)fileLen);
}
// Browser upload: one TI-92+ variable file, create-only, verified by readback.
static uint8_t uploadFile[MAX_PAYLOAD+88];
static size_t uploadLength=0;
static bool uploadBad=false;
static char uploadReason[100]={0};
void rejectUpload(const char *reason){uploadBad=true;snprintf(uploadReason,sizeof(uploadReason),"%s",reason);}
struct ParsedUpload {char name[9];uint8_t type;uint32_t size;const uint8_t *data;};
bool parseUpload(ParsedUpload &v){
  if(uploadBad){return false;}
  if(uploadLength<88||uploadLength>sizeof(uploadFile)){rejectUpload("Invalid file length");return false;}
  const uint8_t *b=uploadFile;
  if(memcmp(b,"**TI92P*",8)!=0 || b[58]!=1 || b[59]!=0 || b[60]!=0x52 || b[80]!=0xA5 || b[81]!=0x5A){
    rejectUpload("Unsupported TI-92+ single-variable file format");return false;
  }
  // Source folder is metadata. The selected Web UI folder is the destination.
  bool sourceEnded=false;
  for(int i=10;i<18;i++){
    if(b[i]==0){sourceEnded=true;continue;}
    if(sourceEnded || !((b[i]>='a'&&b[i]<='z')||(b[i]>='A'&&b[i]<='Z')||(b[i]>='0'&&b[i]<='9')||b[i]=='_')){
      rejectUpload("Invalid source folder name");return false;
    }
  }
  for(int i=0;i<8;i++)if(b[64+i] && !((b[64+i]>='a'&&b[64+i]<='z')||(b[64+i]>='A'&&b[64+i]<='Z')||(b[64+i]>='0'&&b[64+i]<='9')||b[64+i]=='_')){
    rejectUpload("Invalid variable name");return false;
  }
  memcpy(v.name,b+64,8);v.name[8]=0;
  if(!v.name[0]){rejectUpload("Empty variable name");return false;}
  v.type=b[72];
  if(b[73]!=0){rejectUpload("Locked or archived file not supported");return false;}
  v.size=(uint32_t)(uploadLength-88);
  if(v.size>MAX_PAYLOAD-4){rejectUpload("Variable exceeds 32 KB buffer");return false;}
  uint32_t stated=(uint32_t)b[76]|((uint32_t)b[77]<<8)|((uint32_t)b[78]<<16)|((uint32_t)b[79]<<24);
  if(stated!=uploadLength){rejectUpload("File size field mismatch");return false;}
  v.data=b+86;
  uint16_t expected=checksum(v.data,v.size);
  uint16_t got=b[uploadLength-2]|((uint16_t)b[uploadLength-1]<<8);
  if(expected!=got){rejectUpload("TI file checksum mismatch");return false;}
  return true;
}
bool transferUploaded(const ParsedUpload &v,const String &folder){
  // Scan is mandatory. Never send an RTS if the name is already occupied.
  if(!runDirectory(true,folder)||!directoryLayoutValid){rejectUpload("Calculator directory scan failed");return false;}
  for(uint16_t i=0;i<webDirCount;i++)if(strcmp(webDir[i].name,v.name)==0){
    rejectUpload("Name already exists: overwrite blocked");return false;
  }
  if(webDirOverflow){rejectUpload("Directory listing truncated: cannot prove name absent");return false;}
  uint8_t rts[24]={0};
  uint32_t dataLen=v.size+4;
  for(int i=0;i<4;i++)rts[i]=(uint8_t)(dataLen>>(8*i));
  rts[4]=v.type;
  uint8_t n=(uint8_t)strlen(v.name);
  uint8_t pathLen=(uint8_t)(folder.length()+1+n);
  rts[5]=pathLen;
  memcpy(rts+6,folder.c_str(),folder.length());
  rts[6+folder.length()]='\\';
  memcpy(rts+7+folder.length(),v.name,n);
  rts[6+pathLen]=0; // attribute
  static uint8_t data[MAX_PAYLOAD];
  memset(data,0,4);
  memcpy(data+4,v.data,v.size);
  Header h;int e=0;
  releaseBus();
  if(gpio_get_level((gpio_num_t)TIP)!=HIGH||gpio_get_level((gpio_num_t)RING)!=HIGH){e=-110;goto fail;}
  e=sendPacket(0xC9,rts,7+pathLen);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-111;goto fail;}
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x09||h.len!=0){e=-112;goto fail;}
  e=sendControl(0x56);if(e)goto fail;
  e=sendPacket(0x15,data,dataLen);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-113;goto fail;}
  e=sendControl(0x92);if(e)goto fail;
  e=receivePacket(h,BIT_TIMEOUT);if(e)goto fail;
  if(h.id!=0x88||h.cmd!=0x56||h.len!=0){e=-114;goto fail;}
  releaseBus();
  if(!runDirectory(true,folder)||!directoryLayoutValid){rejectUpload("Sent but verification scan failed");return false;}
  {
    bool found=false;
    for(uint16_t i=0;i<webDirCount;i++)if(strcmp(webDir[i].name,v.name)==0 && webDir[i].type==v.type && webDir[i].size==v.size){found=true;break;}
    if(!found){rejectUpload("Sent but directory verification failed");return false;}
  }
  if(!fetchVariable(v.name,v.type,v.size,folder)||downloadedSize!=v.size||memcmp(downloaded,v.data,v.size)!=0){
    rejectUpload("Sent but byte-for-byte readback failed");return false;
  }
  Serial.printf("WEB UPLOAD VERIFIED: %s\\%s type=%02X size=%lu\n",folder.c_str(),v.name,v.type,(unsigned long)v.size);
  return true;
fail:
  releaseBus();
  Serial.printf("WEB UPLOAD TRANSFER FAILED code=%d\n",e);
  rejectUpload("Calculator rejected transfer");return false;
}
// v24: persistent network settings, AP fallback and one authenticated HTTP UI.
Preferences netPrefs;
String staSsid,staPassword,staticIp,staticGateway,staticSubnet,staticDns;
bool useStatic=false, apActive=false, wifiStarted=false;
uint32_t wifiAttemptAt=0,wifiLastDraw=0,wifiBootAt=0;
String apSsid;
const IPAddress apAddress(192,168,4,1),apGateway(192,168,4,1),apMask(255,255,255,0);
void loadNetwork(){
  netPrefs.begin("netlink-wifi",false);
  staSsid=netPrefs.getString("ssid","");
  staPassword=netPrefs.getString("pass","");
  useStatic=netPrefs.getBool("static",WIFI_USE_STATIC);
  staticIp=netPrefs.getString("ip",WIFI_DEFAULT_IP);
  staticGateway=netPrefs.getString("gw",WIFI_DEFAULT_GATEWAY);
  staticSubnet=netPrefs.getString("mask",WIFI_DEFAULT_SUBNET);
  staticDns=netPrefs.getString("dns",WIFI_DEFAULT_DNS);
}
// Calculator-only staged Wi-Fi editor. NVS changes only after explicit commit.
String pendingSsid, pendingPass;
String pendingIp,pendingGw,pendingMask,pendingDns;bool pendingStatic=false;
bool pendingWifi=false;
uint32_t wifiApplyAt=0;
static String networkSummary(){
  String s=String(WiFi.status()==WL_CONNECTED?"STA":"AP")+"|"+staSsid+"|"+
    (WiFi.status()==WL_CONNECTED?WiFi.localIP().toString():WiFi.softAPIP().toString())+"|"+
    (useStatic?"STATIC":"DHCP")+"|"+(apActive?"AP-ON":"AP-OFF");
  return s;
}
void startStation(){
  if(staSsid.isEmpty())return;
  WiFi.mode(apActive?WIFI_AP_STA:WIFI_STA);
  if(useStatic){
    IPAddress ip,gw,mask,dns;
    if(ip.fromString(staticIp)&&gw.fromString(staticGateway)&&mask.fromString(staticSubnet)&&dns.fromString(staticDns)){
      if(!WiFi.config(ip,gw,mask,dns))Serial.println("WIFI: static config rejected");
    }else Serial.println("WIFI: invalid saved static addresses");
  }else WiFi.config(IPAddress(0,0,0,0),IPAddress(0,0,0,0),IPAddress(0,0,0,0));
  WiFi.begin(staSsid.c_str(),staPassword.c_str());
  wifiStarted=true;wifiAttemptAt=millis();
  Serial.printf("WIFI: connecting to %s (%s)\n",staSsid.c_str(),useStatic?"Static":"DHCP");
}
void startAccessPoint(){
  if(apActive)return;
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(apAddress,apGateway,apMask);
  if(!WiFi.softAP(apSsid.c_str(),WIFI_AP_PASSWORD)){
    Serial.println("AP: failed to start (check password >= 8 characters)");return;
  }
  apActive=true;
  Serial.printf("AP: %s at %s\n",apSsid.c_str(),WiFi.softAPIP().toString().c_str());
}
void serviceWifi(){
  // Apply explicitly committed settings, then allow one STA attempt.
  if(wifiApplyAt && (int32_t)(millis()-wifiApplyAt)>=0){
    wifiApplyAt=0;
    WiFi.disconnect(false,false);
    wifiStarted=false;wifiAttemptAt=millis();
    if(apActive){WiFi.softAPdisconnect(true);apActive=false;}
    if(!staSsid.isEmpty())startStation();else startAccessPoint();
  }
  if(WiFi.status()==WL_CONNECTED)return;
  // Stop the failing STA attempt before enabling a stable recovery AP.
  if(!apActive && (staSsid.isEmpty() ||
       (wifiStarted && (uint32_t)(millis()-wifiAttemptAt)>=20000UL))){
    WiFi.disconnect(false,false);
    WiFi.mode(WIFI_AP);
    wifiStarted=false;
    startAccessPoint();
    Serial.println("WIFI: recovery AP active; STA retries paused until settings change/reboot");
  }
  // Deliberately do not retry STA while AP recovery is active.
}

String htmlEscape(const String &s){
  String o; o.reserve(s.length()+12);
  for(size_t i=0;i<s.length();i++){
    char c=s[i];
    if(c=='&')o+="&amp;";else if(c=='<')o+="&lt;";else if(c=='>')o+="&gt;";
    else if(c=='"')o+="&quot;";else if(c=='\'')o+="&#39;";else o+=c;
  }
  return o;
}
bool authorized(){
  if(web.authenticate(WEB_USERNAME,WEB_PASSWORD))return true;
  web.requestAuthentication();return false;
}
String pageHead(const char *title){
  return String("<!doctype html><html lang='en'><meta name='viewport' content='width=device-width,initial-scale=1'>")+
    "<title>TI92-NetLink</title><style>body{font:16px system-ui;background:#101827;color:#ecf4ff;max-width:760px;margin:25px auto;padding:16px}"
    "a{color:#81d4fa}nav a{margin-right:18px}section{background:#1e2b40;border-radius:12px;padding:18px;margin:18px 0}"
    "input,select,button{padding:10px;margin:6px 0;max-width:100%;box-sizing:border-box}label{display:block;margin-top:10px}"
    "button{background:#4da6ff;border:0;border-radius:6px}small{color:#c0c9d6}.modebar{display:flex;flex-wrap:wrap;gap:8px}.modebar button{cursor:pointer}.mode-on{background:#4da6ff;color:#07192c;font-weight:800;border:2px solid #a9dcff}.mode-off{background:#314e70;color:#a7b8cb;font-weight:400;opacity:.7}.mode-notice{background:#283341;color:#b4bfcb;border:1px solid #526071;padding:16px;border-radius:8px;margin-top:16px}</style><h1>TI92-NetLink</h1>"
    "<nav><a href='/'>Dashboard</a><a href='/network'>Network</a></nav><section>"+
    (title[0]?String("<h2>")+title+"</h2>":String(""));
}
String pageEnd(){return "</section><small>TI92-NetLink v1.18.1</small></html>";}
const char* typeLabel(uint8_t t){
  switch(t){
    case 0x00:return "EXPR";case 0x04:return "LIST";case 0x06:return "MAT";
    case 0x0A:return "DATA";case 0x0B:return "TEXT";case 0x0C:return "STR";
    case 0x0D:return "GDB";case 0x0E:return "FIG";case 0x10:return "PIC";
    case 0x12:return "PRGM";case 0x13:return "FUNC";case 0x14:return "MACRO";
    case 0x1F:return "FOLDER";case 0x21:return "ASM";
    default:return "OTHER";
  }
}
String attrLabel(uint8_t a){
  if(a==0x00)return "Normal";
  if(a==0x01)return "&#128274; Locked";
  if(a==0x03)return "&#128190; Archived";
  char hex[8];snprintf(hex,sizeof(hex),"%02X",a);
  return String("Other (0x")+hex+")";
}
String uploadErrorPage(const String &reason){
  return pageHead("Upload not completed")+
    "<p style='background:#5b2a31;border:1px solid #ff8b8b;padding:14px;border-radius:8px'>"
    "&#9888; "+htmlEscape(reason)+"</p>"+
    "<p>No overwrite was authorized. If a transfer had already started, check VAR-LINK before retrying.</p>"+
    "<p><a href='/' style='display:inline-block;padding:10px;background:#315e84;border-radius:6px;color:white'>Back to Dashboard</a></p>"+
    pageEnd();
}
static void setStreamMode(bool enabled){
  if(rawProbeEnabled==enabled)return;
  releaseBus();
  rawProbeEnabled=enabled;
  if(!enabled && sshConnected)sshStop=true;
  terminalSession=false;terminalPendingLen=0;
  streamLive=false;streamLiveUntil=0;lastStreamActivity=0;
  Serial.printf("MODE: %s\n",enabled?"Interactive Stream":"File Transfer");
}
static String modeDenied(){return pageHead("Not available in Interactive Stream mode")+
  "<p>Switch to File Transfer mode to browse, install or transfer calculator files.</p><p><a href='/'>Dashboard</a></p>"+pageEnd();}
void showHome();
void setupWeb(){
    web.on("/mode",HTTP_POST,[](){
      if(!authorized())return;
      String target=web.arg("mode");
      if(target!="file" && target!="stream"){web.send(400,"text/plain","Invalid mode");return;}
      setStreamMode(target=="stream");
      menuOpen=false;detailsScreen=false;showHome();
      web.sendHeader("Location","/",true);web.send(303,"text/plain","Mode updated");
    });
  web.on("/network",HTTP_GET,[](){
    if(!authorized())return;
    String h=pageHead("Network settings");
    h+="<h3>Connection details</h3>";
    h+="<p>Wi-Fi: "+String(WiFi.status()==WL_CONNECTED?"Connected":apActive?"AP active":"Connecting / Disconnected")+"</p>";
    h+="<p>SSID: "+htmlEscape(staSsid)+"</p>";
    h+="<p>Station IP: "+(WiFi.status()==WL_CONNECTED?WiFi.localIP().toString():String("Unavailable"))+"</p>";
    h+="<p>Addressing: "+String(useStatic?"Static":"DHCP")+"</p>";
    h+="<p>AP: "+String(apActive?htmlEscape(apSsid)+" at "+WiFi.softAPIP().toString():"Inactive")+"</p>";
    h+="<h3>Configuration</h3>";
    h+="<form method='post' action='/network'>";
    h+="<label>SSID <input name='ssid' maxlength='32' required value='"+htmlEscape(staSsid)+"'></label>";
    h+="<label>Password <input name='password' type='password' maxlength='63' placeholder='Leave blank to keep current'></label>";
    h+="<label>Addressing <select name='mode'><option value='dhcp'"+String(!useStatic?" selected":"")+">DHCP</option><option value='static'"+String(useStatic?" selected":"")+">Static</option></select></label>";
    h+="<label>Static IP <input name='ip' value='"+htmlEscape(staticIp)+"'></label>";
    h+="<label>Gateway <input name='gw' value='"+htmlEscape(staticGateway)+"'></label>";
    h+="<label>Subnet mask <input name='mask' value='"+htmlEscape(staticSubnet)+"'></label>";
    h+="<label>DNS <input name='dns' value='"+htmlEscape(staticDns)+"'></label>";
    h+="<button type='submit'>Save and reboot</button></form>";
    h+="<p>Fallback AP: "+htmlEscape(apSsid)+" (192.168.4.1). Credentials are configured in wifi_config.h.</p>";
    web.send(200,"text/html",h+pageEnd());
  });
  web.on("/network",HTTP_POST,[](){
    if(!authorized())return;
    String ssid=web.arg("ssid"),pw=web.arg("password");ssid.trim();
    if(ssid.isEmpty()||ssid.length()>32||pw.length()>63){web.send(400,"text/plain","Invalid SSID or password length");return;}
    bool st=web.arg("mode")=="static";
    String ip=web.arg("ip"),gw=web.arg("gw"),mask=web.arg("mask"),dns=web.arg("dns");
    IPAddress tmp;
    if(st && (!tmp.fromString(ip)||!tmp.fromString(gw)||!tmp.fromString(mask)||!tmp.fromString(dns))){
      web.send(400,"text/plain","Invalid static IPv4 configuration");return;
    }
    netPrefs.putString("ssid",ssid);
    if(pw.length())netPrefs.putString("pass",pw);
    netPrefs.putBool("static",st);
    netPrefs.putString("ip",ip);netPrefs.putString("gw",gw);
    netPrefs.putString("mask",mask);netPrefs.putString("dns",dns);
    web.send(200,"text/html",pageHead("Saved")+"<p>Settings saved. Rebooting. Reconnect using the new address or fallback AP.</p>"+pageEnd());
    delay(300);ESP.restart();
  });
  web.on("/",HTTP_GET,[](){
    if(!authorized())return;
    String dashboard=pageHead("Dashboard");
    dashboard+="<h3>Operating mode: <strong>"+String(rawProbeEnabled?"Interactive Stream":"File Transfer")+"</strong></h3>";
    dashboard+="<form method='post' action='/mode' class='modebar'>";
    dashboard+=String("<button class='")+(rawProbeEnabled?"mode-off":"mode-on")+"' name='mode' value='file'>Mode 1: File Transfer</button> ";
    dashboard+=String("<button class='")+(rawProbeEnabled?"mode-on":"mode-off")+"' name='mode' value='stream'>Mode 2: Interactive Stream</button></form>";
    if(rawProbeEnabled){
      dashboard+="<div class='mode-notice'>Current mode is for SSH and Configuration app. File transfer mode not active in this mode.</div>";
      web.send(200,"text/html",dashboard+pageEnd());return;
    }
    dashboard+="<hr><h3>Calculator Files</h3>";
    String requested=web.arg("folder");
    bool root=requested.isEmpty();
    if(!root && (!validFolder(requested)||!folderKnown(requested))){
      web.send(404,"text/html",pageHead("Folder not found")+"<p><a href='/'>Back to folders</a></p>"+pageEnd());return;
    }
    String h=dashboard;
    if(root){
      if(!foldersReady){
        if(!runDirectory(false)||!directoryLayoutValid){
          web.send(503,"text/html",pageHead("Folder scan failed")+
            "<p>Calculator not responding. Check the link and reload Files.</p>"+pageEnd());return;
        }
      }
      h+="<p>Select a folder to browse. Uploads are available inside folders.</p>";
      h+="<form action='/files/scan' method='post'><button type='submit'>Refresh folders</button></form>";
      if(foldersReady){
        h+="<table style='width:100%;text-align:left'><tr><th>Name</th><th>Type</th><th>Status</th></tr>";
        for(uint16_t i=0;i<folderCount;i++){
          const WebDirEntry &f=folders[i];
          h+="<tr><td><a href='/?folder="+htmlEscape(String(f.name))+"'>&#128193; "+htmlEscape(String(f.name))+"</a></td><td>FOLDER</td><td>"+attrLabel(f.attr)+"</td></tr>";
        }
        h+="</table>";
        if(foldersOverflow)h+="<p>Folder list truncated; actions disabled for omitted folders.</p>";
      }else h+="<p>Click Refresh folders to discover calculator folders.</p>";
      web.send(200,"text/html",h+pageEnd());return;
    }
    h+="<p><a href='/'>&larr; All folders</a></p>";
    if(!webDirReady || !requested.equalsIgnoreCase(currentFolder)){
      if(!runDirectory(true,requested)||!directoryLayoutValid){
        web.send(503,"text/html",pageHead("Folder scan failed")+"<p>Calculator did not return this folder.</p><a href='/'>Back</a>"+pageEnd());return;
      }
    }
    h+="<p>Calculator must be on and idle. Uploads target this folder.</p>";
    h+="<h3 style='margin-bottom:8px'>&#128193; Folder: "+htmlEscape(requested)+"</h3>";
    h+="<form action='/files/scan' method='post'><input type='hidden' name='folder' value='"+htmlEscape(requested)+"'><button type='submit'>Refresh folder</button></form>";
    if(webDirReady){
      h+="<table style='width:100%;text-align:left'><tr><th>Name</th><th>Type</th><th>Status</th><th>Bytes</th></tr>";
      for(uint16_t i=0;i<webDirCount;i++){
        const WebDirEntry &e=webDir[i];
        if(e.type==0x1F)continue; // folder is already shown above the table
        h+="<tr><td>"+htmlEscape(String(e.name))+"</td><td>"+String((strcmp(e.name,"nlconfig")==0 && e.type==0x1c)?"NetLink CNF":typeLabel(e.type))+"</td>";
        h+="<td>"+attrLabel(e.attr)+"</td><td>"+(e.type==0x1F?String("Folder"):String(e.size))+"</td>";
        if(e.type!=0x1F && e.size<=MAX_PAYLOAD-4){
          h+="<td><a href='/files/download?folder="+htmlEscape(requested)+"&amp;name="+htmlEscape(String(e.name))+"'>Download</a></td>";
        }else h+="<td>"+String(e.type==0x1F?"":"Too large")+"</td>";
        h+="</tr>";
      }
      h+="</table>";
    }else h+="<p>No valid scan cached yet.</p>";
    h+="<h3>Upload to "+htmlEscape(requested)+"</h3><p>Single-variable TI-92+ file, maximum 32 KB. Destination folder is selected here, regardless of the file's original folder. Existing names are protected.</p>";
    h+="<form action='/files/upload?folder="+htmlEscape(requested)+"' method='post' enctype='multipart/form-data'>";
    h+="<input type='file' name='file' accept='.9xe,.9xz,.9xv' required><button type='submit'>Upload (new only)</button></form>";
    h+="<p>Deletion and overwriting remain disabled.</p>";
    if(webDirReady){
      h+="<p style='font-size:12px;opacity:.7;border-top:1px solid #4b5870;padding-top:10px'>Last scan: "+
        String((millis()-webDirScannedAt)/1000)+" seconds ago";
      if(webDirOverflow)h+=" (listing truncated at 64 entries)";
      h+="</p>";
    }
    web.send(200,"text/html",h+pageEnd());
  });
  web.on("/files",HTTP_GET,[](){
    if(!authorized())return;
    String folder=web.arg("folder");
    web.sendHeader("Location",folder.isEmpty()?"/":("/?folder="+folder),true);
    web.send(303,"text/plain","Moved to Dashboard");
  });
  web.on("/files/upload",HTTP_POST,[](){
    if(!authorized())return;
    if(rawProbeEnabled){web.send(409,"text/html",modeDenied());return;}
    String folder=web.arg("folder");
    if(!validFolder(folder)||!folderKnown(folder)){
      web.send(403,"text/html",uploadErrorPage("Choose an existing destination folder first"));return;
    }
    ParsedUpload parsed={};
    if(!parseUpload(parsed)){
      web.send(400,"text/html",uploadErrorPage(String("Upload refused: ")+uploadReason));return;
    }
    if(!transferUploaded(parsed,folder)){
      web.send(409,"text/html",uploadErrorPage(String("Upload blocked or unverified: ")+uploadReason));return;
    }
    web.send(200,"text/html",pageHead("Upload verified")+
      "<p>New variable installed in <strong>"+htmlEscape(folder)+"</strong> and read back successfully.</p>"
      "<p><a href='/files?folder="+htmlEscape(folder)+"'>Return to folder</a></p>"+pageEnd());
  },[](){
    if(rawProbeEnabled)return;
    HTTPUpload &u=web.upload();
    if(u.status==UPLOAD_FILE_START){uploadLength=0;uploadBad=false;uploadReason[0]=0;}
    else if(u.status==UPLOAD_FILE_WRITE){
      if(uploadBad)return;
      if(uploadLength+u.currentSize>sizeof(uploadFile)){rejectUpload("File too large");return;}
      memcpy(uploadFile+uploadLength,u.buf,u.currentSize);uploadLength+=u.currentSize;
    }else if(u.status==UPLOAD_FILE_ABORTED)rejectUpload("Upload interrupted");
  });
  web.on("/files/download",HTTP_GET,[](){
    if(!authorized())return;
    if(rawProbeEnabled){web.send(409,"text/html",modeDenied());return;}
    String name=web.arg("name"),folder=web.arg("folder");
    if(!validFolder(folder)||!folderKnown(folder)||!webDirReady||!folder.equalsIgnoreCase(currentFolder)||name.isEmpty()||name.length()>8){web.send(400,"text/plain","Scan main first / invalid name");return;}
    const WebDirEntry *selected=nullptr;
    for(uint16_t i=0;i<webDirCount;i++)if(name.equals(webDir[i].name)){selected=&webDir[i];break;}
    if(!selected || selected->type==0x1F || selected->size>MAX_PAYLOAD-4){
      web.send(403,"text/plain","Variable unavailable for download");return;
    }
    WebDirEntry copy=*selected;
    if(!fetchVariable(copy.name,copy.type,copy.size,folder)){
      web.send(503,"text/plain","Calculator transfer failed; code "+String(downloadError));return;
    }
    sendTiFile(copy,folder);
  });
  web.on("/files/scan",HTTP_POST,[](){
    if(!authorized())return;
    if(rawProbeEnabled){web.send(409,"text/html",modeDenied());return;}
    Serial.println("WEB: read-only main folder scan requested");
    String folder=web.arg("folder");
    if(!folder.isEmpty() && (!validFolder(folder)||!folderKnown(folder))){web.send(403,"text/plain","Unknown folder");return;}
    bool ok=folder.isEmpty()?runDirectory(false):runDirectory(true,folder);
    if(!ok || !directoryLayoutValid){
      web.send(503,"text/html",pageHead("Scan failed")+
        "<p>Calculator did not return a valid directory. Check power, cable and idle state.</p>"
        "<p><a href='/'>Back to Dashboard</a></p>"+pageEnd());
      return;
    }
    web.sendHeader("Location",folder.isEmpty()?"/":("/?folder="+folder),true);
    web.send(303,"text/plain","Scan complete");
  });
  web.onNotFound([](){if(!authorized())return;web.send(404,"text/plain","Not found");});
  web.begin();Serial.println("WEB: HTTP server started on port 80");
}
bool aboutScreen=false;
void showAbout(){
  aboutScreen=true;
  if(!oledOK)return;
  oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
  oled.setCursor(10,8);oled.println("TI92-NetLink");
  oled.drawLine(0,23,127,23,SSD1306_WHITE);
  oled.setCursor(14,32);oled.println("by AnalogThinker");
  oled.setCursor(8,54);oled.println("Press: Back to home");
  oled.display();
}
void showHome(){
    if(!oledOK)return;
    bool connected=WiFi.status()==WL_CONNECTED;
    bool showAp=apActive&&!connected;
    String ssid=showAp?apSsid:staSsid;
    if(ssid.isEmpty())ssid="No SSID";
    if(ssid.length()>12)ssid=ssid.substring(0,11)+"~";
    String wifiFlag=connected?"Ok":showAp?"Ok":((uint32_t)(millis()-wifiBootAt)>20000UL && !wifiStarted?"X":((millis()/500)%2?"o":" "));
    oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
    oled.setCursor(0,0);oled.println("NetLink v1.18.1");
    if(sshConnected && ((millis()/500UL)&1U))oled.fillCircle(124,4,3,SSD1306_WHITE);
    oled.setCursor(0,9);oled.print("WiFi: ");oled.println(connected?"Connected":showAp?"AP Active":"Offline");
    oled.setCursor(0,18);oled.print("SSID: ");oled.println(ssid);
    oled.setCursor(0,27);oled.print("IP: ");oled.println(showAp?WiFi.softAPIP().toString():connected?WiFi.localIP().toString():String("--"));
    oled.drawLine(0,38,127,38,SSD1306_WHITE);
    oled.setCursor(0,42);oled.println(rawProbeEnabled?"MODE: INTERACTIVE":"MODE: FILE TRANSFER");
    oled.setCursor(0,55);oled.println("Short:Mode Hold:Menu");oled.display();
  }
  void showMenu(){
    if(!oledOK)return;
    oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
    oled.setCursor(0,0);oled.println("NETLINK MENU");
    oled.drawLine(0,11,127,11,SSD1306_WHITE);
    uint8_t first=menuIndex>=4?menuIndex-3:0;
    for(uint8_t i=0;i<4 && first+i<MENU_COUNT;i++){
      uint8_t idx=first+i;
      oled.setCursor(0,17+i*11);
      oled.print(idx==menuIndex?"> ":"  ");oled.println(menuLabels[idx]);
    }
    oled.display();
  }
  void showDetails(){
    if(!oledOK)return;
    oled.clearDisplay();oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
    oled.setCursor(0,0);oled.println("CONNECTION DETAILS");oled.drawLine(0,11,127,11,SSD1306_WHITE);
    oled.setCursor(0,15);oled.println(WiFi.status()==WL_CONNECTED?"Status: Connected":apActive?"Status: AP active":"Status: Connecting");
    oled.setCursor(0,25);oled.println(String("SSID: ")+(apActive&&WiFi.status()!=WL_CONNECTED?apSsid:staSsid).substring(0,15));
    oled.setCursor(0,35);oled.println(String("IP: ")+(apActive&&WiFi.status()!=WL_CONNECTED?WiFi.softAPIP().toString():WiFi.localIP().toString()));
    oled.setCursor(0,45);oled.println(String("Mode: ")+(apActive&&WiFi.status()!=WL_CONNECTED?"AP DHCP":useStatic?"Static":"DHCP"));
    oled.setCursor(0,55);oled.println("Press: Back");oled.display();
  }
// Offline create-only installer; uses the same verified path as WebUI uploads.
void runInstall(){
  status("Checking main...");
  if(!runDirectory(true) || !directoryLayoutValid || webDirOverflow){
    status("Directory scan failed");return;
  }
  if(netlinkPresent){status("Already installed");return;}
  const uint8_t *b=netlink_bin_start;
  const size_t fileLen=(size_t)(netlink_bin_end-netlink_bin_start);
  if(fileLen<89 || fileLen>MAX_PAYLOAD+88 ||
     memcmp(b,"**TI92P*",8)!=0 || b[58]!=1 || b[59]!=0 || b[60]!=0x52 ||
     b[80]!=0xA5 || b[81]!=0x5A || b[72]!=0x21 || b[73]!=0 ||
     memcmp(b+64,"netlink",7)!=0 ||
     ((uint32_t)b[76]|((uint32_t)b[77]<<8)|((uint32_t)b[78]<<16)|((uint32_t)b[79]<<24))!=fileLen){
    status("Invalid bundled .9xz");return;
  }
  const uint32_t payloadSize=(uint32_t)fileLen-88;
  const uint8_t *payload=b+86;
  const uint16_t stored=(uint16_t)b[fileLen-2]|((uint16_t)b[fileLen-1]<<8);
  if(payloadSize==0 || payloadSize>MAX_PAYLOAD-4 || checksum(payload,payloadSize)!=stored){
    status("Bundled checksum bad");return;
  }
  ParsedUpload app={};
  strcpy(app.name,"netlink");
  app.type=0x21;
  app.size=payloadSize;
  app.data=payload;
  uploadBad=false;uploadReason[0]=0;
  status("Installing NetLink...");
  if(transferUploaded(app,"main")){
    Serial.printf("OFFLINE INSTALL verified %lu bytes\n",(unsigned long)app.size);
    status("NetLink installed!");
  }else{
    Serial.printf("OFFLINE INSTALL FAILED: %s\n",uploadReason);
    status(String("Install failed: ")+uploadReason);
  }
}

void setup(){
  configureBus();pinMode(BTN,INPUT_PULLUP);Serial.begin(115200);delay(1200);
  Wire.begin(SDA_PIN,SCL_PIN);Wire.setClock(100000);
  oledOK=oled.begin(SSD1306_SWITCHCAPVCC,0x3C);
  mode=Mode::INSTALL;rawProbeEnabled=true;releaseBus();
  WiFi.persistent(false);WiFi.setAutoReconnect(true);
  loadNetwork();
  apSsid="TI92-NetLink-"+String((uint32_t)(ESP.getEfuseMac() & 0xFFFF),HEX);
  apSsid.toUpperCase();
  wifiBootAt=millis();
  if(staSsid.isEmpty())startAccessPoint();else startStation();
  setupWeb();showHome();
  libssh_begin();
  BaseType_t sshTaskResult=xTaskCreatePinnedToCore(sshWorker,"sshWorker",24576,nullptr,2,&sshWorkerHandle,1);
  Serial.printf("SSH worker creation: %s\n",sshTaskResult==pdPASS?"OK":"FAILED");
  Serial.println("TI92-NetLink v1.18.1 offline installer ready");
  Serial.println("Serial console commands removed; diagnostics remain enabled.");
}

// Hold indicator is OLED-only: never touches the TI bus or protocol timing.
void showHoldProgress(uint32_t elapsed){
  if(!oledOK)return;
  // No indicator before 250 ms. Fill from 250 to 1000 ms.
  if(elapsed<250)return;
  uint32_t progress=elapsed>=1000?750:(elapsed-250);
  int fill=(int)(progress*120UL/750UL);
  oled.fillRect(0,43,128,21,SSD1306_BLACK);
  oled.setTextColor(SSD1306_WHITE);oled.setTextSize(1);
  oled.setCursor(0,43);
  oled.println(elapsed>=1000?"LONG: Release now!":"Hold for long press");
  oled.drawRect(2,56,124,8,SSD1306_WHITE);
  if(fill>0)oled.fillRect(4,58,fill>120?120:fill,4,SSD1306_WHITE);
  oled.display();
}


  // NLTP v0 prototype. Calculator is bus master: request, then response.
  // Frame: 7E, type, sequence, length (0..64), payload, XOR checksum.
  // Types: H hello, P poll, K key, X exit; response T text, A ack, E error.
  // The legacy NLT2 duplex benchmark is intentionally retained.
  uint8_t terminalSeq=0;
  uint32_t terminalLastSeen=0;
  static uint8_t frameCheck(uint8_t type,uint8_t seq,uint8_t len,const uint8_t *data){
    uint8_t x=type^seq^len;
    for(uint8_t i=0;i<len;i++)x^=data[i];
    return x;
  }
  int terminalReply(uint8_t type,uint8_t seq,const uint8_t *data,uint8_t len){
    uint8_t h[4]={0x7e,type,seq,len};
    for(uint8_t c:h){int e=sendByte(c);if(e)return e;}
    for(uint8_t i=0;i<len;i++){int e=sendByte(data[i]);if(e)return e;}
    return sendByte(frameCheck(type,seq,len,data));
  }
  void serviceTerminal(uint8_t first){
    uint8_t h[3],payload[64],crc=0;
    int e=0;
    if(first!=0x7e){releaseBus();return;}
    for(int i=0;i<3;i++)if((e=recvByte(h[i],BIT_TIMEOUT))){releaseBus();return;}
    uint8_t type=h[0],seq=h[1],len=h[2];
    if(len>64){releaseBus();return;}
    for(uint8_t i=0;i<len;i++)if((e=recvByte(payload[i],BIT_TIMEOUT))){releaseBus();return;}
    if((e=recvByte(crc,BIT_TIMEOUT))){releaseBus();return;}
    if(crc!=frameCheck(type,seq,len,payload)){releaseBus();Serial.printf("[NLTP] Checksum rejected cmd=%c seq=%u len=%u\n",type,seq,len);return;}
    terminalLastSeen=millis();markStreamActivity();
    if(type!='S' && type!='P')
        Serial.printf("[NLTP] RX cmd=%c seq=%u len=%u\n",(type>=32&&type<=126)?type:'?',seq,len);
    if(type=='Q' && len){
      String v;for(uint8_t j=1;j<len;j++)v+=(char)payload[j];
      if(payload[0]=='p')Serial.printf("[NLTP] Profile password supplied: %u bytes (redacted)\n",(unsigned)(len-1));
      else Serial.printf("[NLTP] Profile %c = %s\n",payload[0],v.c_str());
    }
    if(type=='C')Serial.println("[NLTP] SSH connect request received");
    delayMicroseconds(150);
    if(type=='N' && len==0){
      String s=networkSummary();
      if(s.length()>64)s=s.substring(0,64);
      e=terminalReply('I',seq,(const uint8_t*)s.c_str(),(uint8_t)s.length());
    }else if(type=='R' && len==1){
      String v;
      switch(payload[0]){
        case 'm':v=WiFi.status()==WL_CONNECTED?WiFi.subnetMask().toString():staticSubnet;break;
        case 'g':v=WiFi.status()==WL_CONNECTED?WiFi.gatewayIP().toString():staticGateway;break;
        case 'd':v=WiFi.status()==WL_CONNECTED?WiFi.dnsIP().toString():staticDns;break;
        case 'i':v=staticIp;break;
        case 's':v=staSsid;break;
        case 't':v=useStatic?"1":"0";break;
        default:v="";
      }
      e=terminalReply('I',seq,(const uint8_t*)v.c_str(),(uint8_t)v.length());
    }else if(type=='V' && len>=2 && (payload[0]=='i'||payload[0]=='g'||payload[0]=='m'||payload[0]=='d'||payload[0]=='t')){
      String v;for(uint8_t j=1;j<len;j++)v+=(char)payload[j];
      IPAddress a;bool ok=(payload[0]=='t')?(v=="0"||v=="1"):a.fromString(v);
      if(ok){
        if(!pendingWifi){pendingSsid=staSsid;pendingPass=staPassword;pendingIp=staticIp;pendingGw=staticGateway;pendingMask=staticSubnet;pendingDns=staticDns;pendingStatic=useStatic;pendingWifi=true;}
        switch(payload[0]){case 'i':pendingIp=v;break;case 'g':pendingGw=v;break;case 'm':pendingMask=v;break;case 'd':pendingDns=v;break;case 't':pendingStatic=v=="1";break;}
      }
      e=terminalReply(ok?'A':'E',seq,nullptr,0);
    }else if(type=='V' && len>=2 && (payload[0]=='s'||payload[0]=='p')){
      String v;for(uint8_t j=1;j<len;j++)v+=(char)payload[j];
      bool ok=(payload[0]=='s'?v.length()<=32:v.length()<=63);
      if(ok){
        if(!pendingWifi){pendingSsid=staSsid;pendingPass=staPassword;pendingIp=staticIp;pendingGw=staticGateway;pendingMask=staticSubnet;pendingDns=staticDns;pendingStatic=useStatic;pendingWifi=true;}
        if(payload[0]=='s')pendingSsid=v;else pendingPass=v;
      }
      e=terminalReply(ok?'A':'E',seq,nullptr,0);
    }else if(type=='V' && len==1 && payload[0]=='p'){
      if(!pendingWifi){pendingSsid=staSsid;pendingPass=staPassword;pendingIp=staticIp;pendingGw=staticGateway;pendingMask=staticSubnet;pendingDns=staticDns;pendingStatic=useStatic;pendingWifi=true;}
      pendingPass="";e=terminalReply('A',seq,nullptr,0);
    }else if(type=='J' && len==1){
      if(payload[0]==0){pendingWifi=false;pendingSsid="";pendingPass="";e=terminalReply('A',seq,nullptr,0);}
      else if(payload[0]==1 && pendingWifi && pendingSsid.length()>0){
        // Preserve static IP configuration and AP fallback. Reconnect after ACK.
        staSsid=pendingSsid;staPassword=pendingPass;
        bool saved=netPrefs.putString("ssid",staSsid)>0;
        // Empty password is valid for an open network.
        saved=netPrefs.putString("pass",staPassword)==staPassword.length() && saved;
        staticIp=pendingIp;staticGateway=pendingGw;staticSubnet=pendingMask;staticDns=pendingDns;useStatic=pendingStatic;
        netPrefs.putString("ip",staticIp);netPrefs.putString("gw",staticGateway);
        netPrefs.putString("mask",staticSubnet);netPrefs.putString("dns",staticDns);
        netPrefs.putBool("static",useStatic);
        pendingWifi=false;pendingSsid="";pendingPass="";
        if(saved)wifiApplyAt=millis()+1500UL;
        e=terminalReply(saved?'A':'E',seq,nullptr,0);
      }else e=terminalReply('E',seq,nullptr,0);
    }else if(type=='G' && len==1 && payload[0]<8){
      uint8_t slot=payload[0];
      String n=readProfileField(slot,'n'),h=readProfileField(slot,'h');
      String u=readProfileField(slot,'u'),t=readProfileField(slot,'t');
      String f=readProfileField(slot,'f');
      String record=n+"|"+h+"|"+u+"|"+t+"|"+f;
      if(record.length()>64)record=record.substring(0,64);
      e=terminalReply('T',seq,(const uint8_t*)record.c_str(),(uint8_t)record.length());
    }else if(type=='W' && len>=2 && payload[0]<8){
      uint8_t slot=payload[0];char field=(char)payload[1];
      bool valid=(field=='n'||field=='h'||field=='u'||field=='t'||field=='f'||field=='p');
      String value;
      for(uint8_t i=2;i<len;i++){
        if(payload[i]<32||payload[i]>126||payload[i]=='|'){valid=false;break;}
        value+=(char)payload[i];
      }
      if(field=='n' && value.length()>10)valid=false;
      if(field=='h' && value.length()>21)valid=false;
      if(field=='u' && value.length()>12)valid=false;
      if(field=='p' && value.length()>32)valid=false;
      if(field=='t' && value.length()>5)valid=false;
      if(field=='f' && value!="4" && value!="6")valid=false;
      if(field=='p')Serial.println("WARNING: saved password is unencrypted NVS data");
      e=terminalReply(valid && writeProfileField(slot,field,value)?'A':'E',seq,nullptr,0);
    }else if(type=='Q' && len>=1){
      char field=(char)payload[0];String value;bool valid=(field=='h'||field=='u'||field=='t'||field=='p');
      for(uint8_t i=1;i<len;i++){if(payload[i]<32||payload[i]>126||payload[i]=='|'){valid=false;break;}value+=(char)payload[i];}
      if(field=='h'&&value.length()>21)valid=false;
      if(field=='u'&&value.length()>12)valid=false;
      if(field=='t'&&value.length()>5)valid=false;
      if(field=='p'&&value.length()>32)valid=false;
      if(valid){if(field=='h')transientHost=value;else if(field=='u')transientUser=value;
        else if(field=='t')transientPort=value;else transientPassword=value;}
      e=terminalReply(valid?'A':'E',seq,nullptr,0);
    }else if(type=='C' && len==1 && (payload[0]<8||payload[0]==255)){
      if(sshConnected || sshManagerState==1 || sshManagerState==3)
        e=terminalReply('E',seq,nullptr,0);
      else{
        requestedProfile=(payload[0]==255?-2:payload[0]);sshManagerState=1;
        e=terminalReply('A',seq,nullptr,0);
      }
    }else if(type=='F' && len==1 && sshManagerState==3){
      uint8_t off=payload[0];
      if(off<pendingFingerprint.length()){
        String part=pendingFingerprint.substring(off,off+32);
        e=terminalReply('T',seq,(const uint8_t*)part.c_str(),(uint8_t)part.length());
      }else e=terminalReply('E',seq,nullptr,0);
    }else if(type=='A' && len==1 && sshManagerState==3){
      if(payload[0]==1||payload[0]==0){hostDecision=payload[0]?1:-1;e=terminalReply('A',seq,nullptr,0);}
      else e=terminalReply('E',seq,nullptr,0);
    }else if(type=='S' && len==0){
      uint8_t state=sshConnected?2:sshManagerState;
      e=terminalReply('T',seq,&state,1);
    }else if(type=='H' && len==0){
      terminalSession=true;terminalSeq=seq;terminalPendingLen=0;
      if(sshConnected){
        // Preserve queued SSH startup output for the calculator.
        String identity=sshIdentity;
        if(identity.length()>60)identity=identity.substring(0,60);
        e=terminalReply('I',seq,(const uint8_t*)identity.c_str(),(uint8_t)identity.length());
      }else{
        const char *g="NetLink echo mode";
        e=terminalReply('I',seq,(const uint8_t*)g,(uint8_t)strlen(g));
      }
    }else if(type=='K' && len>=1 && len<=3 && terminalSession){
      if(sshConnected){sshPushTx(payload,len);e=terminalReply('A',seq,nullptr,0);}
      else {
        terminalPendingLen=0;
        if(len==1){
          if(payload[0]>=32 && payload[0]<=126){terminalPending[0]=payload[0];terminalPendingLen=1;}
          else if(payload[0]==13){terminalPending[0]='\n';terminalPendingLen=1;}
          else if(payload[0]==0x7f){terminalPending[0]=8;terminalPendingLen=1;}
        }
        e=terminalReply('A',seq,nullptr,0);
      }
    }else if(type=='D' && len==2 && terminalSession){
      Serial.printf("NLTP UNKNOWN AMS KEY: 0x%02X%02X (%u)\n",payload[0],payload[1],(unsigned)((payload[0]<<8)|payload[1]));
      e=terminalReply('A',seq,nullptr,0);
    }else if(type=='P' && len==0 && terminalSession){
      if(sshConnected){
        uint8_t out[64];size_t n=sshPopRx(out,sizeof(out));
        e=n?terminalReply('T',seq,out,(uint8_t)n):terminalReply('A',seq,nullptr,0);
      }else if(terminalPendingLen){
        uint8_t n=terminalPendingLen;terminalPendingLen=0;
        e=terminalReply('T',seq,terminalPending,n);
      }else e=terminalReply('A',seq,nullptr,0);
    }else if(type=='X' && len==0){
      e=terminalReply('A',seq,nullptr,0);
      terminalSession=false;terminalPendingLen=0;
      sshStop=true;hostDecision=-1;requestedProfile=-1;
    }else e=terminalReply('E',seq,nullptr,0);
    if(e)Serial.printf("NLTP reply error %d\n",e);
    releaseBus();
  }
  void serviceRawProbe(){
    if(terminalSession && (uint32_t)(millis()-terminalLastSeen)>8000UL){
      terminalSession=false;
      if(sshConnected)sshStop=true;
      Serial.println("NLTP session timeout: closing SSH");
    }
    uint8_t b[4];
    int e=recvByte(b[0],2000UL);
    if(e==-4)return;
    if(e){releaseBus();return;}
    if(b[0]==0x7e){serviceTerminal(b[0]);return;}
    for(int i=1;i<4;i++)if((e=recvByte(b[i],BIT_TIMEOUT))){releaseBus();return;}
    if(memcmp(b,"NLT2",4)!=0){releaseBus();return;}
    delay(5);
    for(int k=0;k<4;k++)if((e=sendByte((uint8_t)"PONG"[k]))){releaseBus();return;}
    streamLive=true;streamLiveUntil=millis()+3000UL;markStreamActivity();
    const uint16_t sizes[3]={64,128,256};
    for(int t=0;t<3;t++){
      uint16_t errors=0;
      for(uint16_t i=0;i<sizes[t];i++){
        uint8_t x=0;e=recvByte(x,BIT_TIMEOUT);
        if(e){releaseBus();return;}
        if(x!=(uint8_t)((i*17U+t*31U)&255U))errors++;
      }
      if(errors){releaseBus();return;}
      delayMicroseconds(100);if(sendByte(0xA5)){releaseBus();return;}
      delay(20);
    }
    for(int t=0;t<3;t++){
      for(uint16_t i=0;i<sizes[t];i++){
        if(sendByte((uint8_t)((i*17U+t*31U)&255U))){releaseBus();return;}
      }
      uint8_t ack=0;
      if(recvByte(ack,BIT_TIMEOUT)||ack!=0xA5){releaseBus();return;}
      delay(20);
    }
    for(int i=0;i<8;i++){
      uint8_t token=(uint8_t)(0x40+i),echo=0;
      if(sendByte(token)||recvByte(echo,BIT_TIMEOUT)||echo!=token){releaseBus();return;}
    }
    releaseBus();Serial.println("NLT2 duplex benchmark complete");
  }
  void loop(){
    serviceWifi();
    web.handleClient();
    if(rawProbeEnabled){
      serviceRawProbe();
      streamLive=terminalSession || (int32_t)(millis()-streamLiveUntil)<0;
    }
    static bool wasDown=false;
    static uint32_t downAt=0,lastHoldDraw=0;
    bool down=digitalRead(BTN)==LOW;
    if(down&&!wasDown){downAt=millis();lastHoldDraw=0;}
    if(down && !aboutScreen && !detailsScreen){
      uint32_t elapsed=millis()-downAt;
      if(elapsed>=250 && (lastHoldDraw==0||(uint32_t)(millis()-lastHoldDraw)>=60)){
        showHoldProgress(elapsed);lastHoldDraw=millis();
      }
    }
    if(!down&&wasDown){
      uint32_t held=millis()-downAt;
      if(held>=35){
        bool longPress=held>=1000;
        if(aboutScreen){aboutScreen=false;menuOpen=true;showMenu();}
        else if(detailsScreen){detailsScreen=false;menuOpen=true;showMenu();}
        else if(!menuOpen){if(longPress){menuOpen=true;menuIndex=0;showMenu();}else{setStreamMode(!rawProbeEnabled);showHome();}}
        else if(!longPress){menuIndex=(menuIndex+1)%MENU_COUNT;showMenu();}
        else{
          switch(menuIndex){
            case 0: {
              const bool previousMode = rawProbeEnabled;
              setStreamMode(false);
              menuOpen = false;
              runInstall();
              delay(1000);
              setStreamMode(previousMode);
              showHome();
              break;
            }
            case 1:detailsScreen=true;showDetails();break;
            case 2:showAbout();break;
            
            default:menuOpen=false;showHome();break;
          }
        }
      }
    }
    wasDown=down;
    if(!down && !menuOpen && !aboutScreen && !detailsScreen &&
       (uint32_t)(millis()-wifiLastDraw)>=500UL){showHome();wifiLastDraw=millis();}
    delay(10);
  }
