#ifndef PANEL_AUDIO_H
#define PANEL_AUDIO_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    PANEL_AUDIO_DIGITAL,   /* SoC output: local / Bluetooth / cloud */
    PANEL_AUDIO_AUX
} panel_audio_source_t;

typedef struct {
    char adapter_alias[249];  /* Bluetooth advertised name */
    char adapter_name[249];   /* Read-only system name fallback */
    bool powered;
    bool discoverable;
    bool pairable;
    bool paired, services_resolved, control_connected, streaming;
    int connected;        /* Number of connected BlueZ Device1 objects */
    char device[96];      /* First connected device alias */
    char player[128];     /* BlueZ MediaPlayer1 object path, if present */
    char device_path[128];
    char title[160];
    char artist[160];
    char playback_status[24];   /* Same BlueZ value as status */
    char status[24];    /* BlueZ MediaPlayer1.Status; empty if unavailable */
    bool position_known, duration_known;
    uint32_t position_ms, duration_ms; /* Only if reported by this remote player */
} panel_audio_state_t;

/* These return false on unsupported hardware or unsuccessful operations. */
/* Explicit cold-start only, when the factory Qt has not initialized the amp. */
bool panel_audio_initialize(void);
bool panel_audio_select(panel_audio_source_t source);
bool panel_audio_status(panel_audio_state_t *state);
#define PANEL_AUDIO_VOLUME_MAX 30
#define PANEL_AUDIO_TONE_MAX 14
#define PANEL_AUDIO_TONE_NEUTRAL 8
int panel_audio_volume(void);             /* 0..30, -1 if unknown */
int panel_audio_get_volume(void);         /* 0..100 percent, -1 if unknown */
int panel_audio_adjust_volume(int delta);  /* relative amplifier step -> percent */
int panel_audio_set_volume(int delta);    /* relative amplifier step */
int panel_audio_muted(void);              /* 1 muted, 0 unmuted, -1 unknown */
bool panel_audio_set_mute(bool muted);
int panel_audio_tone(bool treble);        /* 0..14, -1 if unknown */
int panel_audio_set_tone(bool treble, int delta);
#define PANEL_AUDIO_ALIAS_MAX 248
bool panel_audio_alias_valid(const char *name);
bool panel_audio_set_alias(const char *name); /* True only on exact readback */
bool panel_audio_pairing(bool enabled);
/* Power gate for exclusive source selection; saved pairings are retained. */
bool panel_audio_bt_power(bool enabled);
void panel_audio_agent_start(void);
bool panel_audio_agent_ready(void);
void panel_audio_agent_stop(void);
bool panel_audio_pairing_open(const panel_audio_state_t *state);
bool panel_audio_disconnect(void);
bool panel_audio_bt_command(const char *command); /* Play, Pause, Next, Previous */
/* The target is a MediaPlayer1 or a MediaControl1 device path.
 * One isolated nonblocking job: command=NULL refreshes status only.
 * Poll: 0 pending, 1 result, -1 no result/failure. */
typedef struct {
    bool command_ok;
    bool status_ok;
    panel_audio_state_t state;
} panel_audio_bt_result_t;
bool panel_audio_bt_async_start(const char *player, const char *command);
bool panel_audio_bt_async_disconnect(void);
int panel_audio_bt_async_poll(panel_audio_bt_result_t *result);
void panel_audio_bt_async_cancel(void);

#endif
