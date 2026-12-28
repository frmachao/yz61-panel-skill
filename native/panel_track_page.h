#ifndef PANEL_TRACK_PAGE_H
#define PANEL_TRACK_PAGE_H
#include <stdbool.h>
#include <stdio.h>

enum { PANEL_TRACK_PAGE_LIMIT = 30 };

typedef struct {
    int offset, loaded, total;
    bool previous, more;
} panel_track_page;

/* The server owns page offsets and total. Never infer a fetchable next
 * page just from a stale playlist count. Limit rendered objects even on
 * malformed input; old backends without page flags stay non-paginated. */
static inline panel_track_page panel_track_page_view(int offset,int loaded,int total,
                                                    bool previous,bool more)
{
    if(offset<0) offset=0;
    if(loaded<0) loaded=0;
    if(loaded>PANEL_TRACK_PAGE_LIMIT) loaded=PANEL_TRACK_PAGE_LIMIT;
    if(total<0) total=0;
    return (panel_track_page){offset,loaded,total,previous&&offset>0,more};
}

static inline bool panel_track_page_paged(panel_track_page p)
{ return p.previous || p.more; }

static inline void panel_track_page_range(panel_track_page p,char *out,size_t size)
{
    if(!panel_track_page_paged(p) || p.loaded<=0) { if(size) *out=0; return; }
    long first=(long)p.offset+1, last=(long)p.offset+p.loaded;
    if(p.total>=last) snprintf(out,size,"%ld–%ld/%d",first,last,p.total);
    else snprintf(out,size,"%ld–%ld",first,last);
}
#endif
