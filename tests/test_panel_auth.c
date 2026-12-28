#include <assert.h>
#include "../native/panel_auth.h"
int main(void) {
    assert(panel_auth_can_scan("unconfigured",true));
    assert(panel_auth_can_scan("unauthorized",true));
    assert(!panel_auth_can_scan("unconfigured",false));
    const char *transient[]={"","restoring","disconnected","error","verification_required","waiting","authorizing","logged_in"};
    for (unsigned i=0;i<sizeof(transient)/sizeof(transient[0]);i++) assert(!panel_auth_can_scan(transient[i],true));
    assert(panel_auth_qr_active("waiting") && panel_auth_qr_active("authorizing"));
    assert(!panel_auth_qr_active("restoring") && !panel_auth_qr_active("unconfigured"));
    return 0;
}
