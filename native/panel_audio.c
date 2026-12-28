#define _POSIX_C_SOURCE 200809L
#include "panel_audio.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <time.h>
#include <unistd.h>

/* Factory YZ61_UPDATE:
 * Pt2314_Channel_Set at 0x442dd4 calls Pt2314_Write_Data(0x44, &byte, 1)
 * (0x442cb0), /dev/i2c-1 + I2C_RDWR. AUX mode passes 0x51 (0x42d348);
 * BT / TF modes pass 0x48 (0x42ef14 / 0x42cc80).
 * Pt2314_Mute_Set at 0x442fbc uses GPIO 42 (0 = mute, 1 = unmute).
 * Source, attenuation and tone settings reproduce verified factory tables only.
 */
#define AMP_MUTE "/sys/class/gpio/gpio42/value"
#define I2C_RDWR 0x0707
struct panel_i2c_msg {
    uint16_t addr, flags, len;
    uint8_t *buf;
};
struct panel_i2c_xfer {
    struct panel_i2c_msg *msgs;
    uint32_t nmsgs;
};

/* Factory volume tables at 0x57fd2c (digital) / 0x57fd0c (AUX).
 * Factory clamps to 30 by default; index 31 is an unrestricted 0 dB
 * entry and is intentionally not exposed. Digital index 8 / AUX index 9 = 0x1a, a conservative
 * default just below the factory startup attenuation 0x19.
 * PT2314 registers are not read back; only successful writes are tracked.
 */
static const uint8_t volume_table[2][31] = {
    {0x3f,0x33,0x2d,0x28,0x22,0x20,0x1e,0x1c,0x1a,0x18,0x17,0x16,0x15,0x14,0x13,0x12,
     0x11,0x10,0x0f,0x0e,0x0d,0x0c,0x0b,0x0a,0x09,0x08,0x07,0x06,0x05,0x04,0x03},
    {0x3f,0x33,0x2d,0x28,0x24,0x22,0x20,0x1e,0x1c,0x1a,0x18,0x17,0x16,0x15,0x14,0x13,
     0x12,0x11,0x10,0x0f,0x0e,0x0d,0x0c,0x0b,0x0a,0x09,0x08,0x07,0x06,0x05,0x04}
};
static const uint8_t tone_table[15] = {
    0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x0e,0x0d,0x0c,0x0b,0x0a,0x09,0x08
};
static int levels[2] = {8, 9};
static int tones[2] = {-1, -1};
static int active_source = -1;

static bool amp_write(int bus, uint8_t value)
{
    struct panel_i2c_msg msg = {.addr = 0x44, .flags = 0, .len = 1, .buf = &value};
    struct panel_i2c_xfer xfer = {.msgs = &msg, .nmsgs = 1};
    return ioctl(bus, I2C_RDWR, &xfer) == 1;
}

static bool write_gpio(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t count = strlen(value);
    bool ok = write(fd, value, count) == (ssize_t)count;
    close(fd);
    return ok;
}

static void export_amp_mute(void)
{
    if (access(AMP_MUTE, F_OK) == 0) return;
    (void)write_gpio("/sys/class/gpio/export", "42");
    for (int i = 0; i < 20 && access(AMP_MUTE, F_OK) != 0; ++i) {
        struct timespec delay = {.tv_nsec = 10000000};
        nanosleep(&delay, NULL);
    }
}

/* Qt performs Pt2314_init from MainWindow::timerEvent at 0x4340b4.
 * The ten first bytes below are precisely its startup writes at 0x4432cc.
 * The last two are its Bass_Set(8) / Treble_Set(8) calls; the table at
 * 0x57fcfc supplies 0x0e, used with 0x60 / 0x70 respectively.
 * Apply the known quieter digital level 8 instead of guessing the previously
 * persisted user volume that Qt normally applies.
 * Only call this at cold startup without the OEM UI, never per source.
 */
