#define MIN_AMS 200
#define USE_TI92PLUS
#define SAVE_SCREEN
#include <tigcclib.h>
#include <string.h>
#include <stdio.h>

/* NetLink terminal v4.2: fixed-cell 4x6 and framebuffer scroll. */
#define COLS 56
#define ROWS 16
static unsigned char seq=0;
static int exitRequested=0;
#define KEY_QUEUE_SIZE 128
static unsigned char keyQueue[KEY_QUEUE_SIZE];
static unsigned char keyHead=0,keyTail=0;
static unsigned short droppedKeys=0;
static void enqueueKey(unsigned char c){
  unsigned char next=(unsigned char)((keyHead+1)&(KEY_QUEUE_SIZE-1));
  if(next==keyTail){droppedKeys++;return;}
  keyQueue[keyHead]=c;keyHead=next;
}
static unsigned char dequeueKeys(char *dst,unsigned char max){
  unsigned char n=0;
  while(n<max && keyTail!=keyHead){
    dst[n++]=(char)keyQueue[keyTail];
    keyTail=(unsigned char)((keyTail+1)&(KEY_QUEUE_SIZE-1));
  }
  return n;
}
static unsigned short debugCode=0;
/* Track the physical 2nd/Diamond press edges so AMS indicators remain
   visible while a modifier is latched. */
static short modifierHeld=0;
static short modifierLatched=0;
static short footerNeedsRestore=0;
static char lines[ROWS][COLS+1];
static int cx=0,cy=0;
static unsigned char dirty[ROWS];
static int allDirty=0;
static int live=0;
static int ledOn=0;
static int cursorOn=0;
static unsigned char oldFont;
static char sessionTitle[37]="NetLink Terminal";
static unsigned char ansiPrivate=0;
static unsigned char wrapPending=0;
static const unsigned char ledOutline[8]={
  0x3C,0x42,0x81,0x81,0x81,0x81,0x42,0x3C
};
/* AMS keyboard events; Diamond+A..Z becomes Ctrl+A..Z.
   Unknown non-ASCII codes are sent as diagnostics, never as text. */
static void scanKeys(void){
  short k, physical;
  int ch;
  physical=OSGetStatKeys();
  if(physical!=STAT_2ND && physical!=STAT_DIAMOND)physical=0;
  if(physical && !modifierHeld){
    /* A second press of the same modifier normally cancels its latch. */
    modifierLatched=(modifierLatched==physical)?0:physical;
    footerNeedsRestore=1;
  }
  modifierHeld=physical;
  if(!kbhit())return;
  k=ngetchx();
  /* Any resolved key combination consumes the pending modifier. */
  modifierLatched=0;
  footerNeedsRestore=1;
  if(k==KEY_ESC){exitRequested=1;return;}
  if(debugCode)return;
  if(k==KEY_ENTER || k==13){enqueueKey('\r');return;}
  if(k==257){enqueueKey(0x7f);return;}
  if(k==KEY_UP || k==KEY_DOWN || k==KEY_LEFT || k==KEY_RIGHT){
    enqueueKey(27);enqueueKey('[');
    enqueueKey(k==KEY_UP?'A':k==KEY_DOWN?'B':k==KEY_RIGHT?'C':'D');
    return;
  }
  /* GCC4TI modifier pseudo-constant; AMS reports modifier+letter. */
  ch=(int)k-(int)KEY_DIAMOND;
  if(ch>='A' && ch<='Z'){enqueueKey((unsigned char)(ch-'A'+1));return;}
  if(ch>='a' && ch<='z'){enqueueKey((unsigned char)(ch-'a'+1));return;}
  if(k>=32 && k<=126){enqueueKey((unsigned char)k);return;}
  debugCode=(unsigned short)k;
}
static int timerStart(unsigned long ticks){
  OSFreeTimer(USER_TIMER);
  return OSRegisterTimer(USER_TIMER,ticks)!=0;
}
static int tx(const char *p,unsigned short n){
  unsigned short sent=0;
  if(!timerStart(100UL))return -3;
  while(sent<n){
    unsigned short chunk=(n-sent>32)?32:n-sent;
    scanKeys();if(exitRequested)return -2;
    if(OSTimerExpired(USER_TIMER))return -1;
    if(OSLinkTxQueueInquire()>=chunk){
      if(OSWriteLinkBlock(p+sent,chunk))return -4;
      sent+=chunk;
    }
  }
  while(OSLinkTxQueueActive()){
    scanKeys();if(exitRequested)return -2;
    if(OSTimerExpired(USER_TIMER))return -1;
  }
  return 0;
}
static int rx(char *p,unsigned short n){
  unsigned short got=0;
  if(!timerStart(100UL))return -3;
  while(got<n){
    scanKeys();if(exitRequested)return -2;
    if(OSTimerExpired(USER_TIMER))return -1;
    got+=(unsigned short)OSReadLinkBlock(p+got,n-got);
  }
  return 0;
}
static int exchange(char type,const char *payload,unsigned char n,char *out,unsigned char *outLen){
  char frame[69],header[4];
  unsigned char x=(unsigned char)type^seq^n,i;
  int rc;
  if(n>64)return -5;
  frame[0]=0x7e;frame[1]=type;frame[2]=(char)seq;frame[3]=(char)n;
  for(i=0;i<n;i++){frame[4+i]=payload[i];x^=(unsigned char)payload[i];}
  frame[4+n]=(char)x;
  rc=tx(frame,n+5);if(rc)return rc;
  rc=rx(header,4);if(rc)return rc;
  if((unsigned char)header[0]!=0x7e||(unsigned char)header[2]!=seq)return -6;
  *outLen=(unsigned char)header[3];if(*outLen>64)return -7;
  rc=rx(out,*outLen+1);if(rc)return rc;
  x=(unsigned char)header[1]^seq^*outLen;
  for(i=0;i<*outLen;i++)x^=(unsigned char)out[i];
  if(x!=(unsigned char)out[*outLen])return -8;
  seq++;
  if(header[1]=='E')return -9;
  return header[1]=='T'?1:(header[1]=='I'?2:0);
}
/* 8x8 status LED: steady ring, blinking filled centre while connected. */
static void paintLed(void){
  int x,y;
  for(y=0;y<8;y++)for(x=0;x<8;x++){
    int ring=(ledOutline[y]&(0x80>>x))!=0;
    int core=(x>=2 && x<=5 && y>=2 && y<=5);
    DrawPix(225+x,3+y,(ring || (live && ledOn && core))?A_NORMAL:A_REVERSE);
  }
}
static void setLive(void){
  live=1;ledOn=1;
  /* Erase WAIT before writing LIVE, avoiding overlapping glyphs. */
  /* LED alone carries the link state; title is reserved for user@host. */
  paintLed();
}
/* XOR underline, restricted to the editable terminal area. */
static void toggleCursor(void){
  int x=5+cx*4,y=17+cy*6+5;
  if(x>232)x=232;
  DrawLine(x,y,x+2,y,A_XOR);
  cursorOn=!cursorOn;
}
static void hideCursor(void){if(cursorOn)toggleCursor();}
/* Small AMS font is proportional. Draw one glyph per fixed 4px cell.
   A 56-column terminal must never use DrawStr for its text rows. */
