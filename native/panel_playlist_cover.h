#ifndef PANEL_PLAYLIST_COVER_H
#define PANEL_PLAYLIST_COVER_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* The bridge writes small, content-addressed PNG thumbnails in this
 * private runtime directory. Never pass a gateway URL or arbitrary path
 * to LVGL's file system, and bound decoded RGBA to 36 KiB per cover. */
#define PLAYLIST_COVER_DIR "/tmp/panel-client/covers"
#define PLAYLIST_COVER_ROOT PLAYLIST_COVER_DIR "/"
#define PLAYLIST_COVER_MAX_DIM 96
#define PLAYLIST_COVER_MAX_FILE (64 * 1024)

static bool playlist_cover_path_valid(const char *path)
{
    if (!path) return false;
    size_t root = sizeof(PLAYLIST_COVER_ROOT) - 1;
    if (strncmp(path, PLAYLIST_COVER_ROOT, root)) return false;
    const char *name = path + root;
    if (strlen(name) != 68 || strcmp(name + 64, ".png")) return false;
    for (unsigned i = 0; i < 64; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') ||
              (name[i] >= 'a' && name[i] <= 'f'))) return false;
    return true;
}

static uint32_t playlist_png_u32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool playlist_png_dimensions(const uint8_t header[24], int *width, int *height)
{
    static const uint8_t magic[] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    if (memcmp(header, magic, sizeof(magic)) || playlist_png_u32(header + 8) != 13 ||
        memcmp(header + 12, "IHDR", 4)) return false;
    uint32_t w = playlist_png_u32(header + 16), h = playlist_png_u32(header + 20);
    if (!w || !h || w > PLAYLIST_COVER_MAX_DIM || h > PLAYLIST_COVER_MAX_DIM) return false;
    *width = (int)w;
    *height = (int)h;
    return true;
}

static bool playlist_cover_dimensions(const char *path, int *width, int *height)
{
    if (!playlist_cover_path_valid(path)) return false;
    struct stat stats;
    if (lstat(PLAYLIST_COVER_DIR, &stats) != 0 || !S_ISDIR(stats.st_mode)) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    uint8_t header[24];
    bool ok = fstat(fd, &stats) == 0 && S_ISREG(stats.st_mode) &&
        stats.st_size >= (off_t)sizeof(header) && stats.st_size <= PLAYLIST_COVER_MAX_FILE &&
        read(fd, header, sizeof(header)) == (ssize_t)sizeof(header) &&
        playlist_png_dimensions(header, width, height);
    close(fd);
    return ok;
}
#endif
