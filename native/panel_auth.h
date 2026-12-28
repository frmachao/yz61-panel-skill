#ifndef PANEL_AUTH_H
#define PANEL_AUTH_H
#include <stdbool.h>
#include <string.h>

/* Only a definitive missing/expired session can offer fresh login. A service
 * outage or a saved session still being checked is not a logout. */
static inline bool panel_auth_can_scan(const char *status, bool login_capable)
{
    return login_capable && (!strcmp(status,"unconfigured") || !strcmp(status,"unauthorized"));
}
static inline bool panel_auth_qr_active(const char *status)
{
    return !strcmp(status,"waiting") || !strcmp(status,"authorizing");
}
#endif
