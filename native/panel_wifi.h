#ifndef PANEL_WIFI_H
#define PANEL_WIFI_H

#include <stdbool.h>

#define PANEL_WIFI_MAX_NETWORKS 48
#define PANEL_WIFI_MAX_SAVED 64

typedef enum {
    PANEL_WIFI_OPEN,
    PANEL_WIFI_PSK,
    PANEL_WIFI_UNSUPPORTED,
} panel_wifi_security;

typedef struct {
    bool available;
    bool connected; /* Association completed; ip may be empty pending DHCP. */
    int id;
    char ssid[33];
    char ssid_hex[65];
    char ip[48];
    char state[32];
} panel_wifi_status;

typedef struct {
    char ssid[33];
    char ssid_hex[65];
    int signal_dbm;
    panel_wifi_security security;
    int saved_id; /* -1 when not saved */
} panel_wifi_network;

typedef struct {
    int id;
    char ssid[33];
    char ssid_hex[65];
    bool disabled;
    bool connected;
} panel_wifi_saved;

/* Starts a bounded background job. Call panel_wifi_poll() regularly from the UI.
 * Only one job may run at a time; no network/password values go to stdout. */
bool panel_wifi_refresh(void);
bool panel_wifi_scan(void);
/* NULL password reuses the saved config, or joins an open network. A nonempty
 * password creates a new profile (leaving any existing profile intact). */
bool panel_wifi_connect(int index, const char *password);
bool panel_wifi_connect_saved(int network_id);
/* Hidden networks require exact SSID bytes; NULL password selects an open network. */
bool panel_wifi_connect_hidden(const char *ssid, const char *password);
/* Explicitly requested actions. Forget removes only the chosen profile. */
bool panel_wifi_reconnect(void);
bool panel_wifi_forget(int network_id);
bool panel_wifi_poll(void); /* true when an operation completes / data change */
bool panel_wifi_busy(void);
const char *panel_wifi_message(void);
const panel_wifi_status *panel_wifi_get_status(void);
int panel_wifi_count(void);
const panel_wifi_network *panel_wifi_get_network(int index);
int panel_wifi_saved_count(void);
const panel_wifi_saved *panel_wifi_get_saved(int index);
/* A networking transaction may finish after the UI exits; it remains bounded
 * and protected by a process lock, so it can safely restore the old profile. */
void panel_wifi_close(void);

#endif
