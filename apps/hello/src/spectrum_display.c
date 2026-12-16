#include "shse_uv_calibration.h"
#include "spectrum_display.h"
#include <stddef.h>
#include "display_layout.h"
#include "status_battery.h"
#include "ui_font_assets.h"
#include "uv_gauge_assets.h"
#include "app_preferences.h"
#include "ui_language.h"
/* Live spectra come from Runtime's401-point CNN cache, never a second model. */
/* The raster/geometry loops are CPU-bound. Keep the project's size-oriented
 * default elsewhere, but let GCC optimize this bounded renderer for speed. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize ("O2", "no-tree-loop-distribute-patterns")
#endif
/* Runtime leases own image/DMA tiles; App owns geometry and palette caches. */
#define W 320
#define TOP 48
#define H 88
#define AA 4
static void plant_init(const RuntimeApi *);
static void plant_draw(const RuntimeApi *);
static int ready;
static int display_page;
static int held,replaying;
static int painting_page;
static RuntimeSensorReading held_frames[6];
static int32_t held_errors[6];
#define HOLD_BLINK_HALF_PERIOD_MS 400U
typedef struct {
 int64_t sum,min,max;
 unsigned count;
} HoldStat;
static int64_t hold_value(const HoldStat *stat);
static HoldStat hold_channels[18],hold_lux,hold_cct,hold_ra,hold_uv;
typedef struct {uint32_t sum;uint16_t min,max;} CnnHold;
static CnnHold hold_spd[51];
static unsigned hold_spd_count;
static RuntimeSpectrum cnn_frame;
/* Q8 heights are only for animation. Keep sensor samples untouched. */
static uint16_t plot_from[51],plot_to[51],plot_shown[51];
static int plot_active,plot_moving;
static uint32_t plot_since,plot_last;
static void animate_plot(const RuntimeApi *,uint32_t);
static uint32_t hold_ra_flags;
static uint32_t hold_stamps[7],hold_seen;
static uint32_t hold_started_at,hold_locked_at;
static enum {HOLD_MAX,HOLD_MIN,HOLD_AVG} hold_mode;
static int hold_collecting,hold_window_ready,hold_marker_visible;

void spectrum_hold_cancel(void)
{
 if(hold_collecting)held=0;
 hold_collecting=hold_window_ready=0;
 hold_marker_visible=1;
 hold_seen=0;
 for(unsigned i=0;i<18;i++)hold_channels[i]=(HoldStat){0};
 hold_lux=hold_cct=hold_ra=hold_uv=(HoldStat){0};
 for(unsigned i=0;i<51;i++)hold_spd[i]=(CnnHold){0};
 hold_spd_count=0;
 hold_ra_flags=0;
 hold_mode=HOLD_MAX;
}

void spectrum_hold_abort_pending(void)
{
 if(!held)spectrum_hold_cancel();
}

void spectrum_hold_begin(uint32_t now)
{
 if(display_page || hold_collecting)return;
 hold_started_at=now;
 hold_collecting=1;
}
/* Keep the last display inputs, including explicit errors. Telemetry continues
 * independently while HOLD prevents replacement of these App-owned inputs. */
static int display_input(uint32_t kind,const RuntimeSensorReading *f,int32_t error)
{
 if(kind<1 || kind>6)return 1;
 if(held && !replaying && (!hold_collecting || hold_window_ready))return 0;
 if(!replaying) {
  held_errors[kind-1]=error;
  held_frames[kind-1]=f?*f:(RuntimeSensorReading){0};
 }
 return 1;
}
/* HOLD statistics retain51 native8nm decoder knots; live rendering uses all401
 * points. Compact sum/min/max keeps App RAM within the existing32KiB ABI. */
static unsigned cnn_hold_value(unsigned i)
{
 const CnnHold *h=&hold_spd[i];
 return hold_mode==HOLD_MAX?h->max:hold_mode==HOLD_MIN?h->min:hold_spd_count?h->sum/hold_spd_count:0;
}
/* Only the 51 native decoder knots are plotted. Store timestamps so
 * changes to integration time do not change the averaging interval. */
enum { LIVE_FRAMES=32 };
static uint16_t live_history[LIVE_FRAMES][51];
static uint32_t live_time[LIVE_FRAMES];
static unsigned live_count,live_slot;
static void average_spectrum(const RuntimeSpectrum *next)
{
 uint32_t stamp=next->timestamp_ms;
 if(live_count && (next->model_id!=cnn_frame.model_id ||
    next->calibration_id!=cnn_frame.calibration_id))live_count=0;
 if(live_count && stamp==cnn_frame.timestamp_ms)return;
 while(live_count && stamp-live_time[(live_slot+LIVE_FRAMES-live_count)%LIVE_FRAMES]>=1000U)
  live_count--;
 if(live_count<LIVE_FRAMES)live_count++;
 live_time[live_slot]=stamp;
 cnn_frame=*next;
 for(unsigned i=0;i<51;i++) {
  live_history[live_slot][i]=next->values[i*8];
  unsigned sum=0;
  for(unsigned j=0;j<live_count;j++)sum+=live_history[(live_slot+LIVE_FRAMES-j)%LIVE_FRAMES][i];
  cnn_frame.values[i*8]=(sum+live_count/2)/live_count;
 }
 live_slot=(live_slot+1)%LIVE_FRAMES;
}

static int cnn_load(const RuntimeApi *api,const RuntimeSensorReading *frame)
{
 if(held && replaying && hold_collecting && hold_window_ready) {
  if(!hold_spd_count)return 0;
  for(unsigned i=0;i<401;i++) {unsigned lo=i/8,hi=lo<50?lo+1:50,f=i&7;
   cnn_frame.values[i]=(uint16_t)((cnn_hold_value(lo)*(8-f)+cnn_hold_value(hi)*f+4)/8);}
  cnn_frame.valid=1;return 1;
 }
 if(held && replaying && !hold_collecting)return cnn_frame.valid!=0;
 if(api->version<0x1001f || api->size<offsetof(RuntimeApi,spectrum_cached)+sizeof(api->spectrum_cached) || !api->spectrum_cached)return 0;
 RuntimeSpectrum next;
 int e=api->spectrum_cached(&next,sizeof(next));
 if(e==RUNTIME_SENSOR_BUSY)return -1;
 if(e || !next.valid)return 0;
 if(frame && next.timestamp_ms!=frame->timestamp_ms)return -1;
 average_spectrum(&next);return 1;
}
static void draw_hold_marker(const RuntimeApi *);
static void draw_xy(const RuntimeApi *,const RuntimeSensorReading *,int32_t);
static uint16_t palette[W];
enum { LCD_HEIGHT=172, RULER_Y=93, RULER_HEIGHT=28,
       SPECTRUM_NUMBER_FRAME_MS=120 };
/* Four horizontal samples, analytically integrated over each pixel's height.
 * Bounded App-owned storage; no large supersampled framebuffer. */
/* Overlay the meter strip with curve storage. Glass needs 2 x 188 x 4 samples. */
_Static_assert(W*5>=188*8 && W*5>=W*AA,"Curve workspace too small");
static union {
 struct { uint16_t lo[W*5],hi[W*5],center[W*5]; } spectrum;
 uint16_t ruler[RULER_HEIGHT][W];
} plot_buffer;
#define stroke_lo plot_buffer.spectrum.lo
#define stroke_hi plot_buffer.spectrum.hi
#define stroke_center plot_buffer.spectrum.center

typedef struct {int a,b,c,d;} CurveSegment;
static CurveSegment curve[50]; /* 50 segments between SDK decoder knots. */
static int16_t stroke_top[W],stroke_bottom[W];
static int ui_aa_field_height(const RuntimeApi *,int,int,const char *,uint16_t,unsigned,unsigned,int,uint16_t,unsigned);
static int text(const RuntimeApi *api,int x,int y,const char *s,uint16_t color)
{
 unsigned n=0;while(s[n])n++;
 unsigned width=n && n<2?12:n*6;
 if(x<0 || x>=320)return DISPLAY_INVALID;
 if(width>(unsigned)(320-x))width=320-x;
 if(width>296)width=296;
 /* Keep padded fixed-width fields opaque as values shrink. Fit native sizes
  * into existing label slots rather than scaling proportional glyphs. */
 for(unsigned size=10;size>=8;size--) {
  int e=ui_aa_field_height(api,x,y,s,color,size,width,0,0,12);
  if(e!=DISPLAY_INVALID)return e;
 }
 return DISPLAY_INVALID;
}
/* Native-size 4-bit coverage, decoded directly into opaque tiles sized to the field. */
static int ui_aa_field_height(const RuntimeApi *api,int x,int y,const char *s,uint16_t color,unsigned size,unsigned field_width,int centered,uint16_t background,unsigned height)
{
 if(!height)height=size;
 if(height<size)return DISPLAY_INVALID;
 const UiAaGlyph *table;unsigned count;
 #define UI_FONT_CASE(n, name) case n: table=name;count=sizeof(name)/sizeof(*table);break
 switch(size) {
  UI_FONT_CASE(8,ui_font_8_aa); UI_FONT_CASE(9,ui_font_9_aa);
  UI_FONT_CASE(10,ui_font_10_aa); UI_FONT_CASE(11,ui_font_11_aa);
  UI_FONT_CASE(12,ui_font_12_aa); UI_FONT_CASE(16,ui_font_16);
  UI_FONT_CASE(20,ui_font_20); UI_FONT_CASE(24,ui_font_24);
  UI_FONT_CASE(32,ui_font_32);
  default:return DISPLAY_INVALID;
 }
 #undef UI_FONT_CASE
 const UiAaGlyph *glyphs[48];
 const UiGlyph *chinese[48]={0};
 unsigned cursor[48],remaining[48]={0},alpha[48],length=0,natural=0;
 while(*s) {
  if(length==48)return DISPLAY_INVALID;
  uint32_t code=(uint8_t)*s++;
  if(code>=0xe0 && code<=0xef && s[0] && s[1] &&
     ((uint8_t)s[0]&0xc0)==0x80 && ((uint8_t)s[1]&0xc0)==0x80) {
   code=((code&15)<<12)|(((uint8_t)s[0]&63)<<6)|((uint8_t)s[1]&63);s+=2;
  } else if(code>=128)code='?';
  if(size==12 && code>=128) {
   unsigned lo=0,hi=sizeof(ui_font_12)/sizeof(*ui_font_12);
   while(lo<hi){unsigned mid=(lo+hi)/2;if(ui_font_12[mid].code<code)lo=mid+1;else hi=mid;}
   /* Preserve the previous blank cell for unsupported Chinese punctuation. */
   static const UiGlyph missing_chinese={.width=12};
   chinese[length]=lo<sizeof(ui_font_12)/sizeof(*ui_font_12) && ui_font_12[lo].code==code?ui_font_12+lo:&missing_chinese;glyphs[length]=0;
   natural+=chinese[length]->width;length++;continue;
  }
  unsigned lo=0,hi=count;
  while(lo<hi) {unsigned mid=(lo+hi)/2;if(table[mid].code<code)lo=mid+1;else hi=mid;}
  if(lo==count || table[lo].code!=code)return DISPLAY_INVALID;
  glyphs[length]=table+lo;cursor[length]=table[lo].offset;
  natural+=table[lo].width;length++;
 }
 unsigned width=field_width?field_width:natural;
 if(width>296 || natural>width)return DISPLAY_INVALID;
 if(!width)return 0;
 uint16_t shades[16];
 for(unsigned a=0;a<16;a++) {
  unsigned r=(((color>>11)&31)*a+((background>>11)&31)*(15-a)+7)/15;
  unsigned g=(((color>>5)&63)*a+((background>>5)&63)*(15-a)+7)/15;
  unsigned b=((color&31)*a+(background&31)*(15-a)+7)/15;
  shades[a]=(uint16_t)((r<<11)|(g<<5)|b);
 }
 /* Keep each large opaque field in one display region. Clipped fields
  * and App-owned canvases still use synchronous bitmaps. */
 uint16_t tile[592];
 unsigned capacity=sizeof(tile)/sizeof(*tile)/width;
 int stream=height>capacity && x>=0 && y>=0 && x+(int)width<=W &&
            y+(int)height<=LCD_HEIGHT && api->display_stream_begin;
 if(stream) {
  RuntimeDisplayRegion region={.x=x,.y=y,.width=width,.height=height};
  int result=api->display_stream_begin(&region,sizeof(region));
  if(result)return result;
 }
 int result=0;
 for(unsigned row=0;row<height;) {
  if(api->should_stop()){result=DISPLAY_STOPPED;break;}
  unsigned rows=height-row,stride=width;
  uint16_t *pixels=tile;
  RuntimeDisplayBuffer buffer;
  if(stream) {
   result=api->display_stream_acquire(&buffer,sizeof(buffer));
   if(result)break;
   if(rows>buffer.rows)rows=buffer.rows;
   stride=buffer.stride;
   if(!rows || stride<width || buffer.count<rows*stride){result=DISPLAY_INVALID;break;}
   pixels=buffer.pixels;
  } else if(rows>capacity)rows=capacity;
  for(unsigned dy=0;dy<rows;dy++)
   for(unsigned dx=0;dx<width;dx++)pixels[dy*stride+dx]=background;
  unsigned offset=centered==2?width-natural:centered?(width-natural)/2:0;
  for(unsigned k=0;k<length;k++) {
   if(chinese[k]) {
    const UiGlyph *g=chinese[k];
    for(unsigned dy=0;dy<rows;dy++)for(unsigned col=0;col<g->width;col++) {
     unsigned bit=(row+dy)*g->width+col;
     if(row+dy<12 && (g->bits[bit/8]&(0x80U>>(bit%8))))pixels[dy*stride+offset+col]=color;
    }
    offset+=g->width;continue;
   }
   const UiAaGlyph *g=glyphs[k];
   for(unsigned dy=0;dy<rows;dy++) {
    if(row+dy<g->top || row+dy>=g->top+g->h)continue;
    for(unsigned col=0;col<g->w;col++) {
     if(!remaining[k]) {
      unsigned run=ui_aa_coverage[cursor[k]++];
      remaining[k]=(run>>4)+1;alpha[k]=run&15;
     }
     pixels[dy*stride+offset+g->left+col]=shades[alpha[k]];
     remaining[k]--;
    }
   }
   offset+=g->width;
  }

  if(stream)result=api->display_stream_submit(buffer.token,rows);
  else {
   RuntimeDisplayDraw d={.op=DISPLAY_BITMAP,.x=x,.y=y+(int)row,
    .data.bitmap={.pixels=pixels,.count=width*rows,.width=width,.height=rows,.stride=width}};
   result=api->display_draw(&d,sizeof(d));
  }
  if(result)break;
  row+=rows;
 }
 if(stream) {
  int drained=api->display_stream_end();
  if(!result)result=drained;
 }
 return result;
}
static int ui_aa_field(const RuntimeApi *api,int x,int y,const char *s,uint16_t color,unsigned size,unsigned field_width,int centered,uint16_t background)
{return ui_aa_field_height(api,x,y,s,color,size,field_width,centered,background,0);}
/* Compose opaque field tiles before transfer: foreground and background arrive
 * together, including erased trailing glyphs, with no preceding black clear. */
static int ui_field_aligned(const RuntimeApi *api,int x,int y,const char *s,uint16_t color,unsigned size,unsigned field_width,int centered)
{
 s=ui_translate(s);
 if(size<12)for(const unsigned char *p=(const unsigned char *)s;*p;p++)if(*p>=128){size=12;break;}
 return ui_aa_field(api,x,y,s,color,size,field_width,centered,0);
}

