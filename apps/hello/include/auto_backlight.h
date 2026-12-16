#pragma once
#include "runtime_api.h"
void auto_backlight_init(const RuntimeApi *api);
void auto_backlight_poll(const RuntimeApi *api,int battery_only,uint32_t idle_ms);
int auto_backlight_can_blank(void);
int auto_backlight_screen_off(const RuntimeApi *api);
void auto_backlight_screen_on(const RuntimeApi *api);
