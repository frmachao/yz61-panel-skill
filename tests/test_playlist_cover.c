#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include <assert.h>
#include <stdio.h>
#include "../native/panel_playlist_cover.h"

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *path = PLAYLIST_COVER_ROOT
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.png";
    assert(playlist_cover_path_valid(path));
    assert(!playlist_cover_path_valid("/etc/passwd"));
    assert(!playlist_cover_path_valid(PLAYLIST_COVER_ROOT "../escape.png"));
    assert(!playlist_cover_path_valid(PLAYLIST_COVER_ROOT "a.png"));
    assert(!playlist_cover_path_valid(PLAYLIST_COVER_ROOT
        "A123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.png"));
    int w, h;
    assert(!playlist_cover_dimensions("/etc/passwd", &w, &h));
    FILE *f = fopen(argv[1], "rb");
    uint8_t header[24];
    assert(f && fread(header, 1, sizeof(header), f) == sizeof(header));
    fclose(f);
    assert(playlist_png_dimensions(header, &w, &h) && w == 96 && h == 48);
    header[23] = 97;
    assert(!playlist_png_dimensions(header, &w, &h));
    header[23] = 0;
    assert(!playlist_png_dimensions(header, &w, &h));
    header[23] = 48;
    header[1] = 'J';
    assert(!playlist_png_dimensions(header, &w, &h));
    puts("playlist cover tests passed");
}