static int ui_field(const RuntimeApi *api,int x,int y,const char *s,uint16_t color,unsigned size,unsigned field_width)
{return ui_field_aligned(api,x,y,s,color,size,field_width,0);}
static int ui_center_field(const RuntimeApi *api,int center,int y,const char *s,uint16_t color,unsigned size,unsigned field_width)
{return ui_field_aligned(api,center-(int)field_width/2,y,s,color,size,field_width,1);}
static int ui_text(const RuntimeApi *api,int x,int y,const char *s,uint16_t color,unsigned size)
{return ui_field(api,x,y,s,color,size,0);}
static int uv_previous_state=-1;
static char uv_previous_index[16];
static char *number(char *p,uint32_t n)
{
 char b[10];unsigned c=0;do {b[c++]=(char)('0'+n%10);n/=10;}while(n);
 while(c) {*p++=b[--c];}
 return p;
}
/* The 380..780 nm plot spans 320 pixels. Label every other 20 nm tick. */
enum { TICK_WIDTH=W/20 };
static void draw_wavelength_axis(const RuntimeApi *api)
{
 for(unsigned tick=0;tick<=20;tick++) {
  int x=(int)((tick*(W-1)+10)/20);
  RuntimeDisplayDraw mark={.op=DISPLAY_FILL_RECT,.x=x,.y=TOP+H,
                           .color=0x9cf3,.data.rect={1,tick%2?6:3}};
  if(api->display_draw(&mark,sizeof(mark)))return;
  if(tick%2 || tick==0 || tick==20) {
   char label[4];
   *number(label,380+20*tick)=0;
   int center=tick==0?24:tick==20?296:x;
   if(ui_center_field(api,center,TOP+H+(tick%2?8:20),label,0xffff,11,28))return;
  }
 }
}
static void ui_rect(const RuntimeApi *api,int x,int y,int width,int height,uint16_t color)
{
 RuntimeDisplayDraw rect={.op=DISPLAY_FILL_RECT,.x=x,.y=y,.color=color,.data.rect={width,height}};
 api->display_draw(&rect,sizeof(rect));
}

enum { UI_CYAN=0x67bf, UI_GOLD=0xfe49, UI_MINT=0x77f5, UI_MUTED=0x9d58, UI_RULE=0x2166, UI_VIOLET=0xc4ff };
static const uint16_t metric_colors[]={UI_MINT,UI_GOLD,UI_CYAN,UI_VIOLET};
static int smooth_fraction(uint32_t elapsed,unsigned duration)
{
 if(elapsed>=duration)return 256;
 int t=(int)(elapsed*256/duration);
 return t*t*(768-2*t)/65536;
}
/* Shared display-only interpolation. Measurement and HOLD use original samples. */
typedef struct {int from,to,shown;uint32_t since;} UiReading;
static UiReading readings[5];
static uint32_t last_motion;
static void reset_readings(void)
{
 for(unsigned i=0;i<5;i++)readings[i]=(UiReading){INT32_MIN,INT32_MIN,INT32_MAX,0};
}
static void set_reading(unsigned i,int value,uint32_t now,int immediate)
{
 UiReading *r=&readings[i];
 if(r->to==value && !immediate)return;
 r->from=immediate || r->shown==INT32_MAX || r->shown==INT32_MIN || value==INT32_MIN?value:r->shown;
 r->to=value;
 r->since=now;
}
static int reading_changed(unsigned i,uint32_t now)
{
 UiReading *r=&readings[i];
 if(r->shown==r->to)return 0;
 if(!display_page) {
  if(r->from==r->to)r->shown=r->to;
  else {
   /* Smooth the displayed value once per frame, independent of sensor cadence. */
   int delta=r->to-r->shown;
   int step=delta/3;
   r->shown+=step?step:(delta>0?1:-1);
  }
  return 1;
 }
 unsigned duration=160U;
 uint32_t elapsed=now-r->since;
 int f=elapsed>=duration?256:(int)(elapsed*192U/duration)+smooth_fraction(elapsed,duration)/4;
 int delta=r->to-r->from;
 int value=r->from+(delta/256)*f+((delta%256)*f)/256;
 if(value==r->shown)return 0;
 r->shown=value;
 return 1;
}
#include "charging_display.h"
#include "glass_display.h"
/* Page 7: same-capture Runtime light-quality cache. No spectral math or I2C
 * in the freestanding App. Swatches identify samples, not measured scores. */
#define QUALITY_R9_BG 0x6008
static int draw_battery(const RuntimeApi *,uint32_t);
/* Opaque eight-row tiles, 4x4 corner coverage: frames and pill swatches use
 * the same geometry, including the R9 row's coloured background. */
static int quality_box(const RuntimeApi *api,int x,int y,unsigned w,unsigned h,uint16_t color,int fill,uint16_t background)
{
 if(w>182 || !w || !h)return DISPLAY_INVALID;
 unsigned radius=h<=8?h/2:6;
 if(radius>w/2)radius=w/2;
 for(unsigned row=0;row<h;row+=8) {
  if(api->should_stop())return DISPLAY_STOPPED;
  unsigned rows=h-row<8?h-row:8;
  uint16_t pixels[182*8];
  for(unsigned dy=0;dy<rows;dy++)for(unsigned col=0;col<w;col++) {
   unsigned count=0;
   /* Straight edges and interiors have exact coverage. Only the rounded
    * corners need the 4x4 samples, including the inner outline corners. */
   if((col>=radius && col<w-radius) ||
      (row+dy>=radius && row+dy<h-radius))
    count=fill || !col || col+1==w || !(row+dy) || row+dy+1==h?16:0;
   else for(unsigned sy=0;sy<4;sy++)for(unsigned sx=0;sx<4;sx++) {
    int xx=col*8+sx*2+1,yy=(row+dy)*8+sy*2+1;
    int outer=rounded(xx,yy,0,0,w*8,h*8,radius*8);
    int inner=!fill && rounded(xx,yy,8,8,w*8-8,h*8-8,radius?radius*8-8:0);
    count+=outer && !inner;
   }
   unsigned r=(((color>>11)&31)*count+((background>>11)&31)*(16-count)+8)/16;
   unsigned g=(((color>>5)&63)*count+((background>>5)&63)*(16-count)+8)/16;
   unsigned b=((color&31)*count+(background&31)*(16-count)+8)/16;
   pixels[dy*w+col]=(uint16_t)((r<<11)|(g<<5)|b);
  }
  RuntimeDisplayDraw d={.op=DISPLAY_BITMAP,.x=x,.y=y+(int)row,
   .data.bitmap={.pixels=pixels,.count=w*rows,.width=w,.height=rows,.stride=w}};
  int e=api->display_draw(&d,sizeof(d));if(e)return e;
 }
 return 0;
}
static int quality_text(const RuntimeApi *api,int x,int y,const char *s,uint16_t color)
{
 unsigned n=0;while(s[n])n++;
 uint16_t background=y==46 && x>=98 && x<182?QUALITY_R9_BG:0;
 for(unsigned size=12;size>=8;size--) {
  int e=ui_aa_field_height(api,x,y,s,color,size,n*6,0,background,12);
  if(e!=DISPLAY_INVALID)return e;
 }
 return DISPLAY_INVALID;
}
/* One opaque, right-aligned field avoids a clear/paint flash and removes
 * old digits when a value becomes shorter. The numeric formats fit 76px beside the larger metric labels. */
static void quality_large_value(const RuntimeApi *api,int y,const char *s,uint16_t color)
{
 unsigned natural=0;
 for(const char *p=s;*p;p++)for(unsigned j=0;j<sizeof(ui_font_20)/sizeof(*ui_font_20);j++)
  if(ui_font_20[j].code==(uint8_t)*p) {natural+=ui_font_20[j].width;break;}
 /* Signed four-decimal Duv needs up to 82px with this proportional font. */
 unsigned width=y==98?82:76;
 (void)ui_field_aligned(api,308-width,y,natural<=width?s:"--",color,20,width,2);
}
static RuntimeLightQuality quality_frame;
static int quality_known,quality_painted;
static int32_t quality_error;
static int quality_api(const RuntimeApi *api)
{
 return api->version>=0x1001d &&
  api->size>=offsetof(RuntimeApi,light_quality_cached)+sizeof(api->light_quality_cached) && api->light_quality_cached;
}
static void quality_value(const RuntimeApi *api,int x,int y,const char *s,unsigned width,uint16_t color)
{
 char value[40];unsigned n=0;
 if(width>=sizeof(value))return;
 while(s[n] && n<width) {value[n]=s[n];n++;}
 while(n<width)value[n++]=' ';
 value[n]=0;(void)quality_text(api,x,y,value,color);
}
static char *quality_fixed(char *p,uint32_t v,unsigned decimals)
{
 uint32_t divisor=1;for(unsigned i=0;i<decimals;i++)divisor*=10;
 p=number(p,v/divisor);
 if(decimals) {
  *p++='.';
  while(divisor>1) {divisor/=10;*p++=(char)('0'+v/divisor%10);}
 }
 *p=0;return p;
}
static void quality_score(const RuntimeApi *api,int x,int y,int32_t v,unsigned width,int decimal,int estimate)
{
 char value[20],*p=value;
 if(v==INT32_MIN) {*p++='-';*p++='-';*p=0;}
 else {
  if(estimate)*p++='~';
  if(!decimal && v < -99500) {*p++='<';*p++='-';*p++='9';*p++='9';*p=0;}
  else {
   uint32_t magnitude=(uint32_t)v;if(v<0) {*p++='-';magnitude=0U-magnitude;}
   if(decimal)quality_fixed(p,(uint32_t)(magnitude+50)/100,1);
   else {*number(p,(uint32_t)(magnitude+500)/1000)=0;}
  }
 }
 quality_value(api,x,y,value,width,v==INT32_MIN?0x9cf3:0xffff);
}
static void quality_render(const RuntimeApi *api,const RuntimeLightQuality *q)
{
 unsigned valid=q?q->valid:0;
 for(unsigned j=0;j<14;j++)quality_score(api,70+(j/7)*86,30+(j%7)*16,
  valid&RUNTIME_QUALITY_CRI?q->ri[j]:INT32_MIN,4,0,0);
 quality_score(api,136,148,valid&RUNTIME_QUALITY_CRI?q->r_mean:INT32_MIN,7,1,0);
 for(unsigned j=0;j<4;j++) {
  char value[20],*p=value;
  unsigned bit= j==0?RUNTIME_QUALITY_EML:j==1?RUNTIME_QUALITY_CS:j==2?RUNTIME_QUALITY_DUV:RUNTIME_QUALITY_PPFD;
  if(!(valid&bit)) {*p++='-';*p++='-';*p=0;}
  else if(j==0) {
   if(q->eml_millilux>=1000000000U) {p=number(p,q->eml_millilux/1000000);*p++='k';*p=0;}
   else {*number(p,(q->eml_millilux/1000+(q->eml_millilux%1000>=500)))=0;}
  }
  else if(j==1)quality_fixed(p,(q->cs_million+5000)/10000,2);
  else if(j==2) {
   int32_t signed_duv=q->duv_micro;uint32_t v=(uint32_t)signed_duv;
   *p++=signed_duv<0?'-':'+';if(signed_duv<0)v=0U-v;
   quality_fixed(p,(v+50)/100,4);
  } else {
   uint32_t v=q->ppfd_milli;
   if(v>=10000000U) {p=quality_fixed(p,v/100000,1);*p++='k';*p=0;}
   else quality_fixed(p,(v+50)/100,1);
  }
  quality_large_value(api,26+j*36,value,valid&bit?0xffff:0x9cf3);
 }

}
static void quality_refresh(const RuntimeApi *api,int force)
{
 if(!quality_api(api))return;
 if(!held || !quality_known) {
  RuntimeLightQuality q;
  int32_t e=api->light_quality_cached(&q,sizeof(q));
  if(e==RUNTIME_SENSOR_STOPPED || e==RUNTIME_SENSOR_BUSY)return;
  if(!force && quality_painted && quality_known && e==quality_error &&
     (e || (q.timestamp_ms==quality_frame.timestamp_ms && q.valid==quality_frame.valid)))return;
  quality_known=1;quality_error=e;
  if(!e)quality_frame=q;
 } else if(!force && quality_painted)return;
 quality_render(api,quality_known && !quality_error?&quality_frame:0);
 quality_painted=1;
}
static void draw_quality(const RuntimeApi *api,const RuntimeSensorReading *f,int32_t error)
{
 if(quality_api(api)) {quality_refresh(api,0);return;}
 /* Older APIs have no Ri/quality cache; keep placeholders, never show Ra. */
 (void)f;(void)error;
}
static int quality_layout(const RuntimeApi *api)
{
 static const uint16_t swatches[]={0xef19,0xeed4,0xbec4,0x06d4,0x6eff,0x34bf,0xd59f,
                                  0xbb5f,0xfaab,0xff20,0x06b5,0x031f,0xfefb,0x73e8};
 if(quality_box(api,5,24,182,142,0x324a,0,0))return DISPLAY_ERROR;
 for(unsigned i=0;i<14;i++) {
  int x=12+(i/7)*86,y=30+(i%7)*16;
  char name[4],*p=name;*p++='R';p=number(p,i+1);*p=0;
  if(i==8 && quality_box(api,94,44,89,16,QUALITY_R9_BG,1,0))return DISPLAY_ERROR;
  /* All Ri labels share one native size and slot, independent of digit widths. */
  if(ui_aa_field_height(api,x,y,name,0xffff,10,20,0,i==8?QUALITY_R9_BG:0,12) || quality_box(api,x+23,y+3,29,7,swatches[i],1,i==8?QUALITY_R9_BG:0))return DISPLAY_ERROR;
 }
 if(text(api,112,148,"AVG",0x9cf3))return DISPLAY_ERROR;
 static const char *const names[]={"EML","CS","Duv","PAR"};
 static const char *const units[]={"lx","","","umol/m2/s"};
 static const uint16_t accents[]={0x07ff,0x47ed,0x07ff,0x87e0};
 for(unsigned i=0;i<4;i++) {
  int y=24+i*36;
  if(quality_box(api,193,y,121,34,0x324a,0,0) ||
     ui_text(api,i==2?196:200,y+2,names[i],accents[i],16) ||
     text(api,i==3?260:296,y+20,units[i],0x9cf3))return DISPLAY_ERROR;
 }
 return 0;
}
/* Wall-clock milliseconds, including preemption/DMA sleep; not CPU time.
 * Aggregate over five seconds to avoid a log event for every frame/tile. */
