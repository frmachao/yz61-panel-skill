#ifndef PANEL_LOCAL_H
#define PANEL_LOCAL_H

#include <stdbool.h>

int panel_volume(void);
int panel_set_volume(int delta);
int panel_brightness(void);
int panel_set_brightness(int delta, int *brightness_before);
void panel_restore_brightness(int brightness_before);
int panel_screen_blank(void);
bool panel_screen_set_blank(bool blank);

void local_scan(void);
int local_count(void);
const char *local_title(int index);
int local_index(void);
bool local_active(void);
bool local_paused(void);
bool local_error(void);
bool local_poll(void);
void local_play(int index);
void local_toggle(void);
void local_skip(int delta);
void local_stop(void);

#endif
