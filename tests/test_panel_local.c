#define _DARWIN_C_SOURCE

#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* The test binary also acts as a synthetic slave process; no media is read,
 * no sound is produced, and no actual MPlayer executable is invoked. */
static const char *test_player_path;
#define PANEL_LOCAL_PLAYER_PATH test_player_path
#include "../native/panel_local.c"

static void nap(void)
{
    const struct timespec delay = {.tv_nsec=10000000};
    nanosleep(&delay, NULL);
}

static int mock_slave(void)
{
    char line[128];
    int position = 1250;
    bool paused = false, silent = false;
    while (fgets(line, sizeof(line), stdin)) {
        if (!strcmp(line, "pause\n")) paused = !paused;
        else if (!strcmp(line, "pausing_keep_force get_time_pos\n")) {
            if (silent) continue;
            /* Simulate MPlayer splitting a response across reads. */
            fputs("ANS_TIME_", stdout); fflush(stdout);
            nap();
            printf("POSITION=%d.%03d\r\n", position / 1000, position % 1000);
        } else if (!strcmp(line, "pausing_keep_force get_time_length\n")) {
            printf("ANS_LENGTH=12.000\n");
        } else if (!strncmp(line, "pausing_keep_force seek ", 24)) {
            int seconds, millis, type;
            assert(sscanf(line + 24, "%d.%d %d", &seconds, &millis, &type) == 3 && type == 2);
            position = seconds * 1000 + millis;
        } else if (!strcmp(line,"test_eof\n")) {
            puts("Exiting... (End of file)");
            return 0;
        } else if (!strcmp(line,"test_failure\n")) return 7;
        else if (!strcmp(line,"test_silent\n")) silent = true;
        else if (!strcmp(line,"test_resume_answers\n")) silent = false;
        else if (!strcmp(line,"test_expect_pause\n")) assert(paused);
        else if (!strcmp(line,"test_expect_play\n")) assert(!paused);
        else return 9; /* Includes unprefixed query/seek that may unpause. */
        fflush(stdout);
    }
    return 0;
}

static void expect_progress(int wanted)
{
    int elapsed, duration;
    uint64_t timeout = local_now() + 4000;
    do {
        (void)local_poll();
        if (local_progress(&elapsed, &duration) && elapsed == wanted && duration == 12000) return;
        nap();
    } while (local_now() < timeout);
    fprintf(stderr, "progress mismatch: %d / %d wanted %d / 12000\n", elapsed, duration, wanted);
    assert(false);
}

static void expect_exit(bool active, int index, bool error)
{
    uint64_t timeout = local_now() + 3000;
    do {
        if (local_poll()) {
            assert(local_active() == active);
            assert(local_index() == index);
            assert(local_error() == error);
            return;
        }
        nap();
    } while (local_now() < timeout);
    assert(false);
}

static void create_empty(const char *root, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, name);
    int fd = open(path, O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);
}

static void remove_empty(const char *root, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, name);
    assert(unlink(path) == 0);
}

int main(int argc, char **argv)
{
    (void)argc;
    if (!strcmp(argv[0], "mplayer")) return mock_slave();
    test_player_path = argv[0];
    signal(SIGPIPE, SIG_IGN);
    char fixture[] = "/tmp/panel-local-test.XXXXXX";
    assert(mkdtemp(fixture));
    assert(setenv("PANEL_MEDIA_DIR", fixture, 1) == 0);
    create_empty(fixture, "a.wav");
    create_empty(fixture, "b.wav");
    local_scan();
    assert(local_count() == 2 && local_index() == -1);
    assert(!local_seek(1));
    assert(local_repeat() == LOCAL_REPEAT_OFF);
    local_play(0);
    int elapsed, duration;
    assert(local_active() && !local_progress(&elapsed,&duration));
    assert(elapsed == -1 && duration == -1);
    expect_progress(1250);
    local_toggle();
    assert(local_paused() && command("test_expect_pause\n"));
    assert(!local_seek(-1) && !local_seek(12001));
    /* Force one old sample in flight, then seek. It must not be used as the new position. */
    position_query_at = 0;
    (void)local_poll();
    assert(local_seek(5000));
    assert(!local_progress(&elapsed, &duration) && elapsed == -1 && duration == 12000);
    expect_progress(5000);
    assert(local_paused() && command("test_expect_pause\n"));
    local_toggle();
    assert(!local_paused() && command("test_expect_play\n"));
    assert(local_seek(12000));
    expect_progress(11999);
    assert(command("test_silent\n"));
    uint64_t timeout = local_now() + 3500;
    while (local_now() < timeout) { (void)local_poll(); nap(); }
    assert(!local_progress(&elapsed, &duration) && elapsed == -1 && duration == 12000);
    assert(command("test_resume_answers\n"));
    expect_progress(11999);
    local_repeat_set(LOCAL_REPEAT_ONE);
    assert(local_repeat() == LOCAL_REPEAT_ONE && command("test_eof\n"));
    expect_exit(true, 0, false);
    expect_progress(1250);
    local_repeat_set(LOCAL_REPEAT_OFF);
    assert(command("test_eof\n"));
    expect_exit(true, 1, false);
    local_repeat_set(LOCAL_REPEAT_ALL);
    expect_progress(1250);
    assert(command("test_eof\n"));
    expect_exit(true, 0, false);
    local_skip(1);
    assert(local_index() == 1);
    local_repeat_set(LOCAL_REPEAT_OFF);
    expect_progress(1250);
    assert(command("test_eof\n"));
    expect_exit(false, 1, false);
    assert(!local_progress(&elapsed,&duration) && elapsed == -1 && duration == -1);
    create_empty(fixture, "0.wav");
    local_scan();
    assert(local_count() == 3 && local_index() == 2 && !strcmp(local_title(local_index()), "b.wav"));
    local_play(2);
    expect_progress(1250);
    local_repeat_set(LOCAL_REPEAT_ONE);
    assert(command("test_failure\n"));
    expect_exit(false, 2, true);
    local_toggle();
    expect_progress(1250);
    local_stop();
    assert(!local_active() && !local_error() && local_index() == 2);
    remove_empty(fixture,"b.wav");
    local_scan();
    assert(local_index() == -1 && local_count() == 2);
    remove_empty(fixture,"a.wav");
    remove_empty(fixture,"0.wav");
    assert(rmdir(fixture) == 0);
    puts("Local progress, seek, paused state, repeat modes, failure, and rescan verified with a synthetic slave.");
    return 0;
}
