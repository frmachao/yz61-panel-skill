#ifndef PANEL_PULL_REFRESH_H
#define PANEL_PULL_REFRESH_H
#include <stdbool.h>

#define PANEL_PULL_REFRESH_DISTANCE 36

typedef struct {
    bool from_top;
    bool armed;
} panel_pull_refresh_t;

static inline void panel_pull_begin(panel_pull_refresh_t *pull, int scroll_y, bool pressed)
{
    pull->from_top = pressed && scroll_y >= -2 && scroll_y <= 2;
    pull->armed = false;
}

static inline bool panel_pull_update(panel_pull_refresh_t *pull, int scroll_y, bool pressed)
{
    if (!pull->from_top || !pressed) return false;
    pull->armed = scroll_y <= -PANEL_PULL_REFRESH_DISTANCE;
    return scroll_y < 0;
}

static inline bool panel_pull_end(panel_pull_refresh_t *pull)
{
    bool refresh = pull->from_top && pull->armed;
    pull->from_top = false;
    pull->armed = false;
    return refresh;
}
#endif