bool panel_audio_initialize(void)
{
    int bus = open("/dev/i2c-1", O_RDWR | O_CLOEXEC);
    if (bus < 0) return false;
    export_amp_mute();
    /* Output-low configures direction and the mute value atomically. */
    if (!write_gpio("/sys/class/gpio/gpio42/direction", "low") ||
        !write_gpio(AMP_MUTE, "0")) { close(bus); return false; }
    const uint8_t startup[] = {
        0xc0, 0xa0, 0xe0, 0x60, 0x70, 0x61, 0x71, 0x80, 0x19, 0x48, 0x6e, 0x7e, 0x1a
    };
    bool ok = true;
    for (unsigned i = 0; i < sizeof(startup); ++i) {
        if (!amp_write(bus, startup[i])) { ok = false; break; }
    }
    close(bus);
    struct timespec delay = {.tv_nsec = 100000000};
    nanosleep(&delay, NULL);
    /* Any failure leaves the amplifier muted. */
    if (!ok || !write_gpio(AMP_MUTE, "1")) {
        active_source = -1;
        tones[0] = tones[1] = -1;
        return false;
    }
    active_source = PANEL_AUDIO_DIGITAL;
    levels[0] = 8; levels[1] = 9;
    tones[0] = tones[1] = PANEL_AUDIO_TONE_NEUTRAL;
    return true;
}

bool panel_audio_select(panel_audio_source_t source)
{
    uint8_t value;
    if (source == PANEL_AUDIO_AUX) value = 0x51;
    else if (source == PANEL_AUDIO_DIGITAL) value = 0x48;
    else return false;

    int bus = open("/dev/i2c-1", O_RDWR | O_CLOEXEC);
    if (bus < 0) return false;
    int mute = open(AMP_MUTE, O_RDWR | O_CLOEXEC);
    if (mute < 0) { close(bus); return false; }
    char prior;
    if (read(mute, &prior, 1) != 1 || (prior != '0' && prior != '1') ||
        lseek(mute, 0, SEEK_SET) < 0 || write(mute, "0", 1) != 1) {
        close(mute); close(bus); return false;
    }
    bool ok = amp_write(bus, value) && amp_write(bus, volume_table[source][levels[source]]);
    struct timespec delay = { .tv_sec = 0, .tv_nsec = 100000000 };
    nanosleep(&delay, NULL);
    bool restored = ok && lseek(mute, 0, SEEK_SET) >= 0 && write(mute, &prior, 1) == 1;
    close(mute);
    close(bus);
    active_source = ok && restored ? source : -1;
    return ok && restored;
}

int panel_audio_volume(void)
{
    return active_source >= 0 ? levels[active_source] : -1;
}

static bool amp_setting(uint8_t value)
{
    int bus = open("/dev/i2c-1", O_RDWR | O_CLOEXEC);
    if (bus < 0) return false;
    bool ok = amp_write(bus, value);
    close(bus);
    return ok;
}

int panel_audio_set_volume(int delta)
{
    if (active_source < 0) return -1;
    int old = levels[active_source];
    int64_t next = (int64_t)old + delta;
    if (next < 0) next = 0;
    if (next > PANEL_AUDIO_VOLUME_MAX) next = PANEL_AUDIO_VOLUME_MAX;
    if (next == old) return old;
    if (!amp_setting(volume_table[active_source][next])) return -1;
    return levels[active_source] = (int)next;
}

int panel_audio_get_volume(void)
{
    int level = panel_audio_volume();
    return level < 0 ? -1 : (level * 100 + PANEL_AUDIO_VOLUME_MAX / 2) / PANEL_AUDIO_VOLUME_MAX;
}

int panel_audio_adjust_volume(int delta)
{
    int level = panel_audio_set_volume(delta);
    return level < 0 ? -1 : panel_audio_get_volume();
}

