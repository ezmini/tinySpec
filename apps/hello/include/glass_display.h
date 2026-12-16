/* Page 9: paired, App-owned measurements; Runtime owns acquisition/CNN. */
#include "glass_photopic.h"
/* Freestanding App has no libgcc division helpers. Shift/subtract is bounded. */
static uint64_t glass_div(uint64_t n,uint64_t d)
{
 if(!d)return 0;
 uint64_t q=0,r=0;
 for(unsigned i=64;i;i--){unsigned carry=(unsigned)(r>>63);r=(r<<1)|((n>>(i-1))&1);if(carry || r>=d){r-=d;q|=1ULL<<(i-1);}}
 return q;
}
typedef struct {
 uint16_t spd[51],band395,band410;
 uint64_t photopic,blue,nir,uv;
 int32_t u,v;
 uint32_t lux,stamp,model,calibration;
 unsigned uv_valid;
 uint32_t uv_stamp;
} GlassSample;
static GlassSample glass_reference,glass_current,glass_locked;
/* Separate ten-frame windows for preview, reference and transmission. */
enum { GLASS_FRAMES=10 };
static GlassSample glass_window[GLASS_FRAMES];
static unsigned glass_count,glass_cursor;
/* UV and the spectral decoder publish independently. Keep both running. */
static uint64_t uv_samples[GLASS_FRAMES],uv_sum;
static uint32_t uv_last;
static unsigned uv_size,uv_next;
static void glass_window_reset(void)
{
 glass_count=glass_cursor=0;
 uv_size=uv_next=uv_sum=0;
}
static int glass_average(const GlassSample *sample,GlassSample *out)
{
 if(glass_count) {
  const GlassSample *last=&glass_window[(glass_cursor+GLASS_FRAMES-1)%GLASS_FRAMES];
  if(sample->model!=last->model || sample->calibration!=last->calibration ||
     sample->stamp-last->stamp>2000U)glass_window_reset();
  else if(sample->stamp==last->stamp)return 0;
 }
 glass_window[glass_cursor]=*sample;
 glass_cursor=(glass_cursor+1)%GLASS_FRAMES;
 if(glass_count<GLASS_FRAMES)glass_count++;


 *out=(GlassSample){.stamp=sample->stamp,.model=sample->model,.calibration=sample->calibration};
 uint32_t spectrum[51]={0},sum395=0,sum410=0;
 uint64_t lux=0;
 unsigned uv_count=0;
 for(unsigned i=0;i<glass_count;i++) {
  const GlassSample *s=&glass_window[i];
  lux+=s->lux;sum395+=s->band395;sum410+=s->band410;
  out->u+=s->u;out->v+=s->v;
  out->photopic+=s->photopic;out->blue+=s->blue;out->nir+=s->nir;
  for(unsigned j=0;j<51;j++)spectrum[j]+=s->spd[j];
  /* UV has its own clock. Count each cached reading only once. */
  if(s->uv_valid) {
   unsigned k=0;
   while(k<i && (!glass_window[k].uv_valid || glass_window[k].uv_stamp!=s->uv_stamp))k++;
   if(k==i){out->uv+=s->uv;uv_count++;}
  }
 }
 for(unsigned j=0;j<51;j++)out->spd[j]=(spectrum[j]+glass_count/2)/glass_count;
 out->band395=(sum395+glass_count/2)/glass_count;
 out->band410=(sum410+glass_count/2)/glass_count;
 out->lux=glass_div(lux+glass_count/2,glass_count);
 out->u=(out->u+glass_count/2)/glass_count;
 out->v=(out->v+glass_count/2)/glass_count;
 out->photopic=glass_div(out->photopic,glass_count);
 out->blue=glass_div(out->blue,glass_count);
 out->nir=glass_div(out->nir,glass_count);
 out->uv_valid=uv_count!=0;
 if(uv_count)out->uv=glass_div(out->uv,uv_count);
 return 1;
}
/* 0 reference preview, 4 live transmission. */
static unsigned glass_state;
static uint32_t glass_requested;
static const char *glass_notice;
static unsigned glass_live_valid,glass_frozen;
static uint32_t glass_poll_at;
static int glass_panel_stage=-1;
static unsigned glass_redraw;
static uint32_t glass_frame_ms,glass_geometry_ms,glass_transfer_ms;
static uint16_t color(unsigned);
static void perf_frame(const RuntimeApi *,uint32_t,uint32_t,uint32_t,uint32_t);
static void glass_read_uv(const RuntimeApi *api,GlassSample *out)
{
 RuntimeSensorReading u;
 if(runtime_has_uv(api) && !api->sensor_cached(RUNTIME_SENSOR_UV,&u,sizeof(u)) && u.count &&
    !(u.flags&RUNTIME_SENSOR_SATURATED) && u.integration_us && u.gain_milli &&
    (glass_state==0 || (int32_t)(u.timestamp_ms-glass_requested)>0) &&
    (uint32_t)(api->millis()-u.timestamp_ms)<2000) {
  out->uv_valid=1;out->uv_stamp=u.timestamp_ms;
  out->uv=u.values[0]>=20?glass_div(glass_div((uint64_t)u.values[0]*1000000000000ULL,u.integration_us),u.gain_milli):0;
 }
}
static int uv_poll(const RuntimeApi *api,uint32_t now)
{
 if(!api->sensor_cached)return 0;
 GlassSample sample={0};
 glass_read_uv(api,&sample);
 if(!sample.uv_valid || (uv_size && sample.uv_stamp==uv_last)) {
  if(!uv_size || now-uv_last<2000U)return 0;
  uv_size=uv_next=uv_sum=0;
  return 1;
 }
 if(uv_size && sample.uv_stamp-uv_last>=2000U)uv_size=uv_next=uv_sum=0;
 uv_last=sample.uv_stamp;
 if(uv_size==GLASS_FRAMES)uv_sum-=uv_samples[uv_next];
 else uv_size++;
 uv_samples[uv_next]=sample.uv;
 uv_sum+=sample.uv;
 uv_next=(uv_next+1)%GLASS_FRAMES;
 return 1;
}
static void uv_apply(GlassSample *out)
{
 out->uv_valid=uv_size!=0;
 out->uv_stamp=uv_last;
 out->uv=uv_size?glass_div(uv_sum,uv_size):0;
}
static int glass_read(const RuntimeApi *api,GlassSample *out)
{
 if(api->version<0x1001f || api->size<offsetof(RuntimeApi,spectrum_cached)+sizeof(api->spectrum_cached) || !api->spectrum_cached || !api->sensor_cached)return 0;
 RuntimeSpectrum s;RuntimeSensorReading c,r;
 if(api->spectrum_cached(&s,sizeof(s)) || !s.valid ||
    (glass_count && glass_window[(glass_cursor+GLASS_FRAMES-1)%GLASS_FRAMES].stamp==s.timestamp_ms) ||
    api->sensor_cached(RUNTIME_SENSOR_COLOR,&c,sizeof(c)) || c.count<13 ||
    api->sensor_cached(RUNTIME_SENSOR_SPECTRAL,&r,sizeof(r)) || r.count<4 ||
    c.timestamp_ms!=s.timestamp_ms || r.timestamp_ms!=s.timestamp_ms ||
    (glass_state==4 && (int32_t)(s.timestamp_ms-glass_requested)<=0) ||
    (uint32_t)(api->millis()-s.timestamp_ms)>2000 ||
    ((c.flags|r.flags|s.flags)&RUNTIME_SENSOR_SATURATED) ||
    !c.values[11] || c.values[11]==UINT32_MAX || !c.values[12])return 0;
 int64_t x=c.values[0],y=c.values[1],den=-2*x+12*y+3000000;
 if(x<=0 || y<=0 || x+y>=1000000 || den<=0)return 0;
 *out=(GlassSample){.lux=c.values[11],.stamp=s.timestamp_ms,.model=s.model_id,.calibration=c.values[12],.u=(int32_t)(glass_div(4000000ULL*x,(uint64_t)den)),.v=(int32_t)(glass_div(9000000ULL*y,(uint64_t)den))};
 out->band395=s.values[15];out->band410=s.values[30];
 for(unsigned i=0;i<401;i++) {
  if(!(i&7))out->spd[i/8]=s.values[i];
  out->photopic+=(uint64_t)s.values[i]*glass_photopic[i]*((i==0 || i==400)?1:2);
  if(i>=20 && i<=120)out->blue+=s.values[i]*((i==20 || i==120)?1U:2U);
 }
 if(out->photopic<=0 || !r.integration_us || !r.gain_milli)return 0;
 /* Narrow NIR channel, not a total solar/thermal rejection estimate. */
 if(r.values[3]>=20)out->nir=glass_div(glass_div((uint64_t)r.values[3]*1000000000000ULL,r.integration_us),r.gain_milli);
 if(display_page!=UV_FILTER_PAGE)glass_read_uv(api,out);
 return 1;
}
static void glass_value(const RuntimeApi *api,unsigned row,int64_t value,int valid,int delta)
{
 char b[24],*p=b;
 if(!valid){*p++='-';*p++='-';}
 else if(delta) {
  unsigned n=(unsigned)((value+50)/100);
  *p++='0';*p++='.';for(unsigned d=1000;d;d/=10)*p++=(char)('0'+n/d%10);
 } else {
  if(value<0){*p++='-';value=-value;}
  if(value>9999)value=9999;
  unsigned n=(unsigned)value;p=number(p,n/10);*p++='.';*p++=(char)('0'+n%10);*p++='%';
 }
 *p=0;(void)ui_field_aligned(api,244,30+row*24,b,0xffff,16,64,2);
}
/* Q16 amplitude ratio: lux ratio / photopic shape ratio, bounded for plotting. */
static uint32_t glass_scale(const GlassSample *sample)
{
 uint64_t a=sample->photopic/65535+1,b=glass_reference.photopic/65535+1;
 uint64_t ratio=glass_div((uint64_t)sample->lux*65536,glass_reference.lux);
 if(ratio>6553600)ratio=6553600;
 ratio=glass_div(ratio*b,a);return ratio>6553600?6553600:(uint32_t)ratio;
}
/* Reuse the main spectrum page geometry workspace: mutually exclusive pages.
 * Four horizontal samples with analytical vertical coverage, Q8 coordinates. */
