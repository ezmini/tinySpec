/* Charging overlay: real power/USB state, opaque tiles with a bitmap fallback. */
typedef struct {const UiAaGlyph *g;unsigned cursor,remaining,alpha;int x,y;uint16_t color;} ChargeGlyph;
static inline uint16_t charge_mix(uint16_t fg,uint16_t bg,unsigned a)
{
 unsigned r=(((fg>>11)&31)*a+((bg>>11)&31)*(15-a)+7)/15;
 unsigned g=(((fg>>5)&63)*a+((bg>>5)&63)*(15-a)+7)/15;
 unsigned b=((fg&31)*a+(bg&31)*(15-a)+7)/15;
 return (uint16_t)((r<<11)|(g<<5)|b);
}
/* Violet to red from left to right. The wave moves through a fixed spectrum. */
static uint16_t charge_spectrum_color(unsigned x)
{
 static const uint16_t stops[]={0x981f,0x32bf,0x06ff,0x07f0,0xffe5,0xfc20,0xf8a5};
 unsigned position=x*90/319,segment=position/15;
 if(segment==6)return stops[6];
 return charge_mix(stops[segment+1],stops[segment],position%15);
}

static unsigned charge_text(ChargeGlyph *out,unsigned n,int x,int y,const char *s,unsigned size,uint16_t color)
{
 const UiAaGlyph *table=size==72?ui_font_72:size==24?ui_font_24:size==32?ui_font_32:size==16?ui_font_16:size==8?ui_font_8_aa:ui_font_10_aa;
 unsigned count=(size==72?sizeof(ui_font_72):size==24?sizeof(ui_font_24):size==32?sizeof(ui_font_32):size==16?sizeof(ui_font_16):size==8?sizeof(ui_font_8_aa):sizeof(ui_font_10_aa))/sizeof(*table);
 for(;*s && n<128;s++)for(unsigned i=0;i<count;i++)if(table[i].code==(uint8_t)*s){
  out[n++]=(ChargeGlyph){.g=table+i,.cursor=table[i].offset,.x=x,.y=y,.color=color};x+=table[i].width;break;
 }
 return n;
}
static unsigned charge_width(const char *s,unsigned size)
{
 const UiAaGlyph *table=size==72?ui_font_72:size==24?ui_font_24:ui_font_16;
 unsigned count=(size==72?sizeof(ui_font_72):size==24?sizeof(ui_font_24):sizeof(ui_font_16))/sizeof(*table),width=0;
 for(;*s;s++)for(unsigned i=0;i<count;i++)if(table[i].code==(uint8_t)*s){width+=table[i].width;break;}
 return width;
}
/* A tiny vector fish, integrated at 4x4 coverage instead of scaling a sprite.
 * Local coordinates use eighth-pixels; it stays below all measurement/status text. */
