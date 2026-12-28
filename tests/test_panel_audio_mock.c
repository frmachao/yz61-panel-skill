#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* Replace all hardware I/O before including implementation. No real I2C
 * or GPIO operations are possible from this test. */
static int mock_open(const char *, int, ...);
static int mock_close(int);
static int mock_access(const char *, int);
static ssize_t mock_read(int, void *, size_t);
static ssize_t mock_write(int, const void *, size_t);
static off_t mock_lseek(int, off_t, int);
static int mock_ioctl(int, unsigned long, ...);
static int mock_nanosleep(const struct timespec *, struct timespec *);
static FILE *mock_popen(const char *, const char *);
static int mock_pclose(FILE *);
static int mock_unlink(const char *);
#define open mock_open
#define close mock_close
#define access mock_access
#define read mock_read
#define write mock_write
#define lseek mock_lseek
#define ioctl mock_ioctl
#define nanosleep mock_nanosleep
#define popen mock_popen
#define pclose mock_pclose
#define unlink mock_unlink
#include "../native/panel_audio.c"
#undef open
#undef close
#undef access
#undef read
#undef write
#undef lseek
#undef ioctl
#undef nanosleep
#undef popen
#undef pclose
#undef unlink

static char mute_value = '1';
static uint8_t writes[128];
static unsigned write_count;
static bool fail_bus;
static int mock_open(const char *p, int flags, ...)
{
    (void)flags;
    if (!strcmp(p, "/dev/i2c-1")) return 5;
    if (!strcmp(p, AMP_MUTE)) return 6;
    if (!strcmp(p, "/sys/class/gpio/gpio42/direction")) return 7;
    if (!strcmp(p, BT_PAIR_WINDOW)) return 8;
    return -1;
}
static int mock_close(int fd) { (void)fd; return 0; }
static int mock_unlink(const char *p) { assert(!strcmp(p, BT_PAIR_WINDOW)); return 0; }
static int mock_access(const char *p, int m) { (void)p;(void)m;return 0; }
static ssize_t mock_read(int fd, void *b, size_t n)
{ assert(fd == 6 && n == 1); *(char*)b = mute_value; return 1; }
static ssize_t mock_write(int fd, const void *b, size_t n)
{
    if (fd == 6) { assert(n == 1); mute_value = *(char*)b; }
    else {
        assert(fd == 7 && n == 3 && !memcmp(b,"low",3));
        mute_value = '0';
    }
    return (ssize_t)n;
}
static off_t mock_lseek(int fd, off_t a, int b)
{ assert(fd == 6 && a == 0 && b == SEEK_SET); return 0; }
static int mock_ioctl(int fd, unsigned long cmd, ...)
{
    assert(fd == 5 && cmd == I2C_RDWR);
    va_list ap; va_start(ap, cmd);
    struct panel_i2c_xfer *x = va_arg(ap, struct panel_i2c_xfer *);
    va_end(ap);
    assert(x->nmsgs == 1 && x->msgs->addr == 0x44 && x->msgs->len == 1 && x->msgs->flags == 0);
    if (fail_bus) return -1;
    assert(write_count < sizeof(writes));
    writes[write_count++] = *x->msgs->buf;
    return 1;
}
static int mock_nanosleep(const struct timespec *a, struct timespec *b)
{ (void)a;(void)b;return 0; }

static char calls[64][512];
static unsigned call_count;
static bool simulate_bt, mock_bt_powered, mock_bt_connected, reject_power_readback;
static FILE *mock_popen(const char *cmd, const char *mode)
{
    assert(!strcmp(mode, "r") && call_count < 64);
    snprintf(calls[call_count++], sizeof(calls[0]), "%s", cmd);
    FILE *f = tmpfile();
    assert(f);
    if (simulate_bt) {
        if (strstr(cmd, "Powered variant:boolean:true") && !reject_power_readback)
            mock_bt_powered=true;
        if (strstr(cmd, "Powered variant:boolean:false") && !reject_power_readback) {
            mock_bt_powered=false; mock_bt_connected=false;
        }
        if (strstr(cmd, "GetManagedObjects")) {
            fprintf(f,
                "         object path \"/org/bluez/hci0\"\n"
                "               string \"org.bluez.Adapter1\"\n"
                "                     string \"Powered\"\n"
                "                     variant boolean %s\n"
                "         object path \"/org/bluez/hci0/dev_TEST\"\n"
                "               string \"org.bluez.Device1\"\n"
                "                     string \"Connected\"\n"
                "                     variant boolean %s\n"
                "                     string \"Paired\"\n"
                "                     variant boolean true\n",
                mock_bt_powered ? "true" : "false", mock_bt_connected ? "true" : "false");
            rewind(f);
        }
    }
    return f;
}
static int mock_pclose(FILE *f) { return fclose(f); }

