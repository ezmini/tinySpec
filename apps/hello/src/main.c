#include "runtime_api.h"
#include "self_check.h"
#include "sensor_telemetry.h"
#include "spectrum_display.h"
#include "auto_backlight.h"
#include <stddef.h>
#include "app_preferences.h"
#define MULTI_CLICK_GAP_MS 350U
#define GLASS_DOUBLE_CLICK_GAP_MS 450U
#define STANDBY_CLICK_GAP_MS 650U
#define PAGE_LONG_PRESS_MS 800U
#define STANDBY_LONG_PRESS_MS 1500U
static void focus_page(const RuntimeApi *api,unsigned page)
{
 if(api->version>=0x10021 && api->size>=offsetof(RuntimeApi,plant_focus)+sizeof(api->plant_focus) && api->plant_focus)api->plant_focus(page==8);
 if(api->version>=0x10012 &&
    api->size>=offsetof(RuntimeApi,flicker_focus)+sizeof(api->flicker_focus) && api->flicker_focus)
  api->flicker_focus(page==5);
}
/* Runtime accepts start_page 0..8 only. Keep v112 storage IDs stable when changing navigation order. */
static const unsigned pages[]={0,GLASS_PAGE,METER_PAGE,UV_FILTER_PAGE};
static unsigned restored_page(unsigned wake,unsigned start)
{
 if(filter_page(wake) || wake==METER_PAGE)return wake;
 return start<4?pages[start]:0;
}
static void remember_page(const RuntimeApi *api,unsigned page)
{
 if(!app_preferences_supported(api))return;
 RuntimeSettings settings;
 if(api->settings_control(SETTINGS_READ,&settings,sizeof(settings)) || !runtime_settings_valid(&settings))return;
 for(unsigned i=0;i<4;i++)if(pages[i]==page && settings.start_page!=i) {
  settings.start_page=i;
  (void)api->settings_control(SETTINGS_WRITE,&settings,sizeof(settings));
  break;
 }
}
int app_main(const RuntimeApi *api)
{
 static const char ok[] = "tinySpec hello: data/bss OK";
 static const char bad[] = "tinySpec hello: data/bss FAILED";
 if (!self_check()) { api->log(bad, sizeof(bad)-1); return 1; }
 api->log(ok, sizeof(ok)-1);
 int has_sleep_state=api->version>=0x10010 &&
  api->size>=offsetof(RuntimeApi,save_sleep_state)+sizeof(api->save_sleep_state);
 unsigned page=has_sleep_state && api->take_sleep_state?api->take_sleep_state():0;
 RuntimeSettings preferences=app_preferences(api);
 page=restored_page(page,preferences.start_page);
 focus_page(api,page);
 if(has_sleep_state && api->save_sleep_state)api->save_sleep_state(page);
 spectrum_display_init(api,page);
 auto_backlight_init(api);
 uint32_t pressed_at=0;
 uint32_t last_activity=api->millis(),settings_at=last_activity;
 int holding=0,long_press=0,pending_click=0,combo=0,double_click=0,recent_click=0;
 int screen_off=0;
 int charging_view=0,charging_first=0,charging_dismissed=0,charging_wait_release=0;
 uint32_t released_at=0,power_at=last_activity-250U,telemetry_at=last_activity-100U;
 RuntimePowerReading power={0};
 int power_known=0;
 while (!api->should_stop()) {
  if(api->millis()-settings_at>=500U) {
   preferences=app_preferences(api);
   settings_at=api->millis();
  }

  uint32_t sampled_at=api->millis();
  /* On older Runtime APIs, preserve USB host availability without dimming. */
  if(sampled_at-power_at>=100U) {
   power_at=sampled_at;
   power_known=api->power_read && api->power_read(&power,sizeof(power))==0;
  }
  int powered=power_known && (power.flags&RUNTIME_POWER_USB);
  if(!screen_off)auto_backlight_poll(api,power_known && !powered,
      api->key_pressed()?0:sampled_at-last_activity);
  if(power_known && (power.flags&RUNTIME_POWER_USB_HOST) && !auto_backlight_can_blank())last_activity=sampled_at;
  if(power_known && !powered)charging_dismissed=0;
  if(charging_view && power_known && !powered) {
   charging_view=0;focus_page(api,page);
   if(!screen_off)spectrum_display_show(api,page);
  }
  if(charging_wait_release) {
   if(api->key_pressed())goto poll_services;
   charging_wait_release=0;
  }
  if(!screen_off && charging_view) {
   if(api->key_pressed()) {
    charging_view=0;charging_dismissed=charging_wait_release=1;
    holding=long_press=pending_click=combo=double_click=recent_click=0;
    focus_page(api,page);spectrum_display_show(api,page);last_activity=sampled_at;
    goto poll_services;
   }
   if(preferences.idle_timeout_s && (uint32_t)(sampled_at-last_activity)>=preferences.idle_timeout_s*1000U)goto idle_standby;
   goto poll_services;
  }
  /* A page-switch press still belongs to navigation until the key is released. */
  if(!screen_off && !charging_dismissed && powered && (power.flags&RUNTIME_POWER_CHARGING) &&
     !spectrum_display_is_held() && api->display_draw && (api->capabilities&RUNTIME_CAP_DISPLAY) &&
     !api->key_pressed()) {
   charging_view=charging_first=1;holding=long_press=pending_click=combo=double_click=recent_click=0;
   focus_page(api,0);last_activity=sampled_at;goto poll_services;
  }
  if(screen_off) {
   if(!api->key_pressed())holding=0;
   else if(!holding) {
    auto_backlight_screen_on(api);
    screen_off=0;
    holding=long_press=1;
    last_activity=sampled_at;
   }
   /* A blanked USB session ends as soon as VBUS is removed. */
   if(screen_off && power_known && !powered)goto idle_standby;
   last_activity=sampled_at;
   goto poll_services;
  }
  if(api->key_pressed()) {
   last_activity=sampled_at;
   if(!holding) {
    holding=1;long_press=0;pressed_at=sampled_at;
    /* Single/double clicks settle promptly; standby remembers the first
     * release independently, even after its single click has executed. */
    double_click=(filter_page(page)?recent_click:pending_click) &&
     (uint32_t)(sampled_at-released_at)<=(filter_page(page)?GLASS_DOUBLE_CLICK_GAP_MS:MULTI_CLICK_GAP_MS);
    combo=recent_click && (uint32_t)(sampled_at-released_at)<=STANDBY_CLICK_GAP_MS;
    recent_click=0;
    if(pending_click && !combo) {
     spectrum_display_toggle_hold(api);
    }
    pending_click=0;
    if(page==0 && !combo)spectrum_hold_begin(sampled_at);
   }
   uint32_t long_press_ms=combo?STANDBY_LONG_PRESS_MS:PAGE_LONG_PRESS_MS;
   if(!long_press && (uint32_t)(sampled_at-pressed_at)>=long_press_ms) {
    long_press=1;
    if(combo) {
     spectrum_hold_cancel();
     if(powered && auto_backlight_screen_off(api)) {
      screen_off=1;
      goto poll_services;
     }
     int32_t result=api->standby();
     if(result==1 || api->should_stop())break;
     if(result<0) {static const char error[]="standby failed";api->log(error,sizeof(error)-1);}
     spectrum_display_show(api,page);
     last_activity=api->millis();
    } else {
     spectrum_hold_cancel();
     switch(page) {
      case 0:page=GLASS_PAGE;break;
      case GLASS_PAGE:page=UV_FILTER_PAGE;break;
      case UV_FILTER_PAGE:page=METER_PAGE;break;
      default:page=0;break;
     }
     focus_page(api,page);
     if(has_sleep_state && api->save_sleep_state)api->save_sleep_state(page);
     remember_page(api,page);
     spectrum_display_show(api,page);
    }
   }
   api->sleep_ms(filter_page(page)?5:20);
   continue;
  }
  if(holding) {
   last_activity=sampled_at;
   if(!long_press && (uint32_t)(sampled_at-pressed_at)>=(filter_page(page)?20U:30U)) {
    if(double_click) {
     if(filter_page(page))spectrum_display_glass_reference(api);
     else if(page==METER_PAGE)meter_iso_change(api,1);
     else if(!spectrum_hold_cycle(api))spectrum_hold_cancel();
    }
    else if(filter_page(page)) {
     /* Immediate release feedback; a later second click still restarts. */
     recent_click=1;released_at=sampled_at;pending_click=0;
     spectrum_display_toggle_hold(api);
    } else {pending_click=recent_click=1;released_at=sampled_at;}
   } else if(!long_press && combo) {
    /* A bounced second press does not consume the first valid click. */
    pending_click=filter_page(page)?0:double_click;recent_click=1;
   } else if(!long_press && page==0 && !pending_click) {
    spectrum_hold_abort_pending();
   }
  }
  holding=0;
  if(pending_click && (uint32_t)(sampled_at-released_at)>MULTI_CLICK_GAP_MS) {
   pending_click=0;
   spectrum_display_toggle_hold(api);
  }
  if(preferences.idle_timeout_s && (uint32_t)(sampled_at-last_activity)>=preferences.idle_timeout_s*1000U) {
idle_standby:
   spectrum_hold_cancel();
   if(powered && auto_backlight_screen_off(api)) {
    screen_off=1;
    goto poll_services;
   }
   int32_t result=api->standby();
   if(result==1 || api->should_stop()) break;
   if(result<0) {static const char error[]="standby failed"; api->log(error,sizeof(error)-1);}
   spectrum_display_show(api,page);
   /* A cancelled/failed attempt gets a fresh timeout, avoiding retries
    * on every loop while keeping cooperative STOP handling intact. */
   last_activity=api->millis();
  }
poll_services:
  if(charging_view) {
   /* Runtime acquisition and USB management keep running; avoid measurement
    * page painters overwriting the charging overlay. */
   if(!screen_off)spectrum_display_charging(api,&power,power_known,sampled_at,charging_first);
   charging_first=0;api->sleep_ms(5);continue;
  }
  if(recent_click && api->millis()-released_at>STANDBY_CLICK_GAP_MS)recent_click=0;
  if(page==0 && !screen_off)spectrum_hold_poll(api,api->millis());
  /* Runtime owns acquisition. Sleeping between cache checks saves wakeups
   * without tying key polling or screen interpolation to the sensor rate. */
  uint32_t now=api->millis();
  int host=power_known && (power.flags&RUNTIME_POWER_USB_HOST);
  if((!screen_off || host) && now-telemetry_at>=(page==METER_PAGE?12U:host?15U:35U)) {
   telemetry_at=now;
   sensor_telemetry_poll(api,page,powered || !power_known);
  }
  if(!screen_off)spectrum_display_animate(api);
  unsigned delay=screen_off?20U:(spectrum_display_busy() || recent_click)?5U:12U;
  if(!screen_off && page==METER_PAGE && spectrum_display_busy())delay=1U;
  api->sleep_ms(delay);
 }
 return 0;
}
