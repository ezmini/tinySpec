#include "auto_backlight.h"
#include <stddef.h>


/* Linear interpolation in millilux / PWM permille. Keep dark rooms readable. */
static uint32_t brightness(uint32_t millilux)
{
 static const uint32_t lux[]={0,10000,100000,500000,2000000,10000000};
 static const uint16_t pwm[]={40,60,125,250,500,1000};
 for(unsigned i=1;i<sizeof(lux)/sizeof(lux[0]);i++)
  if(millilux<lux[i])
   return pwm[i-1]+(millilux-lux[i-1])*(pwm[i]-pwm[i-1])/(lux[i]-lux[i-1]);
 return 1000;
}
static uint32_t current,target,last_step,last_poll;
static int enabled;
int auto_backlight_can_blank(void) {return enabled;}
int auto_backlight_screen_off(const RuntimeApi *api)
{
 if(!enabled)return 0;
 /* Fade gives immediate feedback that the standby gesture was accepted. */
 for(unsigned step=1;step<=10;step++) {
  if(api->should_stop())return 0;
  unsigned remaining=10-step;
  if(api->display_set_backlight(current*remaining*remaining/100)!=DISPLAY_OK) {
   (void)api->display_set_backlight(current);
   return 0;
  }
  api->sleep_ms(25);
 }
 return 1;
}
void auto_backlight_screen_on(const RuntimeApi *api)
{
 (void)api->display_set_backlight(current);
}
void auto_backlight_init(const RuntimeApi *api)
{
 enabled=api->version>=0x1000c &&
  api->size>=offsetof(RuntimeApi,display_set_backlight)+sizeof(api->display_set_backlight) &&
  api->display_set_backlight && api->sensor_cached && api->millis;
 current=target=125;
 if(enabled) {
  last_step=last_poll=api->millis();
  if(!api->should_stop()) (void)api->display_set_backlight(current);
 }
}
/* Only the LTR390 ALS channel controls the ambient brightness target. */
static uint32_t ambient(const RuntimeApi *api,uint32_t now)
{
 RuntimeSensorReading frame;
 if(!runtime_has_uv(api) ||
    api->sensor_cached(RUNTIME_SENSOR_ILLUMINANCE,&frame,sizeof(frame)) ||
    frame.sensor!=RUNTIME_SENSOR_ILLUMINANCE || !frame.count ||
    now-frame.timestamp_ms>1500U)return UINT32_MAX;
 return (frame.flags&RUNTIME_SENSOR_SATURATED)?10000000U:frame.values[0];
}
/* Adaptive dimming affects only backlight PWM. The idle timeout and
 * measurement cadence are independent of this display activity timer. */
void auto_backlight_poll(const RuntimeApi *api,int battery_only,uint32_t idle_ms)
{
 static uint32_t baseline,changed_at;
 static int have_lux,dimmed;
 if(!enabled || api->should_stop())return;
 uint32_t now=api->millis();
 static unsigned falling;
 if(now-last_poll>=200U) {
  last_poll=now;
  uint32_t lux=ambient(api,now);
  if(lux!=UINT32_MAX) {
   uint32_t change=lux>baseline?lux-baseline:baseline-lux;
   if(!have_lux || change>baseline/8+500U) {
    changed_at=now;baseline=lux;have_lux=1;
   }
   uint32_t next=brightness(lux);
   unsigned band=4U+target/40U;
   /* Require sustained darkness before fading down. */
   if(next+band<target) {
    if(falling<3)falling++;
    if(falling>=3)target=next;
   } else {
    falling=0;
    if(next>target+band)target=next;
   }
  } else falling=0;
 }
 uint32_t quiet=now-changed_at;
 if(quiet>idle_ms)quiet=idle_ms;
 int dim=battery_only && quiet>=30000U;
 uint32_t desired=target;
 if(dim && target>35) {
  desired=target*(quiet>=90000U?40U:65U)/100U;
  if(desired<35)desired=35;
 }
 if(dim)dimmed=1;
 if(current==desired){if(!dim)dimmed=0;return;}
 if(now-last_step<25U)return;
 last_step=now;
 uint32_t delta=desired>current?desired-current:current-desired;
 uint32_t step=dimmed && !dim?(delta+2)/3:
               desired>current?(delta+6)/7:(delta+19)/20;
 uint32_t next=desired>current?current+step:current-step;
 if(api->display_set_backlight(next)==DISPLAY_OK)current=next;
}
