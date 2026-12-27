#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static FILE *mock_popen(const char *, const char *);
static int mock_pclose(FILE *);
#define popen mock_popen
#define pclose mock_pclose
#include "../native/panel_audio.c"
#undef popen
#undef pclose

static bool fail_reply;
static bool new_track;
static bool no_player;
static const char fixture[] =
    "         object path \"/org/bluez/hci0\"\n"
    "               string \"org.bluez.Adapter1\"\n"
    "                     string \"Powered\"\n"
    "                     variant boolean true\n"
    "         object path \"/org/bluez/hci0/dev_AA\"\n"
    "               string \"org.bluez.Device1\"\n"
    "                     string \"Connected\"\n"
    "                     variant boolean true\n"
    "                     string \"Paired\"\n"
    "                     variant boolean true\n"
    "                     string \"ServicesResolved\"\n"
    "                     variant boolean true\n"
    "                     string \"Alias\"\n"
    "                     variant string \"Test phone\"\n"
    "               string \"org.bluez.MediaControl1\"\n"
    "                     string \"Connected\"\n"
    "                     variant boolean true\n"
    "         object path \"/org/bluez/hci0/dev_AA/fd0\"\n"
    "               string \"org.bluez.MediaTransport1\"\n"
    "                     string \"Device\"\n"
    "                     variant object path \"/org/bluez/hci0/dev_AA\"\n"
    "                     string \"State\"\n"
    "                     variant string \"active\"\n"
    "         object path \"/org/bluez/hci0/dev_AA/player0\"\n"
    "               string \"org.bluez.MediaPlayer1\"\n"
    "                     string \"Status\"\n"
    "                     variant string \"playing\"\n"
    "                     string \"Track\"\n"
    "                     variant array [\n"
    "                              string \"Title\"\n"
    "                              variant string \"Synthetic test metadata\"\n"
    "                     ]\n";

static FILE *mock_popen(const char *command, const char *mode)
{
    assert(!strcmp(mode, "r"));
    struct timespec delay = {.tv_nsec=250000000};
    nanosleep(&delay, NULL); /* Artificial D-Bus delay, no actual device. */
    FILE *f = tmpfile();
    assert(f);
    fail_reply = strstr(command, "MediaPlayer1.Pause") != NULL ||
        (no_player && !strstr(command, "MediaControl1.Play") && !strstr(command, "GetManagedObjects"));
    if (strstr(command, "GetManagedObjects")) {
        if (no_player) {
            const char *player = strstr(fixture, "         object path \"/org/bluez/hci0/dev_AA/player0\"");
            assert(player && fwrite(fixture, 1, (size_t)(player - fixture), f) == (size_t)(player - fixture));
        } else if (new_track) {
            const char *old_title = strstr(fixture, "Synthetic test metadata");
            assert(old_title);
            size_t prefix = (size_t)(old_title - fixture);
            assert(fwrite(fixture,1,prefix,f)==prefix);
            fputs("Synthetic next metadata", f);
            fputs(old_title + strlen("Synthetic test metadata"), f);
        } else {
            assert(fwrite(fixture,1,sizeof(fixture)-1,f)==sizeof(fixture)-1);
        }
        rewind(f);
    }
    return f;
}
static int mock_pclose(FILE *f)
{
    int rc = fclose(f);
    return fail_reply ? 1 : rc;
}

static uint64_t ticks(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}

static panel_audio_bt_result_t wait_result(void)
{
    panel_audio_bt_result_t result;
    uint64_t deadline = ticks() + 3000;
    int rc;
    do {
        rc = panel_audio_bt_async_poll(&result);
        assert(ticks() < deadline);
        if (!rc) {
            struct timespec delay = {.tv_nsec=10000000};
            nanosleep(&delay,NULL);
        }
    } while (!rc);
    assert(rc == 1);
    return result;
}

int main(void)
{
    const char *path = "/org/bluez/hci0/dev_AA/player0";
    assert(!panel_audio_bt_async_start("/org/bluez/hci0/dev_AA;evil", "Play"));
    assert(!panel_audio_bt_async_start(path, "Invalid"));
    uint64_t begin = ticks();
    assert(panel_audio_bt_async_start(path, "Play"));
    assert(ticks()-begin < 150);
    panel_audio_bt_result_t pending;
    assert(panel_audio_bt_async_poll(&pending) == 0);
    assert(!panel_audio_bt_async_start(path, "Pause"));
    panel_audio_bt_result_t result = wait_result();
    assert(result.command_ok && result.status_ok);
    assert(result.state.connected == 1 && !strcmp(result.state.status, "playing"));
    assert(result.state.paired && result.state.services_resolved);
    assert(result.state.control_connected && result.state.streaming);
    assert(!strcmp(result.state.title, "Synthetic test metadata"));
    /* Command ACK is not evidence that the remote title has changed. */
    assert(panel_audio_bt_async_start(path,"Next"));
    result = wait_result();
    assert(result.command_ok && result.status_ok);
    assert(!strcmp(result.state.title, "Synthetic test metadata"));
    new_track = true;
    assert(panel_audio_bt_async_start(NULL,NULL));
    result = wait_result();
    assert(result.status_ok && !strcmp(result.state.title, "Synthetic next metadata"));
    assert(panel_audio_bt_async_start(path,"Pause"));
    result = wait_result();
    assert(!result.command_ok && result.status_ok && !strcmp(result.state.status,"playing"));
    assert(panel_audio_bt_async_start(NULL,NULL));
    begin = ticks();
    panel_audio_bt_async_cancel();
    assert(ticks()-begin < 150);
    assert(panel_audio_bt_async_poll(&pending) == -1);
    assert(panel_audio_bt_async_start(NULL,NULL));
    result = wait_result();
    assert(result.status_ok);
    no_player = true;
    assert(panel_audio_bt_async_start("/org/bluez/hci0/dev_AA", "Play"));
    result = wait_result();
    assert(result.command_ok && result.status_ok && !*result.state.player);
    assert(result.state.control_connected && result.state.streaming);
    puts("Bluetooth asynchronous command mock passed");
}
