#include <assert.h>
#include <string.h>
#include "../native/panel_track_page.h"

int main(void)
{
    char text[48];
    panel_track_page p=panel_track_page_view(0,30,170,false,true);
    assert(p.loaded==30 && !p.previous && p.more);
    panel_track_page_range(p,text,sizeof(text));
    assert(!strcmp(text,"1–30/170"));
    p=panel_track_page_view(30,30,170,true,true);
    panel_track_page_range(p,text,sizeof(text));
    assert(p.previous && p.more && !strcmp(text,"31–60/170"));
    p=panel_track_page_view(150,20,170,true,false);
    panel_track_page_range(p,text,sizeof(text));
    assert(p.previous && !p.more && !strcmp(text,"151–170/170"));
    p=panel_track_page_view(0,30,30,false,false);
    panel_track_page_range(p,text,sizeof(text));
    assert(!*text && !panel_track_page_paged(p));
    p=panel_track_page_view(0,30,31,false,true);
    panel_track_page_range(p,text,sizeof(text));
    assert(p.more && !strcmp(text,"1–30/31"));
    p=panel_track_page_view(0,10000,0,true,true);
    assert(p.loaded==30 && !p.previous && p.more);
    panel_track_page_range(p,text,sizeof(text));
    assert(!strcmp(text,"1–30"));
    return 0;
}