static void drawTextRow(int row){
  int col;
  FontSetSys(F_4x6);
  for(col=0;col<COLS && lines[row][col];col++)
    if(lines[row][col]!=' ')DrawChar(5+4*col,17+6*row,lines[row][col],A_NORMAL);
  FontSetSys(F_6x8);
}
static void drawUI(void){
  int i;
  ClrScr();
  FontSetSys(F_6x8);
  DrawLine(0,0,239,0,A_NORMAL);DrawLine(0,127,239,127,A_NORMAL);
  DrawLine(0,0,0,127,A_NORMAL);DrawLine(239,0,239,127,A_NORMAL);
  DrawLine(0,13,239,13,A_NORMAL);DrawLine(0,115,239,115,A_NORMAL);
  DrawStr(5,3,sessionTitle,A_NORMAL);
  paintLed();
  for(i=0;i<ROWS;i++)drawTextRow(i);
  DrawStr(180,118,"ESC: Exit",A_NORMAL);
}
static void repaintRows(void){
  int i,j;
  hideCursor();
  for(i=0;i<ROWS;i++){
    if(!allDirty && !dirty[i])continue;
    for(j=0;j<6;j++)DrawLine(2,17+i*6+j,237,17+i*6+j,A_REVERSE);
    drawTextRow(i);
    dirty[i]=0;
  }
  allDirty=0;
  if(live)toggleCursor();
}
static void refreshFooter(void){
  int y;
  for(y=117;y<126;y++)DrawLine(2,y,237,y,A_REVERSE);
  DrawStr(180,118,"ESC: Exit",A_NORMAL);
  /* AMS modifier indicators can overwrite both footer separators. */
  DrawLine(0,115,239,115,A_NORMAL);
  DrawLine(0,127,239,127,A_NORMAL);
  DrawLine(0,116,0,127,A_NORMAL);
  DrawLine(239,116,239,127,A_NORMAL);
}
static void blinkStatus(void){
  ledOn=!ledOn;
  paintLed();
  /* Do not paint over the AMS indicator while 2nd/Diamond is active.
     Restore the complete footer only once the modifier is consumed or unset. */
  if(!modifierHeld && !modifierLatched && footerNeedsRestore){
    refreshFooter();
    footerNeedsRestore=0;
  }
  if(live)toggleCursor();
}
static void newline(void){
  int i;
  cx=0;
  if(cy<ROWS-1){cy++;return;}
  /* Flush pending dirty rows before shifting physical framebuffer pixels. */
  repaintRows();
  hideCursor();
  /* TI-92+ monochrome LCD: 240px / 8 = 30 bytes per scanline.
     Only y=17..112 is shifted; header and footer remain untouched. */
  memmove((void *)((unsigned char *)LCD_MEM+17*30),
          (const void *)((unsigned char *)LCD_MEM+23*30),90*30);
  memset((void *)((unsigned char *)LCD_MEM+107*30),0,6*30);
  /* Restore the two vertical border edges in the shifted region. */
  DrawLine(0,17,0,112,A_NORMAL);
  DrawLine(239,17,239,112,A_NORMAL);
  for(i=0;i<ROWS-1;i++)memcpy(lines[i],lines[i+1],COLS+1);
  memset(lines[ROWS-1],0,COLS+1);
  dirty[ROWS-1]=1;
}
/* Minimal CSI parser. Ignore styling, handle cursor and erase commands.
   State persists across NLTP frames. */
