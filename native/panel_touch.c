#define _POSIX_C_SOURCE 200809L
#include "panel_touch.h"
#include "lvgl.h"

#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define PREVIEW_GRAB "/tmp/panel-client/touch-grabbed"
#define PREVIEW_GO "/tmp/panel-client/touch-start"

static int input = -1;
static int x, y;
static bool pressed;
static bool blocked, wait_release;
static lv_indev_t *touch_device;

bool panel_touch_open(void)
{
    bool inherited = getenv("PANEL_PREVIEW_TOUCH_FD") != NULL;
    input = inherited ? 3 : open("/dev/input/event0", O_RDONLY);
    if (input < 0 || fcntl(input, F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(input, F_SETFD, FD_CLOEXEC) < 0 ||
        ioctl(input, EVIOCGRAB, 1) < 0) {
        perror("Could not isolate the panel touch device");
        return false;
    }
    if (!inherited) return true;

    /* The preview supervisor shares fd 3 and keeps the grab through restoration. */
    FILE *ready = fopen(PREVIEW_GRAB, "w");
    if (!ready) return false;
    fclose(ready);
    const struct timespec delay = {.tv_nsec = 50000000};
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        if (access(PREVIEW_GO, F_OK) == 0) return true;
        nanosleep(&delay, NULL);
    }
    fprintf(stderr, "Preview touch handoff timed out\n");
    return false;
}

static int coordinate(int value)
{
    if (value < 0) return 0;
    if (value > 480) return 479;
    return value * 479 / 480;
}

static void touch_read(lv_indev_t *device, lv_indev_data_t *data)
{
    (void)device;
    struct input_event event;
    while (read(input, &event, sizeof(event)) == sizeof(event)) {
        if (event.type == EV_ABS) {
            switch (event.code) {
                case ABS_X:
                case ABS_MT_POSITION_X: x = coordinate(event.value); break;
                case ABS_Y:
                case ABS_MT_POSITION_Y: y = coordinate(event.value); break;
                case ABS_MT_TRACKING_ID: pressed = event.value >= 0; break;
                default: break;
            }
        } else if (event.type == EV_KEY && event.code == BTN_TOUCH) {
            pressed = event.value != 0;
        } else if (event.type == EV_SYN && event.code == SYN_DROPPED) {
            pressed = false;
        }
    }
    data->point.x = x;
    data->point.y = y;
    if (blocked || !pressed) wait_release = pressed;
    data->state = pressed && !blocked && !wait_release ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void panel_touch_attach(void)
{
    struct input_event event;
    while (read(input, &event, sizeof(event)) == sizeof(event)) {}
    touch_device = lv_indev_create();
    lv_indev_set_type(touch_device, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch_device, touch_read);
}

void panel_touch_set_blocked(bool block)
{
    if (block) {
        lv_indev_reset(touch_device, NULL);
        blocked = true;
    } else {
        lv_indev_data_t ignored;
        touch_read(touch_device, &ignored);
        blocked = false;
    }
}