static unsigned glass_sqrt(unsigned n)
{
 unsigned r=0,bit=1U<<30;
 while(bit>n)bit>>=2;
 while(bit){if(n>=r+bit){n-=r+bit;r=(r>>1)+bit;}else r>>=1;bit>>=2;}
 return r;
}
static int glass_tangent(int a,int b)
{
 if(!a || !b || (a<0)!=(b<0))return 0;
 return (2*a*b)/(a+b);
}
static void glass_geometry(const GlassSample *s,unsigned offset,uint32_t scale,uint64_t peak)
{
 int nodes[51];
 for(unsigned i=0;i<51;i++)nodes[i]=(int)glass_div((uint64_t)s->spd[i]*scale*104*256,peak<<16);
 for(unsigned i=0;i<50;i++) {
  int a=nodes[i],b=nodes[i+1],prev=i?nodes[i-1]:a,next=i<49?nodes[i+2]:b;
  int m=glass_tangent(a-prev,b-a),n=glass_tangent(b-a,next-b);
  curve[i]=(CurveSegment){2*a-2*b+m+n,-3*a+3*b-2*m-n,m,a};
 }
 for(unsigned sample=0;sample<188*4;sample++) {
  unsigned q=sample*50*256/(188*4-1),i=q>>8,t=q&255;
  int v;
  if(i>=50)v=nodes[50];
  else {
   const CurveSegment *c=&curve[i];
   v=((((((c->a*(int)t)>>8)+c->b)*(int)t>>8)+c->c)*(int)t>>8)+c->d;
   int a=nodes[i],b=nodes[i+1],lo=a<b?a:b,hi=a>b?a:b;
   if(v<lo)v=lo;
   if(v>hi)v=hi;
  }
  stroke_center[offset+sample]=(uint16_t)(110*256-v);
 }
 for(unsigned sample=0;sample<188*4;sample++) {
  int before=stroke_center[offset+(sample?sample-1:sample)];
  int after=stroke_center[offset+(sample+1<188*4?sample+1:sample)];
  int slope=(after-before)*2;
  if(slope>32767)slope=32767;
  if(slope< -32767)slope= -32767;
  stroke_lo[offset+sample]=(uint16_t)(glass_sqrt(65536U+(unsigned)(slope*slope))*3/4);
 }
 /* Per-column bounds skip coverage math outside each 1.5px stroke. */
 for(unsigned x=0;x<188;x++) {
  unsigned low=65535,high=0;
  for(unsigned k=0;k<4;k++) {
   unsigned i=offset+x*4+k;
   unsigned a=stroke_center[i]>stroke_lo[i]?stroke_center[i]-stroke_lo[i]:0;
   unsigned b=stroke_center[i]+stroke_lo[i];
   if(a<low)low=a;
   if(b>high)high=b;
  }
  unsigned slot=x*4+(offset?2:0);
  stroke_hi[slot]=(uint16_t)(low>>8);stroke_hi[slot+1]=(uint16_t)(high>>8);
 }
}
static uint16_t glass_blend(uint16_t bg,uint16_t fg,unsigned a)
{
 unsigned r=(((bg>>11)&31)*(256-a)+((fg>>11)&31)*a)>>8;
 unsigned g=(((bg>>5)&63)*(256-a)+((fg>>5)&63)*a)>>8;
 unsigned b=((bg&31)*(256-a)+(fg&31)*a)>>8;
 return (uint16_t)((r<<11)|(g<<5)|b);
}
static unsigned glass_coverage(unsigned offset,unsigned x,unsigned y,int dashed)
{
 unsigned sum=0;
 for(unsigned k=0;k<4;k++) {
  unsigned index=offset+x*4+k;
  if(dashed && ((x*4+k)%40)>=24)continue;
  int center=stroke_center[index],half=stroke_lo[index];
  int low=center-half,high=center+half,top=(int)y*256,bottom=top+256;
  int a=low>top?low:top,b=high<bottom?high:bottom;
  if(b>a)sum+=(unsigned)(b-a);
 }
 return sum/4;
}
static void glass_status(const RuntimeApi *api)
{
 static unsigned last_flags;
 static const char *last_notice;
 unsigned flags=glass_count | (glass_state<<5) | (glass_frozen<<9) | (glass_live_valid<<10);
 if(glass_panel_stage>=0 && flags==last_flags && glass_notice==last_notice)return;
 last_flags=flags;last_notice=glass_notice;
 int second=glass_state==4;
 uint16_t tint=glass_frozen?RUNTIME_RGB565(255,190,72):0x77f5;
 char progress[16]="AVG ";
 char *end=number(progress+4,glass_count);
 *end++='/';
 *number(end,GLASS_FRAMES)=0;
 if(display_page==UV_FILTER_PAGE && glass_frozen)
  (void)ui_aa_field(api,79,7,"已锁定",0xffe0,12,140,1,0x6323);
 else
  (void)ui_field(api,79,7,glass_frozen?"AVG 已锁定":progress,second?tint:0xbdf7,12,140);
 const char *hint=glass_frozen?"单击继续  双击重置":
                  glass_notice?glass_notice:
                  second?"单击锁定  双击重置":"移开滤镜后单击采集参考值";
 if(!glass_notice && !glass_live_valid && !glass_frozen)hint="等待有效信号";
 (void)ui_center_field(api,160,display_page==UV_FILTER_PAGE?148:159,hint,glass_notice?0xffe0:second?tint:0xbdf7,12,260);
}
static int glass_interrupted(const RuntimeApi *api)
{return api->should_stop() || (!painting_page && api->key_pressed && api->key_pressed());}
static int uv_rejection(uint64_t current,uint64_t reference)
{
 if(!reference)return INT32_MIN;
 uint64_t ratio=glass_div(current*1000+reference/2,reference);
 return ratio>9999?INT32_MIN:1000-(int)ratio;
}