static void test_pairing(void)
{
    assert(!panel_audio_pairing(true));
    agent_pid = getpid(); /* The mock reports the window and readiness file present. */
    assert(panel_audio_pairing(true));
    assert(call_count == 3 && strstr(calls[0], "Powered variant:boolean:true"));
    assert(strstr(calls[1], "Pairable variant:boolean:true"));
    assert(strstr(calls[2], "Discoverable variant:boolean:true"));
    assert(panel_audio_pairing(false));
    assert(call_count == 5 && strstr(calls[3], "Discoverable variant:boolean:false"));
    assert(strstr(calls[4], "Pairable variant:boolean:false"));
}

static void test_bt_power_gate(void)
{
    simulate_bt=true; mock_bt_powered=true; mock_bt_connected=true;
    unsigned first=call_count;
    assert(panel_audio_bt_power(false));
    assert(!mock_bt_powered && !mock_bt_connected);
    assert(panel_audio_bt_power(false)); /* idempotent */
    assert(panel_audio_bt_power(true));
    assert(mock_bt_powered);
    reject_power_readback=true;
    assert(!panel_audio_bt_power(false)); /* method success is insufficient */
    assert(mock_bt_powered);
    for (unsigned i=first;i<call_count;i++)
        assert(!strstr(calls[i],"RemoveDevice")); /* never forget pairings */
    simulate_bt=false;
}

static void test_amp(void)
{
    assert(panel_audio_volume() == -1);
    /* Cold boot must never show a made-up volume after a failed I2C write. */
    fail_bus = true;
    assert(!panel_audio_initialize() && panel_audio_get_volume() == -1);
    assert(mute_value == '0');
    fail_bus = false;
    assert(panel_audio_initialize());
    const uint8_t init[] = {0xc0,0xa0,0xe0,0x60,0x70,0x61,0x71,0x80,0x19,0x48,0x6e,0x7e,0x1a};
    assert(write_count == sizeof(init) && !memcmp(writes, init, sizeof(init)));
    assert(mute_value == '1' && panel_audio_volume() == 8);
    assert(panel_audio_get_volume() == 27);
    assert(panel_audio_set_volume(1) == 9 && writes[write_count-1] == 0x18);
    assert(panel_audio_select(PANEL_AUDIO_AUX));
    assert(writes[write_count-2] == 0x51 && writes[write_count-1] == 0x1a);
    assert(panel_audio_set_volume(100) == 30 && writes[write_count-1] == 0x04);
    assert(panel_audio_set_mute(true) && panel_audio_muted() == 1);
    assert(panel_audio_select(PANEL_AUDIO_DIGITAL));
    assert(mute_value == '0' && panel_audio_volume() == 9 && writes[write_count-1] == 0x18);
    assert(panel_audio_set_volume(100) == 30 && writes[write_count-1] == 0x03);
    assert(panel_audio_set_tone(false, 1) == 9 && writes[write_count-1] == 0x6d);
    assert(panel_audio_set_tone(true, -1) == 7 && writes[write_count-1] == 0x77);
    assert(panel_audio_set_mute(false) && panel_audio_muted() == 0);
    fail_bus = true;
    assert(!panel_audio_select(PANEL_AUDIO_AUX) && mute_value == '0' && panel_audio_volume() == -1);
    assert(!panel_audio_set_mute(false) && panel_audio_set_tone(false, 1) == -1);
}

