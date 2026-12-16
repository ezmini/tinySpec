#pragma once
#include "runtime_api.h"
enum { GLASS_PAGE=9, METER_PAGE=10, UV_FILTER_PAGE=11 };
static inline int filter_page(unsigned page)
{
 return page==GLASS_PAGE || page==UV_FILTER_PAGE;
}
void meter_iso_change(const RuntimeApi *api,int reset);
void spectrum_display_init(const RuntimeApi *api,unsigned page);
void spectrum_display_update(const RuntimeApi *api, const RuntimeSensorReading *frame, int32_t error);
void spectrum_display_metric(const RuntimeApi *api, uint32_t kind, const RuntimeSensorReading *frame, int32_t error);
void spectrum_display_power(const RuntimeApi *api, const RuntimePowerReading *reading);
int spectrum_display_busy(void);
void spectrum_display_animate(const RuntimeApi *api);
void spectrum_display_show(const RuntimeApi *api,unsigned page);
void spectrum_display_glass_reference(const RuntimeApi *api);
void spectrum_display_toggle_hold(const RuntimeApi *api);
void spectrum_hold_begin(uint32_t now);
void spectrum_hold_cancel(void);
void spectrum_hold_poll(const RuntimeApi *api,uint32_t now);
int spectrum_hold_cycle(const RuntimeApi *api);
void spectrum_hold_abort_pending(void);

int spectrum_display_is_held(void);

void spectrum_display_charging(const RuntimeApi *,const RuntimePowerReading *,int known,uint32_t now,int force);
