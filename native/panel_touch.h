#ifndef PANEL_TOUCH_H
#define PANEL_TOUCH_H

#include <stdbool.h>

bool panel_touch_open(void);
void panel_touch_attach(void);
void panel_touch_set_blocked(bool blocked);

#endif
