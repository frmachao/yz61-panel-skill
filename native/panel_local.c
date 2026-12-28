#define _POSIX_C_SOURCE 200809L
#include "panel_local.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BRIGHTNESS "/sys/class/backlight/pwm-backlight.0/brightness"
#define MAX_BRIGHTNESS "/sys/class/backlight/pwm-backlight.0/max_brightness"
#define BL_POWER "/sys/class/backlight/pwm-backlight.0/bl_power"
#define MEDIA_LIMIT 80
#define FILE_PATH_SIZE 512
#ifndef PANEL_LOCAL_PLAYER_PATH
#define PANEL_LOCAL_PLAYER_PATH "/usr/bin/mplayer"
#endif
#define PROGRESS_INTERVAL_MS 500
#define QUERY_TIMEOUT_MS 2500

static char media[MEDIA_LIMIT][FILE_PATH_SIZE];
static int media_count;
static int selected = -1;
static pid_t player;
static int player_input = -1;
static int player_output = -1;
static int progress_elapsed = -1, progress_duration = -1;
static uint64_t position_query_at, duration_query_at, last_position_at;
static bool position_pending, duration_pending, discard_position, saw_eof;
static char output_line[512];
static size_t output_used;
static bool output_overflow;
static enum local_repeat_mode repeat_mode = LOCAL_REPEAT_OFF;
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
    char previous[FILE_PATH_SIZE] = "";
    if (selected >= 0 && selected < media_count)
        memcpy(previous, media[selected], sizeof(previous));
    media_count = 0;
    selected = -1;
    unsigned remaining = 900;
    scan_directory(root, 0, &remaining);
    qsort(media, media_count, sizeof(media[0]), compare_paths);
    for (int i = 0; *previous && i < media_count; ++i) {
        if (!strcmp(previous, media[i])) { selected = i; break; }
    }
    if (selected < 0) failed = false;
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

static uint64_t local_now(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000 + (uint64_t)value.tv_nsec / 1000000;
}

static bool command(const char *text)
{
    if (player_input < 0) return false;
    size_t count = strlen(text);
    /* Every command fits PIPE_BUF; a nonblocking pipe cannot split it. */
    return write(player_input, text, count) == (ssize_t)count;
}

static int response_ms(const char *value)
{
    char *end;
    errno = 0;
    double seconds = strtod(value, &end);
    if (end == value || *end != '\0' || errno || !isfinite(seconds) ||
        seconds < 0 || seconds > (INT_MAX - 1) / 1000.0) return -1;
    return (int)(seconds * 1000 + 0.5);
}

static void output_response(char *line, uint64_t now)
{
    /* Only the solicited numeric answers affect the playback model. */
    if (position_pending && !strncmp(line, "ANS_TIME_POSITION=", 18)) {
        int value = response_ms(line + 18);
        position_pending = false;
        if (discard_position) {
            discard_position = false;
            position_query_at = 0;
            return;
        }
        if (value >= 0) {
            progress_elapsed = value;
            last_position_at = now;
        }
    } else if (duration_pending && !strncmp(line, "ANS_LENGTH=", 11)) {
        int value = response_ms(line + 11);
        duration_pending = false;
        if (value > 0) progress_duration = value;
    } else if (!strncmp(line, "Exiting... (End of file)", 23) || !strcmp(line, "EOF code: 1")) {
        saw_eof = true;
    }
}

static void drain_output(uint64_t now)
{
    if (player_output < 0) return;
    /* Bound work even if MPlayer prints extensive decoder diagnostics. */
    char chunk[1024];
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        ssize_t size = read(player_output, chunk, sizeof(chunk));
        if (size <= 0) return;
        for (ssize_t i = 0; i < size; ++i) {
            unsigned char c = (unsigned char)chunk[i];
            if (c == '\n' || c == '\r') {
                if (!output_overflow && output_used) {
                    output_line[output_used] = 0;
                    output_response(output_line, now);
                }
                output_used = 0;
                output_overflow = false;
            } else if (!output_overflow) {
                if (c == '\0' || output_used + 1 >= sizeof(output_line)) output_overflow = true;
                else output_line[output_used++] = (char)c;
            }
        }
    }
}

static void sample_progress(uint64_t now)
{
    if (position_pending && now - position_query_at >= QUERY_TIMEOUT_MS) {
        position_pending = false;
        discard_position = false;
    }
    if (duration_pending && now - duration_query_at >= QUERY_TIMEOUT_MS)
        duration_pending = false;
    if (progress_elapsed >= 0 && now - last_position_at >= QUERY_TIMEOUT_MS)
        progress_elapsed = -1;
    if (!position_pending && (!position_query_at || now - position_query_at >= PROGRESS_INTERVAL_MS)) {
        /* Ordinary slave queries can wake an already-paused MPlayer 1.3. */
        if (command("pausing_keep_force get_time_pos\n")) {
            position_query_at = now;
            position_pending = true;
        }
    }
    if (!duration_pending && (!duration_query_at || now - duration_query_at >=
                              (progress_duration > 0 ? 5000 : PROGRESS_INTERVAL_MS))) {
        if (command("pausing_keep_force get_time_length\n")) {
            duration_query_at = now;
            duration_pending = true;
        }
    }
}