static uint16_t charge_fish_pixel(uint16_t bg,int dx,int dy,int tail)
{
 unsigned red=0,green=0,blue=0;
 for(int sy=0;sy<4;sy++)for(int sx=0;sx<4;sx++) {
  int x=dx+sx*2-3,y=dy+sy*2-3,ay=y<0?-y:y;
  int body=x*x*16+y*y*64<=82944;
  int fan=x>=-128 && x<=-56,ty=y-tail*(-x-56)/72;
  int half=8+(-x-56)*3/8,aty=ty<0?-ty:ty;
  fan=fan && aty<=half && !(x<-112 && aty<(-x-112)/2);
  int dorsal=y>=-56 && y<-24 && (x+12<0?-(x+12):x+12)<=(y+56)/2;
  int ventral=y>24 && y<44 && (x-8<0?-(x-8):x-8)<=(44-y)*2/3;
  uint16_t color=bg;
  if(fan || dorsal || ventral)color=charge_mix(0x6ffb,bg,11);
  if(body) {
   color=y<-8?0x5ed5:y>18?0xdffe:0xaff8;
   if(y>=-6 && y<=2 && x<32)color=0xdfff; /* luminous flank */
   if(x>=25 && x<=31 && y>=-7 && y<=20)color=0x2630; /* gill */
   int ex=x-47,ey=y+8,eye=ex*ex+ey*ey;
   if(eye<90)color=0xefff;
   if(eye<42)color=0x0125;
   if(x>=64 && y>=6 && y<=10)color=0x24ef; /* short mouth crease */
  } else if(!fan && !dorsal && !ventral && x*x*25+y*y*100<160000 && ay<43)
   color=charge_mix(0x67fa,bg,2);
  red+=(color>>11)&31;green+=(color>>5)&63;blue+=color&31;
 }
 return (uint16_t)((((red+8)/16)<<11)|(((green+8)/16)<<5)|((blue+8)/16));
}
enum { CHARGE_FRAME_MS=32, CHARGE_WAVE_ROW=132 };

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
void spectrum_display_charging(const RuntimeApi *api,const RuntimePowerReading *p,int known,uint32_t now,int force)
{
 static uint32_t last,fish_started,previous_state;
 static int painted;
 if(force)painted=0;
 if(!api->display_draw || !(api->capabilities&RUNTIME_CAP_DISPLAY))return;
 int valid=known && (p->flags&RUNTIME_POWER_BATTERY_VALID) && p->percentage<=100;
 int usb=known && (p->flags&RUNTIME_POWER_USB),host=usb && (p->flags&RUNTIME_POWER_USB_HOST);
 int charging=usb && (p->flags&RUNTIME_POWER_CHARGING),rx=host && (p->flags&RUNTIME_POWER_SERIAL_RX);
 unsigned energy=valid?p->percentage:50;
 unsigned serial_known=known && (p->flags&RUNTIME_POWER_SERIAL_STATUS);
 unsigned state=energy | (valid<<7) | (usb<<8) | (host<<9) |
  (charging<<10) | (rx<<11) | (serial_known<<12);
 int full=!painted || ((state^previous_state)&~(1U<<11));
 int serial_changed=state!=previous_state;
 uint32_t since_last=now-last;
 if(!full && (!charging || since_last<CHARGE_FRAME_MS)) {
  if(serial_changed) {
   ui_field(api,208,110,!serial_known?"未知":!host?"未连接":rx?"接收中":"空闲",rx?UI_MINT:UI_MUTED,12,96);
   previous_state=state;
  }
  return;
 }
 if(!painted)fish_started=now;
 unsigned elapsed=(uint32_t)(now-fish_started);
 unsigned fish_time=elapsed>=12000?(elapsed-12000)%60000:60000;
 unsigned duration=11000-energy*50;
 int fish_visible=charging && fish_time<duration;
 int direction=((elapsed>=12000?(elapsed-12000)/60000:0)&1)?-1:1;
 int fish_x=-96+(int)(2880U*fish_time/duration);
 if(direction<0)fish_x=2560-fish_x;
 /* Move 3 eighth-pixels every 5 ms. Geometry stays fractional between frames. */
 unsigned phase=charging?(elapsed%12800)*3/5%2560:0;
 static const int8_t wave[32]={0,25,49,71,90,106,117,125,127,125,117,106,90,71,49,25,0,-25,-49,-71,-90,-106,-117,-125,-127,-125,-117,-106,-90,-71,-49,-25};
 int fish_y=155*8+wave[(now/140)%32]*12/127;
 int tail=wave[(now/(45-energy/5))%32]*10/127;
 ChargeGlyph glyphs[128];unsigned n=0;
 if(full) {
  char percent[5]="--";
  if(valid)*number(percent,p->percentage)=0;
  unsigned w=charge_width(percent,72);
  n=charge_text(glyphs,n,22,12,"tinySpec",10,UI_CYAN);
  n=charge_text(glyphs,n,18,36,percent,72,0xffff);
  if(valid)n=charge_text(glyphs,n,22+w,78,"%",24,UI_MINT);
 }
 unsigned first=full?0:CHARGE_WAVE_ROW;
 int stream=api->size>=offsetof(RuntimeApi,display_stream_end)+sizeof(api->display_stream_end) &&
  api->display_stream_begin &&
  api->display_stream_acquire && api->display_stream_submit && api->display_stream_end;
 if(stream) {
  RuntimeDisplayRegion region={.x=0,.y=first,.width=320,.height=172-first};
  if(api->display_stream_begin(&region,sizeof(region)))return;
 }
 uint16_t bitmap[320*4];
 for(unsigned row=first;row<172;){
  if(api->should_stop && api->should_stop())goto stream_failed;
  uint16_t *pixels=bitmap;
  unsigned rows=4,stride=320;
  RuntimeDisplayBuffer buffer;
  if(stream) {
   if(api->display_stream_acquire(&buffer,sizeof(buffer)))goto stream_failed;
   pixels=buffer.pixels;stride=buffer.stride;rows=buffer.rows;
   if(row<CHARGE_WAVE_ROW && rows>CHARGE_WAVE_ROW-row)rows=CHARGE_WAVE_ROW-row;
   if(rows>172-row)rows=172-row;
   if(!rows)goto stream_failed;
  }
  /* Integrate four horizontal subpixels over each pixel's full height.
   * Edges stay in Q8 until coverage is converted to RGB565; text is native-size. */
  for(unsigned x=0;x<320;x++) {
   int edge[3][4],min_edge[3],max_edge[3]={0},average[3];
   uint16_t hue=0,colors[3],highlights[3];
   if(row>=CHARGE_WAVE_ROW) {
    hue=charge_spectrum_color(x);
    for(unsigned layer=0;layer<3;layer++) {
     colors[layer]=charge_mix(hue,0x0021,4+layer*2);
     highlights[layer]=charge_mix(0xffff,hue,1+layer);
    }
   }
   if(row>=CHARGE_WAVE_ROW)for(unsigned layer=0;layer<3;layer++) {
    int low=65535,high=0,sum=0;
    for(unsigned sample=0;sample<4;sample++) {
     unsigned position=x*8+sample*2+1+phase+layer*320;
     unsigned index=position/80%32,fraction=position%80;
     int value=wave[index]*(80-(int)fraction)+wave[(index+1)%32]*(int)fraction;
     int height=(140+(int)layer*7)*256+value*(7+(int)layer*2)*256/(127*80);
     edge[layer][sample]=height;
     if(height<low)low=height;
     if(height>high)high=height;
     sum+=height;
    }
    min_edge[layer]=low;max_edge[layer]=high;average[layer]=sum/1024;
   }
   for(unsigned dy=0;dy<rows;dy++) {
    int y=row+dy;uint16_t bg=row<CHARGE_WAVE_ROW?0:0x0021;
    if(row>=CHARGE_WAVE_ROW) {
     int bottom=(y+1)*256;
     unsigned first_layer=bottom>=max_edge[2]+512?2:bottom>=max_edge[1]+512?1:0;
     for(unsigned layer=first_layer;layer<3;layer++) {
      if(bottom<=min_edge[layer])continue;
      uint16_t color=colors[layer];
      if(layer==2) {
       int depth=y-average[layer];
       unsigned tint=depth<=0?0:depth>15?10:(unsigned)depth*2/3;
       if(tint)color=charge_mix(hue,color,tint);
      }
      if(bottom>=max_edge[layer]+512){bg=color;continue;}
      unsigned fill=0,deep=0;
      for(unsigned sample=0;sample<4;sample++) {
       int area=bottom-edge[layer][sample],below=area-256;
       fill+=area<=0?0:area>=256?256:(unsigned)area;
       deep+=below<=0?0:below>=256?256:(unsigned)below;
      }
      bg=charge_mix(color,bg,(fill*15+512)/1024);
      bg=charge_mix(highlights[layer],bg,((fill-deep)*15+512)/1024);
     }
    }
    if(x>=296 && x<=300 && y>=14 && y<=18 && ((int)x-298)*((int)x-298)+(y-16)*(y-16)<=4)bg=host?0x97da:0x334b;
    if(fish_visible && y>=145 && y<=165) {
     int dx=((int)x*8-fish_x)*direction,dy_fish=y*8-fish_y;
     if(dx>=-136 && dx<=88 && dy_fish>=-64 && dy_fish<=48)bg=charge_fish_pixel(bg,dx,dy_fish,tail);
    }
    pixels[dy*stride+x]=bg;
   }
  }
  for(unsigned k=0;k<n;k++){
   ChargeGlyph *g=&glyphs[k];
   for(unsigned dy=0;dy<rows;dy++){
    int y=(int)row+dy-g->y-g->g->top;
    if(y<0 || y>=g->g->h)continue;
    for(unsigned col=0;col<g->g->w;col++){
     if(!g->remaining){unsigned v=ui_aa_coverage[g->cursor++];g->remaining=(v>>4)+1;g->alpha=v&15;}
     int x=g->x+g->g->left+col;
     if(x>=0 && x<320){uint16_t *pixel=&pixels[dy*stride+x];*pixel=charge_mix(g->color,*pixel,g->alpha);}
     g->remaining--;
    }
   }
  }
  if(stream) {
   if(api->display_stream_submit(buffer.token,rows))goto stream_failed;
  } else {
   RuntimeDisplayDraw d={.op=DISPLAY_BITMAP,.x=0,.y=row,.data.bitmap={.pixels=pixels,.count=1280,.width=320,.height=4,.stride=320}};
   if(api->display_draw(&d,sizeof(d)))goto stream_failed;
  }
  row+=rows;
 }
 if(stream && api->display_stream_end())goto stream_failed;
 if(full) {
  ui_rect(api,22,30,276,1,UI_RULE);
  ui_rect(api,193,44,1,77,UI_RULE);
  ui_rect(api,208,83,84,1,UI_RULE);
  ui_field(api,23,115,charging?"充电中":usb?"USB供电":"已断开",UI_MINT,12,110);
  ui_field(api,208,46,"USB连接",UI_CYAN,12,96);
  ui_field(api,208,62,host?"已连接":usb?"仅供电":"未连接",0xffff,12,96);
  ui_field(api,208,94,"串口接收",UI_CYAN,12,96);
 }
 if(full || serial_changed) {
  ui_field(api,208,110,!serial_known?"未知":!host?"未连接":rx?"接收中":"空闲",rx?UI_MINT:UI_MUTED,12,96);
 }
 last=full?now:now-since_last%CHARGE_FRAME_MS;
 previous_state=state;painted=1;
 return;

stream_failed:
 if(stream)(void)api->display_stream_end();
 if(full)painted=0;
}