int panel_audio_muted(void)
{
    int fd = open(AMP_MUTE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char value;
    ssize_t n = read(fd, &value, 1);
    close(fd);
    if (n != 1 || (value != '0' && value != '1')) return -1;
    return value == '0';
}

bool panel_audio_set_mute(bool muted)
{
    if (!muted && active_source < 0) return false;
    return write_gpio(AMP_MUTE, muted ? "0" : "1");
}

int panel_audio_tone(bool treble)
{
    return tones[treble ? 1 : 0];
}

int panel_audio_set_tone(bool treble, int delta)
{
    if (active_source < 0) return -1;
    unsigned index = treble ? 1u : 0u;
    int old = tones[index] < 0 ? PANEL_AUDIO_TONE_NEUTRAL : tones[index];
    int64_t next = (int64_t)old + delta;
    if (next < 0) next = 0;
    if (next > PANEL_AUDIO_TONE_MAX) next = PANEL_AUDIO_TONE_MAX;
    if (tones[index] >= 0 && next == old) return old;
    if (!amp_setting((treble ? 0x70 : 0x60) | tone_table[next])) return -1;
    return tones[index] = (int)next;
}

#define DBUS "/usr/bin/dbus-send --system --print-reply --reply-timeout=2000 --dest=org.bluez "
#define ADAPTER "/org/bluez/hci0 "
#define BT_AGENT_PATH "/usr/data/panel-client/bluetooth-agent"
#define BT_AGENT_READY "/tmp/panel-client/bt-agent.ready"
#define BT_PAIR_WINDOW "/tmp/panel-client/bt-pairing"

static pid_t agent_pid;

void panel_audio_agent_start(void)
{
    unlink(BT_AGENT_READY);
    unlink(BT_PAIR_WINDOW);
    if (access(BT_AGENT_PATH, X_OK) != 0) return;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) {
        signal(SIGTERM, SIG_DFL);
#ifdef __linux__
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != parent) _exit(1);
#else
        if (getppid() != parent) _exit(1);
#endif
        execl(BT_AGENT_PATH, "bluetooth-agent", (char *)NULL);
        _exit(1);
    }
    if (child > 0) agent_pid = child;
}

bool panel_audio_agent_ready(void)
{
    if (agent_pid <= 0) return false;
    if (waitpid(agent_pid, NULL, WNOHANG) == agent_pid) {
        agent_pid = 0;
        unlink(BT_PAIR_WINDOW);
        unlink(BT_AGENT_READY);
        return false;
    }
    return access(BT_AGENT_READY, F_OK) == 0;
}

void panel_audio_agent_stop(void)
{
    if (agent_pid <= 0) return;
    unlink(BT_PAIR_WINDOW);
    (void)kill(agent_pid, SIGTERM);
    while (waitpid(agent_pid, NULL, 0) < 0 && errno == EINTR) {}
    agent_pid = 0;
    unlink(BT_AGENT_READY);
}

static bool quoted(const char *line, char *out, size_t size)
{
    const char *q = strchr(line, '"');
    if (!q) return false;
    ++q;
    const char *end = strrchr(q, '"');
    if (!end || (size_t)(end-q) >= size) return false;
    memcpy(out, q, (size_t)(end-q));
    out[end-q] = 0;
    return true;
}

/* BlueZ ObjectManager includes overlapping property names across interfaces.
 * Parse the Device1 and MediaPlayer1 objects separately, then match the
 * player path to the selected connected device (no stale player from
 * another saved phone); Track is an a{sv} nested dictionary. */
typedef struct {
    char path[128], title[160], artist[160], status[24];
    bool position_known, duration_known;
    uint32_t position_ms, duration_ms;
} bt_player_t;

/* Position/Duration are optional AVRCP metadata. UINT32_MAX is BlueZ's
 * end/unknown marker, not a valid progress value. */
static bool bt_milliseconds(const char *p, uint32_t *value)
{
    const char prefix[] = "variant uint32 ";
    if (strncmp(p, prefix, sizeof(prefix)-1)) return false;
    p += sizeof(prefix)-1;
    if (*p < '0' || *p > '9') return false;
    uint64_t n = 0;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (unsigned)(*p++ - '0');
        if (n >= UINT32_MAX) return false;
    }
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') ++p;
    if (*p) return false;
    *value = (uint32_t)n;
    return true;
}

typedef struct {
    char alias[96], player[128];
    bool connected, paired, services_resolved, control_connected;
} bt_device_t;