static const uint16_t uv_tints[]={UI_VIOLET,UI_CYAN,UI_MINT};
static void uv_value(const RuntimeApi *api,unsigned column,int value)
{
 int center=56+104*column;
 char label[16]="--";
 unsigned width=0;
 if(value!=INT32_MIN) {
  if(value>0)width=value>=1000?86:(value*86+500)/1000;
  char *p=label;
  if(value<0){*p++='-';value=-value;}
  p=number(p,value/10);
  *p++='.';*p++=(char)('0'+value%10);*p++='%';*p=0;
 }
 if(ui_center_field(api,center,57,label,0xffff,24,98)==DISPLAY_INVALID)
  ui_aa_field_height(api,center-49,57,label,0xffff,20,98,1,0,24);
 if(width)ui_rect(api,center-43,93,width,4,uv_tints[column]);
 if(width<86)ui_rect(api,center-43+width,93,86-width,4,UI_RULE);
}

static void glass_animate_values(const RuntimeApi *api,uint32_t now)
{
 if(glass_panel_stage<0)return;
 unsigned count=display_page==UV_FILTER_PAGE?3:glass_state==4?5:1;
 for(unsigned i=0;i<count;i++) {
  if(!reading_changed(i,now))continue;
  int v=readings[i].shown;
  if(display_page==UV_FILTER_PAGE)uv_value(api,i,v);
  else if(glass_state==4) {
   if(i==2 && !runtime_has_uv(api))continue;
   unsigned row=i>2 && !runtime_has_uv(api)?i-1:i;
   glass_value(api,row,v,v!=INT32_MIN,i==4);
  }
  else {
   char label[16]="--";
   if(v!=INT32_MIN)*number(label,v)=0;
   ui_center_field(api,256,51,label,0xffff,20,104);
  }
 }
}

