#define _POSIX_C_SOURCE 200809L
#include "panel_settings.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifndef PANEL_SETTINGS_DIR
#define PANEL_SETTINGS_DIR "/usr/data/panel-client"
#endif
#define IDLE_PATH PANEL_SETTINGS_DIR "/idle-timeout"

static bool supported_timeout(unsigned long seconds)
{
    return seconds == 0 || seconds == PANEL_IDLE_DEFAULT || seconds == 60 || seconds == 120;
}

unsigned panel_idle_timeout_load(void)
{
    FILE *file = fopen(IDLE_PATH, "r");
    if (!file) return PANEL_IDLE_DEFAULT;
    char line[16];
    bool read = fgets(line, sizeof(line), file) && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!read) return PANEL_IDLE_DEFAULT;

    char *end;
    unsigned long seconds = strtoul(line, &end, 10);
    if (end == line || (*end && (*end != '\n' || end[1])) || !supported_timeout(seconds))
        return PANEL_IDLE_DEFAULT;
    return (unsigned)seconds;
}

bool panel_idle_timeout_save(unsigned seconds)
{
    if (!supported_timeout(seconds)) return false;
    int directory = open(PANEL_SETTINGS_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) return false;
    char temporary[] = IDLE_PATH ".XXXXXX";
    int fd = mkstemp(temporary);
    if (fd < 0) {
        close(directory);
        return false;
    }

    char value[8];
    int length = snprintf(value, sizeof(value), "%u\n", seconds);
    bool written = write(fd, value, (size_t)length) == length && fsync(fd) == 0;
    bool closed = close(fd) == 0;
    bool replaced = written && closed && rename(temporary, IDLE_PATH) == 0;
    if (replaced) {
        if (fsync(directory) != 0) perror("Could not sync updated panel settings");
    } else {
        unlink(temporary);
    }
    close(directory);
    return replaced;
}