bool local_progress(int *elapsed_ms, int *duration_ms)
{
    if (elapsed_ms) *elapsed_ms = progress_elapsed;
    if (duration_ms) *duration_ms = progress_duration;
    return player > 0 && progress_elapsed >= 0 && progress_duration > 0;
}

bool local_seek(int position_ms)
{
    if (!player || progress_duration <= 0 || position_ms < 0 || position_ms > progress_duration)
        return false;
    /* Do not seek exactly to EOF, which would advance the current queue. */
    if (position_ms == progress_duration) --position_ms;
    char text[80];
    snprintf(text, sizeof(text), "pausing_keep_force seek %d.%03d 2\n", position_ms / 1000, position_ms % 1000);
    if (!command(text)) return false;
    /* The old in-flight sample predates the seek. Never present the requested
     * position as confirmed until a following slave query actually replies. */
    progress_elapsed = -1;
    discard_position = position_pending;
    if (!position_pending) position_query_at = 0;
    return true;
}

enum local_repeat_mode local_repeat(void) { return repeat_mode; }
void local_repeat_set(enum local_repeat_mode mode)
{
    if (mode >= LOCAL_REPEAT_OFF && mode <= LOCAL_REPEAT_ONE) repeat_mode = mode;
}

static void reset_player(void)
{
    if (player_input >= 0) close(player_input);
    if (player_output >= 0) close(player_output);
    player_input = player_output = -1;
    player = 0;
    paused = false;
    progress_elapsed = progress_duration = -1;
    position_query_at = duration_query_at = last_position_at = 0;
    position_pending = duration_pending = discard_position = saw_eof = false;
    output_used = 0;
    output_overflow = false;
}

bool local_poll(void)
{
    if (!player) return false;
    uint64_t now = local_now();
    drain_output(now);
    int status;
    pid_t exited = waitpid(player, &status, WNOHANG);
    if (!exited) {
        if (!stopping) sample_progress(now);
        return false;
    }
    if (exited < 0 && errno == EINTR) return false;
    /* A child may exit between the first drain and waitpid. Read final EOF. */
    drain_output(now);
    bool success = exited == player && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    /* Never loop a file that failed to produce any evidence of real playback. */
    bool finished = success && (saw_eof || (progress_duration > 0 && last_position_at));
    failed = !stopping && !finished;
    reset_player();
    if (!stopping && finished && selected >= 0) {
        if (repeat_mode == LOCAL_REPEAT_ONE) local_play(selected);
        else if (selected + 1 < media_count) local_play(selected + 1);
        else if (repeat_mode == LOCAL_REPEAT_ALL && media_count) local_play(0);
    }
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

    int input[2], output[2];
    if (pipe(input) != 0) return;
    if (pipe(output) != 0) { close(input[0]); close(input[1]); return; }
    if (fcntl(input[1], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(input[1], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(output[0], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(output[0], F_SETFD, FD_CLOEXEC) < 0) {
        close(input[0]); close(input[1]); close(output[0]); close(output[1]);
        return;
    }
    pid_t parent = getpid();
    pid_t child = fork();
    if (child == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
#ifdef __linux__
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) _exit(1);
#endif
        if (getppid() != parent) _exit(1);
        close(input[1]);
        close(output[0]);
        if (dup2(input[0], STDIN_FILENO) < 0 ||
            dup2(output[1], STDOUT_FILENO) < 0 || dup2(output[1], STDERR_FILENO) < 0) _exit(1);
        if (input[0] != STDIN_FILENO) close(input[0]);
        if (output[1] != STDOUT_FILENO && output[1] != STDERR_FILENO) close(output[1]);
        execl(PANEL_LOCAL_PLAYER_PATH, "mplayer", "-noconfig", "all", "-slave",
              "-nolirc", "-novideo", "-ao", "alsa:device=speaker", "-quiet",
              media[index], (char *)NULL);
        _exit(1);
    }
    close(input[0]);
    close(output[1]);
    if (child < 0) {
        close(input[1]); close(output[0]);
        return;
    }
    player = child;
    player_input = input[1];
    player_output = output[0];
    failed = false;
}

void local_toggle(void)
{
    if (!player) {
        local_play(selected);
    } else if (command("pause\n")) {
        paused = !paused;
    }
}

void local_skip(int delta)
{
    if (selected < 0 || !media_count) return;
    local_play((selected + delta + media_count) % media_count);
}