static void uv_filter_render(const RuntimeApi *api)
{
 const GlassSample *sample=glass_frozen?&glass_locked:&glass_current;
 int values[3]={INT32_MIN,INT32_MIN,INT32_MIN};
 if(glass_state==4 && (glass_frozen || (glass_live_valid && !glass_notice))) {
  if(sample->uv_valid && sample->uv && glass_reference.uv_valid)
   values[0]=uv_rejection(sample->uv,glass_reference.uv);
  uint64_t scale=glass_scale(sample);
  if(glass_reference.band395>=656)
   values[1]=uv_rejection(sample->band395*scale,(uint64_t)glass_reference.band395*65536);
  if(glass_reference.band410>=656)
   values[2]=uv_rejection(sample->band410*scale,(uint64_t)glass_reference.band410*65536);
 }
 glass_status(api);
 if(glass_panel_stage<0) {
  reset_readings();
  ui_field(api,16,7,"阻隔率",0xffff,12,60);
  ui_rect(api,12,25,296,1,UI_RULE);
  ui_rect(api,12,137,296,1,UI_RULE);
  static const char *const labels[]={"UV 宽带","395 nm","410 nm"};
  static const char *const sources[]={"含365 nm","光谱估算","光谱估算"};
  for(unsigned i=0;i<3;i++) {
   int x=56+104*(int)i;
   ui_center_field(api,x,35,labels[i],uv_tints[i],12,98);
   ui_center_field(api,x,111,sources[i],UI_MUTED,12,98);
   if(i)ui_rect(api,x-52,34,1,92,UI_RULE);
  }
  glass_panel_stage=0;
 }
 uint32_t now=api->millis();
 for(unsigned i=0;i<3;i++)set_reading(i,values[i],now,glass_frozen);
 glass_animate_values(api,now);
 glass_redraw=0;
}

