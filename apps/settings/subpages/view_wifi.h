#ifndef SETTINGS_VIEW_WIFI_H
#define SETTINGS_VIEW_WIFI_H

#include <lvgl.h>

struct SettingsApp;

void settings_view_wifi_init_registry(struct SettingsApp* app);

void settings_view_wifi_refresh(void);

#endif // SETTINGS_VIEW_WIFI_H
