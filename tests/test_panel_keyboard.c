/* Run on the YZ61 as a headless LVGL test – does not open the real touch,
 * framebuffer, network, or audio interfaces. Exercise actual page builders. */
#define main panel_client_main
#include "../native/panel_client.c"
#undef main
#undef NDEBUG
#include <assert.h>
#include "src/widgets/buttonmatrix/lv_buttonmatrix_private.h"

static lv_point_t tap_point;
static bool tap_pressed;
static uint32_t fake_ticks;

static uint32_t test_tick(void) { return fake_ticks; }
static void test_touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point = tap_point;
    data->state = tap_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void test_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *map)
{
    (void)area;
    (void)map;
    lv_display_flush_ready(disp);
}

static lv_obj_t *keyboard(lv_obj_t *screen, lv_obj_t *input)
{
    lv_obj_update_layout(screen);
    lv_obj_t *kb = lv_obj_get_child_by_type(screen, 0, &lv_keyboard_class);
    assert(kb && lv_keyboard_get_textarea(kb) == input);
    lv_area_t a;
    lv_obj_get_coords(kb, &a);
    printf("keyboard bounds: %ld,%ld..%ld,%ld\n",
           (long)a.x1, (long)a.y1, (long)a.x2, (long)a.y2);
    fflush(stdout);
    assert(a.x1 == 12 && a.y1 == 244 && a.x2 == 467 && a.y2 == 471);
    return kb;
}

static void touch_key(lv_obj_t *kb, lv_indev_t *indev, const char *key)
{
    lv_obj_update_layout(lv_screen_active());
    const lv_buttonmatrix_t *buttons = (const lv_buttonmatrix_t *)kb;
    uint32_t id;
    for (id = 0; id < buttons->btn_cnt; ++id) {
        const char *label = lv_buttonmatrix_get_button_text(kb, id);
        if (label && !strcmp(label, key)) break;
    }
    assert(id < buttons->btn_cnt);
    lv_area_t bounds;
    lv_obj_get_coords(kb, &bounds);
    const lv_area_t *a = &buttons->button_areas[id];
    tap_point.x = bounds.x1 + (a->x1 + a->x2) / 2;
    tap_point.y = bounds.y1 + (a->y1 + a->y2) / 2;
    tap_pressed = true;
    fake_ticks += 40;
    lv_indev_read(indev);
    tap_pressed = false;
    fake_ticks += 80;
    lv_indev_read(indev);
}

static void test_input(lv_obj_t *kb, lv_obj_t *ta, lv_indev_t *indev)
{
    lv_textarea_set_text(ta, "");
    touch_key(kb, indev, "q");
    assert(!strcmp(lv_textarea_get_text(ta), "q"));
    touch_key(kb, indev, "ABC");
    assert(lv_keyboard_get_mode(kb) == LV_KEYBOARD_MODE_TEXT_UPPER);
    touch_key(kb, indev, "W");
    touch_key(kb, indev, "1#");
    assert(lv_keyboard_get_mode(kb) == LV_KEYBOARD_MODE_SPECIAL);
    touch_key(kb, indev, "9");
    touch_key(kb, indev, "@");
    assert(!strcmp(lv_textarea_get_text(ta), "qW9@"));
    touch_key(kb, indev, LV_SYMBOL_BACKSPACE);
    assert(!strcmp(lv_textarea_get_text(ta), "qW9"));
    touch_key(kb, indev, "abc");
    assert(lv_keyboard_get_mode(kb) == LV_KEYBOARD_MODE_TEXT_LOWER);
    touch_key(kb, indev, "z");
    assert(!strcmp(lv_textarea_get_text(ta), "qW9z"));
}

int main(void)
{
    static uint32_t drawbuf[480 * 20];
    lv_init();
    lv_tick_set_cb(test_tick);
    lv_display_t *display = lv_display_create(480, 480);
    lv_display_set_buffers(display, drawbuf, NULL, sizeof(drawbuf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, test_flush);
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, test_touch_read);
    lv_indev_set_display(indev, display);
    lv_indev_set_mode(indev, LV_INDEV_MODE_EVENT);
    font_small = font_body = font_title = font_clock = &lv_font_montserrat_20;
    lv_obj_t *screen = lv_screen_active();

    /* Bluetooth name page is tested first, before Wi-Fi globally sets its
       custom maps; then the real masked Wi-Fi and hidden-network SSID pages. */
    page = BLUETOOTH_NAME;
    snprintf(bluetooth_name_draft, sizeof(bluetooth_name_draft), "test");
    render();
    test_input(keyboard(screen, bluetooth_name_input), bluetooth_name_input, indev);
    puts("Bluetooth name keyboard touch, case, digits, symbols, and delete passed");

    page = WIFI_PASSWORD;
    wifi_input_view = WIFI_INPUT_HIDDEN_PASSWORD;
    snprintf(wifi_hidden_ssid, sizeof(wifi_hidden_ssid), "test-network");
    render();
    assert(lv_textarea_get_password_mode(wifi_password_input));
    test_input(keyboard(screen, wifi_password_input), wifi_password_input, indev);
    puts("Wi-Fi password keyboard touch, case, digits, symbols, and delete passed");

    wifi_input_view = WIFI_INPUT_HIDDEN_NAME;
    render();
    assert(!lv_textarea_get_password_mode(wifi_password_input));
    test_input(keyboard(screen, wifi_password_input), wifi_password_input, indev);
    puts("Hidden Wi-Fi SSID keyboard passed");
    return 0;
}