static unsigned char ansiState=0;
static unsigned short ansiArgs[2]={0,0};
static unsigned char ansiArgIndex=0;
static void markAll(void){allDirty=1;}
static void eraseRow(int row,int start,int end){
  int j;
  if(row<0 || row>=ROWS)return;
  if(start<0)start=0;
  if(end>=COLS)end=COLS-1;
  for(j=start;j<=end;j++)lines[row][j]=' ';
  lines[row][COLS]=0;
  dirty[row]=1;
}
static void eraseDisplay(unsigned short mode){
  int i;
  if(mode==2){for(i=0;i<ROWS;i++)eraseRow(i,0,COLS);cx=0;cy=0;markAll();}
  else if(mode==0){eraseRow(cy,cx,COLS);for(i=cy+1;i<ROWS;i++)eraseRow(i,0,COLS);}
  else if(mode==1){for(i=0;i<cy;i++)eraseRow(i,0,COLS);eraseRow(cy,0,cx);}
}
static void put(char c){
  unsigned char u=(unsigned char)c;
  if(ansiState==3){
    if(u==7){ansiState=0;return;}
    if(u==27){ansiState=4;return;}
    return;
  }
  if(ansiState==4){ansiState=(c=='\\')?0:3;return;}
  if(ansiState==1){
    if(c==']'){ansiState=3;return;}
    ansiState=(c=='[')?2:0;
    ansiArgs[0]=ansiArgs[1]=0;ansiArgIndex=0;ansiPrivate=0;
    return;
  }
  if(ansiState==2){
    unsigned short n=ansiArgs[0]?ansiArgs[0]:1;
    if(c=='?' || c=='>' || c=='!' || c=='='){ansiPrivate=1;return;}
    if((unsigned char)c>=0x20 && (unsigned char)c<=0x2F)return;
    if((unsigned char)c>=0x40 && (unsigned char)c<=0x7E){
      ansiState=0;
      if(ansiPrivate)return;
    }
    if(c>='0' && c<='9'){
      if(ansiArgs[ansiArgIndex]<999)ansiArgs[ansiArgIndex]=ansiArgs[ansiArgIndex]*10+(c-'0');
      return;
    }
    if(c==';'){if(ansiArgIndex<1)ansiArgIndex++;return;}
    if(c=='A'){cy=(cy>=n)?cy-n:0;wrapPending=0;return;}
    if(c=='B'){cy=(cy+n<ROWS)?cy+n:ROWS-1;wrapPending=0;return;}
    if(c=='C'){cx=(cx+n<COLS)?cx+n:COLS-1;wrapPending=0;return;}
    if(c=='D'){cx=(cx>=n)?cx-n:0;wrapPending=0;return;}
    if(c=='H'||c=='f'){
      unsigned short col=ansiArgs[1]?ansiArgs[1]:1;
      cy=(n<=ROWS)?n-1:ROWS-1;
      cx=(col<=COLS)?col-1:COLS-1;wrapPending=0;return;
    }
    if(c=='J'){eraseDisplay(ansiArgs[0]);return;}
    if(c=='K'){
      if(ansiArgs[0]==0)eraseRow(cy,cx,COLS);
      else if(ansiArgs[0]==1)eraseRow(cy,0,cx);
      else if(ansiArgs[0]==2)eraseRow(cy,0,COLS);
      return;
    }
    return; /* SGR and unsupported CSI ignored. */
  }
  if(u==27){ansiState=1;return;}
  if(c=='\r'){cx=0;wrapPending=0;return;}
  if(c=='\n'){
    wrapPending=0;
    newline();return;
  }
  if(c=='\b'){
    if(cx>0)cx--;
    wrapPending=0;
    return;
  }
  if(c<32||c>126)return;
  if(wrapPending){newline();wrapPending=0;}
  if(cx>=COLS)newline();
  {
    int j;
    // Fill gaps created by CSI cursor movement, without truncating text.
    for(j=0;j<cx;j++)if(lines[cy][j]==0)lines[cy][j]=' ';
    lines[cy][cx++]=c;
    if(cx<COLS && lines[cy][cx]==0)lines[cy][cx]=0;
    lines[cy][COLS]=0;
  }
  if(cx>=COLS){cx=COLS-1;wrapPending=1;}
  dirty[cy]=1;
}
static void text(const char *s,unsigned char n){
  unsigned char i;
  hideCursor();
  for(i=0;i<n;i++)put(s[i]);
  repaintRows();
}
static void updateSessionTitle(const char *p,unsigned char n){
  unsigned char i,limit=n<26?n:26;
  char title[37];
  memset(title,0,sizeof(title));
  memcpy(title,"NetLink - ",10);
  for(i=0;i<limit;i++){
    char ch=p[i];title[10+i]=(ch>=32 && ch<=126)?ch:'?';
  }
  title[10+limit]=0;
  hideCursor();
  {int y;for(y=2;y<12;y++)DrawLine(2,y,218,y,A_REVERSE);}
  strcpy(sessionTitle,title);
  FontSetSys(F_6x8);DrawStr(5,3,sessionTitle,A_NORMAL);
  if(live)toggleCursor();
}
static void errorScreen(int rc,const char *stage){
  char msg[48];
  ClrScr();FontSetSys(F_6x8);
  DrawStr(8,8,"NetLink terminal stopped",A_NORMAL);
  sprintf(msg,"Stage: %s   Error: %d",stage,rc);
  DrawStr(8,24,msg,A_NORMAL);
  if(rc==-1) {
    DrawStr(8,44,"No response from ESP32.",A_NORMAL);
    DrawStr(8,55,"Check cable, power and",A_NORMAL);
    DrawStr(8,66,"Interactive Stream mode.",A_NORMAL);
  } else if(rc==-8 || rc==-6 || rc==-7) {
    DrawStr(8,44,"Invalid NLTP response.",A_NORMAL);
  } else if(rc==-3) {
    DrawStr(8,44,"AMS timer unavailable.",A_NORMAL);
  } else {
    DrawStr(8,44,"Link or protocol failure.",A_NORMAL);
  }
  DrawStr(8,90,"Press any key to return",A_NORMAL);
  GKeyFlush();
  while(!kbhit()){}
  ngetchx();
}
static void runTerminal(void){
  char out[65];
  unsigned char n=0;
  int rc=0,opened=0,kind,cancelled=0;
  const char *stage="hello";
  oldFont=FontSetSys(F_6x8);
  memset(lines,0,sizeof(lines));
  cx=0;cy=0;seq=0;keyHead=keyTail=0;droppedKeys=0;debugCode=0;exitRequested=0;
  ansiState=0;ansiPrivate=0;wrapPending=0;
  ansiArgs[0]=ansiArgs[1]=0;ansiArgIndex=0;
  modifierHeld=0;modifierLatched=0;footerNeedsRestore=0;
  ledOn=0;cursorOn=0;live=0;allDirty=0;memset(dirty,0,sizeof(dirty));
  drawUI();
  /* Clear the key event used to launch the program. */
  GKeyFlush();
  OSLinkOpen();opened=1;
  rc=exchange('H',0,0,out,&n);
  if(rc<0)goto done;
  setLive();
  if(rc==2)updateSessionTitle(out,n);
  toggleCursor();
  stage="terminal";
  {unsigned char animationTicks=0;
  while(!exitRequested){
    scanKeys();
    if(exitRequested)break;
    if(keyTail!=keyHead){
      char sendBuf[3];
      unsigned char sendLen=dequeueKeys(sendBuf,3);
      stage="keyboard TX";
      kind=exchange('K',sendBuf,sendLen,out,&n);
      if(kind<0){rc=kind;break;}
      if(kind==1)text(out,n);
    }
    if(debugCode){
      char codeBytes[2];
      unsigned short code=debugCode;debugCode=0;
      codeBytes[0]=(char)(code>>8);codeBytes[1]=(char)code;
      stage="key diagnostic";
      kind=exchange('D',codeBytes,2,out,&n);
      if(kind<0){rc=kind;break;}
    }
    stage="poll";
    kind=exchange('P',0,0,out,&n);
    if(kind<0){rc=kind;break;}
    if(kind==1)text(out,n);
    /* One 50 ms AMS timer tick between polls; ESC stays responsive. */
    if(!timerStart(1UL)){rc=-3;stage="poll timer";break;}
    while(!OSTimerExpired(USER_TIMER) && !exitRequested)scanKeys();
    if(++animationTicks>=10){
      animationTicks=0;blinkStatus();
      /* A remote shell exit closes SSH on the ESP32. Return to Manager. */
      kind=exchange('S',0,0,out,&n);
      if(kind>=0 && n==1 && (unsigned char)out[0]!=2){exitRequested=1;break;}
    }
  }
  }
 done:
  cancelled=exitRequested || rc==-2;
    if(opened && cancelled){
    /* Best-effort disconnect: do not wait for a reply if the link is broken. */
    char frame[5];
    frame[0]=0x7e;frame[1]='X';frame[2]=(char)seq;frame[3]=0;
    frame[4]=(char)('X'^seq);
    exitRequested=0;
    tx(frame,5);
  }
  if(opened)OSLinkReset();
  OSFreeTimer(USER_TIMER);
  if(rc<0 && !cancelled)errorScreen(rc,stage);
  FontSetSys(oldFont);
}


