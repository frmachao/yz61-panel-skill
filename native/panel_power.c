#define _POSIX_C_SOURCE 200809L
#include "panel_power.h"

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#define KEY_DIR "/sys/class/gpio/gpio43/direction"
#define KEY_VALUE "/sys/class/gpio/gpio43/value"

enum { DEBOUNCE_MS = 30, LONG_PRESS_MS = 3000, MAX_SAMPLE_GAP_MS = 250 };
static int key_fd = -1;
static bool armed;
static bool candidate_pressed, pressed, long_sent;
static uint64_t candidate_since, pressed_since, last_sample_at;

static bool write_setting(const char *path, const char *value, size_t count)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = write(fd, value, count) == (ssize_t)count;
    close(fd);
    return ok;
}

bool panel_power_open(void)
{
    if (access(KEY_DIR, F_OK) != 0)
        (void)write_setting("/sys/class/gpio/export", "43", 2);
    if (!write_setting(KEY_DIR, "in", 2)) return false;
    key_fd = open(KEY_VALUE, O_RDONLY | O_CLOEXEC);
    return key_fd >= 0;
}

/* A boot-time hold, read error or sampling gap during a press requires a new release. */
static enum panel_power_press sample_key(char level, uint64_t now)
{
    bool interrupted_press = (candidate_pressed || pressed) && now - last_sample_at > MAX_SAMPLE_GAP_MS;
    last_sample_at = now;
    if (interrupted_press || (level != '0' && level != '1')) {
        armed = false;
        pressed = false;
        candidate_pressed = true;
        candidate_since = now;
        return PANEL_POWER_NONE;
    }

    bool down = level == '0';
    if (down != candidate_pressed) {
        candidate_pressed = down;
        candidate_since = now;
    }
    if (now - candidate_since < DEBOUNCE_MS) return PANEL_POWER_NONE;
    if (!armed) {
        if (!down) {
            armed = true;
            pressed = false;
        }
        return PANEL_POWER_NONE;
    }
    if (down != pressed) {
        pressed = down;
        if (down) {
            pressed_since = candidate_since;
            long_sent = false;
        } else if (!long_sent) {
            return candidate_since - pressed_since < LONG_PRESS_MS ? PANEL_POWER_SHORT : PANEL_POWER_LONG;
        }
    }
    if (pressed && !long_sent && now - pressed_since >= LONG_PRESS_MS) {
        long_sent = true;
        return PANEL_POWER_LONG;
    }
    return PANEL_POWER_NONE;
}

enum panel_power_press panel_power_poll(uint64_t now)
{
    if (key_fd < 0) return PANEL_POWER_NONE;
    char level = 0;
    if (lseek(key_fd, 0, SEEK_SET) < 0 || read(key_fd, &level, 1) != 1) level = 0;
    return sample_key(level, now);
}

void panel_power_close(void)
{
    if (key_fd >= 0) close(key_fd);
    key_fd = -1;
}

bool panel_power_reboot(void)
{
    char *const argv[] = {"reboot", NULL};
    pid_t pid;
    if (posix_spawn(&pid, "/sbin/reboot", NULL, NULL, argv, environ) != 0) return false;
    int status;
    pid_t done;
    do { done = waitpid(pid, &status, 0); } while (done < 0 && errno == EINTR);
    return done == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
