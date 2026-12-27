#ifndef PANEL_SETTINGS_H
#define PANEL_SETTINGS_H

#include <stdbool.h>

enum { PANEL_IDLE_DEFAULT = 30 };

unsigned panel_idle_timeout_load(void);
bool panel_idle_timeout_save(unsigned seconds);

#endif
