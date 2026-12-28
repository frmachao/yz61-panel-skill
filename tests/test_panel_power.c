#include <assert.h>
#include "../native/panel_power.c"

static bool released(void) { return initialized && armed && !candidate_pressed && !pressed && last_sample_at-candidate_since>=DEBOUNCE_MS; }
static void reset(void) { initialized=armed=pressed=candidate_pressed=long_sent=false; candidate_since=pressed_since=last_sample_at=0; }
static void no_event(char level,uint64_t from,uint64_t through) {
    for (uint64_t t=from;t<=through;t+=100) assert(sample_key(level,t)==PANEL_POWER_NONE);
}
int main(void) {
    /* Already held during boot; even a 200ms release glitch cannot arm. */
    reset(); no_event('0',100,4100); assert(!released());
    no_event('1',4200,4400); no_event('0',4500,8500); assert(!released());
    no_event('1',8600,9500); assert(!released());
    assert(sample_key('1',9600)==PANEL_POWER_NONE && released());

    /* Short press once despite contact bounce. */
    assert(sample_key('0',9700)==PANEL_POWER_NONE);
    assert(sample_key('1',9710)==PANEL_POWER_NONE);
    assert(sample_key('0',9720)==PANEL_POWER_NONE);
    assert(sample_key('0',9750)==PANEL_POWER_NONE);
    assert(sample_key('1',9800)==PANEL_POWER_NONE);
    assert(sample_key('1',9830)==PANEL_POWER_SHORT && released());
    assert(sample_key('1',9900)==PANEL_POWER_NONE);

    /* Long press fires once even while held; a new boot must ignore the held key until stable release. */
    no_event('0',10000,12900); assert(sample_key('0',13000)==PANEL_POWER_LONG);
    assert(!released()); no_event('0',13100,15000);
    assert(sample_key('1',15100)==PANEL_POWER_NONE && !released());
    assert(sample_key('1',15130)==PANEL_POWER_NONE && released());

    /* Boot initial high isn't instant arming; key may settle late. */
    reset(); assert(sample_key('1',14000)==PANEL_POWER_NONE && !released());
    no_event('1',14100,14300); no_event('0',14400,19000); assert(!armed);
    no_event('1',19100,20100); assert(released());

    /* A blocked UI or read error during a press requires a new release. */
    assert(sample_key('0',20200)==PANEL_POWER_NONE); assert(sample_key('0',20230)==PANEL_POWER_NONE);
    assert(sample_key('1',24000)==PANEL_POWER_NONE && !armed);
    no_event('1',24100,25000); assert(released());
    assert(sample_key('0',25100)==PANEL_POWER_NONE); assert(sample_key('0',25130)==PANEL_POWER_NONE);
    assert(sample_key(0,25140)==PANEL_POWER_NONE); no_event('0',25200,29000); assert(!armed);
    no_event('1',29100,30100); assert(released());
    assert(sample_key('0',30200)==PANEL_POWER_NONE); assert(sample_key('0',30230)==PANEL_POWER_NONE);
    assert(sample_key('1',30300)==PANEL_POWER_NONE); assert(sample_key('1',30330)==PANEL_POWER_SHORT);
    return 0;
}