static void select_bt_device(panel_audio_state_t *state, const bt_device_t *device, const char *path)
{
    if (!device->connected) return;
    ++state->connected;
    if (*state->device_path && (state->paired || !device->paired)) return;
    snprintf(state->device_path, sizeof(state->device_path), "%s", path);
    snprintf(state->device, sizeof(state->device), "%s", device->alias);
    snprintf(state->player, sizeof(state->player), "%s", device->player);
    state->paired = device->paired;
    state->services_resolved = device->services_resolved;
    state->control_connected = device->control_connected;
}

static bool read_bt_state(FILE *f, panel_audio_state_t *state)
{
    memset(state, 0, sizeof(*state));
    char line[1024], path[128] = "", field[64] = "", track_field[64] = "";
    char transport_device[128] = "", streaming_device[128] = "";
    bool transport_active = false;
    enum { OTHER, ADAPTER1, DEVICE1, CONTROL1, PLAYER1, TRANSPORT1 } interface = OTHER;
    bool adapter_found = false;
    bt_device_t device = {0};
    bt_player_t players[8] = {0};
    unsigned player_count = 0;
    bt_player_t *player = NULL;
    while (fgets(line, sizeof(line), f)) {
        const char *p = line;
        while (*p == ' ') ++p;
        unsigned indent = (unsigned)(p-line);
        if (!strncmp(p, "object path ", 12)) {
            select_bt_device(state, &device, path);
            device = (bt_device_t){0};
            if (transport_active) memcpy(streaming_device, transport_device, sizeof(streaming_device));
            transport_active = false;
            transport_device[0] = 0;
            interface = OTHER;
            player = NULL;
            path[0] = 0;
            quoted(p, path, sizeof(path));
        } else if (indent == 15 && !strncmp(p, "string ", 7)) {
            field[0] = track_field[0] = 0;
            if (strstr(p, "\"org.bluez.Adapter1\"") && !strcmp(path, "/org/bluez/hci0")) { interface = ADAPTER1; adapter_found = true; }
            else if (strstr(p, "\"org.bluez.Device1\"")) interface = DEVICE1;
            else if (strstr(p, "\"org.bluez.MediaControl1\"")) interface = CONTROL1;
            else if (strstr(p, "\"org.bluez.MediaTransport1\"")) interface = TRANSPORT1;
            else if (strstr(p, "\"org.bluez.MediaPlayer1\"") && player_count < 8) {
                interface = PLAYER1;
                player = &players[player_count++];
                snprintf(player->path, sizeof(player->path), "%s", path);
            } else interface = OTHER;
        } else if (indent == 21 && !strncmp(p, "string ", 7)) {
            field[0] = track_field[0] = 0;
            quoted(p, field, sizeof(field));
        } else if (interface == PLAYER1 && player && !strcmp(field, "Track") &&
                   indent > 21 && !strncmp(p, "string ", 7)) {
            track_field[0] = 0;
            quoted(p, track_field, sizeof(track_field));
        } else if (!strncmp(p, "variant ", 8)) {
            bool yes = strstr(p, "boolean true") != NULL;
            if (interface == ADAPTER1 && indent == 21) {
                if (!strcmp(field, "Powered")) state->powered = yes;
                else if (!strcmp(field, "Discoverable")) state->discoverable = yes;
                else if (!strcmp(field, "Pairable")) state->pairable = yes;
                else if (!strcmp(field, "Alias")) quoted(p, state->adapter_alias, sizeof(state->adapter_alias));
                else if (!strcmp(field, "Name")) quoted(p, state->adapter_name, sizeof(state->adapter_name));
            } else if (interface == DEVICE1 && indent == 21) {
                if (!strcmp(field, "Connected")) device.connected = yes;
                else if (!strcmp(field, "Paired")) device.paired = yes;
                else if (!strcmp(field, "ServicesResolved")) device.services_resolved = yes;
                else if (!strcmp(field, "Alias")) quoted(p, device.alias, sizeof(device.alias));
            } else if (interface == CONTROL1 && indent == 21) {
                if (!strcmp(field, "Connected")) device.control_connected = yes;
                else if (!strcmp(field, "Player")) quoted(p, device.player, sizeof(device.player));
            } else if (interface == TRANSPORT1 && indent == 21) {
                if (!strcmp(field, "Device")) quoted(p, transport_device, sizeof(transport_device));
                else if (!strcmp(field, "State")) transport_active = strstr(p, "\"active\"") != NULL;
            } else if (interface == PLAYER1 && player) {
                if (indent == 21 && !strcmp(field, "Status"))
                    quoted(p, player->status, sizeof(player->status));
                else if (indent == 21 && !strcmp(field, "Position"))
                    player->position_known = bt_milliseconds(p, &player->position_ms);
                else if (indent > 21 && !strcmp(field, "Track")) {
                    if (!strcmp(track_field, "Title")) quoted(p, player->title, sizeof(player->title));
                    else if (!strcmp(track_field, "Artist")) quoted(p, player->artist, sizeof(player->artist));
                    else if (!strcmp(track_field, "Duration"))
                        player->duration_known = bt_milliseconds(p, &player->duration_ms) && player->duration_ms > 0;
                }
            }
        }
    }
    select_bt_device(state, &device, path);
    if (transport_active) memcpy(streaming_device, transport_device, sizeof(streaming_device));
    size_t n = strlen(state->device_path);
    state->streaming = n && !strcmp(streaming_device, state->device_path);
    char addressed[128];
    memcpy(addressed, state->player, sizeof(addressed));
    state->player[0] = 0;
    for (unsigned i = 0; n && i < player_count; ++i) {
        bt_player_t *p = &players[i];
        if (strncmp(p->path, state->device_path, n) || p->path[n] != '/') continue;
        if (*addressed && strcmp(p->path, addressed)) continue;
        snprintf(state->player, sizeof(state->player), "%s", p->path);
        snprintf(state->title, sizeof(state->title), "%s", p->title);
        snprintf(state->artist, sizeof(state->artist), "%s", p->artist);
        snprintf(state->status, sizeof(state->status), "%s", p->status);
        snprintf(state->playback_status, sizeof(state->playback_status), "%s", p->status);
        state->position_known = p->position_known; state->position_ms = p->position_ms;
        state->duration_known = p->duration_known; state->duration_ms = p->duration_ms;
        if (!strcmp(p->status, "playing")) break;
    }
    return adapter_found;
}

