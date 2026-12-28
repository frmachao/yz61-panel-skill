#include <assert.h>
#include "../native/panel_pull_refresh.h"

int main(void)
{
    panel_pull_refresh_t p = {0};
    panel_pull_begin(&p, 0, true);
    assert(panel_pull_update(&p, -12, true) && !p.armed);
    assert(panel_pull_update(&p, -36, true) && p.armed);
    assert(panel_pull_end(&p));
    assert(!panel_pull_end(&p));
    panel_pull_begin(&p, 0, true);
    panel_pull_update(&p, -40, true);
    panel_pull_update(&p, -10, true);
    assert(!panel_pull_end(&p));
    panel_pull_begin(&p, 150, true);
    assert(!panel_pull_update(&p, -80, true));
    assert(!panel_pull_end(&p));
    panel_pull_begin(&p, 0, true);
    assert(!panel_pull_update(&p, -50, false));
    assert(!panel_pull_end(&p));
    panel_pull_begin(&p, 0, false);
    assert(!panel_pull_update(&p, -50, true));
    assert(!panel_pull_end(&p));
}
