#ifndef PANEL_POWER_H
#define PANEL_POWER_H

#include <stdbool.h>
#include <stdint.h>

enum panel_power_press { PANEL_POWER_NONE, PANEL_POWER_SHORT, PANEL_POWER_LONG };

bool panel_power_open(void);
enum panel_power_press panel_power_poll(uint64_t now);
void panel_power_close(void);
bool panel_power_reboot(void);

#endif