bool panel_audio_status(panel_audio_state_t *state)
{
    if (!state) return false;
    memset(state, 0, sizeof(*state));
    FILE *f = popen(DBUS "/ org.freedesktop.DBus.ObjectManager.GetManagedObjects 2>/dev/null", "r");
    if (!f) return false;
    bool found = read_bt_state(f, state);
    return pclose(f) == 0 && found;
}

static bool call(const char *command)
{
    FILE *f = popen(command, "r");
    if (!f) return false;
    char buf[256];
    while (fgets(buf, sizeof(buf), f)) {}
    return pclose(f) == 0;
}

/* BlueZ local name limit is 248 bytes. Accept valid UTF-8 but reject
 * empty/whitespace-only names, malformed encodings, controls and bidi
 * formatting characters that cannot be represented safely on this UI. */
bool panel_audio_alias_valid(const char *name)
{
    if (!name) return false;
    size_t size = strlen(name);
    if (!size || size > PANEL_AUDIO_ALIAS_MAX) return false;
    const unsigned char *p = (const unsigned char *)name;
    bool content = false;
    while (*p) {
        uint32_t cp;
        unsigned rest;
        if (*p < 0x80) { cp = *p++; rest = 0; }
        else if (*p >= 0xc2 && *p <= 0xdf) { cp = *p++ & 0x1f; rest = 1; }
        else if (*p >= 0xe0 && *p <= 0xef) { cp = *p++ & 0x0f; rest = 2; }
        else if (*p >= 0xf0 && *p <= 0xf4) { cp = *p++ & 0x07; rest = 3; }
        else return false;
        unsigned n = rest;
        while (rest--) {
            if ((*p & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (*p++ & 0x3f);
        }
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) ||
            (n == 3 && cp < 0x10000) || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp < 0x20 ||
            (cp >= 0x7f && cp <= 0x9f) || (cp >= 0x2028 && cp <= 0x202e) ||
            (cp >= 0x2066 && cp <= 0x2069)) return false;
        if (cp != 0x20 && cp != 0xa0 && cp != 0x1680 &&
            !(cp >= 0x2000 && cp <= 0x200a) && cp != 0x202f &&
            cp != 0x205f && cp != 0x3000) content = true;
    }
    return content;
}

