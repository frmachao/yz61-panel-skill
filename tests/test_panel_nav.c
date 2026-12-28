#include <assert.h>
#include <stdio.h>
#include "../native/panel_nav.h"
int main(void) {
    panel_nav nav={0};
    assert(panel_nav_tab(&nav,TAB_LIBRARY)==SOURCES);
    panel_nav_visit(&nav,PLAYLISTS); panel_nav_save_scroll(&nav,PLAYLISTS,216);
    panel_nav_select(&nav,"playlist:A"); panel_nav_visit(&nav,TRACKS);
    panel_nav_save_scroll(&nav,TRACKS,687);
    panel_nav_visit(&nav,HOME); panel_nav_visit(&nav,TUNING);
    panel_nav_visit(&nav,EQUALIZER); panel_nav_visit(&nav,SETTINGS);
    panel_nav_visit(&nav,WIFI);
    assert(panel_nav_tab(&nav,TAB_PLAYER)==HOME);
    assert(panel_nav_tab(&nav,TAB_LIBRARY)==TRACKS);
    assert(!strcmp(nav.selected,"playlist:A"));
    assert(panel_nav_scroll_y(&nav,TRACKS)==687);
    panel_nav_select(&nav,"playlist:B"); assert(panel_nav_scroll_y(&nav,TRACKS)==0);
    panel_nav_save_scroll(&nav,TRACKS,140);
    panel_nav_select(&nav,"playlist:A"); assert(panel_nav_scroll_y(&nav,TRACKS)==687);
    panel_nav_visit(&nav,PLAYLISTS); assert(panel_nav_scroll_y(&nav,PLAYLISTS)==216);
    panel_nav_visit(&nav,LOCAL); panel_nav_save_scroll(&nav,LOCAL,1024);
    panel_nav_visit(&nav,HOME); panel_nav_visit(&nav,SETTINGS);
    assert(panel_nav_tab(&nav,TAB_LIBRARY)==LOCAL && panel_nav_scroll_y(&nav,LOCAL)==1024);
    puts("Panel four-tab navigation and playlist scroll restoration passed");
}
