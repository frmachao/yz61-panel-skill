#define _POSIX_C_SOURCE 200809L
#include "panel_local.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BRIGHTNESS "/sys/class/backlight/pwm-backlight.0/brightness"
#define MAX_BRIGHTNESS "/sys/class/backlight/pwm-backlight.0/max_brightness"
#define BL_POWER "/sys/class/backlight/pwm-backlight.0/bl_power"
#define MEDIA_LIMIT 80
#define FILE_PATH_SIZE 512

static char media[MEDIA_LIMIT][FILE_PATH_SIZE];
static int media_count;
static int selected = -1;
static pid_t player;
static int player_input = -1;
static bool paused;
static bool failed;
static bool stopping;
static int read_number(const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    int value;
    int result = fscanf(file, "%d", &value);
    fclose(file);
    return result == 1 ? value : -1;
}

static bool write_brightness(int value)
{
    FILE *file = fopen(BRIGHTNESS, "w");
    if (!file) return false;
    bool written = fprintf(file, "%d\n", value) > 0;
    return fclose(file) == 0 && written;
}

static int read_volume(const char *command)
{
    FILE *output = popen(command, "r");
    if (!output) return -1;
    int volume = -1;
    char line[256];
    while (fgets(line, sizeof(line), output)) {
        const char *percent = strchr(line, '[');
        if (!strstr(line, ": Playback") || !percent) continue;
        int value;
        char unit;
        if (sscanf(percent, "[%d%c", &value, &unit) == 2 && unit == '%' &&
            value >= 0 && value <= 100) volume = value;
    }
    return pclose(output) == 0 ? volume : -1;
}

int panel_volume(void)
{
    return read_volume("LC_ALL=C /usr/bin/amixer sget Master 2>/dev/null");
}

int panel_set_volume(int delta)
{
    return read_volume(delta > 0 ?
        "LC_ALL=C /usr/bin/amixer sset Master 2+ 2>/dev/null" :
        "LC_ALL=C /usr/bin/amixer sset Master 2- 2>/dev/null");
}

int panel_brightness(void)
{
    int current = read_number(BRIGHTNESS);
    int maximum = read_number(MAX_BRIGHTNESS);
    return current >= 0 && maximum > 0 ? (current * 100 + maximum / 2) / maximum : -1;
}

int panel_set_brightness(int delta, int *brightness_before)
{
    int current = read_number(BRIGHTNESS);
    int maximum = read_number(MAX_BRIGHTNESS);
    if (current < 0 || maximum <= 0) return -1;
    int next = current + delta * maximum / 100;
    int minimum = maximum / 8;
    if (next < minimum) next = minimum;
    if (next > maximum) next = maximum;
    if (*brightness_before < 0) *brightness_before = current;
    return write_brightness(next) ? panel_brightness() : -1;
}

void panel_restore_brightness(int brightness_before)
{
    if (brightness_before >= 0) write_brightness(brightness_before);
}

int panel_screen_blank(void)
{
    int power = read_number(BL_POWER);
    return power < 0 ? -1 : power != 0;
}

bool panel_screen_set_blank(bool blank)
{
    FILE *file = fopen(BL_POWER, "w");
    if (!file) return false;
    bool written = fputs(blank ? "1\n" : "0\n", file) >= 0;
    return fclose(file) == 0 && written && panel_screen_blank() == blank;
}

static bool audio_file(const char *name)
{
    const char *suffix = strrchr(name, '.');
    if (!suffix) return false;
    static const char *const formats[] = {".mp3", ".wav", ".flac", ".m4a", ".aac", ".ogg", ".wma", ".ac3"};
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (!strcasecmp(suffix, formats[i])) return true;
    return false;
}

static void scan_directory(const char *root, unsigned depth, unsigned *remaining)
{
    DIR *directory = opendir(root);
    if (!directory) return;
    struct dirent *entry;
    while (*remaining && media_count < MEDIA_LIMIT && (entry = readdir(directory))) {
        --*remaining;
        if (entry->d_name[0] == '.') continue;
        char path[FILE_PATH_SIZE];
        int length = snprintf(path, sizeof(path), "%s/%s", root, entry->d_name);
        if (length < 0 || (size_t)length >= sizeof(path)) continue;
        struct stat info;
        if (lstat(path, &info) != 0) continue;
        if (S_ISDIR(info.st_mode) && depth < 3)
            scan_directory(path, depth + 1, remaining);
        else if (S_ISREG(info.st_mode) && audio_file(entry->d_name))
            strcpy(media[media_count++], path);
    }
    closedir(directory);
}

static int compare_paths(const void *left, const void *right)
{
    return strcasecmp(left, right);
}

void local_scan(void)
{
    if (local_active()) return;
    const char *root = getenv("PANEL_MEDIA_DIR");
    if (!root || root[0] != '/') root = "/mnt/sdcard";
    media_count = 0;
    selected = -1;
    unsigned remaining = 900;
    scan_directory(root, 0, &remaining);
    qsort(media, media_count, sizeof(media[0]), compare_paths);
}

int local_count(void) { return media_count; }
int local_index(void) { return selected; }
bool local_active(void) { return player > 0; }
bool local_paused(void) { return player > 0 && paused; }
bool local_error(void) { return failed; }

const char *local_title(int index)
{
    if (index < 0 || index >= media_count) return "";
    const char *name = strrchr(media[index], '/');
    return name ? name + 1 : media[index];
}

static void reset_player(void)
{
    if (player_input >= 0) close(player_input);
    player_input = -1;
    player = 0;
    paused = false;
}

bool local_poll(void)
{
    if (!player) return false;
    int status;
    if (waitpid(player, &status, WNOHANG) != player) return false;
    failed = !WIFEXITED(status) || WEXITSTATUS(status) != 0;
    reset_player();
    if (!stopping && !failed && selected >= 0 && selected + 1 < media_count)
        local_play(selected + 1);
    return true;
}

void local_stop(void)
{
    if (!player) return;
    stopping = true;
    close(player_input);
    player_input = -1;
    kill(player, SIGTERM);
    const struct timespec delay = {.tv_nsec = 10000000};
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (local_poll()) {
            failed = false;
            stopping = false;
            return;
        }
        nanosleep(&delay, NULL);
    }
    kill(player, SIGKILL);
    waitpid(player, NULL, 0);
    reset_player();
    failed = false;
    stopping = false;
}

void local_play(int index)
{
    if (index < 0 || index >= media_count) return;
    local_stop();
    selected = index;
    failed = true;

    int input[2];
    if (pipe(input) != 0) return;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0 || getppid() != parent) _exit(1);
        close(input[1]);
        if (dup2(input[0], STDIN_FILENO) < 0) _exit(1);
        if (input[0] != STDIN_FILENO) close(input[0]);
        execl("/usr/bin/mplayer", "mplayer", "-noconfig", "all", "-slave",
              "-nolirc", "-novideo", "-ao", "alsa:device=speaker", "-quiet",
              media[index], (char *)NULL);
        _exit(1);
    }
    close(input[0]);
    if (child < 0 || fcntl(input[1], F_SETFL, O_NONBLOCK) < 0) {
        if (child > 0) {
            kill(child, SIGTERM);
            waitpid(child, NULL, 0);
        }
        close(input[1]);
        return;
    }
    player = child;
    player_input = input[1];
    failed = false;
}

void local_toggle(void)
{
    if (!player) {
        local_play(selected);
    } else if (write(player_input, "pause\n", 6) == 6) {
        paused = !paused;
    }
}

void local_skip(int delta)
{
    if (selected < 0 || !media_count) return;
    local_play((selected + delta + media_count) % media_count);
}