/* User-provided name is delivered as one exec argv element, never a
 * shell command. No pairing / disconnect / adapter power side effects. */
bool panel_audio_set_alias(const char *name)
{
    if (!panel_audio_alias_valid(name)) return false;
    char argument[PANEL_AUDIO_ALIAS_MAX+sizeof("variant:string:")];
    snprintf(argument, sizeof(argument), "variant:string:%s", name);
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            (void)dup2(fd, STDIN_FILENO);
            (void)dup2(fd, STDOUT_FILENO);
            (void)dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO) close(fd);
        }
        execl("/usr/bin/dbus-send", "dbus-send", "--system", "--print-reply",
              "--reply-timeout=2000", "--dest=org.bluez", "/org/bluez/hci0",
              "org.freedesktop.DBus.Properties.Set", "string:org.bluez.Adapter1",
              "string:Alias", argument, (char *)NULL);
        _exit(127);
    }
    int result;
    pid_t done;
    do { done = waitpid(pid, &result, 0); } while (done < 0 && errno == EINTR);
    if (done != pid || !WIFEXITED(result) || WEXITSTATUS(result) != 0) return false;
    panel_audio_state_t state;
    return panel_audio_status(&state) && !strcmp(state.adapter_alias, name);
}

bool panel_audio_pairing(bool enabled)
{
    if (enabled) {
        if (!panel_audio_agent_ready()) return false;
        if (!call(DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Powered variant:boolean:true 2>/dev/null")) return false;
        if (!call(DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Pairable variant:boolean:true 2>/dev/null")) return false;
        int fd = open(BT_PAIR_WINDOW, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) {
            close(fd);
            if (call(DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Discoverable variant:boolean:true 2>/dev/null"))
                return true;
        }
        (void)panel_audio_pairing(false);
        return false;
    }
    unlink(BT_PAIR_WINDOW);
    /* Stop both new pairing and discoverability, without powering off
     * Bluetooth or disconnecting existing paired/connected devices. */
    bool visible = call(DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Discoverable variant:boolean:false 2>/dev/null");
    bool pairable = call(DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Pairable variant:boolean:false 2>/dev/null");
    return visible && pairable;
}

bool panel_audio_bt_power(bool enabled)
{
    panel_audio_state_t state;
    if (!panel_audio_status(&state)) return false;
    if (!enabled) {
        /* No pairing window may survive leaving the Bluetooth audio source. */
        if (state.powered && !panel_audio_pairing(false)) return false;
        if (!state.powered) unlink(BT_PAIR_WINDOW);
    }
    if (state.powered == enabled && (enabled || state.connected == 0)) return true;
    const char *command = enabled
      ? DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Powered variant:boolean:true 2>/dev/null"
      : DBUS ADAPTER "org.freedesktop.DBus.Properties.Set string:org.bluez.Adapter1 string:Powered variant:boolean:false 2>/dev/null";
    if (!call(command)) return false;
    /* Do not trust the D-Bus reply alone. A disabled adapter cannot accept
     * a phone reconnect while other sources own the digital output. */
    return panel_audio_status(&state) && state.powered == enabled &&
           (enabled || state.connected == 0);
}

bool panel_audio_pairing_open(const panel_audio_state_t *state)
{
    return state->discoverable && state->pairable && access(BT_PAIR_WINDOW, F_OK) == 0;
}

static bool valid_path(const char *path)
{
    if (strncmp(path, "/org/bluez/hci0/dev_", sizeof("/org/bluez/hci0/dev_") - 1)) return false;
    for (; *path; ++path)
        if (!isalnum((unsigned char)*path) && *path != '/' && *path != '_') return false;
    return true;
}

bool panel_audio_disconnect(void)
{
    panel_audio_state_t state;
    if (!panel_audio_status(&state) || !valid_path(state.device_path)) return false;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), DBUS "%s org.bluez.Device1.Disconnect 2>/dev/null", state.device_path);
    return call(cmd);
}

static bool bt_command_valid(const char *command)
{
    return command && (!strcmp(command, "Play") || !strcmp(command, "Pause") ||
                       !strcmp(command, "Next") || !strcmp(command, "Previous"));
}

static bool bt_command_path(const char *target, const char *command)
{
    if (!target || !valid_path(target) || !bt_command_valid(command)) return false;
    bool player = strchr(target + sizeof("/org/bluez/hci0/dev_") - 1, '/') != NULL;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), DBUS "%s org.bluez.%s.%s 2>/dev/null", target,
             player ? "MediaPlayer1" : "MediaControl1", command);
    return call(cmd);
}

bool panel_audio_bt_command(const char *command)
{
    if (!bt_command_valid(command)) return false;
    panel_audio_state_t state;
    if (!panel_audio_status(&state)) return false;
    const char *target = *state.player ? state.player : state.control_connected ? state.device_path : NULL;
    return bt_command_path(target, command);
}

/* The AVRCP call and status read may each wait on D-Bus. Keep both out
 * of the LVGL event loop; there is never more than one child in flight.
 * A transport command uses the UI-supplied, validated cached player path. */
static pid_t bt_job_pid;
static int bt_job_fd = -1;
static panel_audio_bt_result_t bt_job_result;
static size_t bt_job_bytes;

static void bt_job_finish(void)
{
    if (bt_job_fd >= 0) close(bt_job_fd);
    bt_job_fd = -1;
    if (bt_job_pid > 0) {
        while (waitpid(bt_job_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    bt_job_pid = 0;
    bt_job_bytes = 0;
}

static bool bt_async_start(const char *player, const char *command, bool disconnect)
{
    if (bt_job_pid || (command && (!player || !valid_path(player) || !bt_command_valid(command)))) return false;
    int fd[2];
    if (pipe(fd) != 0) return false;
    if (fcntl(fd[0], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(fd[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(fd[0]); close(fd[1]); return false;
    }
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return false; }
    if (pid == 0) {
        close(fd[0]);
        panel_audio_bt_result_t result = {0};
        if (disconnect) {
            (void)panel_audio_pairing(false);
            result.command_ok = panel_audio_disconnect();
        } else {
            result.command_ok = !command || bt_command_path(player, command);
            result.status_ok = panel_audio_status(&result.state);
        }
        /* Result is smaller than PIPE_BUF; one write, then immediate exit. */
        ssize_t n;
        do { n = write(fd[1], &result, sizeof(result)); } while (n < 0 && errno == EINTR);
        close(fd[1]);
        _exit(n == (ssize_t)sizeof(result) ? 0 : 1);
    }
    close(fd[1]);
    bt_job_pid = pid;
    bt_job_fd = fd[0];
    bt_job_bytes = 0;
    return true;
}

bool panel_audio_bt_async_start(const char *player, const char *command)
{
    return bt_async_start(player, command, false);
}

bool panel_audio_bt_async_disconnect(void)
{
    return bt_async_start(NULL, NULL, true);
}

int panel_audio_bt_async_poll(panel_audio_bt_result_t *result)
{
    if (!result || bt_job_pid <= 0 || bt_job_fd < 0) return -1;
    ssize_t n = read(bt_job_fd, (char *)&bt_job_result + bt_job_bytes,
                     sizeof(bt_job_result) - bt_job_bytes);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n <= 0) { bt_job_finish(); return -1; }
    bt_job_bytes += (size_t)n;
    if (bt_job_bytes < sizeof(bt_job_result)) return 0;
    *result = bt_job_result;
    bt_job_finish();
    return 1;
}

void panel_audio_bt_async_cancel(void)
{
    if (bt_job_pid > 0) (void)kill(bt_job_pid, SIGKILL);
    bt_job_finish();
}