static void glass_render(const RuntimeApi *api)
{
 uint32_t started=api->millis?api->millis():0;
 glass_redraw=1;
 if(glass_interrupted(api))return;
 if(display_page==UV_FILTER_PAGE){uv_filter_render(api);return;}
 int second=glass_state==4;
 int live=glass_live_valid && !glass_notice;
 int valid=glass_frozen || live;
 const GlassSample *reading=glass_frozen?&glass_locked:&glass_current;
 int layout=glass_panel_stage!=second;
 if(layout) {
  reset_readings();
  ui_field(api,12,7,"玻璃滤镜",UI_CYAN,12,60);
  ui_rect(api,201,29,1,119,UI_RULE);
  ui_field(api,12,147,"380",UI_MUTED,10,0);
  ui_field(api,66,147,"500",UI_MUTED,10,0);
  ui_field(api,133,147,"650",UI_MUTED,10,0);
  ui_field(api,167,147,"780nm",UI_MUTED,10,0);
 }
 glass_status(api);
 if(layout)ui_field(api,12,23,second?"- - 参考光谱 / 滤镜光谱":"实时光谱",0xbdf7,12,184);
 const char *labels[]={"透光率","阻红外","阻紫外","阻蓝光","色偏"};
 uint32_t scale=second && valid?glass_scale(reading):65536;
 uint64_t delta=0;
 if(second){int64_t a=reading->u-glass_reference.u,b=reading->v-glass_reference.v;
  uint64_t square=(uint64_t)(a*a+b*b);if(square){delta=square;uint64_t next=(delta+1)/2;while(next<delta){delta=next;next=(delta+glass_div(square,delta))/2;}}}
 /* Clear the metric panel when moving between the two stages. */
 RuntimeDisplayDraw clear={.op=DISPLAY_FILL_RECT,.x=204,.y=24,.data.rect={104,130}};
 if(glass_panel_stage!=second){(void)api->display_draw(&clear,sizeof(clear));glass_panel_stage=second;}
 if(second)for(unsigned i=0,row=0;i<5;i++) {
  if(i==2 && !runtime_has_uv(api))continue;
  if(layout) {
   static const uint16_t tint[]={UI_MINT,UI_GOLD,UI_VIOLET,UI_CYAN,UI_MUTED};
   ui_field(api,205,34+row*24,labels[i],tint[i],12,0);
   if(row)ui_rect(api,207,26+row*24,100,1,UI_RULE);
  }
  int64_t value=0;int ok=valid;
  if(valid)switch(i) {
   case 0:value=glass_div(1000ULL*reading->lux,glass_reference.lux);break;
   case 1:ok=glass_reference.nir>0 && reading->nir>0;value=ok?1000-(int64_t)glass_div(1000*reading->nir,glass_reference.nir):0;break;
   case 2:ok=glass_reference.uv_valid && reading->uv_valid && glass_reference.uv>0 && reading->uv>0;value=ok?1000-(int64_t)glass_div(1000*reading->uv,glass_reference.uv):0;break;
   case 3:ok=glass_reference.blue>100;value=ok?1000-(int64_t)(glass_div(1000*reading->blue*scale,glass_reference.blue)>>16):0;break;
   default:value=delta;break;
  }
  if(i!=4 && (value>9999 || value< -9999))ok=0;
  set_reading(i,ok?(int)value:INT32_MIN,started,glass_frozen);
  row++;
 } else {
  if(layout) {
   ui_center_field(api,256,32,"参考照度 lx",UI_CYAN,12,104);
   ui_rect(api,214,82,84,1,UI_RULE);
   ui_center_field(api,256,97,"保持光源稳定",UI_MUTED,12,100);
   ui_center_field(api,256,121,"单击采集",UI_GOLD,12,100);
  }
  set_reading(0,valid?(int)(reading->lux/1000):INT32_MIN,started,0);
 }
 glass_animate_values(api,started);
 uint64_t peak=1;
 for(unsigned i=0;i<51;i++) {
  if(second && glass_reference.spd[i]>peak)peak=glass_reference.spd[i];
  uint64_t cur=valid?((uint64_t)reading->spd[i]*scale>>16):0;
  if(cur>peak)peak=cur;
 }
 for(unsigned x=0;x<188;x++)palette[x]=color(380+x*400/187);
 if(second)glass_geometry(&glass_reference,0,65536,peak);
 if(glass_interrupted(api))return;
 if(valid)glass_geometry(reading,188*4,scale,peak);
 glass_geometry_ms=api->millis?api->millis()-started:0;
 if(glass_interrupted(api))return;
 RuntimeDisplayRegion region={.x=12,.y=35,.width=188,.height=112};
 if(api->display_stream_begin(&region,sizeof(region)))return;
 glass_transfer_ms=0;
 unsigned y=0;
 while(y<112) {
  if(glass_interrupted(api))break;
  RuntimeDisplayBuffer buffer;
  uint32_t transfer_start=api->millis?api->millis():0;
  if(api->display_stream_acquire(&buffer,sizeof(buffer)))break;
  glass_transfer_ms+=api->millis?api->millis()-transfer_start:0;
  unsigned rows=buffer.rows;if(rows>112-y)rows=112-y;
  if(!rows || buffer.stride<188 || buffer.count<rows*buffer.stride)break;
  for(unsigned row=0;row<rows;row++)for(unsigned x=0;x<188;x++) {
   unsigned yy=y+row;uint16_t bg=(yy==110 || yy==82 || yy==54 || yy==26)?0x18e3:0;
   unsigned slot=x*4;
   if(second && yy>=stroke_hi[slot] && yy<=stroke_hi[slot+1])bg=glass_blend(bg,0x9cf3,glass_coverage(0,x,yy,1));
   if(valid && yy>=stroke_hi[slot+2] && yy<=stroke_hi[slot+3])bg=glass_blend(bg,palette[x],glass_coverage(188*4,x,yy,0));
   buffer.pixels[row*buffer.stride+x]=bg;
  }
  transfer_start=api->millis?api->millis():0;
  if(api->display_stream_submit(buffer.token,rows))break;
  glass_transfer_ms+=api->millis?api->millis()-transfer_start:0;
  y+=rows;
 }
 uint32_t transfer_start=api->millis?api->millis():0;
 int ended=api->display_stream_end();
 glass_transfer_ms+=api->millis?api->millis()-transfer_start:0;
 if(y<112 || ended)return;
 glass_redraw=0;
 glass_frame_ms=api->millis?api->millis()-started:0;
 perf_frame(api,started,glass_geometry_ms,glass_frame_ms-glass_geometry_ms-glass_transfer_ms,glass_transfer_ms);
}
static void glass_clear(const RuntimeApi *api)
{
 glass_window_reset();
 glass_state=0;glass_frozen=0;glass_requested=0;glass_notice=0;glass_live_valid=0;
 glass_reference=(GlassSample){0};glass_current=(GlassSample){0};
 glass_poll_at=api->millis()-100U;glass_panel_stage=-1;glass_redraw=1;
}
static void glass_reset(const RuntimeApi *api)
{
 glass_clear(api);
 glass_render(api);
}
static void glass_click(const RuntimeApi *api)
{
 uint32_t now=api->millis();
 if(glass_frozen) {
  glass_frozen=0;
 } else if(!glass_live_valid || now-glass_current.stamp>2000U) {
  glass_notice="等待有效信号";
 } else if(display_page==UV_FILTER_PAGE && glass_state==0 &&
           (!glass_current.uv_valid || !glass_current.uv || now-glass_current.uv_stamp>=2000U)) {
  glass_notice="等待有效信号";
 } else if(glass_state==4) {
  glass_locked=glass_current;
  glass_frozen=1;
 } else {
  /* Capture the displayed average immediately. Only new frames enter the test. */
  glass_reference=glass_current;
  glass_state=4;
  glass_requested=now;
  glass_window_reset();
  glass_live_valid=0;
  glass_notice=0;
 }
 glass_render(api);
}
static void glass_poll(const RuntimeApi *api)
{
 uint32_t now=api->millis();
 if((uint32_t)(now-glass_poll_at)<40)return;
 glass_poll_at=now;
 if(glass_frozen) {
  if(glass_redraw)glass_render(api);
  return;
 }
 int uv_changed=display_page==UV_FILTER_PAGE && uv_poll(api,now);
 GlassSample next;
 if(glass_read(api,&next)) {
  if(glass_state==4 && (next.model!=glass_reference.model || next.calibration!=glass_reference.calibration)) {
   glass_window_reset();
   glass_notice="模型已变  双击重置";glass_live_valid=0;glass_render(api);return;
  }
  if(glass_average(&next,&glass_current)) {
   if(display_page==UV_FILTER_PAGE)uv_apply(&glass_current);
   glass_notice=0;
   glass_live_valid=1;
   glass_render(api);return;
  }
 }
 if(glass_live_valid && now-glass_current.stamp>2000U) {
  glass_window_reset();
  glass_live_valid=0;glass_notice="等待有效信号";glass_render(api);
 } else if(uv_changed && glass_live_valid) {
  uv_apply(&glass_current);
  glass_render(api);
 } else if(glass_redraw)glass_render(api);
}
