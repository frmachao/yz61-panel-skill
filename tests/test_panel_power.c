#include <assert.h>

#include "../native/panel_power.c"

int main(void)
{
    /* A button held when the UI starts must be released before use. */
    assert(sample_key('0', 100) == PANEL_POWER_NONE);
    assert(sample_key('0', 2200) == PANEL_POWER_NONE);
    assert(sample_key('1', 2250) == PANEL_POWER_NONE);
    assert(sample_key('1', 2280) == PANEL_POWER_NONE);

    /* Contact bounce produces a single short press on stable release. */
    assert(sample_key('0', 2300) == PANEL_POWER_NONE);
    assert(sample_key('1', 2310) == PANEL_POWER_NONE);
    assert(sample_key('0', 2320) == PANEL_POWER_NONE);
    assert(sample_key('0', 2350) == PANEL_POWER_NONE);
    assert(sample_key('1', 2400) == PANEL_POWER_NONE);
    assert(sample_key('1', 2430) == PANEL_POWER_SHORT);
    assert(sample_key('1', 2500) == PANEL_POWER_NONE);

    /* A held key fires once; its release never toggles the screen. */
    assert(sample_key('0', 3000) == PANEL_POWER_NONE);
    assert(sample_key('0', 3030) == PANEL_POWER_NONE);
    for (uint64_t time = 3100; time <= 5900; time += 100)
        assert(sample_key('0', time) == PANEL_POWER_NONE);
    assert(sample_key('0', 5999) == PANEL_POWER_NONE);
    assert(sample_key('0', 6000) == PANEL_POWER_LONG);
    assert(sample_key('0', 7000) == PANEL_POWER_NONE);
    assert(sample_key('1', 7010) == PANEL_POWER_NONE);
    assert(sample_key('1', 7040) == PANEL_POWER_NONE);

    /* A blocked UI or Bluetooth call cannot turn a brief press into shutdown. */
    assert(sample_key('0', 8000) == PANEL_POWER_NONE);
    assert(sample_key('0', 8030) == PANEL_POWER_NONE);
    assert(sample_key('1', 11010) == PANEL_POWER_NONE);
    assert(sample_key('1', 11040) == PANEL_POWER_NONE);
    assert(sample_key('1', 11070) == PANEL_POWER_NONE);

    assert(sample_key('0', 11100) == PANEL_POWER_NONE);
    assert(sample_key('0', 11130) == PANEL_POWER_NONE);
    assert(sample_key(0, 11140) == PANEL_POWER_NONE);
    assert(sample_key('0', 14500) == PANEL_POWER_NONE);
    assert(sample_key('1', 14510) == PANEL_POWER_NONE);
    assert(sample_key('1', 14540) == PANEL_POWER_NONE);
    assert(sample_key('0', 14600) == PANEL_POWER_NONE);
    assert(sample_key('0', 14630) == PANEL_POWER_NONE);
    assert(sample_key('1', 14700) == PANEL_POWER_NONE);
    assert(sample_key('1', 14730) == PANEL_POWER_SHORT);
}