static void test_bluez(void)
{
    const char fixture[] =
        "         object path \"/org/bluez/hci0\"\n"
        "               string \"org.bluez.Adapter1\"\n"
        "                     string \"Alias\"\n"
        "                     variant string \"Room \"music\"\"\n"
        "                     string \"Name\"\n"
        "                     variant string \"st_1024\"\n"
        "                     string \"Powered\"\n"
        "                     variant boolean true\n"
        "                     string \"Discoverable\"\n"
        "                     variant boolean false\n"
        "                     string \"Pairable\"\n"
        "                     variant boolean true\n"
        "         object path \"/org/bluez/hci0/dev_DEAD/player0\"\n"
        "               string \"org.bluez.MediaPlayer1\"\n"
        "                     string \"Status\"\n"
        "                     variant string \"playing\"\n"
        "                     string \"Track\"\n"
        "                     variant array [\n"
        "                              string \"Title\"\n"
        "                              variant string \"Stale\"\n"
        "                     ]\n"
        "         object path \"/org/bluez/hci0/dev_GOOD/player0\"\n"
        "               string \"org.bluez.MediaPlayer1\"\n"
        "                     string \"Track\"\n"
        "                     variant array [\n"
        "                              string \"Title\"\n"
        "                              variant string \"Actual song\"\n"
        "                              string \"Artist\"\n"
        "                              variant string \"Actual artist\"\n"
        "                              string \"Duration\"\n"
        "                              variant uint32 185000\n"
        "                     ]\n"
        "                     string \"Status\"\n"
        "                     variant string \"paused\"\n"
        "                     string \"Position\"\n"
        "                     variant uint32 63000\n"
        "         object path \"/org/bluez/hci0/dev_GOOD\"\n"
        "               string \"org.bluez.Device1\"\n"
        "                     string \"Alias\"\n"
        "                     variant string \"My phone\"\n"
        "                     string \"Connected\"\n"
        "                     variant boolean true\n"
        "               string \"org.bluez.MediaControl1\"\n"
        "                     string \"Connected\"\n"
        "                     variant boolean false\n";
    FILE *f = tmpfile();
    assert(f && fwrite(fixture,1,sizeof(fixture)-1,f)==sizeof(fixture)-1);
    rewind(f);
    panel_audio_state_t s;
    assert(read_bt_state(f,&s));
    fclose(f);
    assert(s.powered && !s.discoverable && s.pairable && s.connected == 1);
    assert(!strcmp(s.adapter_alias, "Room \"music\""));
    assert(!strcmp(s.adapter_name, "st_1024"));
    assert(!strcmp(s.player, "/org/bluez/hci0/dev_GOOD/player0"));
    assert(!strcmp(s.device, "My phone") && !strcmp(s.title, "Actual song"));
    assert(!strcmp(s.artist, "Actual artist") && !strcmp(s.status, "paused"));
    assert(!strcmp(s.playback_status, s.status));
    assert(s.position_known && s.position_ms == 63000);
    assert(s.duration_known && s.duration_ms == 185000);
    uint32_t ms;
    assert(bt_milliseconds("variant uint32 0\n", &ms) && ms == 0);
    assert(!bt_milliseconds("variant uint32 4294967295\n", &ms));
    assert(!bt_milliseconds("variant uint32 -1\n", &ms));
    assert(!bt_milliseconds("variant uint32 23invalid\n", &ms));
}

static void test_alias(void)
{
    assert(panel_audio_alias_valid("Living room"));
    char parsed[64];
    assert(quoted("variant string \"Backslash \\ name and \"quotes\"\"", parsed, sizeof(parsed)));
    assert(!strcmp(parsed, "Backslash \\ name and \"quotes\""));
    assert(panel_audio_alias_valid("客厅音箱"));
    assert(panel_audio_alias_valid("Music $(id); \"quoted\""));
    assert(!panel_audio_alias_valid(""));
    assert(!panel_audio_alias_valid("  "));
    assert(!panel_audio_alias_valid("one\ntwo"));
    assert(!panel_audio_alias_valid("\xC0\xAF"));
    assert(!panel_audio_alias_valid("\xED\xA0\x80"));
    assert(!panel_audio_alias_valid("\xF4\x90\x80\x80"));
    assert(!panel_audio_alias_valid("\xE2\x80\xAE"));
    char max[250];
    memset(max, 'a', sizeof(max));
    max[248] = 0;
    assert(panel_audio_alias_valid(max));
    max[248] = 'a';
    max[249] = 0;
    assert(!panel_audio_alias_valid(max));
}

int main(void)
{
    test_amp();
    test_bluez();
    test_alias();
    test_pairing();
    test_bt_power_gate();
    puts("panel_audio mock tests passed");
}
