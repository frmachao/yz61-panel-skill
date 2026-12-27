#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
    struct fb_var_screeninfo variable;
    struct fb_fix_screeninfo fixed;
    int framebuffer = open("/dev/fb0", O_RDONLY);
    if (framebuffer < 0 || ioctl(framebuffer, FBIOGET_VSCREENINFO, &variable) < 0 ||
        ioctl(framebuffer, FBIOGET_FSCREENINFO, &fixed) < 0) {
        fprintf(stderr, "Framebuffer probe failed: %s\n", strerror(errno));
        return 1;
    }
    printf("Framebuffer %ux%u, virtual %ux%u, %u bpp, stride %u, memory %u\n",
           variable.xres, variable.yres, variable.xres_virtual, variable.yres_virtual,
           variable.bits_per_pixel, fixed.line_length, fixed.smem_len);
    printf("Offsets %u,%u, RGB offsets %u,%u,%u, channel lengths %u,%u,%u\n",
           variable.xoffset, variable.yoffset, variable.red.offset,
           variable.green.offset, variable.blue.offset,
           variable.red.length, variable.green.length, variable.blue.length);
    close(framebuffer);

    int touch = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (touch < 0) {
        fprintf(stderr, "Touch probe failed: %s\n", strerror(errno));
        return 1;
    }
    int axes[] = {ABS_X, ABS_Y, ABS_MT_POSITION_X, ABS_MT_POSITION_Y};
    for (unsigned index = 0; index < sizeof(axes) / sizeof(axes[0]); index++) {
        struct input_absinfo axis;
        if (ioctl(touch, EVIOCGABS(axes[index]), &axis) == 0) {
            printf("Touch axis %d range %d..%d\n", axes[index], axis.minimum, axis.maximum);
        }
    }
    close(touch);
    return 0;
}