typedef struct {
 uint32_t epoch,frames,geometry,raster,transfer,max_frame,first,last;
} RenderPerf;
static RenderPerf perf;
static uint32_t perf_now(const RuntimeApi *api)
{return api->millis?api->millis():0;}
static char *perf_field(char *p,const char *name,uint32_t value)
{
 *p++=',';*p++='"';while(*name)*p++=*name++;*p++='"';*p++=':';
 return number(p,value);
}
static void perf_frame(const RuntimeApi *api,uint32_t start,uint32_t geometry,
                       uint32_t raster,uint32_t transfer)
{
 if(!api->millis || !api->log)return;
 uint32_t now=perf_now(api);
 if(!perf.frames)perf.first=start;
 if(!perf.epoch)perf.epoch=start;
 perf.frames++;perf.geometry+=geometry;perf.raster+=raster;perf.transfer+=transfer;
 uint32_t elapsed=now-start;if(elapsed>perf.max_frame)perf.max_frame=elapsed;
 perf.last=start;
 if((uint32_t)(now-perf.epoch)<5000)return;
 char bytes[320],*p=bytes;
 const char *prefix="{\"type\":\"tinyspec.render_perf\",\"version\":2";
 while(*prefix)*p++=*prefix++;
 p=perf_field(p,"window_ms",now-perf.epoch);
 p=perf_field(p,"frames",perf.frames);
 p=perf_field(p,"frame_span_ms",perf.last-perf.first);
 p=perf_field(p,"geometry_ms",perf.geometry);
 p=perf_field(p,"raster_ms",perf.raster);
 p=perf_field(p,"transfer_ms",perf.transfer);
 p=perf_field(p,"max_frame_ms",perf.max_frame);
 *p++='}';api->log(bytes,(uint32_t)(p-bytes));
 perf=(RenderPerf){.epoch=now};
}
static void debug_value(const RuntimeApi *api,int row,const char *label,
                        uint32_t value,int signed_value,const char *suffix)
{
 char line[40],*p=line;
 while(*label)*p++=*label++;
 if(value==UINT32_MAX) {*p++='-';*p++='-';}
 else {
  if(signed_value && (int32_t)value<0) {*p++='-';value=0U-value;}
  p=number(p,value);
  while(*suffix)*p++=*suffix++;
 }
 while(p<line+38)*p++=' ';
 *p=0;
 (void)text(api,8,row,line,0xffff);
}
static void draw_color_debug(const RuntimeApi *api,const RuntimeSensorReading *f,int32_t error)
{
 static const char *const states[]={
  "OK","LOW SIGNAL","CHANNEL CLIPPED","CCT OUT OF RANGE","REFERENCE TOO FAR","INVALID COLOR"
 };
 int valid=!error && f && f->count>=11;
 const char *state=error==RUNTIME_SENSOR_UNAVAILABLE || error==RUNTIME_SENSOR_BUSY?"WAITING":"READ ERROR";
 if(valid) {
  unsigned status=f->values[10];
  state=f->flags&RUNTIME_SENSOR_SATURATED?"SATURATED":
        status<sizeof(states)/sizeof(states[0])?states[status]:"UNKNOWN";
 }
 char line[39],*p=line;
 while(*state)*p++=*state++;
 while(p<line+38)*p++=' ';
 *p=0;
 (void)text(api,8,26,line,0xffe0);
 debug_value(api,44,"CCT K: ",valid && f->values[2]?f->values[2]:UINT32_MAX,0,"");
 debug_value(api,60,"Ra x1000: ",valid?f->values[5]:UINT32_MAX,1,"");
 debug_value(api,76,"Counts (Ra >=300): ",valid?f->values[6]:UINT32_MAX,0,"");
 debug_value(api,92,"Planck uv x1e6: ",valid?f->values[7]:UINT32_MAX,0," / 20000");
 debug_value(api,108,"Ref uv x1e6: ",valid?f->values[8]:UINT32_MAX,0," / 5400");
 debug_value(api,124,"Ref K: ",valid && f->values[9]?f->values[9]:UINT32_MAX,0,"");
 debug_value(api,140,"Frame ms: ",valid?f->timestamp_ms:UINT32_MAX,0,"");
}
/* Fixed-point coverage raster, streamed in bounded two-row tiles. */
static unsigned uv_peak_value[31],uv_peak_stamp[31];
static char uv_previous_peak[16];
enum { UV_CONTENT_Y_OFFSET = 8 };
static int uv_decoration(const RuntimeApi *api)
{
 for(unsigned y=16;y<146;y+=2) {
  if(api->should_stop())return DISPLAY_STOPPED;
  uint16_t pixels[320*2];
  for(unsigned dy=0;dy<2;dy++)for(unsigned x=0;x<320;x++) {
   unsigned yy=y+dy;uint16_t c=0;
   int cx=x<218?218:x>310?310:(int)x;
   int cy=yy<24?24:yy>137?137:(int)yy;
   int edge=((int)x-cx)*((int)x-cx)+((int)yy-cy)*((int)yy-cy);
   if(edge>=49 && edge<=64)c=0x326a;
   if((yy==48 && x>=218 && x<=310) || (yy==62 && x>=8 && x<=72))c=0x21a6;
   int dx=(int)x-40,dy2=(int)yy-50;
   if(dx*dx+dy2*dy2<20)c=0xb19f;
   if(((dx==0 && (dy2>=-10 && dy2<=10)) || (dy2==0 && dx>=-10 && dx<=10)) && dx*dx+dy2*dy2>=49)c=0xb19f;
   pixels[dy*320+x]=c;
  }
  RuntimeDisplayDraw d={.op=DISPLAY_BITMAP,.x=0,.y=UV_CONTENT_Y_OFFSET+(int)y,
   .data.bitmap={.pixels=pixels,.count=640,.width=320,.height=2,.stride=320}};
  int result=api->display_draw(&d,sizeof(d));if(result)return result;
 }
 return 0;
}
/* Return a Q8-degree angle in [-20,340), measured counterclockwise. */
static int uv_angle(int dx,int dy)
{
 unsigned ax=dx<0?(unsigned)-dx:(unsigned)dx;
 unsigned ay=dy<0?(unsigned)-dy:(unsigned)dy;
 if(!ax && !ay)return 0;
 int a=ax>=ay?uv_atan[ay*256/ax]:90*256-uv_atan[ax*256/ay];
 if(dx<0)a=180*256-a;
 if(dy<0)a=-a;
 if(a < -20*256)a+=360*256;
 return a;
}
static uint16_t uv_arc_pixel(unsigned x,unsigned y)
{
 /* 8x8 area coverage on both edges and the rounded end caps. */
 int dx=(int)x*16-62*16,dy=65*16-(int)y*16;
 int angle=uv_angle(dx+8,dy-8);
 int in_arc=angle<=200*256;
 int end=angle>200*256 && angle<270*256?0:110;
 int ex=(int)x*16-(uv_marker[end][0]+8)/16;
 int ey=(int)y*16-(uv_marker[end][1]+8)/16;
 int radius=(dx+8)*(dx+8)+(dy-8)*(dy-8);
 unsigned coverage=0;
 if(in_arc && radius>=52*52*256 && radius<=58*58*256)coverage=64;
 else if((in_arc && radius>=49*49*256 && radius<=61*61*256) ||
         (!in_arc && ex*ex+ey*ey<7*7*256)) {
  for(int sy=1;sy<16;sy+=2)for(int sx=1;sx<16;sx+=2) {
   int xx=dx+sx,yy=dy-sy;
   int a=uv_angle(xx,yy),inside=0;
   if(a<=200*256) {
    int rr=xx*xx+yy*yy;
    inside=rr>=808*808 && rr<=952*952;
   } else {
    int cx=ex+sx,cy=ey+sy;
    inside=cx*cx+cy*cy<=72*72;
   }
   coverage+=(unsigned)inside;
  }
 }
 if(!coverage)return 0;
 int t=(200*256-angle)*255/(220*256);
 if(!in_arc)t=end?255:0;
 if(t<0)t=0;
 if(t>255)t=255;
 static const struct {uint8_t t,r,g,b;} stops[]={
  {0,0,220,173},{43,40,245,55},{92,246,255,0},{128,255,179,0},
  {173,255,28,16},{214,235,0,117},{255,143,19,180}
 };
 unsigned k=0;while(k<5 && t>stops[k+1].t)k++;
 unsigned f=(unsigned)(t-stops[k].t),span=stops[k+1].t-stops[k].t;
 unsigned r=(stops[k].r*(span-f)+stops[k+1].r*f)*coverage;
 unsigned g=(stops[k].g*(span-f)+stops[k+1].g*f)*coverage;
 unsigned b=(stops[k].b*(span-f)+stops[k+1].b*f)*coverage;
 /* Spatial rounding reduces RGB565 bands without changing mean color. */
 static const uint8_t bayer[4][4]={{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
 unsigned divisor=span*64*255,rounding=divisor*(2*bayer[y%4][x%4]+1)/32;
 r=(r*31+rounding)/divisor;
 g=(g*63+rounding)/divisor;
 b=(b*31+rounding)/divisor;
 return (uint16_t)((r<<11)|(g<<5)|b);
}
static int uv_gauge(const RuntimeApi *api,unsigned value,int valid)
{
 unsigned marker=value>=110?110:value;
 int mx=uv_marker[marker][0],my=uv_marker[marker][1];
 for(unsigned y=0;y<94;y+=2) {
  if(api->should_stop())return DISPLAY_STOPPED;
  uint16_t pixels[124*2];
  for(unsigned dy=0;dy<2;dy++)for(unsigned x=0;x<124;x++) {
   uint16_t color=uv_arc_pixel(x,y+dy);
   int dx=(int)x*256-mx,yy=(int)(y+dy)*256-my;
   if(valid && dx>=-1024 && dx<=768 && yy>=-1024 && yy<=768) {
    unsigned coverage=0;
    for(int sy=32;sy<256;sy+=64)for(int sx=32;sx<256;sx+=64) {
     int xx=dx+sx,cy=yy+sy;
     if(xx*xx+cy*cy<=640*640)coverage++;
    }
    unsigned r=(color>>11)&31,g=(color>>5)&63,b=color&31;
    r+=((31-r)*coverage+8)/16;
    g+=((63-g)*coverage+8)/16;
    b+=((31-b)*coverage+8)/16;
    color=(uint16_t)((r<<11)|(g<<5)|b);
   }
   pixels[dy*124+x]=color;
  }
  RuntimeDisplayDraw d={.op=DISPLAY_BITMAP,.x=80,.y=20+UV_CONTENT_Y_OFFSET+(int)y,
   .data.bitmap={.pixels=pixels,.count=248,.width=124,.height=2,.stride=124}};
  int result=api->display_draw(&d,sizeof(d));if(result)return result;
 }
 return 0;
}
static void draw_uv(const RuntimeApi *api,const RuntimeSensorReading *frame,int32_t error)
{
 static const char *const grades[]={"低","中等","高","很高","极高"};
 /* Advice applies to this reading at the sensor's current location. */
 static const char *const advice[][3]={
  {"紫外线较弱", "可正常户外活动", "敏感肌肤仍需遮阳"},
  {"建议涂抹防晒霜", "佩戴太阳镜", "遮阳帽，适当防护"},
  {"减少阳光直晒", "撑伞并涂防晒霜", "戴帽子及太阳镜"},
  {"尽快到阴凉处", "缩短户外停留", "遮阳并涂防晒霜"},
  {"请立即避开直晒", "优先到室内活动", "全面遮阳并防晒"}
 };
 static const uint16_t colors[]={0x6f94,0xfee9,0xfd28,0xfc10,0xcf1f};
 static const unsigned limits[]={30,60,80,110};
 int valid=!error && frame && frame->count;
 int saturated=valid && (frame->flags&RUNTIME_SENSOR_SATURATED);
 char index[16]="--";
 const char *grade=saturated?"已饱和":"无数据";
 const char *const *tips=0;
 uint16_t accent=0x9cf3;
 unsigned tenths=0;
 int state=saturated?6:5;
 if(valid && !saturated && (uint32_t)(api->millis()-frame->timestamp_ms)<=5000U) {
  if(shse_uv_tenths(frame->values[0],frame->gain_milli,frame->integration_us,&tenths)) {
   unsigned band=0;
   while(band<4 && tenths>=limits[band])band++;
   char *p=number(index,tenths/10U);
   *p++='.';*p++=(char)('0'+tenths%10U);*p=0;
   accent=colors[band];grade=grades[band];tips=advice[band];state=(int)band;
  } else {grade="无数据";state=7;}
 }
 int changed=state!=uv_previous_state;
 unsigned same=0;while(index[same] && index[same]==uv_previous_index[same])same++;
 if(changed || index[same]!=uv_previous_index[same]) {
  if(uv_gauge(api,tenths,state<5) ||
     ui_center_field(api,142,52+UV_CONTENT_Y_OFFSET,"UVI",0xffff,12,64) ||
     ui_center_field(api,142,69+UV_CONTENT_Y_OFFSET,index,accent,32,80) ||
     ui_center_field(api,142,111+UV_CONTENT_Y_OFFSET,grade,accent,16,80))goto failed;
 }
 char peak[16]="--";
 if(state<5) {
  /* 3-second rolling peak, in 100ms buckets; repeated cached frames are safe. */
  unsigned tick=frame->timestamp_ms/100U,slot=tick%31,maximum=tenths;
  if(uv_peak_stamp[slot]!=tick+1)uv_peak_value[slot]=0;
  uv_peak_stamp[slot]=tick+1;
  if(tenths>uv_peak_value[slot])uv_peak_value[slot]=tenths;
  for(unsigned i=0;i<31;i++)
   if(uv_peak_stamp[i] && tick-(uv_peak_stamp[i]-1)<30 && uv_peak_value[i]>maximum)maximum=uv_peak_value[i];
  char *p=number(peak,maximum/10);*p++='.';*p++=(char)('0'+maximum%10);*p=0;
 }
 unsigned n=0;while(peak[n] && peak[n]==uv_previous_peak[n])n++;
 if(uv_previous_state<0 || peak[n]!=uv_previous_peak[n]) {
  if(ui_field(api,8,95+UV_CONTENT_Y_OFFSET,peak,0xffff,20,68))goto failed;
 }
 if(changed) {
  if(ui_field(api,216,56+UV_CONTENT_Y_OFFSET,grade,accent,16,96))goto failed;
  for(unsigned i=0;i<3;i++) {
   static const char *const unavailable[]={"等待有效测量", "保持传感器无遮挡", "先做好遮阳防护"};
   static const char *const clipped[]={"光线超出量程", "等待重新测量", "先做好遮阳防护"};
   static const char *const outside[]={"等待有效测量", "保持传感器无遮挡", "先做好遮阳防护"};
   const char *line=tips?tips[i]:saturated?clipped[i]:state==7?outside[i]:unavailable[i];
   if(ui_field(api,216,82+UV_CONTENT_Y_OFFSET+(int)i*19,line,0xffff,12,96))goto failed;
  }
 }
 for(unsigned i=0;i<sizeof(uv_previous_peak);i++) {
  uv_previous_peak[i]=peak[i];if(!peak[i])break;
 }
 for(unsigned i=0;i<sizeof(uv_previous_index);i++) {
  uv_previous_index[i]=index[i];if(!index[i])break;
 }
 uv_previous_state=state;
 return;
failed:
 /* Retry all fields after a stopped/failed partial transfer. */
 uv_previous_state=-1;uv_previous_index[0]=0;
}
/* Five compact columns occupy the 48px header alongside status icons. Runtime supplies
 * estimated Ra and battery state; unavailable readings remain explicit. */
static uint32_t flicker_stamp,flicker_frequency;
static int flicker_seen,flicker_error;
#define FLICKER_STATS_MS 3000U
static struct {uint32_t stamp,hz;} flicker_history[8];
static unsigned flicker_next;
static uint32_t flicker_display_stats[3];

static void draw_flicker_stats(const RuntimeApi *api)
{
 if(held || !ready || api->should_stop())return;
 uint32_t now=api->millis?api->millis():flicker_stamp;
 uint32_t highest=0,lowest=UINT32_MAX,sum=0;
 unsigned count=0;
 for(unsigned i=0;i<sizeof(flicker_history)/sizeof(*flicker_history);i++) {
  uint32_t hz=flicker_history[i].hz;
  if(!hz)continue;
  if((uint32_t)(now-flicker_history[i].stamp)>=FLICKER_STATS_MS) {
   flicker_history[i].hz=0;
   continue;
  }
  if(hz>highest)highest=hz;
  if(hz<lowest)lowest=hz;
  sum+=hz;count++;
 }
 uint32_t values[]={0,0,0};
 if(count) {
  values[0]=(highest+500)/1000;
  values[1]=(sum+500*count)/(1000*count);
  values[2]=(lowest+500)/1000;
 }
 if(values[0]==flicker_display_stats[0] && values[1]==flicker_display_stats[1] &&
    values[2]==flicker_display_stats[2])return;
 char line[]="3s  MAX ---  AVG ---  MIN --- Hz";
 for(unsigned i=0;i<3;i++)if(values[i]) {
  char *end=line+11+9*i;
  uint32_t value=values[i];
  do {*--end=(char)('0'+value%10);value/=10;}while(value);
  while(end>line+8+9*i)*--end=' ';
 }
 if(!text(api,34,155,line,0xbdf7))
  for(unsigned i=0;i<3;i++)flicker_display_stats[i]=values[i];
}


enum { FLICKER_X=34, FLICKER_Y=83, FLICKER_W=276, FLICKER_H=58 };
static int draw_flicker_plot(const RuntimeApi *api,const RuntimeFlickerWaveform *wave,
                             unsigned count,uint32_t midpoint_twice)
{
 uint8_t heights[FLICKER_W];
 if(count)for(unsigned x=0;x<FLICKER_W;x++) {
  unsigned t=x*(count-1)*256/(FLICKER_W-1),i=t/256,part=t%256;
  uint32_t sample=wave->samples[i]*(256-part);
  if(part)sample+=wave->samples[i+1]*part;
  heights[x]=(uint8_t)(FLICKER_H-1-sample*(FLICKER_H-1)/(midpoint_twice*256));
 }
 RuntimeDisplayRegion region={.x=FLICKER_X,.y=FLICKER_Y,.width=FLICKER_W,.height=FLICKER_H};
 int result=api->display_stream_begin(&region,sizeof(region));
 if(result)return result;
 for(unsigned y=0;y<FLICKER_H && !result;) {
  RuntimeDisplayBuffer buffer;
  result=api->display_stream_acquire(&buffer,sizeof(buffer));
  if(result)break;
  unsigned rows=FLICKER_H-y;
  if(rows>buffer.rows)rows=buffer.rows;
  uint16_t *pixels=buffer.pixels;
  for(unsigned row=0;row<rows;row++)for(unsigned x=0;x<FLICKER_W;x++) {
   unsigned py=y+row;
   uint16_t color=(py==0 || py==FLICKER_H/2 || py==FLICKER_H-1)?0x420b:
    (x%69==0 || x==FLICKER_W-1)?0x2947:0x1083;
   if(count) {
    unsigned a=heights[x?x-1:x],b=heights[x];
    unsigned top=a<b?a:b,bottom=a>b?a:b;
    if(py>=top && py<=bottom+1)color=0x5eff;
   }
   pixels[row*buffer.stride+x]=color;
  }
  result=api->display_stream_submit(buffer.token,rows);
  y+=rows;
 }
 int drained=api->display_stream_end();
 return result?result:drained;
}
/* IEEE Std 1789-2015 §8.1.1. Compare unrounded mHz and per-mille.
 * Only called in the instrument's reliable dominant-frequency range. */
static unsigned flicker_ieee_risk(uint32_t frequency,uint32_t depth)
{
 if(frequency<20000 || frequency>=900000 || depth>1000)return 0;
 uint32_t modulation=depth*1000000U;
 uint32_t rp2=frequency*(frequency<90000?100U:333U);
 uint32_t rp1=frequency*(frequency<90000?250U:800U);
 return modulation<rp2?1:modulation<rp1?2:3;
}
static void draw_flicker(const RuntimeApi *api)
{
 if(held || !ready || api->should_stop())return;
 RuntimeFlickerWaveform wave;
 int error=RUNTIME_SENSOR_UNAVAILABLE;
 if(api->version>=0x10011 &&
    api->size>=offsetof(RuntimeApi,flicker_cached)+sizeof(api->flicker_cached) && api->flicker_cached)
  error=api->flicker_cached(&wave,sizeof(wave));
 if(error==RUNTIME_SENSOR_STOPPED || (error==RUNTIME_SENSOR_BUSY && flicker_seen))return;
 const RuntimeSensorReading *f=&wave.summary;
 if(!error && api->millis && (uint32_t)(api->millis()-f->timestamp_ms)>=FLICKER_STATS_MS)
  error=RUNTIME_SENSOR_TIMEOUT;
 uint32_t stamp=error?0:f->timestamp_ms;
 if(flicker_seen && error==flicker_error && stamp==flicker_stamp)return;
 uint32_t low=UINT16_MAX,high=0;
 unsigned count=0;
 const char *status="WAITING";
 uint32_t frequency=0;
 int confirmed=0;
 if(!error) {
  uint32_t state=f->values[6];
  status=state==RUNTIME_FLICKER_OVERFLOW?"FIFO OVERFLOW":
         state==RUNTIME_FLICKER_CLIPPED?(f->gain_milli>500?"GAIN DOWN":"CLIPPED"):
         state==RUNTIME_FLICKER_EDGE?"NEAR LIMIT":
         state==RUNTIME_FLICKER_LOW?"LOW SIGNAL":
         state==RUNTIME_FLICKER_LOW_CONFIDENCE?"LOW CONFIDENCE":"";
  if(wave.count==RUNTIME_FLICKER_WAVEFORM_SAMPLES && state!=RUNTIME_FLICKER_OVERFLOW) {
   for(unsigned i=0;i<wave.count;i++) {
    if(wave.samples[i]<low)low=wave.samples[i];
    if(wave.samples[i]>high)high=wave.samples[i];
   }
   if(high) {
    uint32_t hz=f->values[1];
    count=hz?8000000U/hz+1:201;
    if(count<25)count=25;
    if(count>256)count=256;
   }
  }
  if(state==RUNTIME_FLICKER_OK && f->values[1]>=20000 && f->values[1]<900000) {
   frequency=f->values[1];
   uint32_t diff=frequency>flicker_frequency?frequency-flicker_frequency:flicker_frequency-frequency;
   confirmed=flicker_frequency && stamp-flicker_stamp<=8000 && diff<=frequency/20+2000;
   if(!confirmed)status="CONFIRMING";
  }
 } else if(error!=RUNTIME_SENSOR_BUSY)status=error==RUNTIME_SENSOR_TIMEOUT?"FD TIMEOUT":"NO CAPTURE";
 if(draw_flicker_plot(api,&wave,count,low+high))return;
 char hz_label[]="---",depth_label[6]="--.-",time_label[]="--- ms  ";
 if(confirmed)*number(hz_label,(frequency+500)/1000)=0;
 unsigned risk=0;
 if(count && !(f->flags&RUNTIME_SENSOR_SATURATED) && high>=4) {
  if(confirmed && !(f->flags&RUNTIME_FLICKER_TRACKED))
   risk=flicker_ieee_risk(frequency,f->values[5]);
  uint32_t depth=f->values[5]>1000?1000:f->values[5];
  char *p=number(depth_label,depth/10);
  *p++='.';*p++=(char)('0'+depth%10);*p=0;
 }
 if(count) {
  char *p=number(time_label,((count-1)*f->integration_us+500)/1000);
  *p++=' ';*p++='m';*p++='s';while(p<time_label+8)*p++=' ';
 }
 char message[17];unsigned n=0;
 while(status[n]) {message[n]=status[n];n++;}
 while(n<15)message[n++]=' ';
 message[n]=0;
 static const char *const risk_label[]={
  "N/A","NOEL","LOW RISK","ABOVE RP1"
 };
 static const uint16_t risk_color[]={0xbdf7,0x67f0,0xff33,0xfaaa};
 if(ui_field(api,26,19,risk_label[risk],risk_color[risk],32,250) ||
    ui_field(api,88,53,hz_label,0xffff,20,38) ||
    ui_field(api,221,53,depth_label,0xffff,20,56) ||
    text(api,262,143,time_label,0xbdf7) ||
    text(api,153,6,message,0xbdf7))return;
 if(frequency && (!flicker_history[(flicker_next+7)%8].hz ||
                  flicker_history[(flicker_next+7)%8].stamp!=stamp)) {
  flicker_history[flicker_next].stamp=stamp;
  flicker_history[flicker_next].hz=frequency;
  flicker_next=(flicker_next+1)%(sizeof(flicker_history)/sizeof(*flicker_history));
 }
 flicker_stamp=stamp;flicker_frequency=frequency;
 flicker_error=error;flicker_seen=1;
}
/* EV100 = log2(millilux / 2500), incident meter C=250.
 * Round to tenths with Q16 half-step thresholds, without libm. */
static int ev_tenths(uint32_t millilux)
{
 static const uint32_t limits[]={67847,72717,77936,83530,89525,95950,102837,110218,118129,126607};
 int ev=0;
 while(millilux>=5000U*65536U) {millilux>>=1;ev+=10;}
 while(millilux<2500U*65536U) {millilux<<=1;ev-=10;}
 ev+=160;
 for(unsigned i=0;i<10 && millilux>=2500U*limits[i];i++)ev++;
 return ev;
}

/* Tenths of a stop. The shutter scale runs backwards, so aligned ticks
 * satisfy Av + Tv = EV100 + log2(ISO / 100). */
static const struct {const char *name;int av;} apertures[]={
 {"1",0},{"1.4",10},{"2",20},{"2.8",30},{"4",40},
 {"5.6",50},{"8",60},{"11",70},{"16",80},{"22",90}
};
static const struct {const char *name;int tv;} shutters[]={
 {"8s",-30},{"4s",-20},{"2s",-10},{"1s",0},
 {"2",10},{"4",20},{"8",30},{"15",39},{"30",49},
 {"60",59},{"125",70},{"250",80},{"500",90},{"1000",100},{"2000",110}
};
static const struct {const char *name;int offset;} meter_iso[]={
 {"100",0},{"200",10},{"400",20},{"800",30},{"1600",40},{"25",-20},{"50",-10}
};
static unsigned iso_index;
static int meter_ev=INT32_MIN;


typedef struct {unsigned aperture,shutter;} MeterPair;
static MeterPair meter_recommend(int target)
{
 /* PS program line on the full-stop scale. Split the exposure change
  * equally between Av and Tv until either end of the scale is reached. */
 int stop=target>=0?(target+5)/10:(target-5)/10;
 if(stop< -3)stop=-3;
 if(stop>20)stop=20;
 int av=stop>3?(stop-3)/2:0;
 if(stop-av>11)av=stop-11;
 return (MeterPair){(unsigned)av,(unsigned)(stop-av+3)};
}

static void meter_pair_label(char *label,MeterPair pair)
{
 const char *a=apertures[pair.aperture].name;
 const char *t=shutters[pair.shutter].name;
 *label++='F';
 while(*a)*label++=*a++;
 *label++=' ';*label++=' ';
 int reciprocal=shutters[pair.shutter].tv>0;
 if(reciprocal){*label++='1';*label++='/';}
 while(*t)*label++=*t++;
 if(reciprocal)*label++='s';
 *label=0;
}

/* Compose ticks and labels together so a moving scale never flashes blank. */
static int32_t ruler_bitmap(const RuntimeDisplayDraw *d,uint32_t size)
{
 (void)size;
 if(d->op!=DISPLAY_BITMAP)return DISPLAY_INVALID;
 for(unsigned row=0;row<d->data.bitmap.height;row++) {
  int y=d->y+(int)row;
  if(y<0 || y>=RULER_HEIGHT)continue;
  for(unsigned col=0;col<d->data.bitmap.width;col++) {
   int x=d->x+(int)col;
   if(x>=0 && x<W)plot_buffer.ruler[y][x]=d->data.bitmap.pixels[row*d->data.bitmap.stride+col];
  }
 }
 return 0;
}

static int ruler_position,ruler_valid,ruler_dirty;
static unsigned painted_iso,painted_pair;
static int painted_ev;
enum { PAIR_INK=0x97ee, PAIR_BG=0x0923, RECOMMENDED_TICK_WIDTH=7 };
static unsigned marked_shutter;
static void aperture_tick(const RuntimeApi *api,unsigned i,int selected)
{
 int x=25+apertures[i].av*3;
 ui_aa_field(api,x-14,63,apertures[i].name,selected?PAIR_INK:0xffff,16,28,1,selected?PAIR_BG:0);
 uint16_t pixels[RECOMMENDED_TICK_WIDTH*11];
 for(unsigned row=0;row<11;row++)
  for(unsigned col=0;col<RECOMMENDED_TICK_WIDTH;col++)
   pixels[row*RECOMMENDED_TICK_WIDTH+col]=selected?PAIR_INK:col>=2 && col<=4?UI_CYAN:0;
 RuntimeDisplayDraw tick={.op=DISPLAY_BITMAP,.x=x-RECOMMENDED_TICK_WIDTH/2,.y=80,
  .data.bitmap={.pixels=pixels,.count=sizeof(pixels)/sizeof(*pixels),
                .width=RECOMMENDED_TICK_WIDTH,.height=11,.stride=RECOMMENDED_TICK_WIDTH}};
 api->display_draw(&tick,sizeof(tick));
}
static void draw_ruler(const RuntimeApi *api,int position)
{
 RuntimeApi canvas={.should_stop=api->should_stop,.display_draw=ruler_bitmap};
 ruler_dirty=1;
 for(unsigned y=0;y<RULER_HEIGHT;y++)
  for(unsigned x=0;x<W;x++)plot_buffer.ruler[y][x]=0;
 for(unsigned i=0;i<sizeof(shutters)/sizeof(*shutters);i++) {
  int x=25+position-3*shutters[i].tv;
  if(x < -15 || x>=W+15)continue;
  int selected=i==marked_shutter;
  uint16_t ink=selected?PAIR_INK:UI_GOLD;
  int half=selected?RECOMMENDED_TICK_WIDTH/2:1;
  for(int col=x-half;col<=x+half;col++)if(col>=0 && col<W)
   for(unsigned row=0;row<11;row++)plot_buffer.ruler[row][col]=ink;
  int wide=shutters[i].tv>=100;
  int width=wide?30:26;
  ui_aa_field(&canvas,x-width/2,wide?17:16,shutters[i].name,ink,wide?10:12,width,1,
              i==marked_shutter?PAIR_BG:0);
 }
 /* Stream the fully composed scale with the background between ticks and
  * labels. A retry replaces the entire region after any partial transfer. */
 RuntimeDisplayRegion region={.y=RULER_Y,.width=W,.height=RULER_HEIGHT};
 if(api->display_stream_begin(&region,sizeof(region)))return;
 unsigned y=0;
 while(y<RULER_HEIGHT && !api->should_stop()) {
  RuntimeDisplayBuffer buffer;
  if(api->display_stream_acquire(&buffer,sizeof(buffer)))break;
  unsigned rows=RULER_HEIGHT-y;
  if(rows>buffer.rows)rows=buffer.rows;
  if(!rows || buffer.stride<W || buffer.count<rows*buffer.stride)break;
  for(unsigned row=0;row<rows;row++)
   for(unsigned x=0;x<W;x++)buffer.pixels[row*buffer.stride+x]=plot_buffer.ruler[y+row][x];
  if(api->display_stream_submit(buffer.token,rows))break;
  y+=rows;
 }
 int drained=api->display_stream_end();
 if(y==RULER_HEIGHT && !drained) {
  ruler_position=position;
  ruler_dirty=0;
 }
}

static void meter_number(const RuntimeApi *api,int target)
{
 if(painted_ev==target)return;
 if(target==INT32_MIN) {
  ui_center_field(api,77,17,"--",0xffff,32,116);
 } else {
  int magnitude=target<0?-target:target;
  int first=painted_ev==INT32_MIN || painted_ev==INT32_MAX;
  int previous=first?0:painted_ev<0?-painted_ev:painted_ev;
  /* Center the complete EV string. Reserve the width of digit 0 so
   * the decimal point stays fixed when the fractional digit changes. */
  static int digit_x;
  int layout=first || previous/10!=magnitude/10 || (painted_ev<0)!=(target<0);
  if(layout) {
   char prefix[12],*p=prefix;
   if(target<0)*p++='-';
   p=number(p,magnitude/10);
   *p++='.';*p=0;
   unsigned width=0;
   for(const char *c=prefix;*c;c++)
    for(unsigned j=0;j<sizeof(ui_font_32)/sizeof(*ui_font_32);j++)
     if(ui_font_32[j].code==(unsigned)*c){width+=ui_font_32[j].width;break;}
   digit_x=19+(116-width-20)/2+width;
   ui_field_aligned(api,19,17,prefix,0xffff,32,digit_x-19,2);
   ui_rect(api,digit_x+20,17,135-digit_x-20,32,0);
  }
  if(layout || previous%10!=magnitude%10) {
   char digit[2]={(char)('0'+magnitude%10),0};
   ui_field(api,digit_x,17,digit,0xffff,32,20);
  }
 }
 painted_ev=target;
}

static void meter_draw(const RuntimeApi *api)
{
 int target=meter_ev==INT32_MIN?INT32_MIN:meter_ev+meter_iso[iso_index].offset;
 meter_number(api,target);
 if(painted_iso!=iso_index) {
  ui_center_field(api,219,17,meter_iso[iso_index].name,UI_GOLD,32,98);
  painted_iso=iso_index;
 }
 if(target < -30 || target>200) {
  unsigned status=target==INT32_MIN?1000U:1001U;
  if(painted_pair==status)return;
  if(painted_pair<1000U)aperture_tick(api,painted_pair/32U,0);
  painted_pair=status;
  if(ruler_valid)ui_rect(api,0,RULER_Y,W,RULER_HEIGHT,0);
  ruler_valid=ruler_dirty=0;
  ui_rect(api,12,143,296,21,0);
  ui_center_field(api,160,149,target==INT32_MIN?"等待有效信号":"超出量程",UI_GOLD,12,260);
  return;
 }
 MeterPair pair=meter_recommend(target);
 int redraw_ruler=ruler_dirty || !ruler_valid ||
                  ruler_position!=target*3 || marked_shutter!=pair.shutter;
 marked_shutter=pair.shutter;
 ruler_valid=1;
 if(redraw_ruler)draw_ruler(api,target*3);
 unsigned key=pair.aperture*32U+pair.shutter;
 if(painted_pair==key)return;
 unsigned previous=painted_pair;
 if(previous/32U!=pair.aperture) {
  if(previous<1000U)aperture_tick(api,previous/32U,0);
  aperture_tick(api,pair.aperture,1);
 }
 painted_pair=key;
 char label[20];
 meter_pair_label(label,pair);
 if(previous>=1000U) {
  ui_rect(api,12,143,296,21,0);
  ui_center_field(api,60,148,"推荐",PAIR_INK,12,60);
 }
 ui_aa_field(api,91,143,label,PAIR_INK,20,138,1,PAIR_BG);
 int slow=shutters[pair.shutter].tv<70;
 if(previous>=1000U || slow!=(shutters[previous%32].tv<70))
  ui_center_field(api,262,148,slow?"慢快门":"",UI_GOLD,12,60);
}

void meter_iso_change(const RuntimeApi *api,int reset)
{
 iso_index=reset?0:(iso_index+1)%(sizeof(meter_iso)/sizeof(*meter_iso));
 meter_draw(api);
}

static void meter_sample(const RuntimeApi *api,int ev)
{
 if(ev!=meter_ev){meter_ev=ev;meter_draw(api);}
}

static void meter_init(const RuntimeApi *api)
{
 painted_ev=INT32_MAX;
 painted_iso=painted_pair=UINT32_MAX;
 ruler_valid=ruler_dirty=0;
 meter_ev=INT32_MIN;
 ui_center_field(api,77,4,"测光 EV",UI_CYAN,12,110);
 ui_center_field(api,219,4,"ISO",UI_GOLD,12,80);
 ui_rect(api,148,8,1,35,UI_RULE);

 ui_rect(api,18,55,98,1,UI_CYAN);
 ui_rect(api,204,55,98,1,UI_GOLD);
 ui_center_field(api,160,49,"光圈 F",UI_CYAN,12,80);
 for(unsigned i=0;i<sizeof(apertures)/sizeof(*apertures);i++) {
  int x=25+apertures[i].av*3;
  aperture_tick(api,i,0);
  if(i)ui_rect(api,x-15,86,1,5,0x3472);
 }
 ui_rect(api,12,91,296,2,UI_RULE);
 ui_rect(api,18,132,284,1,UI_RULE);
 meter_draw(api);
}

static void paint_meter_value(const RuntimeApi *api,unsigned column,int tenths)
{
 char label[16],*p=label;
 if(tenths==INT32_MIN) {*p++='-';*p++='-';}
 else {
  if(tenths<0) {*p++='-';tenths=-tenths;}
  p=number(p,(unsigned)tenths/10);
  if(column!=2 && (column!=0 || tenths<10000)) {
   *p++='.';
   *p++=(char)('0'+tenths%10);
  }
 }
 *p=0;
 int center=46+76*(int)column;
 if(ui_center_field(api,center,23,label,0xffff,20,74)==DISPLAY_INVALID)
  ui_aa_field_height(api,center-37,23,label,0xffff,16,74,1,0,20);
}

static void meter_value(const RuntimeApi *api,unsigned column,int value)
{
 uint32_t now=api->millis();
 set_reading(column,value,now,held || painting_page);
 if((held || painting_page || readings[column].shown==INT32_MAX) &&
    reading_changed(column,now))paint_meter_value(api,column,readings[column].shown);
}

void spectrum_display_metric(const RuntimeApi *api,uint32_t kind,const RuntimeSensorReading *f,int32_t error)
{
 /* The measurement page uses XYZ-corrected TCS lux from the same COLOR
  * capture as xy/CCT. LTR lux remains available to ambient backlight control. */
 if(!replaying && api->version>=0x10018 && (api->capabilities&RUNTIME_CAP_SPECTRAL)) {
  if(kind==RUNTIME_SENSOR_ILLUMINANCE && (!f || !(f->flags&RUNTIME_SENSOR_XYZ_CORRECTED)))return;
  if(kind==RUNTIME_SENSOR_COLOR) {
   RuntimeSensorReading lux={.sensor=RUNTIME_SENSOR_ILLUMINANCE,.count=1,
                             .flags=RUNTIME_SENSOR_XYZ_CORRECTED};
   int32_t lux_error=error;
   if(!error && f && f->count>=13 && f->values[12] && f->values[11]!=UINT32_MAX) {
    lux=*f;lux.sensor=RUNTIME_SENSOR_ILLUMINANCE;lux.count=1;lux.values[0]=f->values[11];
   } else if(!lux_error)lux_error=RUNTIME_SENSOR_UNAVAILABLE;
   spectrum_display_metric(api,RUNTIME_SENSOR_ILLUMINANCE,&lux,lux_error);
  }
 }
 if(!display_input(kind,f,error))return;
 if(!ready || api->should_stop() || (!painting_page && api->key_pressed && api->key_pressed()))return;
 if(display_page==METER_PAGE) {
  if(kind==RUNTIME_SENSOR_ILLUMINANCE) {
   uint32_t ml=!error && f && f->count && !(f->flags&RUNTIME_SENSOR_SATURATED)?f->values[0]:0;
   int ev=ml && ml!=UINT32_MAX?ev_tenths(ml):INT32_MIN;
   meter_sample(api,ev);
  }
  return;
 }
 if(filter_page(display_page) || display_page==8)return;
 if(display_page==7) {if(kind==RUNTIME_SENSOR_COLOR)draw_quality(api,f,error);return;}
 if(display_page==5)return;
 if(display_page==4) {if(kind==RUNTIME_SENSOR_UV)draw_uv(api,f,error);return;}
 if(display_page==2) {if(kind==RUNTIME_SENSOR_COLOR)draw_color_debug(api,f,error);return;}
 if(display_page) {if(kind==RUNTIME_SENSOR_COLOR)draw_xy(api,f,error);return;}
 int valid=!error && f && !(f->flags&RUNTIME_SENSOR_SATURATED);
 if(kind==RUNTIME_SENSOR_ILLUMINANCE) {
  uint32_t ml=valid && f->count?f->values[0]:UINT32_MAX;
  meter_value(api,0,ml==UINT32_MAX?INT32_MIN:(int)(ml/100+(ml%100>=50)));
  meter_value(api,1,ml && ml!=UINT32_MAX?ev_tenths(ml):INT32_MIN);
 } else if(kind==RUNTIME_SENSOR_COLOR) {
  uint32_t kelvin=valid && f->count>=3?f->values[2]:0;
  meter_value(api,2,kelvin && kelvin<100000?(int)kelvin*10:INT32_MIN);
  int32_t ra=valid && f->count>=6?(int32_t)f->values[5]:-1;
  meter_value(api,3,ra==-1 || ra < -1000000 || ra>1000000?INT32_MIN:(ra+(ra<0?-50:50))/100);
 }
}
/* Battery fills a temporary Runtime lease. Geometry uses a 4x4 subpixel grid. */
static RuntimePowerReading battery_state;
static uint32_t battery_epoch,battery_frame;
static int battery_known;
static int draw_battery(const RuntimeApi *api,uint32_t phase)
{
 RuntimeSettings preferences=app_preferences(api);
 RuntimeDisplayRegion region={.x=STATUS_BATTERY_X,.y=STATUS_BATTERY_Y,.width=26,.height=16};
 RuntimeDisplayBuffer buffer;
 int result=api->display_stream_begin(&region,sizeof(region));if(result)return result;
 result=api->display_stream_acquire(&buffer,sizeof(buffer));
 if(result) {api->display_stream_end();return result;}
 status_battery_pixels(buffer.pixels,&battery_state,battery_known,phase,preferences.battery_percent);
 result=api->display_stream_submit(buffer.token,16);
 int drained=api->display_stream_end();return result?result:drained;
}
void spectrum_display_power(const RuntimeApi *api,const RuntimePowerReading *r)
{
 if(!ready || api->should_stop() || (api->key_pressed && api->key_pressed()))return;
 uint32_t now=api->millis?api->millis():0;
 if(battery_known && r && r->flags==battery_state.flags &&
    r->percentage==battery_state.percentage && !(r->flags&RUNTIME_POWER_CHARGING))return;
 int was_charging=battery_known && (battery_state.flags&RUNTIME_POWER_CHARGING);
 battery_known=r!=0;
 battery_state=r?*r:(RuntimePowerReading){0};
 if(!was_charging || !(battery_state.flags&RUNTIME_POWER_CHARGING))battery_epoch=now;
 battery_frame=(uint32_t)(now-battery_epoch)/100;
 (void)draw_battery(api,battery_frame);
}
int spectrum_display_busy(void)
{
 if(!display_page && plot_moving)return 1;
 if(display_page==METER_PAGE)return ruler_dirty;
 for(unsigned i=0;i<5;i++)if(readings[i].shown!=INT32_MAX && readings[i].to!=readings[i].shown)return 1;
 return 0;
}

void spectrum_display_animate(const RuntimeApi *api)
{
 if(!ready || api->should_stop() || (api->key_pressed && api->key_pressed()))return;
 uint32_t now=api->millis();
 if(display_page==METER_PAGE && ruler_dirty)meter_draw(api);
 unsigned frame_ms=display_page?16U:SPECTRUM_NUMBER_FRAME_MS;
 if(now-last_motion>=frame_ms) {
  last_motion=now;
  if(filter_page(display_page))glass_animate_values(api,now);
  else if(!display_page) {
   for(unsigned i=0;i<4;i++)
    if(reading_changed(i,now))paint_meter_value(api,i,readings[i].shown);
  }
 }
 if(!display_page && plot_moving && now-plot_last>=38U)animate_plot(api,now);
 if(filter_page(display_page))glass_poll(api);
 if(display_page==8){plant_draw(api);return;}
 if(display_page==7 && ready && !api->should_stop() && !(api->key_pressed && api->key_pressed())) {
  quality_refresh(api,0);
 }
 if(display_page==5 && !(api->key_pressed && api->key_pressed())) {
  draw_flicker(api);draw_flicker_stats(api);
 }
 if(!battery_known || !(battery_state.flags&RUNTIME_POWER_CHARGING))return;
 uint32_t phase=(uint32_t)(api->millis()-battery_epoch)/100;
 if(phase==battery_frame)return;
 if(!draw_battery(api,phase))battery_frame=phase;
}
static uint16_t color(unsigned wavelength)
{
 static const uint16_t stops[]={380,440,490,510,550,580,610,660,780,900};
 static const uint8_t rgb[][3]={{112,0,255},{24,20,255},{0,185,255},{0,230,90},{115,245,0},{255,235,0},{255,140,0},{245,25,15},{190,15,40},{100,30,70}};
 unsigned i=0;while(i<8 && wavelength>stops[i+1])i++;
 unsigned t=wavelength-stops[i],span=stops[i+1]-stops[i],v[3];
 for(unsigned k=0;k<3;k++)v[k]=(rgb[i][k]*(span-t)+rgb[i+1][k]*t)/span;
 return RUNTIME_RGB565(v[0],v[1],v[2]);
}
/* RGB565 coverage blend, used for the subpixel edge and translucent fill. */
static inline __attribute__((always_inline)) uint16_t blend(uint16_t bg,uint16_t fg,unsigned alpha)
{
 if(!bg) {
  unsigned r=(((fg>>11)&31)*alpha)>>8;
  unsigned g=(((fg>>5)&63)*alpha)>>8;
  unsigned b=((fg&31)*alpha)>>8;
  return (uint16_t)((r<<11)|(g<<5)|b);
 }
 /* Bias the signed channel delta by a whole number of 256s. This gives
  * exact floor rounding with unsigned shifts and one multiply per channel. */
 unsigned r0=(bg>>11)&31,g0=(bg>>5)&63,b0=bg&31;
 unsigned r=(r0*256+8192+((int)((fg>>11)&31)-(int)r0)*(int)alpha)>>8;
 unsigned g=(g0*256+16384+((int)((fg>>5)&63)-(int)g0)*(int)alpha)>>8;
 unsigned b=(b0*256+8192+((int)(fg&31)-(int)b0)*(int)alpha)>>8;
 r-=32;g-=64;b-=32;
 return (uint16_t)((r<<11)|(g<<5)|b);
}
static unsigned isqrt(unsigned n)
{
 unsigned root=0,bit=1U<<30;
 while(bit>n)bit>>=2;
 while(bit) {
  if(n>=root+bit) {n-=root+bit;root=(root>>1)+bit;}
  else root>>=1;
  bit>>=2;
 }
 return root;
}
/* Display-only monotone cubic through CNN's51 native8nm nodes. Preserve
 * node heights/peak wavelength and bound every segment by its endpoints.
 * The Runtime401-point SPD, CRI and all numerical outputs are untouched. */
static int cnn_tangent(int left,int right)
{
 if(!left || !right || (left<0)!=(right<0))return 0;
 unsigned a=(unsigned)(left<0?-left:left),b=(unsigned)(right<0?-right:right);
 int slope=(int)(2*a*b/(a+b));
 return left<0?-slope:slope;
}
static int cnn_endpoint(int first,int second)
{
 int slope=(3*first-second)/2;
 if((slope<0)!=(first<0) || !first)return 0;
 if((first<0)!=(second<0)) {
  int limit=3*first;
  if((first>0 && slope>limit) || (first<0 && slope<limit))slope=limit;
 }
 return slope;
}
static void prepare_cnn_curve(void)
{
 int level[51],slope[50],m[51];
 for(unsigned i=0;i<51;i++)level[i]=plot_shown[i];
 for(unsigned i=0;i<50;i++)slope[i]=(level[i+1]-level[i])/8;
 m[0]=cnn_endpoint(slope[0],slope[1]);m[50]=cnn_endpoint(slope[49],slope[48]);
 for(unsigned i=1;i<51-1;i++)m[i]=cnn_tangent(slope[i-1],slope[i]);
 for(unsigned i=0;i<50;i++)curve[i]=(CurveSegment){
  2*level[i]-2*level[i+1]+8*(m[i]+m[i+1]),
  -3*level[i]+3*level[i+1]-8*(2*m[i]+m[i+1]),8*m[i],level[i]};
}
static uint16_t curve_sample(int s)
{
  int x=((2*s+1-AA)*400*128)/(AA*(W-1));if(x<0)x=0;if(x>400*256)x=400*256;
  unsigned i=(unsigned)x/2048;if(i>49)i=49;
  int t=(x-(int)i*2048)*2;
  const CurveSegment *c=&curve[i];
  int v=(((c->a*t/4096+c->b)*t/4096+c->c)*t/4096)+c->d;
  int end=c->a+c->b+c->c+c->d,low=c->d<end?c->d:end,high=c->d>end?c->d:end;
  if(v<low)v=low;
  if(v>high)v=high;
  return (uint16_t)((H-1)*256-v);
}
static void include(int value,int *lo,int *hi)
{
 if(value<*lo)*lo=value;
 if(value>*hi)*hi=value;
}
static void bounds(unsigned x)
{
 int lo=32767,hi=-32768;
 for(unsigned s=x*AA;s<(x+1)*AA;s++) {
  if(stroke_lo[s]<lo)lo=stroke_lo[s];
  if(stroke_hi[s]>hi)hi=stroke_hi[s];
 }
 stroke_top[x]=(int16_t)lo;stroke_bottom[x]=(int16_t)hi;
}
static __attribute__((noinline)) int prepare_stroke(const RuntimeApi *api)
{
 uint16_t *center=stroke_center;
 uint16_t cap[AA+1];
 for(int s=0;s<W*AA;s++)center[s]=curve_sample(s);
 for(unsigned k=0;k<=AA;k++) {
  unsigned dx=k*(256/AA);cap[k]=(uint16_t)isqrt(256U*256U-dx*dx);
 }
 for(int s=0;s<W*AA;s++) {
  stroke_lo[s]=(uint16_t)(center[s]-256);stroke_hi[s]=(uint16_t)(center[s]+256);
 }
 /* Scatter each disc/rectangle into the vertical sample rays it crosses.
  * Compute each segment's normal once, rather than once per nearby ray. */
 /* Direct-mapped, frame-local cache. Equal absolute slopes have equal
  * normal magnitudes; collisions only recompute, never approximate. */
 struct {int16_t slope,nx,ny;} normals[64];
 for(unsigned i=0;i<64;i++)normals[i].slope=-1;
 for(int t=0;t<W*AA;t++) {
  if(!(t&63) && (api->should_stop() || (!painting_page && api->key_pressed && api->key_pressed())))return 0;
  /* Interior discs on a horizontal run are contained in the run's capsule.
   * Its initialized rays and the two endpoint discs already cover them. */
  int flat_inside=t>0 && t+1<W*AA && center[t-1]==center[t] && center[t+1]==center[t];
  for(int k=-AA;!flat_inside && k<=AA;k++)if(t+k>=0 && t+k<W*AA) {
   unsigned s=(unsigned)(t+k),distance=(unsigned)(k<0?-k:k);
   int lo=center[t]-cap[distance],hi=center[t]+cap[distance];
   if(lo<stroke_lo[s])stroke_lo[s]=(uint16_t)lo;
   if(hi>stroke_hi[s])stroke_hi[s]=(uint16_t)hi;
  }
  if(t+1==W*AA)continue;
  int dx=256/AA,dy=(int)center[t+1]-center[t];
  /* Horizontal rectangles touch only their endpoint rays; initialization
   * already contains exactly their [center-256,center+256] interval. */
  if(!dy)continue;
  /* Extra precision matters near horizontal joins: a segment is only
   * 1/4px long, so rounding its length to Q8 visibly jitters its normal. */
  int nx,ny;
  unsigned magnitude=(unsigned)(dy<0?-dy:dy),slot=magnitude%64;
  if(normals[slot].slope==(int)magnitude) {
   nx=dy<0?normals[slot].nx:-normals[slot].nx;ny=normals[slot].ny;
  }
  else {
   int length=(int)isqrt((unsigned)(dx*dx+dy*dy)*256U);
   nx=-dy*4096/length;ny=dx*4096/length;
   normals[slot].slope=(int16_t)magnitude;
   normals[slot].nx=(int16_t)(nx<0?-nx:nx);normals[slot].ny=(int16_t)ny;
  }
  int px[4]={-nx,dx-nx,dx+nx,nx};
  int py[4]={center[t]-ny,center[t+1]-ny,center[t+1]+ny,center[t]+ny};
  /* Visit only rays intersecting each edge. Signed ceil/floor division is
   * explicit because C truncates negative division toward zero. Keep the
   * same integer intersection formula and inclusive endpoint semantics. */
  for(unsigned k=0;k<4;k++) {
   unsigned next=(k+1)%4;int x0=px[k],x1=px[next];
   int left=x0<x1?x0:x1,right=x0>x1?x0:x1;
   int first=t+(left>=0?(left+dx-1)/dx:left/dx);
   int last=t+(right>=0?right/dx:(right-dx+1)/dx);
   if(first<t-AA)first=t-AA;
   if(last>t+AA+1)last=t+AA+1;
   if(first<0)first=0;
   if(last>=W*AA)last=W*AA-1;
   /* Long edges: exact quotient/remainder stepping replaces a division at
    * every ray. Floor form keeps the remainder nonnegative; convert back
    * to C's truncation toward zero for the original intersection value. */
   if(last-first>=3 && x0!=x1) {
    int denominator=x1-x0,numerator=(py[next]-py[k])*((first-t)*dx-x0);
    int step=(py[next]-py[k])*dx;
    if(denominator<0) {denominator=-denominator;numerator=-numerator;step=-step;}
    int q=numerator/denominator,r=numerator%denominator;
    int dq=step/denominator,dr=step%denominator;
    if(r<0) {q--;r+=denominator;}
    if(dr<0) {dq--;dr+=denominator;}
    for(int s=first;s<=last;s++) {
     int lo=stroke_lo[s],hi=stroke_hi[s];
     include(py[k]+q+(q<0 && r!=0),&lo,&hi);
     stroke_lo[s]=(uint16_t)lo;stroke_hi[s]=(uint16_t)hi;
     q+=dq;r+=dr;if(r>=denominator) {q++;r-=denominator;}
    }
    continue;
   }
   for(int s=first;s<=last;s++) {
    int x=(s-t)*dx,lo=stroke_lo[s],hi=stroke_hi[s];
    if(x0==x1) {include(py[k],&lo,&hi);include(py[next],&lo,&hi);}
    else include(py[k]+(py[next]-py[k])*(x-x0)/(x1-x0),&lo,&hi);
    stroke_lo[s]=(uint16_t)lo;stroke_hi[s]=(uint16_t)hi;
   }
  }
 }
 for(unsigned x=0;x<W;x++)bounds(x);
 return 1;
}
static void coverage(unsigned x,int y,const uint16_t center[AA],unsigned *fill,unsigned *stroke)
{
 if(y+128<=stroke_top[x]) {*fill=*stroke=0;return;}
 if(y-128>=stroke_bottom[x]) {*fill=256;*stroke=0;return;}
 unsigned area=0,line=0;
 for(unsigned k=0;k<AA;k++) {
  unsigned s=x*AA+k;
  int amount=y+128-center[k];
  area+=amount<=0?0:amount>=256?256:(unsigned)amount;
  int top=stroke_lo[s],bottom=stroke_hi[s];
  if(top<y-128)top=y-128;
  if(bottom>y+128)bottom=y+128;
  if(bottom>top)line+=(unsigned)(bottom-top);
 }
 *fill=(area+AA/2)/AA;*stroke=(line+AA/2)/AA;
}
static void init_page(const RuntimeApi *api,int replay)
{
 ui_language=0;
 ready=0;
 live_count=0;plot_moving=plot_active=0;
 perf=(RenderPerf){0};
 if(!(api->capabilities&RUNTIME_CAP_DISPLAY) || !api->display_draw || !api->display_get_info || !api->display_fill ||
    !api->display_stream_begin || !api->display_stream_acquire || !api->display_stream_submit || !api->display_stream_end)return;
 RuntimeDisplayInfo info;
 if(api->display_get_info(&info,sizeof(info)) || info.width!=W || info.height!=LCD_HEIGHT)return;
 if(api->display_fill(0))return;
 reset_readings();
 flicker_seen=0;flicker_frequency=0;flicker_stamp=0;
 if(display_page==METER_PAGE){held=0;ready=1;meter_init(api);(void)draw_battery(api,0);return;}
 if(filter_page(display_page)){held=0;ready=1;glass_panel_stage=-1;glass_render(api);(void)draw_battery(api,0);return;}
 if(display_page==8){ready=1;plant_init(api);return;}
 if(display_page==7) {
  quality_painted=0;
  if(!held)quality_known=0;
  if(quality_layout(api) || draw_battery(api,0))return;
  ready=1;
  quality_refresh(api,1);
  if(!quality_painted)quality_render(api,0);
  if(!replay && !quality_api(api))draw_quality(api,0,RUNTIME_SENSOR_UNAVAILABLE);
  return;
 }
 if(display_page==5) {
  for(unsigned i=0;i<3;i++)flicker_display_stats[i]=UINT32_MAX;
  battery_known=0;battery_state=(RuntimePowerReading){0};battery_epoch=battery_frame=0;
  if(text(api,26,6,"IEEE 1789",0x9cf3) ||
     text(api,26,58,"FREQUENCY",0x9cf3) || text(api,180,58,"DEPTH",0x9cf3) ||
     text(api,130,58,"Hz",0xbdf7) || text(api,281,58,"%",0xbdf7) ||
     text(api,6,81,"200%",0xbdf7) || text(api,6,105,"100%",0xbdf7) ||
     text(api,12,133,"0%",0xbdf7) || text(api,34,143,"0 ms",0xbdf7) ||
     draw_battery(api,0))return;
  ready=1;draw_flicker(api);draw_flicker_stats(api);return;
 }
 uv_previous_state=-1;uv_previous_index[0]=0;
 if(display_page==4) {
  for(unsigned i=0;i<31;i++)uv_peak_stamp[i]=uv_peak_value[i]=0;
  uv_previous_peak[0]=0;
  if(uv_decoration(api) || ui_text(api,8,20+UV_CONTENT_Y_OFFSET,"紫外线",0xffff,20) ||
     ui_text(api,8,72+UV_CONTENT_Y_OFFSET,"3秒最大值",0x9cf3,12) ||
     ui_text(api,8,120+UV_CONTENT_Y_OFFSET,"UVI",0x9cf3,12) ||
     ui_center_field(api,90,111+UV_CONTENT_Y_OFFSET,"0",0x9cf3,12,16) ||
     ui_center_field(api,194,111+UV_CONTENT_Y_OFFSET,"11+",0x9cf3,12,24) ||
     ui_text(api,216,25+UV_CONTENT_Y_OFFSET,"防晒建议",0xffe0,20))return;
  ready=1;
  if(!replay)draw_uv(api,0,RUNTIME_SENSOR_UNAVAILABLE);
  return;
 }
 if(display_page==2) {
  if(text(api,8,6,"CCT / CRI DEBUG",0x9cf3))return;
  ready=1;
  draw_color_debug(api,0,RUNTIME_SENSOR_UNAVAILABLE);
  return;
 }
 if(display_page) {
  battery_known=0;battery_state=(RuntimePowerReading){0};battery_epoch=battery_frame=0;
  if(draw_battery(api,0))return;
  ready=1;if(!replay)draw_xy(api,0,RUNTIME_SENSOR_UNAVAILABLE);return;
 }
 draw_wavelength_axis(api);
 static const char *const names[]={"照度 lx","曝光 EV100","色温 K","显色 Ra"};
 for(unsigned i=0;i<4;i++) {
  ui_center_field(api,i==3?244:46+76*(int)i,6,names[i],metric_colors[i],12,i==3?54:74);
  ui_rect(api,16+76*i,45,60,2,metric_colors[i]);
  meter_value(api,i,INT32_MIN);
 }
 battery_known=0;battery_state=(RuntimePowerReading){0};battery_epoch=battery_frame=0;
 if(draw_battery(api,0))return;
 draw_hold_marker(api);
 for(unsigned x=0;x<W;x++)palette[x]=color(380+x*(780-380)/(W-1));
 ready=1;if(!replay)spectrum_display_update(api,0,RUNTIME_SENSOR_UNAVAILABLE);
}
void spectrum_display_init(const RuntimeApi *api,unsigned page)
{
 spectrum_hold_cancel();
 held=replaying=0;
 for(unsigned i=0;i<6;i++)held_errors[i]=RUNTIME_SENSOR_UNAVAILABLE;
 if(filter_page(page))glass_clear(api);
 display_page=page;
 init_page(api,0);
}
void spectrum_display_update(const RuntimeApi *api,const RuntimeSensorReading *frame,int32_t error)
{
 if(!display_input(RUNTIME_SENSOR_SPECTRAL,frame,error))return;
 if(!ready || api->should_stop() || (!painting_page && api->key_pressed && api->key_pressed()))return;
 if(display_page)return;
 if(frame && (frame->flags&RUNTIME_SENSOR_SATURATED))error=RUNTIME_SENSOR_UNAVAILABLE;
 uint32_t peak=0;
 if(!error && frame && frame->count==18 && (api->capabilities&RUNTIME_CAP_SPECTRAL)) {
  int loaded=cnn_load(api,frame);
  if(loaded<0)return;
  if(loaded) {
   for(unsigned i=0;i<RUNTIME_SPECTRUM_POINTS;i+=8)
    if(cnn_frame.values[i]>peak)peak=cnn_frame.values[i];
  }
 }
 if(!peak || held)live_count=0;
 uint32_t now=api->millis();
 int difference=0;
 for(unsigned i=0;i<51;i++) {
  plot_from[i]=plot_shown[i];
  plot_to[i]=peak?(uint16_t)(cnn_frame.values[i*8]*((H-10)*256U)/peak):0;
  int delta=(int)plot_to[i]-plot_from[i];
  if(delta<0)delta=-delta;
  if(delta>difference)difference=delta;
 }
 /* Avoid additional refreshes for subpixel noise or a locked reading. */
 if(peak && plot_active && !held && !painting_page && difference<64 &&
    battery_known && !(battery_state.flags&RUNTIME_POWER_USB) && now-plot_last<900U) {
  plot_moving=0;
  return;
 }
 plot_moving=peak && plot_active && !held && !painting_page && difference>=512;
 plot_active=peak!=0;
 plot_since=now;
 animate_plot(api,now);
}

static void animate_plot(const RuntimeApi *api,uint32_t now)
{
 uint32_t started=perf_now(api),raster_ms=0,transfer_ms=0;
 plot_last=now;
 int fraction=plot_moving?smooth_fraction(now-plot_since+36U,150):256;
 if(fraction==256)plot_moving=0;
 for(unsigned i=0;i<51;i++)
  plot_shown[i]=plot_from[i]+((int)plot_to[i]-plot_from[i])*fraction/256;
 int peak=plot_active;
 if(peak)prepare_cnn_curve();
 if(peak && !prepare_stroke(api))return;
 uint32_t geometry_ms=perf_now(api)-started;
 uint32_t raster_start=perf_now(api);
 /* Frame invariants: row opacity and the highlighted curve color. */
 uint16_t highlight[W];
 uint8_t opacity[H];
 for(unsigned x=0;x<W;x++)highlight[x]=blend(palette[x],0xffff,100);
 for(unsigned y=0;y<H;y++)opacity[y]=(uint8_t)(28+((H-1-y)*108/(H-1)));
 RuntimeDisplayRegion region={.y=TOP,.width=W,.height=H};
 uint32_t transfer_start=perf_now(api);
 if(api->display_stream_begin(&region,sizeof(region)))return;
 raster_ms+=transfer_start-raster_start;
 raster_start=perf_now(api);transfer_ms+=raster_start-transfer_start;
 for(unsigned y=0;y<H;) {
  if(api->should_stop() || (!painting_page && api->key_pressed && api->key_pressed()))goto spectrum_done;
  RuntimeDisplayBuffer buffer;
  if(api->display_stream_acquire(&buffer,sizeof(buffer)))goto spectrum_done;
  uint16_t *tile=buffer.pixels;
  unsigned rows=buffer.rows;
  if(rows>H-y)rows=H-y;
  if(!rows || buffer.stride!=W || buffer.count<rows*W)goto spectrum_done;
  for(unsigned x=0;x<W;x++) {
   const uint16_t *center=stroke_center+x*AA;
   uint16_t foreground=palette[x];
   unsigned axis_x=x<W/2?x:x+1;
   int grid_column=axis_x%(2*TICK_WIDTH)==TICK_WIDTH;
   for(unsigned row=0;row<rows;row++) {
   unsigned py=y+row;
   uint16_t pixel=(py%22==0 || grid_column)?0x18e4:0x0021;
   if(peak) {
    int top=(int)py*256-128,bottom=top+256;
    if(top>=stroke_bottom[x])pixel=blend(pixel,foreground,opacity[py]);
    else if(bottom>stroke_top[x]) {
     unsigned fill,stroke;
     coverage(x,(int)py*256,center,&fill,&stroke);
     if(fill)pixel=blend(pixel,foreground,(fill*opacity[py]+128)/256);
     if(stroke)pixel=blend(pixel,highlight[x],stroke);
    }
   }
   tile[row*W+x]=pixel;
   }
  }
  transfer_start=perf_now(api);
  raster_ms+=transfer_start-raster_start;
  if(api->display_stream_submit(buffer.token,rows))goto spectrum_done;
  raster_start=perf_now(api);transfer_ms+=raster_start-transfer_start;
  y+=rows;
 }
 transfer_start=perf_now(api);
 if(api->display_stream_end())return;
 transfer_ms+=perf_now(api)-transfer_start;
 perf_frame(api,started,geometry_ms,raster_ms,transfer_ms);
 return;
spectrum_done:
 (void)api->display_stream_end();
}

/* CIE 1931 2-degree spectral locus, 380..780 nm / 5 nm, xy in 1e-4.
 * Derived from the same CMFs as runtime/main/cri_tables.h; attribution and
 * BSD license: Docs/CRI_DATA_LICENSE.txt. Last-to-first is the purple line.
 * https://cie.co.at/datatable/cie-1931-colour-matching-functions-2-degree-observer
 */
static const uint16_t locus[][2]={
 {1741,50},
 {1740,50},
 {1738,49},
 {1736,49},
 {1733,48},
 {1730,48},
 {1726,48},
 {1721,48},
 {1714,51},
 {1703,58},
 {1689,69},
 {1669,86},
 {1644,109},
 {1611,138},
 {1566,177},
 {1510,227},
 {1440,297},
 {1355,399},
 {1241,578},
 {1096,868},
 {913,1327},
 {687,2007},
 {454,2950},
 {235,4127},
 {82,5384},
 {39,6548},
 {139,7502},
 {389,8120},
 {743,8338},
 {1142,8262},
 {1547,8059},
 {1929,7816},
 {2296,7543},
 {2658,7243},
 {3016,6923},
 {3374,6588},
 {3731,6245},
 {4087,5896},
 {4441,5547},
 {4788,5202},
 {5125,4866},
 {5448,4544},
 {5752,4242},
 {6029,3965},
 {6270,3725},
 {6482,3514},
 {6658,3340},
 {6801,3197},
 {6915,3083},
 {7006,2993},
 {7079,2920},
 {7140,2859},
 {7190,2809},
 {7230,2769},
 {7260,2740},
 {7283,2717},
 {7300,2700},
 {7311,2689},
 {7320,2680},
 {7327,2673},
 {7334,2666},
 {7340,2660},
 {7344,2656},
 {7346,2654},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {7347,2653},
 {4593,5407},
 {4534,5466},
 {4481,5519},
 {4432,5568},
 {4387,5613},
 {4346,5654},
 {4309,5691},
 {4275,5725},
 {4244,5756},
 {4215,5785},
 {4189,5811},
 {4165,5835},
 {4143,5857},
 {4123,5877},
 {4105,5895},
 {4088,5912},
 {4073,5927},
 {4059,5941},
 {4046,5954},
 {4034,5966},
 {4023,5977},
 {4013,5987},
 {4004,5996},
 {3996,6004},
 {3989,6011},
 {3982,6018},
 {3975,6025},
 {3970,6030},
 {3964,6036},
 {3960,6040},
 {3955,6045},
 {3951,6049},
 {3948,6052},
 {3944,6056},
 {3941,6059},
 {3939,6061},
 {3936,6064},
 {3934,6066},
 {3932,6068},
 {3931,6069},
 {3929,6071},
 {3928,6072},
 {3927,6073},
 {3926,6074},
 {3925,6075},
 {3924,6076},
 {3923,6077},
 {3923,6077},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3922,6078},
 {3923,6077},
 {3923,6077},
 {3923,6077},
 {3924,6076},
 {3924,6076},
 {3925,6075},
 {3925,6075},
 {3926,6074},
 {3926,6074},
 {3927,6073},
 {3927,6073},
 {3928,6072},
 {3929,6071},
 {3929,6071},
 {3930,6070},
 {3930,6070},
 {3931,6069},
 {3932,6068},
 {3933,6067},
 {3933,6067},
 {3934,6066},
 {3935,6065},
 {3935,6065},
};
static void xy_number(const RuntimeApi *api,int y,char axis,uint32_t v,int valid)
{
 char label[12]={axis,'=','-','-',' ',' ',' ',' ',' ',0};
 if(valid) {
  label[2]=(char)('0'+v/1000000);label[3]='.';
  for(unsigned i=0,div=100000;i<4;i++,div/=10)label[4+i]=(char)('0'+v/div%10);
 }
 (void)text(api,180,y,label,0xffff);
}
static void draw_xy(const RuntimeApi *api,const RuntimeSensorReading *f,int32_t error)
{
 int valid=!error && f && f->count>=2 && !(f->flags&RUNTIME_SENSOR_SATURATED) &&
  f->values[0]<=800000 && f->values[1]>0 && f->values[1]<=900000 &&
  f->values[0]+f->values[1]<=1000000;
 (void)text(api,180,28,"CIE 1931",0xffff);
 (void)text(api,180,44,"xy / 2 deg",0x9cf3);
 xy_number(api,70,'x',valid?f->values[0]:0,valid);
 xy_number(api,88,'y',valid?f->values[1]:0,valid);
 (void)text(api,180,116,api->version>=0x10018?"XYZ CAL / RA EST":"EST / UNCAL",0x9cf3);
 (void)text(api,180,144,"Long: next",0x9cf3);
 (void)text(api,2,20,"y",0x9cf3);
 (void)text(api,2,36,"0.8",0x9cf3);
 (void)text(api,18,160,"0     0.4    0.8 x",0x9cf3);
 int mx=valid?(int)(f->values[0]*160/1000000):-20;
 int my=valid?144-(int)(f->values[1]*160/1000000):-20;
 /* Equal x/y scale: 160 pixels per chromaticity unit. Scan-convert the
  * convex locus, using Runtime tiles and no framebuffer or floating point.
  * XYZ -> linear sRGB, clip negatives and normalize for illustrative color;
  * LCD gamut cannot reproduce the full visible locus. */
 RuntimeDisplayRegion region={.x=24,.y=16,.width=132,.height=144};
 if(api->display_stream_begin(&region,sizeof(region)))return;
 for(int y=0;y<144;) {
  if(api->should_stop() || (!painting_page && api->key_pressed && api->key_pressed()))break;
  RuntimeDisplayBuffer buffer;
  if(api->display_stream_acquire(&buffer,sizeof(buffer)))break;
  uint16_t *tile=buffer.pixels;
  int rows=(int)buffer.rows;
  for(int row=0;row<rows;row++) {
   int py=y+row,cy=(144-py)*10000/160,lo=10000,hi=-1;
   for(unsigned i=0,j=80;i<81;j=i++) {
    int ax=locus[j][0],ay=locus[j][1],bx=locus[i][0],by=locus[i][1];
    if((ay>cy)==(by>cy))continue;
    int ix=ax+(bx-ax)*(cy-ay)/(by-ay);
    if(ix<lo)lo=ix;
    if(ix>hi)hi=ix;
   }
   for(int x=0;x<132;x++) {
    int cx=x*10000/160;
    uint16_t pixel=(x%16==0 || py%16==0)?0x2104:0;
    if(cx>=lo && cx<=hi) {
     int z=10000-cx-cy;
     int r=(324*cx-154*cy-50*z)/100;
     int g=(-97*cx+188*cy+4*z)/100;
     int b=(6*cx-20*cy+106*z)/100;
     if(r<0)r=0;
     if(g<0)g=0;
     if(b<0)b=0;
     int peak=r>g?r:g;if(b>peak)peak=b;
     if(peak)pixel=RUNTIME_RGB565(r*255/peak,g*255/peak,b*255/peak);
     if(cx-lo<70 || hi-cx<70)pixel=0xbdf7;
    }
    int dx=x-mx,dy=py-my;
    if(valid && dx>=-4 && dx<=4 && dy>=-4 && dy<=4) {
     if(dx==0 || dy==0)pixel=0;
     else if(dx==1 || dx==-1 || dy==1 || dy==-1)pixel=0xffff;
    }
    tile[row*132+x]=pixel;
   }
  }
  if(api->display_stream_submit(buffer.token,(uint32_t)rows))break;
  y+=rows;
 }
 (void)api->display_stream_end();
}
void spectrum_display_show(const RuntimeApi *api,unsigned page)
{
 if(filter_page(page) && page!=(unsigned)display_page)glass_clear(api);
 if(page==8 || display_page==8 || page==5 || display_page==5 || (page==7 && display_page!=7) || (!page && display_page))held=0;
 display_page=page;
 int replay=held || (api->version>=0x10005 &&
  api->size>=offsetof(RuntimeApi,sensor_cached)+sizeof(api->sensor_cached) && api->sensor_cached);
 replaying=1;
 init_page(api,replay);
 /* Repaint from Runtime's cache even if telemetry already deduplicated it.
  * No acquisition, I2C access, or sampling ownership in the App. */
 replaying=0;
 if(!ready || !replay)return;
 /* An explicit page change must paint even while the long-press key is down. */
 painting_page=1;
 for(uint32_t kind=1;kind<=6;kind++) {
  if(api->should_stop())break;
  RuntimeSensorReading frame;
  int32_t e;
  if(held) {frame=held_frames[kind-1];e=held_errors[kind-1];}
  else e=api->sensor_cached(kind,&frame,sizeof(frame));
  replaying=held;
  if(kind==RUNTIME_SENSOR_SPECTRAL)spectrum_display_update(api,e?0:&frame,e);
  else spectrum_display_metric(api,kind,e?0:&frame,e);
  replaying=0;
 }
 painting_page=0;
 if(!api->should_stop() && held && display_page)(void)text(api,display_page==7?202:display_page==1?180:252,(display_page==2 || display_page==7)?6:154,"HOLD",0xffe0);
}

static void draw_hold_marker(const RuntimeApi *api)
{
 if(display_page)return;
 const char *status="实时";
 if(held)status=hold_collecting && !hold_window_ready?"采样中":
                 hold_mode==HOLD_MAX?"最大值":hold_mode==HOLD_MIN?"最小值":"平均值";
 ui_center_field(api,160,156,held?status:"波长 nm   AVG 1s",held?UI_GOLD:UI_MUTED,12,144);
}

static void hold_add(HoldStat *stat,int64_t value)
{
 if(!stat->count || value<stat->min)stat->min=value;
 if(!stat->count || value>stat->max)stat->max=value;
 stat->sum+=value;
 stat->count++;
}

static int64_t hold_value(const HoldStat *stat)
{
 if(!stat->count)return 0;
 if(hold_mode==HOLD_MAX)return stat->max;
 if(hold_mode==HOLD_MIN)return stat->min;
 /* The 3 s window has fewer than 65536 samples. Divide in two
  * 16-bit steps using native RV32 division in the freestanding App. */
 uint64_t magnitude=stat->sum<0?(uint64_t)-stat->sum:(uint64_t)stat->sum;
 uint32_t high=(uint32_t)(magnitude>>16);
 uint32_t low=((high%stat->count)<<16)|(uint16_t)magnitude;
 uint32_t mean=((high/stat->count)<<16)+low/stat->count;
 return stat->sum<0?-(int64_t)mean:mean;
}

static void hold_result(RuntimeSensorReading *frame)
{
 if(!hold_channels[0].count)return;
 frame->count=18;
 for(unsigned i=0;i<18;i++)frame->values[i]=(uint32_t)hold_value(&hold_channels[i]);
}

static void hold_sample(const RuntimeApi *api,uint32_t kind,const RuntimeSensorReading *f)
{
 if(!f->count || (f->flags&RUNTIME_SENSOR_SATURATED))return;
 if(kind==RUNTIME_SENSOR_SPECTRAL && f->count==18) {
  RuntimeSpectrum spectrum;
  if(api->version>=0x1001f && api->spectrum_cached &&
     !api->spectrum_cached(&spectrum,sizeof(spectrum)) && spectrum.valid && spectrum.timestamp_ms==f->timestamp_ms && hold_spd_count<65535) {
   for(unsigned i=0;i<51;i++){unsigned v=spectrum.values[i*8];CnnHold *h=&hold_spd[i];
    if(!hold_spd_count || v<h->min)h->min=(uint16_t)v;
    if(!hold_spd_count || v>h->max)h->max=(uint16_t)v;
    h->sum+=v;}
   hold_spd_count++;
  }
  for(unsigned i=0;i<18;i++)
   hold_add(&hold_channels[i],f->values[i]>UINT16_MAX?UINT16_MAX:f->values[i]);
 } else if(kind==RUNTIME_SENSOR_ILLUMINANCE)hold_add(&hold_lux,f->values[0]);
 else if(kind==RUNTIME_SENSOR_UV)hold_add(&hold_uv,f->values[0]);
 else if(kind==RUNTIME_SENSOR_COLOR) {
  if(f->count>=3 && f->values[2] && f->values[2]<100000)hold_add(&hold_cct,f->values[2]);
  int32_t ra=(int32_t)f->values[5];
  if(f->count>=6 && f->values[5]!=UINT32_MAX && ra>=-1000000 && ra<=1000000) {
   hold_add(&hold_ra,ra);
   hold_ra_flags|=f->flags&RUNTIME_SENSOR_CRI_DIAGNOSTIC;
  }
 }
}

static void draw_hold_result(const RuntimeApi *api)
{
 RuntimeSensorReading frame={0};
 hold_result(&frame);
 replaying=painting_page=1;
 spectrum_display_update(api,&frame,frame.count?0:RUNTIME_SENSOR_UNAVAILABLE);
 frame=(RuntimeSensorReading){.count=hold_lux.count?1:0,.values={(uint32_t)hold_value(&hold_lux)}};
 spectrum_display_metric(api,RUNTIME_SENSOR_ILLUMINANCE,&frame,0);
 frame=(RuntimeSensorReading){.count=hold_cct.count || hold_ra.count?6:0,.flags=hold_ra_flags,
  .values={1,1,(uint32_t)hold_value(&hold_cct),0,0,hold_ra.count?(uint32_t)hold_value(&hold_ra):UINT32_MAX}};
 spectrum_display_metric(api,RUNTIME_SENSOR_COLOR,&frame,0);
 frame=(RuntimeSensorReading){.count=hold_uv.count?1:0,.values={(uint32_t)hold_value(&hold_uv)}};
 spectrum_display_metric(api,RUNTIME_SENSOR_UV,&frame,0);
 replaying=painting_page=0;
}

void spectrum_hold_poll(const RuntimeApi *api,uint32_t now)
{
 if(!hold_collecting || hold_window_ready)return;
 RuntimeSettings preferences=app_preferences(api);
 if(api->version>=0x10005 &&
    api->size>=offsetof(RuntimeApi,sensor_cached)+sizeof(api->sensor_cached) && api->sensor_cached) {
  for(uint32_t kind=1;kind<=6;kind++) {
   if(kind==RUNTIME_SENSOR_ALS || (kind==RUNTIME_SENSOR_UV && !runtime_has_uv(api)))continue;
   if(kind==RUNTIME_SENSOR_ILLUMINANCE && api->version>=0x10018 &&
      (api->capabilities&RUNTIME_CAP_SPECTRAL))continue;
   RuntimeSensorReading frame;
   unsigned mask=1U<<kind;
   if(api->sensor_cached(kind,&frame,sizeof(frame)) || frame.timestamp_ms-hold_started_at>=preferences.hold_window_ms ||
      ((hold_seen&mask) && frame.timestamp_ms==hold_stamps[kind]))continue;
   hold_stamps[kind]=frame.timestamp_ms;
   hold_seen|=mask;
   hold_sample(api,kind,&frame);
   if(kind==RUNTIME_SENSOR_COLOR && frame.count>=13 && frame.values[12] &&
      frame.values[11]!=UINT32_MAX && !(frame.flags&RUNTIME_SENSOR_SATURATED))
    hold_add(&hold_lux,frame.values[11]);
  }
 }
 hold_window_ready=now-hold_started_at>=preferences.hold_window_ms;
 if(!held)return;
 int visible=hold_window_ready || ((now-hold_locked_at)/HOLD_BLINK_HALF_PERIOD_MS)%2==0;
 if(hold_window_ready || visible!=hold_marker_visible) {
  hold_marker_visible=visible;
  draw_hold_marker(api);
 }
 if(hold_window_ready)draw_hold_result(api);
}

int spectrum_hold_cycle(const RuntimeApi *api)
{
 if(!held || !hold_collecting)return 0;
 if(hold_window_ready) {
  hold_mode=(hold_mode+1)%3;
  draw_hold_marker(api);
  draw_hold_result(api);
 }
 return 1;
}

void spectrum_display_glass_reference(const RuntimeApi *api)
{if(filter_page(display_page))glass_reset(api);}

void spectrum_display_toggle_hold(const RuntimeApi *api)
{
 if(filter_page(display_page)){glass_click(api);return;}
 if(display_page==METER_PAGE){meter_iso_change(api,0);return;}
 if(display_page==8){held=!held;(void)text(api,100,3,held?"HOLD":"    ",0xffe0);return;}
 if(!display_page && held) {
  spectrum_hold_cancel();
  held=0;
 } else held=!held;
 if(held) {
  if(hold_collecting) {
   hold_locked_at=api->millis();
   hold_marker_visible=1;
  }
  draw_hold_marker(api);
  if(hold_collecting && hold_window_ready)draw_hold_result(api);
 } else spectrum_display_show(api,(unsigned)display_page);
}

int spectrum_display_is_held(void) {return held;}

/* Plant page: photon spectrum, three PAR fractions and engineering estimates.
 * Uses DMA leases; only one compact cache is added to App static RAM. */
static uint32_t plant_stamp,plant_hash;
static int plant_seen,plant_painted,plant_uv_seen;
static uint32_t plant_uv_value;
static uint32_t plant_metrics[9];
static void plant_num(char *s,uint32_t v,unsigned decimals)
{
 if(v==UINT32_MAX){s[0]='-';s[1]='-';s[2]=0;return;}
 unsigned divisor=decimals==1?100:decimals==2?10:1;
 v=v/divisor+(v%divisor>=((divisor+1)/2));unsigned base=decimals==1?10:decimals==2?100:1000;
 char digits[12];unsigned n=0,whole=v/base;do{digits[n++]=(char)('0'+whole%10);whole/=10;}while(whole);
 unsigned j=0;while(n)s[j++]=digits[--n];s[j++]='.';
 while(base>1){base/=10;s[j++]=(char)('0'+v/base%10);}s[j]=0;
}

/* Keep metric titles left of x232: radio status owns x232..266/y4..20. */
static void plant_init(const RuntimeApi *a)
{
 plant_seen=plant_painted=plant_uv_seen=0;plant_stamp=plant_hash=0;plant_uv_value=UINT32_MAX;
 for(unsigned i=0;i<9;i++)plant_metrics[i]=UINT32_MAX;
 (void)text(a,16,3,"PPFD",0x9cf3);(void)text(a,134,3,"DLI12",0x9cf3);
 (void)draw_battery(a,0);
 (void)ui_field(a,16,17,"--",0xa7f3,32,112);
 (void)ui_field(a,134,17,"--",0xa7f3,32,70);
 if(runtime_has_uv(a)) {
  (void)text(a,212,3,"UV",0x9cf3);
  (void)ui_field(a,212,22,"--",0xcbbf,24,92);
 }
 (void)text(a,16,120,"380",0x9cf3);(void)text(a,136,120,"nm",0x9cf3);(void)text(a,280,120,"780",0x9cf3);
}
/* Same shape-preserving Hermite tangents as the spectrum page, through
 * all101 native4nm photon knots. Reuse the existing geometry scratch; no
 * extra static framebuffer. Spatial AA changes display only, never metrics. */
static void plant_geometry(const RuntimePlant *p,int valid)
{
 int level[101],slope[100],m[101];uint32_t peak=0;
 for(unsigned i=0;i<101;i++){uint32_t v=(uint32_t)p->spectrum.values[i*4]*(380+i*4);if(v>peak)peak=v;}
 for(unsigned i=0;i<101;i++)level[i]=valid&&peak?(int)(((uint32_t)p->spectrum.values[i*4]*(380+i*4)/256)* (60*256U)/(peak/256+1)):0;
 for(unsigned i=0;i<100;i++)slope[i]=(level[i+1]-level[i])/4;
 m[0]=cnn_endpoint(slope[0],slope[1]);m[100]=cnn_endpoint(slope[99],slope[98]);
 for(unsigned i=1;i<100;i++)m[i]=cnn_tangent(slope[i-1],slope[i]);
 for(unsigned x=0;x<288;x++)for(unsigned k=0;k<4;k++){
  int pos=((int)(x*4+k)*400*256-384)/(287*4);if(pos<0)pos=0;if(pos>400*256)pos=400*256;
  unsigned i=(unsigned)pos/1024;if(i>99)i=99;int t=(pos-(int)i*1024)*4;
  int a=2*level[i]-2*level[i+1]+4*(m[i]+m[i+1]);
  int b=-3*level[i]+3*level[i+1]-4*(2*m[i]+m[i+1]);
  int value=(((a*t/4096+b)*t/4096+4*m[i])*t/4096)+level[i];
  int lo=level[i]<level[i+1]?level[i]:level[i+1],hi=level[i]>level[i+1]?level[i]:level[i+1];
  if(value<lo)value=lo;
  if(value>hi)value=hi;
  stroke_center[x*4+k]=(uint16_t)(61*256-value);
 }
}
static int plant_graph(const RuntimeApi *a,const RuntimePlant *p,int valid)
{
 plant_geometry(p,valid);
 RuntimeDisplayRegion region={.x=16,.y=54,.width=288,.height=62};
 if(a->display_stream_begin(&region,sizeof(region)))return -1;
 unsigned row=0;int ok=1;
 while(row<62){
  if(a->should_stop()){ok=0;break;}
  RuntimeDisplayBuffer b;if(a->display_stream_acquire(&b,sizeof(b))){ok=0;break;}
  unsigned rows=b.rows<62-row?b.rows:62-row;
  for(unsigned y=0;y<rows;y++)for(unsigned x=0;x<288;x++){
   unsigned yy=row+y,fill=0,line=0;
   for(unsigned k=0;k<4;k++){
    int delta=(int)(yy*256+128)-(int)stroke_center[x*4+k];
    fill+=delta<=0?0:delta>=256?256:(unsigned)delta;
    int d=delta<0?-delta:delta;line+=d>=256?0:256-(unsigned)d;
   }
   uint16_t bg=yy==61 || yy==20 || yy==40?0x18e3:0;
   uint16_t full=color(380+x*400/287);
   uint16_t c=valid?blend(bg,full,fill/8):bg;
   if(valid)c=blend(c,full,line/4);
   b.pixels[y*b.stride+x]=c;
  }
  if(a->display_stream_submit(b.token,rows)){ok=0;break;}row+=rows;
 }
 if(a->display_stream_end() || !ok)return -1;
 return 0;
}
static int plant_bar(const RuntimeApi *a,const uint32_t share[3],int valid)
{
 RuntimeDisplayRegion region={.x=16,.y=134,.width=288,.height=2};
 if(a->display_stream_begin(&region,sizeof(region)))return -1;
 RuntimeDisplayBuffer b;int result=-1;
 if(!a->display_stream_acquire(&b,sizeof(b))){
  unsigned first=288*share[0]/1000,second=288*(share[0]+share[1])/1000;
  for(unsigned y=0;y<2;y++)for(unsigned x=0;x<288;x++)b.pixels[y*b.stride+x]=valid?(x<first?0x4bff:x<second?0x3d8f:0xfaaa):0;
  result=a->display_stream_submit(b.token,2);
 }
 if(a->display_stream_end())result=-1;
 return result;
}
/* Relative sensor signal only: normalize to18x/400ms; no UVI or invented
 * UVA/UVB W/m2 conversion. This is not the daylight-only UV model. */
static int plant_uv_draw(const RuntimeApi *a)
{
 RuntimeSensorReading f;uint32_t value=UINT32_MAX;
 int e=a->sensor_cached?a->sensor_cached(RUNTIME_SENSOR_UV,&f,sizeof(f)):RUNTIME_SENSOR_UNAVAILABLE;
 if(e==RUNTIME_SENSOR_BUSY)return 0;
 if(!e && f.count && !(f.flags&RUNTIME_SENSOR_SATURATED) && f.values[0]<=0xfffffU &&
    (uint32_t)(a->millis()-f.timestamp_ms)<=5000U){
  unsigned gain=f.gain_milli/1000,ms=f.integration_us/1000;
  unsigned exposure=gain<=18 && ms<=400?gain*ms:0;
  if(exposure && 7200U%exposure==0 && 7200U/exposure<=288)value=f.values[0]*(7200U/exposure);
 }
 if(plant_uv_seen && plant_uv_value==value)return 0;
 char s[16];if(value==UINT32_MAX){s[0]='-';s[1]='-';s[2]=0;}else *number(s,value)=0;
 int r=ui_field(a,212,22,s,0xcbbf,24,92);
 if(r==DISPLAY_INVALID)r=ui_field(a,212,22,s,0xcbbf,20,92);
 if(r==DISPLAY_INVALID)r=ui_field(a,212,22,s,0xcbbf,16,92);
 if(!r){plant_uv_seen=1;plant_uv_value=value;}
 return r;
}
static void plant_draw(const RuntimeApi *a)
{
 if(!ready || held || a->should_stop() || (a->key_pressed && a->key_pressed()))return;
 RuntimePlant next;
 if(a->version<0x10021 || a->size<offsetof(RuntimeApi,plant_cached)+sizeof(a->plant_cached) || !a->plant_cached)return;
 int32_t e=a->plant_cached(&next,sizeof(next));if(e==RUNTIME_SENSOR_BUSY)return;
 if(e){next=(RuntimePlant){0};next.spectrum.timestamp_ms=UINT32_MAX;}
 if(runtime_has_uv(a) && plant_uv_draw(a))return;
 if(plant_seen && plant_stamp==next.spectrum.timestamp_ms)return;
 int shape=next.valid&RUNTIME_PLANT_SHAPE,absolute=next.valid&RUNTIME_PLANT_ABSOLUTE;
 uint32_t values[9]={absolute?next.ppfd_milli:UINT32_MAX,absolute?next.dli12_milli:UINT32_MAX,
  shape?next.blue_permille:UINT32_MAX,shape?next.green_permille:UINT32_MAX,shape?next.red_permille:UINT32_MAX,
  absolute?next.eppfd_milli:UINT32_MAX,absolute?next.fr_milli:UINT32_MAX,shape?next.rb_milli:UINT32_MAX,(uint32_t)shape};
 char number_buf[16],buf[24];
 for(unsigned k=0;k<2;k++)if(!plant_painted || values[k]!=plant_metrics[k]){
  plant_num(number_buf,values[k],1);
  unsigned x=k?134:16,width=k?70:112;
  int r=ui_field(a,x,17,number_buf,0xa7f3,32,width);
  if(r==DISPLAY_INVALID)r=ui_field(a,x,17,number_buf,0xa7f3,24,width);
  if(r)return;
 }
 if(!plant_painted || plant_hash!=next.spectrum.shape_hash || values[8]!=plant_metrics[8])
  if(plant_graph(a,&next,shape))return;
 uint32_t share[3]={next.blue_permille,next.green_permille,next.red_permille};
 if(!plant_painted || values[2]!=plant_metrics[2] || values[3]!=plant_metrics[3] || values[4]!=plant_metrics[4])
  if(plant_bar(a,share,shape))return;
 const uint16_t colors[3]={0x7bff,0x87f0,0xfb8e};
 for(unsigned k=0;k<3;k++)if(!plant_painted || values[k+2]!=plant_metrics[k+2]){
  buf[0]="BGR"[k];buf[1]=' ';unsigned j=2;
  plant_num(number_buf,shape?share[k]*100:UINT32_MAX,1);
  for(unsigned z=0;number_buf[z];z++)buf[j++]=number_buf[z];
  if(shape)buf[j++]='%';
  while(j<15)buf[j++]=' ';
  buf[j]=0;
  if(text(a,16+98*k,139,buf,colors[k]))return;
 }
 const char *names[3]={"ePPFD ","FR ","R:B "};
 for(unsigned k=0;k<3;k++)if(!plant_painted || values[k+5]!=plant_metrics[k+5]){
  unsigned j=0;const char *prefix=names[k];while(*prefix)buf[j++]=*prefix++;
  plant_num(number_buf,values[k+5],k==2?2:1);
  for(unsigned z=0;number_buf[z];z++)buf[j++]=number_buf[z];
  while(j<16)buf[j++]=' ';
  buf[j]=0;
  if(text(a,16+100*k,155,buf,0xbdf7))return;
 }
 for(unsigned k=0;k<9;k++)plant_metrics[k]=values[k];
 plant_painted=plant_seen=1;plant_stamp=next.spectrum.timestamp_ms;plant_hash=next.spectrum.shape_hash;
}