/* NetLink Manager v0.3: NVS profiles + SSH launcher + v4.2 terminal */
#define SLOTS 8
#define NAME_LEN 10
#define HOST_LEN 21
#define USER_LEN 12
typedef struct {char name[11],host[22],user[13],port[6],font[2],password[33];} NLProfile;

static int nlSelected=0,nlMenu=0,nlRunning=1,nlHandDown=0;
static unsigned char nlSavedFont;
static int nlLinked=0;
/* Native AMS custom CNF variable in the current folder. */
#define NL_FILE "nlconfig"
typedef struct {char magic[4];unsigned short version;NLProfile entries[8];char trust[8][64];unsigned short checksum;} NLDatabase;
typedef struct {char magic[4];unsigned short version;NLProfile entries[8];unsigned short checksum;} NLDatabaseOld;
static NLDatabase nlDb;
static unsigned short nlChecksum(void){const unsigned char *b=(const unsigned char*)&nlDb;unsigned short v=0x4e4c;unsigned int i;for(i=0;i<sizeof(nlDb)-sizeof(nlDb.checksum);i++)v=(unsigned short)((v<<1)|(v>>15))^b[i];return v;}
/* AMS 2.09 custom variable API: FClose writes the CNF type trailer. */
#define NL_TYPE "CNF"
static void nlDefaults(void){int i;for(i=0;i<8;i++){if(!nlDb.entries[i].port[0])strcpy(nlDb.entries[i].port,"22");if(nlDb.entries[i].font[0]!='4' && nlDb.entries[i].font[0]!='6')strcpy(nlDb.entries[i].font,"4");}}
static int nlSave(void){
 FILES fs;
 unsigned short wr,cl;
 memcpy(nlDb.magic,"NLDB",4);
 nlDb.version=2;
 nlDb.checksum=nlChecksum();
 if(FOpen(NL_FILE,&fs,FM_WRITE,NL_TYPE)!=FS_OK)return 0;
 wr=FWrite(&nlDb,(unsigned short)sizeof(nlDb),&fs);
 cl=FClose(&fs);
 return wr==FS_OK && cl==FS_OK;
}
static int nlLoad(void){
 FILES fs;
 unsigned short rd;
 int valid=0;
 if(FOpen(NL_FILE,&fs,FM_READ,NL_TYPE)==FS_OK){
  if(FGetSize(&fs)==sizeof(NLDatabaseOld)){
   NLDatabaseOld old;
   rd=FRead(&old,(unsigned short)sizeof(old),&fs);
   if(rd==FS_OK && memcmp(old.magic,"NLDB",4)==0 && old.version==1){
     unsigned short chk=0x4e4c;unsigned int z;
     const unsigned char *b=(const unsigned char*)&old;
     for(z=0;z<sizeof(old)-sizeof(old.checksum);z++)chk=(unsigned short)((chk<<1)|(chk>>15))^b[z];
     if(chk==old.checksum){memset(&nlDb,0,sizeof(nlDb));memcpy(nlDb.entries,old.entries,sizeof(old.entries));valid=1;}
   }
  }else if(FGetSize(&fs)==sizeof(nlDb)){
   rd=FRead(&nlDb,(unsigned short)sizeof(nlDb),&fs);
   valid=rd==FS_OK && memcmp(nlDb.magic,"NLDB",4)==0 &&
     nlDb.version==2 && nlDb.checksum==nlChecksum();
  }
  FClose(&fs);
 }
 if(!valid){
  memset(&nlDb,0,sizeof(nlDb));
  nlDefaults();
  /* A missing database is initialized automatically. */
  if(FAccess(NL_FILE,FM_READ_ACCESS,NL_TYPE)==FS_NOT_FOUND)nlSave();
 }
 if(valid){nlDefaults();if(nlDb.version!=2)nlSave();}
 return valid;
}

