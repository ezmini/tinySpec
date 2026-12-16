#include "sensor_telemetry.h"
#include <stddef.h>
#include "spectrum_display.h"
static char *text(char *p,const char *s) {while(*s) *p++=*s++; return p;}
static char *number(char *p,uint32_t n)
{
 char digits[10]; unsigned count=0;
 do {digits[count++]=(char)('0'+n%10); n/=10;} while(n);
 while(count) *p++=digits[--count];
 return p;
}
static void publish(const RuntimeApi *api,uint32_t kind,const RuntimeSensorReading *frame,int32_t e)
{
 if(api->should_stop() || e==RUNTIME_SENSOR_STOPPED)return;
 if(kind==1)spectrum_display_update(api,e?0:frame,e);
 else spectrum_display_metric(api,kind,e?0:frame,e);
 /* Bounded JSON event: at most 18 uint32 values; no libc or heap needed. */
 char bytes[512],*p=text(bytes,"{\"type\":\"tinyspec.sensor\",\"version\":1,\"kind\":");
 p=number(p,kind); p=text(p,",\"error\":");
 if(e<0) {*p++='-'; p=number(p,(uint32_t)-e);} else p=number(p,(uint32_t)e);
 if(!e) {
  p=text(p,",\"timestamp_ms\":"); p=number(p,frame->timestamp_ms);
  p=text(p,",\"integration_us\":"); p=number(p,frame->integration_us);
  p=text(p,",\"gain_milli\":"); p=number(p,frame->gain_milli);
  p=text(p,",\"flags\":"); p=number(p,frame->flags);
  p=text(p,",\"values\":[");
  for(uint32_t i=0;i<frame->count && i<18;i++) {if(i) *p++=','; p=number(p,frame->values[i]);}
  *p++=']';
 }
 *p++='}'; api->log(bytes,(uint32_t)(p-bytes));
}

void sensor_telemetry_poll(const RuntimeApi *api,unsigned page,int usb)
{
 static uint32_t timestamp[6],seen;
 static uint32_t power_at;
 static int power_seen;
 if(api->version>=0x10007 && api->size>=offsetof(RuntimeApi,power_read)+sizeof(api->power_read) &&
    api->power_read && api->millis && !api->should_stop()) {
  uint32_t now=api->millis();
  if(!power_seen || (uint32_t)(now-power_at)>=1000) {
   RuntimePowerReading power;
   int32_t e=api->power_read(&power,sizeof(power));
   if(e!=RUNTIME_SENSOR_BUSY) {
    power_seen=1;power_at=now;
    if(e!=RUNTIME_SENSOR_STOPPED)spectrum_display_power(api,e?0:&power);
   }
  }
 }
 static int32_t error[6];
 if(api->version<0x10005 || api->size<offsetof(RuntimeApi,sensor_cached)+sizeof(api->sensor_cached) || !api->sensor_cached)return;
 for(uint32_t kind=1;kind<=6;kind++) {
  if(api->should_stop() || (api->key_pressed && api->key_pressed()))return;
  /* The filter pages already take their own coherent snapshots. */
  if(!usb) {
   if(filter_page(page))continue;
   if(kind!=RUNTIME_SENSOR_COLOR && !(page==0 && kind==RUNTIME_SENSOR_SPECTRAL))continue;
  }
  if(!runtime_has_uv(api) &&
     (kind==RUNTIME_SENSOR_UV || kind==RUNTIME_SENSOR_ALS || kind==RUNTIME_SENSOR_ILLUMINANCE))continue;
  RuntimeSensorReading frame;
  int32_t e=api->sensor_cached(kind,&frame,sizeof(frame));
  if(e==RUNTIME_SENSOR_STOPPED)return;
  if(e==RUNTIME_SENSOR_BUSY)continue;
  unsigned i=kind-1,mask=1U<<i;
  if((seen&mask) && error[i]==e && (e || timestamp[i]==frame.timestamp_ms))continue;
  seen|=mask;error[i]=e;
  if(!e)timestamp[i]=frame.timestamp_ms;
  if(usb)publish(api,kind,e?0:&frame,e);
  else if(kind==RUNTIME_SENSOR_SPECTRAL)spectrum_display_update(api,e?0:&frame,e);
  else spectrum_display_metric(api,kind,e?0:&frame,e);
 }
}
