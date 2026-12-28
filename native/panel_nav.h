#ifndef PANEL_NAV_H
#define PANEL_NAV_H
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* A tab selection changes the view, not the audio source. The library's
 * last route and each list scroll survive crossing to another tab. */
enum view { HOME, LOGIN, SETTINGS, LOCKED, TRACKS, SOURCES, PLAYLISTS, TUNING, LOCAL,
            LOGOUT, BOOT_CHOICE, BLUETOOTH, AUX, WIFI, WIFI_PASSWORD, BOOT_WAIT,
            EQUALIZER, BLUETOOTH_NAME, ONLINE, BT_MANAGE, DISPLAY, TIMEOUT, ABOUT };
enum panel_tab { TAB_PLAYER, TAB_LIBRARY, TAB_AUDIO, TAB_SYSTEM };
enum { NAV_PLAYLIST_SLOTS = 8, NAV_ID_SIZE = 512 };
typedef struct {
    char id[NAV_ID_SIZE];
    int32_t y;
} panel_nav_scroll;
typedef struct {
    enum view library;
    int32_t playlists_y, local_y, settings_y;
    char selected[NAV_ID_SIZE];
    panel_nav_scroll playlist_tracks[NAV_PLAYLIST_SLOTS];
    unsigned next_slot;
} panel_nav;

static inline bool panel_nav_is_library(enum view page)
{
    return page == SOURCES || page == PLAYLISTS || page == TRACKS ||
           page == LOCAL || page == BLUETOOTH || page == AUX || page == LOGIN;
}

static inline void panel_nav_visit(panel_nav *nav, enum view page)
{
    if (panel_nav_is_library(page) && page != LOGIN) nav->library = page;
}

static inline enum view panel_nav_tab(const panel_nav *nav, enum panel_tab tab)
{
    if (tab == TAB_PLAYER) return HOME;
    if (tab == TAB_AUDIO) return TUNING;
    if (tab == TAB_SYSTEM) return SETTINGS;
    return panel_nav_is_library(nav->library) ? nav->library : SOURCES;
}

static inline void panel_nav_select(panel_nav *nav, const char *id)
{
    size_t n = strlen(id);
    if (n >= sizeof(nav->selected)) n = sizeof(nav->selected)-1;
    memcpy(nav->selected,id,n); nav->selected[n]=0;
}

static inline panel_nav_scroll *panel_nav_track_slot(panel_nav *nav, bool create)
{
    if (!nav->selected[0]) return NULL;
    for (unsigned i=0;i<NAV_PLAYLIST_SLOTS;++i)
        if (!strcmp(nav->selected,nav->playlist_tracks[i].id))
            return &nav->playlist_tracks[i];
    if (!create) return NULL;
    panel_nav_scroll *slot = &nav->playlist_tracks[nav->next_slot++ % NAV_PLAYLIST_SLOTS];
    memcpy(slot->id,nav->selected,sizeof(slot->id)); slot->y=0;
    return slot;
}

static inline void panel_nav_save_scroll(panel_nav *nav, enum view list, int32_t y)
{
    if (y<0) y=0;
    if (list==PLAYLISTS) nav->playlists_y=y;
    if (list==LOCAL) nav->local_y=y;
    if (list==SETTINGS) nav->settings_y=y;
    if (list==TRACKS) {
        panel_nav_scroll *slot=panel_nav_track_slot(nav,true);
        if (slot) slot->y=y;
    }
}

static inline int32_t panel_nav_scroll_y(panel_nav *nav, enum view list)
{
    if (list==PLAYLISTS) return nav->playlists_y;
    if (list==LOCAL) return nav->local_y;
    if (list==SETTINGS) return nav->settings_y;
    if (list==TRACKS) {
        panel_nav_scroll *slot=panel_nav_track_slot(nav,false);
        return slot ? slot->y : 0;
    }
    return 0;
}
#endif