static void nlFrame(const char *title){
 ClrScr();FontSetSys(F_6x8);DrawLine(0,0,239,0,A_NORMAL);DrawLine(0,127,239,127,A_NORMAL);
 DrawLine(0,0,0,127,A_NORMAL);DrawLine(239,0,239,127,A_NORMAL);
 DrawLine(0,13,239,13,A_NORMAL);DrawLine(0,111,239,111,A_NORMAL);DrawStr(5,3,title,A_NORMAL);
}
static void nlFooter(const char *s){FontSetSys(F_4x6);DrawStr(4,115,s,A_NORMAL);FontSetSys(F_6x8);}
static void nlNotice(const char *title,const char *a,const char *b){nlFrame(title);DrawStr(7,34,a,A_NORMAL);DrawStr(7,52,b,A_NORMAL);nlFooter("ENTER/ESC: Back");}
static void nlPause(void){while(1){if(kbhit()){short k=ngetchx();if(k==KEY_ESC||k==KEY_ENTER)break;}}GKeyFlush();}
static int nlReq(char cmd,const char *data,unsigned char count,char *out,unsigned char *len){int r;
 if(!nlLinked){OSLinkOpen();nlLinked=1;}r=exchange(cmd,data,count,out,len);return r;
}
static void nlCopy(char *dest,int cap,const char *start,int n){if(n>=cap)n=cap-1;if(n<0)n=0;memcpy(dest,start,n);dest[n]=0;}
static void nlFetch(int slot){(void)slot; /* Profiles are already in local AMS variable. */}
static int nlWrite(int slot,char field,const char *value){(void)slot;(void)field;(void)value;return nlSave();}
/* Tile geometry restored from the hardware-approved Manager v0.2. */
static void nlTileLabel(int x,int y,const char *text,int maxChars){
 char clipped[14];int i=0;
 while(text[i] && i<maxChars && i<13){clipped[i]=text[i];i++;}
 clipped[i]=0;
 DrawStr(x,y,clipped,A_NORMAL);
}
static void nlDashboard(void){
 int i,x,y;char id[5];
 nlFrame("NETLINK  |  SSH SESSIONS");
 FontSetSys(F_4x6);
 for(i=0;i<8;i++){
  NLProfile *q=&nlDb.entries[i];
  x=3+(i%4)*59;y=17+(i/4)*46;
  if(i==nlSelected){
   DrawLine(x,y,x+55,y,A_NORMAL);DrawLine(x,y+43,x+55,y+43,A_NORMAL);
   DrawLine(x,y,x,y+43,A_NORMAL);DrawLine(x+55,y,x+55,y+43,A_NORMAL);
  }
  sprintf(id,"F%d",i+1);DrawStr(x+2,y+1,id,A_NORMAL);
  /* v0.2 CRT: 22x14 monitor, stem and stand. */
  DrawLine(x+16,y+4,x+38,y+4,A_NORMAL);
  DrawLine(x+16,y+18,x+38,y+18,A_NORMAL);
  DrawLine(x+16,y+4,x+16,y+18,A_NORMAL);
  DrawLine(x+38,y+4,x+38,y+18,A_NORMAL);
  DrawLine(x+26,y+19,x+26,y+21,A_NORMAL);
  DrawLine(x+22,y+22,x+32,y+22,A_NORMAL);
  if(q->host[0])DrawStr(x+18,y+8,"ssh>",A_NORMAL);
  nlTileLabel(x+3,y+25,q->host[0]?(q->name[0]?q->name:"SSH"):"[EMPTY]",12);
  if(q->host[0])nlTileLabel(x+3,y+33,q->host,13);
 }
 FontSetSys(F_6x8);
 nlFooter("F1-F8: Quick Launch | HAND Edit | APPS Menu");
}
/* ASCII symbols: reliable across AMS revisions; F2 opens the picker. */
static int nlPickSymbol(void){
 const char *symbols="!@#$%^&*()-_=+[]{};:'\"\\|,./<>?~`";
 int pos=0,n=strlen(symbols);short key;
 while(1){char b[60];nlFrame("INSERT ASCII SYMBOL");
  DrawStr(9,25,"LEFT/RIGHT: Choose symbol",A_NORMAL);
  sprintf(b,"Selected: %c     ASCII: %d",symbols[pos],(unsigned char)symbols[pos]);
  DrawStr(9,51,b,A_NORMAL);DrawStr(9,75,"ENTER: Insert   ESC: Back",A_NORMAL);
  while(!kbhit()){}key=ngetchx();
  if(key==KEY_ESC)return -1;if(key==KEY_ENTER)return (unsigned char)symbols[pos];
  if(key==KEY_LEFT)pos=(pos+n-1)%n;if(key==KEY_RIGHT)pos=(pos+1)%n;
 }
}
static int nlEditText(const char *label,char *value,int cap,int secret){char b[65];int len=strlen(value),done=0,visible=0;short k;
 if(len>=cap)len=cap-1;memcpy(b,value,len);b[len]=0;
 while(!done){int i;nlFrame(label);DrawStr(7,25,"ENTER Accept | ESC Cancel | F2 Symbols",A_NORMAL);
 FontSetSys(F_4x6);DrawStr(7,47,secret?"F1 Show/Hide | F2 Symbols":"F2 Symbols | BACKSPACE deletes",A_NORMAL);
 DrawLine(7,63,231,63,A_NORMAL);DrawLine(7,81,231,81,A_NORMAL);
 DrawLine(7,63,7,81,A_NORMAL);DrawLine(231,63,231,81,A_NORMAL);
 FontSetSys(F_6x8);if(secret&&!visible){char stars[65];for(i=0;i<len;i++)stars[i]='*';stars[len]=0;DrawStr(12,69,stars,A_NORMAL);}else DrawStr(12,69,b,A_NORMAL);
 while(!kbhit()){}k=ngetchx();if(k==KEY_ESC)return 0;if(k==KEY_ENTER)break;
 if(k==KEY_F1 && secret){visible=!visible;}
 else if(k==KEY_F2){int sym=nlPickSymbol();if(sym>=32 && sym<=126 && len<cap-1){b[len++]=(char)sym;b[len]=0;}}
 else if(k==8||k==257){if(len>0)b[--len]=0;}
 else if(k>=32&&k<=126&&len<cap-1){b[len++]=(char)k;b[len]=0;}
 }
 strcpy(value,b);return 1;
}
static int nlChooseFont(char *font){
 int choice=font[0]=='6'?1:0;short k;int old;
 while(1){
  nlFrame("TERMINAL FONT");
  FontSetSys(F_6x8);
  DrawStr(9,20,choice==0?"> 4 - Smallest (default)":"  4 - Smallest (default)",A_NORMAL);
  DrawStr(9,34,choice==1?"> 6 - Regular":"  6 - Regular",A_NORMAL);
  DrawLine(8,49,230,49,A_NORMAL);
  DrawStr(9,54,choice==0?"Size 4 terminal preview":"Size 6 terminal preview",A_NORMAL);
  old=FontSetSys(choice==0?F_4x6:F_6x8);
  DrawStr(9,68,"netlink@debian:~$ ls",A_NORMAL);
  DrawStr(9,80,"Documents  Downloads  netlink",A_NORMAL);
  DrawStr(9,92,"netlink@debian:~$ _",A_NORMAL);
  FontSetSys(old);
  nlFooter("UP/DOWN: Choose | ENTER: Save | ESC: Back");
  while(!kbhit()){}k=ngetchx();
  if(k==KEY_ESC)return 0;
  if(k==KEY_UP||k==KEY_DOWN)choice=1-choice;
  if(k==KEY_ENTER){font[0]=choice?'6':'4';font[1]=0;return 1;}
 }
}
static void nlEditor(void){static const char *labels[]={"Nickname","Host / IP","Username","Port","Terminal font","Password (Opt.)"};
 static const char fieldCodes[]="nhutfp";int idx=0,done=0;char temp[65];NLProfile *q=&nlDb.entries[nlSelected];
 while(!done){int i;short k;char b[64];nlFrame("EDIT SSH PROFILE");
 for(i=0;i<6;i++){const char *v="";if(i==0)v=q->name;else if(i==1)v=q->host;else if(i==2)v=q->user;else if(i==3)v=q->port;else if(i==4)v=q->font;else v="[Hidden]";
 sprintf(b,"%c %s",i==idx?'>':' ',labels[i]);DrawStr(4,17+i*14,b,A_NORMAL);FontSetSys(F_4x6);DrawStr(127,19+i*14,v,A_NORMAL);FontSetSys(F_6x8);}
 nlFooter("UP/DOWN Field | ENTER Edit | ESC Done");
 while(!kbhit()){}k=ngetchx();if(k==KEY_ESC)break;
 if(k==KEY_UP)idx=(idx+5)%6;else if(k==KEY_DOWN)idx=(idx+1)%6;
 else if(k==KEY_ENTER){char *v;int cap;if(idx==0){v=q->name;cap=11;}else if(idx==1){v=q->host;cap=22;}else if(idx==2){v=q->user;cap=13;}else if(idx==3){v=q->port;cap=6;}else if(idx==4){v=q->font;cap=2;}else{v=temp;cap=33;strcpy(temp,q->password);}
 {char before[65];strcpy(before,v);
 if((idx==4?nlChooseFont(v):nlEditText(labels[idx],v,cap,idx==5))){if(idx==5)strcpy(q->password,temp);
 if((idx==1||idx==3) && strcmp(before,v)!=0)nlDb.trust[nlSelected][0]=0;if(!nlWrite(nlSelected,fieldCodes[idx],v)){nlNotice("SAVE FAILED","Local profile write failed","Check Stream mode");nlPause();}else nlFetch(nlSelected);}}
 if(idx==5)memset(temp,0,sizeof(temp));
 }
 }
 GKeyFlush();
}
static void nlConnect(void){char req[1],out[65],diag[64];unsigned char n=0;int state=0,tries=0,r,statusFailures=0;short k;
 /* Clear any ESC flag left by a previous terminal session and restart the
    calculator link from a known state before the first Manager frame. */
 exitRequested=0;
 if(nlLinked){OSLinkReset();nlLinked=0;}
 OSLinkReset();GKeyFlush();
 if(!nlDb.entries[nlSelected].host[0]){nlEditor();return;}
 {
 NLProfile *q=&nlDb.entries[nlSelected];const char *v[4]={q->host,q->user,q->port,q->password};const char keys[4]={'h','u','t','p'};int j;
 for(j=0;j<4;j++){char d[64];int len=strlen(v[j]);d[0]=keys[j];memcpy(d+1,v[j],len);
 r=nlReq('Q',d,(unsigned char)(len+1),out,&n);
 if(j==0 && r==-1){
   OSLinkReset();nlLinked=0;exitRequested=0;
   r=nlReq('Q',d,(unsigned char)(len+1),out,&n);
 }
 if(r<0){
  sprintf(diag,"Field %c: transport error %d",keys[j],r);
  nlNotice("PROFILE TRANSFER FAILED",diag,
    r==-3?"Timer registration failed":
    r==-2?"ESC/cancel flag set":
    r==-1?"Link timeout":
    r==-4?"Link write failed":
    r==-6?"Invalid response header":
    r==-7?"Response too large":
    r==-8?"Response checksum failed":
    r==-9?"ESP32 rejected command":"Other transport error");
  nlPause();return;
 }}
 }
 req[0]=(char)255;r=nlReq('C',req,1,out,&n);
 if(r<0){nlNotice("LINK ERROR","ESP32 did not respond","Check Stream mode");nlPause();return;}
 nlFrame("CONNECTING SSH");DrawStr(8,34,nlDb.entries[nlSelected].host,A_NORMAL);nlFooter("ESC: Cancel | Verify key on calculator");
 while(tries++<350){char st[1];unsigned char sl=0;
 if(kbhit()){k=ngetchx();if(k==KEY_ESC){state=6;nlReq('X',0,0,out,&n);break;}}
 st[0]=0;r=nlReq('S',0,0,out,&sl);if(r>=0&&sl){statusFailures=0;state=(unsigned char)out[0];
  if(state==2||state==4)break;
  if(state==3){
    char fp[65],part[65];unsigned char plen=0;int fingerprintOffset,rr,choice=0;
    NLProfile *profile=&nlDb.entries[nlSelected];
    memset(fp,0,sizeof(fp));
    for(fingerprintOffset=0;fingerprintOffset<64;fingerprintOffset+=32){
      char pos=(char)fingerprintOffset;
      rr=nlReq('F',&pos,1,part,&plen);
      if(rr<0||plen==0||plen>32){state=5;break;}
      memcpy(fp+fingerprintOffset,part,plen);
      if(plen<32)break;
    }
    if(state==5)break;
    if(nlDb.trust[nlSelected][0] && strcmp(nlDb.trust[nlSelected],fp)==0){choice=1;}
    else{
      nlFrame(nlDb.trust[nlSelected][0]?"WARNING: HOST KEY CHANGED":"SSH HOST VERIFICATION");
      DrawStr(7,23,profile->host,A_NORMAL);
      FontSetSys(F_4x6);
      DrawStr(7,43,"SHA256 fingerprint:",A_NORMAL);
      {char line[34];int i;for(i=0;i<3;i++){
        int begin=i*22;int count=(int)strlen(fp)-begin;
        if(count<=0)break;if(count>22)count=22;
        memcpy(line,fp+begin,count);line[count]=0;
        DrawStr(7,55+i*10,line,A_NORMAL);
      }}
      FontSetSys(F_6x8);
      nlFooter("ENTER Trust | ESC Reject");
      GKeyFlush();
      while(!choice){if(kbhit()){
        short pressed=ngetchx();
        if(pressed==KEY_ENTER)choice=1;
        else if(pressed==KEY_ESC)choice=-1;
      }}
    }
    {char approve=choice==1?1:0;rr=nlReq('A',&approve,1,out,&n);
      if(rr<0){state=5;break;}}
    if(choice<0){state=6;break;}
    if(strcmp(nlDb.trust[nlSelected],fp)!=0){
      strcpy(nlDb.trust[nlSelected],fp);
      if(!nlSave()){nlNotice("TRUST SAVE FAILED","Cannot save host key","Connection continues");nlPause();}
    }
    tries=0;
    nlFrame("CONNECTING SSH");
    DrawStr(8,34,profile->host,A_NORMAL);
    nlFooter("ESC Cancel | Waiting for SSH");

  }
 }else if(++statusFailures>=4){state=5;break;}
 if(tries%25==0){nlFrame("CONNECTING SSH");DrawStr(8,34,nlDb.entries[nlSelected].host,A_NORMAL);DrawStr(8,55,state==3?"Password may need Serial":"Waiting for SSH server...",A_NORMAL);nlFooter("ESC: Cancel | Verify key on calculator");}
 }
 if(state==2){OSLinkReset();nlLinked=0;GKeyFlush();runTerminal();GKeyFlush();}
 else{nlNotice("SSH NOT CONNECTED",state==6?"Cancelled by user":(state==5?"Link/status exchange failed":(state==3?"Authentication pending":"Connection failed / cancelled")),"Check ESP32 / link status");nlPause();}
}
/* ESP32 settings are not stored in nlconfig. */
static int nlNetCommand(char cmd,const char *data,unsigned char count,char *out,unsigned char *n){
 int r=nlReq(cmd,data,count,out,n);
 if(r<0){nlNotice("ESP32 LINK ERROR","NLTP command failed","Check link / mode");nlPause();}
 return r;
}
static void nlNetworkDetails(void){
 char out[65],line[80],*parts[5],*q,mask[65],gw[65],dns[65];unsigned char n=0;int i;
 if(nlNetCommand('N',0,0,out,&n)<0)return;
 out[n]=0;parts[0]=out;
 for(i=1;i<5;i++){q=strchr(parts[i-1],'|');if(!q){parts[i]="";continue;}*q=0;parts[i]=q+1;}
 {char f='m';if(nlNetCommand('R',&f,1,mask,&n)<0)return;mask[n]=0;}
 {char f='g';if(nlNetCommand('R',&f,1,gw,&n)<0)return;gw[n]=0;}
 {char f='d';if(nlNetCommand('R',&f,1,dns,&n)<0)return;dns[n]=0;}
 nlFrame("ESP32 NETWORK");FontSetSys(F_4x6);
 sprintf(line,"Status: %.12s  Mode: %.8s",parts[0],parts[3]);DrawStr(9,21,line,A_NORMAL);
 sprintf(line,"SSID: %.30s",parts[1]);DrawStr(9,34,line,A_NORMAL);
 sprintf(line,"IP: %.20s",parts[2]);DrawStr(9,47,line,A_NORMAL);
 sprintf(line,"Mask: %.20s",mask);DrawStr(9,60,line,A_NORMAL);
 sprintf(line,"Gateway: %.20s",gw);DrawStr(9,73,line,A_NORMAL);
 sprintf(line,"DNS: %.20s",dns);DrawStr(9,86,line,A_NORMAL);
 FontSetSys(F_6x8);nlFooter("ENTER/ESC: Back");nlPause();
}
static void nlWifiEditor(void){
 char ssid[34]="",password[63]="",out[65],payload[65];unsigned char n=0;
 int changedS=0,changedP=0,r;short k;
 while(1){
  nlFrame("ESP32 WIFI SETTINGS");
  DrawStr(9,22,"1: Edit SSID",A_NORMAL);
  DrawStr(9,38,"2: Set new password",A_NORMAL);
  DrawStr(9,54,"ENTER: Apply to ESP32",A_NORMAL);
  DrawStr(9,70,"ESC: Discard changes",A_NORMAL);
  DrawStr(9,91,changedS?ssid:"SSID unchanged",A_NORMAL);
  nlFooter("Changes saved only on ESP32");
  while(!kbhit()){}k=ngetchx();
  if(k==KEY_ESC){payload[0]=0;nlReq('J',payload,1,out,&n);return;}
  if(k=='1'){if(nlEditText("NEW WIFI SSID",ssid,sizeof(ssid),0))changedS=1;}
  if(k=='2'){if(nlEditText("NEW WIFI PASSWORD",password,sizeof(password),1))changedP=1;}
  if(k==KEY_ENTER){
    if(!changedS&&!changedP){nlNotice("NO CHANGES","Nothing to apply","");nlPause();continue;}
    nlFrame("CONFIRM WIFI CHANGE");DrawStr(9,31,"ESP32 will reconnect Wi-Fi",A_NORMAL);
    DrawStr(9,49,"Wrong credentials -> AP fallback",A_NORMAL);
    DrawStr(9,69,"ENTER: Save   ESC: Back",A_NORMAL);
    while(!kbhit()){}k=ngetchx();if(k!=KEY_ENTER)continue;
    if(changedS){payload[0]='s';strcpy(payload+1,ssid);r=nlNetCommand('V',payload,strlen(ssid)+1,out,&n);if(r<0)return;}
    if(changedP){payload[0]='p';strcpy(payload+1,password);r=nlNetCommand('V',payload,strlen(password)+1,out,&n);if(r<0)return;}
    payload[0]=1;r=nlNetCommand('J',payload,1,out,&n);
    if(r>=0){nlNotice("WIFI SETTINGS SAVED","ESP32 reconnecting","Use Network Details to check");nlPause();}return;
  }
 }
}
static void nlStaticEditor(void){
 const char *labels[]={"STATIC IP","GATEWAY","SUBNET MASK","DNS SERVER"};
 const char codes[]={'i','g','m','d'};
 char values[4][24],out[65],buf[65];unsigned char n=0;int i,dirty=0;short k;
 for(i=0;i<4;i++){char f=codes[i];if(nlNetCommand('R',&f,1,out,&n)<0)return;out[n]=0;nlCopy(values[i],24,out,n);}
 while(1){nlFrame("STATIC NETWORK SETTINGS");
  for(i=0;i<4;i++){char b[60];sprintf(b,"%d: %s %.17s",i+1,labels[i],values[i]);DrawStr(9,22+i*19,b,A_NORMAL);}
  nlFooter("ENTER Save Static | D DHCP | ESC Cancel");
  while(!kbhit()){}k=ngetchx();
  if(k==KEY_ESC){buf[0]=0;nlReq('J',buf,1,out,&n);return;}
  if(k>='1'&&k<='4'){i=k-'1';if(nlEditText(labels[i],values[i],sizeof(values[i]),0))dirty=1;}
  if(k==KEY_ENTER||k=='d'||k=='D'){
    int useStaticMode=(k==KEY_ENTER),r;
    if(useStaticMode){for(i=0;i<4;i++){
      buf[0]=codes[i];strcpy(buf+1,values[i]);r=nlNetCommand('V',buf,strlen(values[i])+1,out,&n);if(r<0)return;}}
    buf[0]='t';buf[1]=useStaticMode?'1':'0';r=nlNetCommand('V',buf,2,out,&n);if(r<0)return;
    nlFrame("CONFIRM NETWORK CHANGE");DrawStr(9,35,useStaticMode?"Apply STATIC network?":"Switch to DHCP?",A_NORMAL);
    DrawStr(9,55,"ENTER Confirm | ESC Cancel",A_NORMAL);
    while(!kbhit()){}k=ngetchx();
    buf[0]=k==KEY_ENTER?1:0;r=nlNetCommand('J',buf,1,out,&n);
    if(r>=0&&buf[0]){nlNotice("NETWORK SAVED","ESP32 reconnecting","");nlPause();}return;
  }
 }
}
static void nlAppsMenu(void){
 const char *items[]={"Refresh profiles","Network details","Wi-Fi settings","Static IP / DHCP","About NetLink","Back"};
 int selected=0,i;short k;
 while(1){nlFrame("NETLINK APPS");
  for(i=0;i<6;i++){char b[50];sprintf(b,"%c %s",selected==i?'>':' ',items[i]);DrawStr(9,20+i*15,b,A_NORMAL);}
  nlFooter("UP/DOWN Select | ENTER Open | ESC Back");
  while(!kbhit()){}k=ngetchx();
  if(k==KEY_ESC)return;
  if(k==KEY_UP)selected=(selected+5)%6;
  if(k==KEY_DOWN)selected=(selected+1)%6;
  if(k==KEY_ENTER){if(selected==0){nlLoad();nlNotice("PROFILES","Local CNF refreshed","");nlPause();}
    else if(selected==1)nlNetworkDetails();else if(selected==2)nlWifiEditor();
    else if(selected==3)nlStaticEditor();
    else if(selected==4){nlNotice("NETLINK","Manager v0.14 / ESP v1.16","SSH + WiFi control");nlPause();}
    else return;}
 }
}
void _main(void){int i;short k;int menuOpen=0;nlSavedFont=FontSetSys(F_6x8);nlRunning=1;nlSelected=0;nlHandDown=0;nlLinked=0;seq=0;exitRequested=0;GKeyFlush();
 nlLoad();nlDashboard();
 while(nlRunning){int hand=_keytest(RR_HAND)!=0;if(hand&&!nlHandDown&&!menuOpen){nlEditor();nlDashboard();}nlHandDown=hand;
 if(!kbhit())continue;k=ngetchx();if(k==KEY_ESC){if(menuOpen){menuOpen=0;nlDashboard();}else nlRunning=0;continue;}
 if(k==KEY_APPS){nlAppsMenu();nlDashboard();continue;}

 if(k>=KEY_F1&&k<=KEY_F8){nlSelected=k-KEY_F1;nlConnect();nlDashboard();continue;}
 if(k==KEY_LEFT)nlSelected=(nlSelected%4==0)?nlSelected+3:nlSelected-1;
 else if(k==KEY_RIGHT)nlSelected=(nlSelected%4==3)?nlSelected-3:nlSelected+1;
 else if(k==KEY_UP||k==KEY_DOWN)nlSelected=(nlSelected+4)%8;
 else if(k==KEY_ENTER){nlConnect();nlDashboard();continue;}else continue;nlDashboard();
 }
 if(nlLinked)OSLinkReset();FontSetSys(nlSavedFont);
}
