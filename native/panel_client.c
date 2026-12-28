#define _POSIX_C_SOURCE 200809L
#include "lvgl.h"
#include "cJSON.h"
#include "panel_local.h"
#include "panel_power.h"
#include "panel_settings.h"
#include "panel_touch.h"
#include "panel_playlist_cover.h"
#include "panel_pull_refresh.h"
#include "panel_track_page.h"
#include "panel_source.h"
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STATE_PATH "/tmp/panel-client/state.json"
#define EVENT_PATH "/tmp/panel-client/event.json"

#define BG 0x101617
#define SURFACE 0x20292a
#define SECONDARY 0x344143
#define TEXT 0xf5f6f7
#define MUTED 0xb0b6bc
#define ACCENT 0xa5d8c8
#define ON_ACCENT 0x11251e
#define PRESSED 0x42494f

#include "panel_nav.h"
#include "panel_auth.h"
static panel_nav navigation;
static enum view scroll_owner;
static lv_obj_t *scroll_list;
static char playing_playlist[NAV_ID_SIZE];
static enum view bt_manage_return = SETTINGS;
static int exit_status;
static bool managed;
static bool choose_only;
static uint64_t choose_exit_at;
static bool cold_audio_pending;
static bool screen_blank, panel_off, reboot_requested;
static bool online_stop_pending, off_bt_job, restore_amp;
static uint64_t off_next_poll;
static enum view active_audio_view = HOME;
static uint64_t boot_deadline;
static lv_obj_t *boot_countdown;
enum { BOOT_CHOICE_SECONDS = 5, EXIT_BOOT_NEW = 43 };
static bool audio_enter(enum view target);
static bool audio_select_digital(void);
static bool stop_online_now(unsigned wait_ms);
static void wifi_enter(void);
static int brightness_before = -1;
static int volume = -1;
static int brightness = -1;
static const char *control_error;
static int login_return = PLAYLISTS;
static char requested_playlist[512];
static uint64_t playlist_deadline;
static lv_obj_t *playlist_status;
static bool playlist_refreshing;
static bool playlist_refresh_queued;
static panel_pull_refresh_t playlist_pull;
static const char network_provider[] = "netease";
static const char *network_error;
static uint64_t pending_event_id, pending_event_deadline;
static bool music_service_stale = true;
static time_t music_service_mtime;
static uint64_t music_service_seen_ms;

static volatile sig_atomic_t running = 1;
static const lv_font_t *font_small;
static const lv_font_t *font_body;
static const lv_font_t *font_title;
static const lv_font_t *font_clock;
static lv_obj_t *clock_time;
static lv_obj_t *clock_date;
static unsigned idle_seconds = PANEL_IDLE_DEFAULT;
static bool idle_save_failed;
static enum view unlocked_page;
static char state_contents[65536];
static cJSON *state;
static enum view page;
static unsigned event_number;
static uint64_t deadline;

static lv_color_t color(uint32_t value)
{
    return lv_color_hex(value);
}

static uint64_t milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static uint32_t tick(void)
{
    return (uint32_t)milliseconds();
}

static void stop(int signal_number)
{
    (void)signal_number;
    running = 0;
}

static const char *field(const cJSON *object, const char *name, const char *fallback)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(value) ? value->valuestring : fallback;
}

static bool network_matches(const cJSON *snapshot)
{
    return !strcmp(field(snapshot, "provider", ""), network_provider);
}

static const cJSON *network_state(void)
{
    return !music_service_stale && network_matches(state) ? state : NULL;
}

static const char *network_title(void)
{
    return "网易云音乐";
}

/* One outstanding event at a time: the NetEase metadata service consumes a single atomic
 * event.json and acknowledges the numeric ID in state.json. */
static bool emit(const char *action, const char *resource)
{
    /* Only the backend protocol's deliberate operations; no generic command. */
    if (strcmp(action, "provider") && strcmp(action, "login") &&
        strcmp(action, "logout") && strcmp(action, "playlist") &&
        strcmp(action, "playlist_more") && strcmp(action, "playlist_prev") &&
        strcmp(action, "play") && strcmp(action, "toggle") &&
        strcmp(action, "next") && strcmp(action, "previous") &&
        strcmp(action, "stop")) return false;
    if (pending_event_id) {
        network_error = "正在等待网易云服务响应";
        return false;
    }
    char temporary[128];
    snprintf(temporary, sizeof(temporary), "%s.part", EVENT_PATH);
    FILE *file = fopen(temporary, "w");
    if (!file) { network_error = "无法向网易云服务发送指令"; return false; }
    uint64_t id = milliseconds() * 1000 + (++event_number % 1000);
    cJSON *event = cJSON_CreateObject();
    cJSON_AddNumberToObject(event, "id", (double)id);
    cJSON_AddStringToObject(event, "action", action);
    cJSON_AddStringToObject(event, "provider", network_provider);
    cJSON_AddStringToObject(event, "resource", resource ? resource : "");
    char *text = cJSON_PrintUnformatted(event);
    bool wrote = text && fputs(text, file) >= 0;
    free(text);
    bool closed = fclose(file) == 0;
    cJSON_Delete(event);
    if (!wrote || !closed || rename(temporary, EVENT_PATH) != 0) {
        unlink(temporary);
        network_error = "发送网易云请求失败";
        return false;
    }
    pending_event_id = id;
    pending_event_deadline = milliseconds() + 15000;
    network_error = NULL;
    return true;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, int x, int y,
                       int width, const lv_font_t *font, uint32_t ink)
{
    lv_obj_t *object = lv_label_create(parent);
    lv_label_set_text(object, text);
    lv_obj_set_pos(object, x, y);
    lv_obj_set_width(object, width);
    lv_obj_set_style_text_font(object, font, 0);
    lv_obj_set_style_text_color(object, color(ink), 0);
    /* DOT needs an explicit single-line height: content-sized labels wrap
     * long track names and can overlap the next line of a compact card. */
    lv_obj_set_height(object, font->line_height);
    lv_label_set_long_mode(object, LV_LABEL_LONG_DOT);
    return object;
}

static lv_obj_t *card(lv_obj_t *parent, int x, int y, int width, int height)
{
    lv_obj_t *object = lv_obj_create(parent);
    lv_obj_remove_style_all(object);
    lv_obj_set_pos(object, x, y);
    lv_obj_set_size(object, width, height);
    lv_obj_set_style_radius(object, 24, 0);
    lv_obj_set_style_bg_color(object, color(SURFACE), 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_remove_flag(object, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return object;
}

static void render(void);
static void audio_transport(lv_event_t *event);
static int audio_volume_step(int delta);
static int audio_get_volume(void);
static void select_network_provider(const char *provider);
static bool prepare_source(panel_source_target target);
static bool playback_active_source(enum view target);
static void remember_scroll(void);
static void restore_scroll(lv_obj_t *list,enum view owner);
static void dock(lv_obj_t *screen, enum panel_tab active);

static void unlock(lv_event_t *event)
{
    (void)event;
    page = unlocked_page;
    lv_display_trigger_activity(NULL);
    render();
}

static void lock_screen(lv_event_t *event)
{
    (void)event;
    unlocked_page = page;
    page = LOCKED;
    render();
}


static void go(enum view target)
{
    enum view previous = page;
    if (target == LOCAL && previous != LOCAL && navigation.library != LOCAL && !local_active())
        local_scan();
    if (target == BT_MANAGE && previous != BLUETOOTH_NAME)
        bt_manage_return = previous == BLUETOOTH ? BLUETOOTH : SETTINGS;
    if (target == SETTINGS) idle_save_failed = false;
    if (target == TUNING) {
        control_error = NULL;
        volume = audio_get_volume();
    }
    if (target == DISPLAY) { control_error = NULL; brightness = panel_brightness(); }
    page = target;
    panel_nav_visit(&navigation, target);
    if (target == WIFI) wifi_enter();
    render();
}

static void navigate(lv_event_t *event)
{
    go((enum view)(intptr_t)lv_event_get_user_data(event));
}

static void tab_click(lv_event_t *event)
{
    go(panel_nav_tab(&navigation, (enum panel_tab)(intptr_t)lv_event_get_user_data(event)));
}

static void rescan_local(lv_event_t *event)
{
    (void)event;
    local_scan();
    render();
}

static void action(lv_event_t *event)
{
    const char *name = lv_event_get_user_data(event);
    if (strcmp(name, "exit") == 0) {
        running = 0;
        return;
    }
    if (strcmp(name, "logout") == 0) {
        if (page != LOGOUT) return;
        if (!emit(name, "")) { render(); return; }
        page = SETTINGS;
        render();
        return;
    }
    if (!strcmp(name, "toggle") || !strcmp(name, "previous") || !strcmp(name, "next")) {
        audio_transport(event);
        return;
    }
    if (!strcmp(name, "login")) {
        const cJSON *snapshot = network_state();
        const char *status = field(snapshot,"status","");
        const cJSON *cap = cJSON_GetObjectItemCaseSensitive(snapshot,"capabilities");
        if (!panel_auth_can_scan(status,cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cap,"login"))) &&
            !(page == LOGIN && panel_auth_qr_active(status))) {
            render(); return;
        }
    }
    if (!emit(name, "")) { render(); return; }
    if (strcmp(name, "login") == 0 && page != LOGIN) {
        login_return = page;
        page = LOGIN;
        render();
    }
}

static lv_obj_t *button(lv_obj_t *parent, const char *text, int x, int y,
                        int width, int height, bool accent,
                        lv_event_cb_t callback, void *data)
{
    lv_obj_t *object = lv_button_create(parent);
    lv_obj_set_pos(object, x, y);
    lv_obj_set_size(object, width, height);
    lv_obj_set_style_bg_color(object, color(accent ? ACCENT : SECONDARY), 0);
    lv_obj_set_style_radius(object, 18, 0);
    lv_obj_set_style_bg_color(object, color(accent ? 0x9ecbb7 : PRESSED), LV_STATE_PRESSED);
    lv_obj_set_style_opa(object, LV_OPA_50, LV_STATE_DISABLED);
    lv_obj_set_style_shadow_width(object, 0, 0);
    lv_obj_set_style_border_width(object, 0, 0);
    lv_obj_set_style_pad_all(object, 0, 0);
    lv_obj_t *caption = lv_label_create(object);
    lv_label_set_text(caption, text);
    bool symbol = (unsigned char)text[0] == 0xef;
    lv_obj_set_style_text_font(caption, symbol ? &lv_font_montserrat_20 : font_body, 0);
    lv_obj_set_style_text_color(caption, color(accent ? ON_ACCENT : TEXT), 0);
    lv_obj_set_width(caption, width - 18);
    lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(caption, LV_LABEL_LONG_DOT);
    lv_obj_center(caption);
    if (callback) lv_obj_add_event_cb(object, callback, LV_EVENT_CLICKED, data);
    return object;
}

static void heading(lv_obj_t *screen, const char *title, enum view back)
{
    button(screen, LV_SYMBOL_LEFT, 24, 20, 60, 58, false, navigate, (void *)(intptr_t)back);
    label(screen, title, 100, 28, 356, font_title, TEXT);
}

/* The four source cards and the three primary links use independent,
 * large touch targets; labels are never separate touch handlers. */
static void icon_tile(lv_obj_t *screen, const char *symbol, const char *title,
                      const char *detail, int x, int y, int w, int h,
                      bool active, lv_event_cb_t event, void *data)
{
    lv_obj_t *object = card(screen, x, y, w, h);
    lv_obj_add_flag(object, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(object, color(PRESSED), LV_STATE_PRESSED);
    if (active) {
        lv_obj_set_style_border_width(object, 2, 0);
        lv_obj_set_style_border_color(object, color(ACCENT), 0);
    }
    lv_obj_t *badge = card(object, 16, 15, 44, 44);
    lv_obj_set_style_radius(badge, 15, 0);
    lv_obj_set_style_bg_color(badge, color(SECONDARY), 0);
    lv_obj_t *icon = label(badge, symbol, 0, 0, 44, &lv_font_montserrat_20, ACCENT);
    lv_obj_set_style_text_align(icon, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(icon);
    label(object, title, 16, 68, w - 32, font_body, TEXT);
    label(object, detail, 16, 104, w - 32, font_small, active ? ACCENT : MUTED);
    lv_obj_add_event_cb(object, event, LV_EVENT_CLICKED, data);
}

static lv_obj_t *list_area(lv_obj_t *screen, int y)
{
    lv_obj_t *list = lv_obj_create(screen);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 24, y);
    lv_obj_set_size(list,432,((panel_nav_is_library(page) && page!=LOGIN) || page==SETTINGS ? 404 : 456)-y);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_bg_color(list, color(MUTED), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(list, LV_OPA_50, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(list, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(list, 2, LV_PART_SCROLLBAR);
    return list;
}

static lv_obj_t *list_row(lv_obj_t *list, const char *title, const char *detail, int index,
                          lv_event_cb_t event, void *data)
{
    lv_obj_t *row = card(list, 0, index * 76, 432, 68);
    label(row, title, 20, *detail ? 5 : 17, event ? 354 : 392, font_body, TEXT);
    if (*detail) label(row, detail, 20, 37, event ? 354 : 392, font_small, MUTED);
    if (event) {
        label(row, LV_SYMBOL_RIGHT, 389, 24, 24, &lv_font_montserrat_20, MUTED);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row, color(SECONDARY), LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, event, LV_EVENT_CLICKED, data);
    }
    return row;
}

#include "panel_audio_ui.inc"
#include "panel_wifi_ui.inc"

static bool network_playback_running(void)
{
    const cJSON *playback = cJSON_GetObjectItemCaseSensitive(network_state(), "playback");
    const char *status = field(playback, "status", "idle");
    return !strcmp(status, "resolving") || !strcmp(status, "buffering") ||
           !strcmp(status, "playing") || !strcmp(status, "paused");
}

static uint64_t state_file_ack(void)
{
    static char probe[65536];
    FILE *file = fopen(STATE_PATH, "r");
    if (!file) return 0;
    size_t count = fread(probe, 1, sizeof(probe) - 1, file);
    fclose(file);
    if (!count) return 0;
    probe[count] = 0;
    cJSON *parsed = cJSON_Parse(probe);
    if (!cJSON_IsObject(parsed)) { cJSON_Delete(parsed); return 0; }
    const cJSON *ack = cJSON_GetObjectItemCaseSensitive(parsed, "event_ack");
    uint64_t value = cJSON_IsNumber(ack) ? (uint64_t)ack->valuedouble : 0;
    cJSON_Delete(parsed);
    return value;
}

/* Moving to TF/AUX/Bluetooth must not leave the online MPlayer owning the
 * ALSA device. The backend acknowledges a stop only after it has reaped its
 * player, so these source changes briefly wait for that real acknowledgement. */
static bool stop_online_now(unsigned wait_ms)
{
    if (pending_event_id) { network_error = "正在等待网易云服务响应"; return false; }
    if (!network_playback_running() && active_audio_view != ONLINE) return true;
    if (!emit("stop", "")) return false;
    uint64_t wanted = pending_event_id;
    uint64_t until = milliseconds() + wait_ms;
    while (milliseconds() < until) {
        if (state_file_ack() == wanted) { pending_event_id = 0; return true; }
        struct timespec delay = {.tv_nsec = 20000000};
        nanosleep(&delay, NULL);
    }
    return false;
}

static void reconcile_online_playback(void)
{
    if (active_audio_view == ONLINE || pending_event_id || !network_playback_running()) return;
    (void)stop_online_now(0);
}

static void select_network_provider(const char *provider)
{
    if (strcmp(provider, network_provider)) return;
    if (network_state()) {
        page = PLAYLISTS;
        panel_nav_visit(&navigation,page);
        return;
    }
    if (pending_event_id) { network_error = "正在等待网易云服务响应"; return; }
    requested_playlist[0] = 0;
    if (!emit("provider", network_provider)) return;
    page = PLAYLISTS;
    panel_nav_visit(&navigation,page);
}

static void choose_provider(lv_event_t *event)
{
    select_network_provider(lv_event_get_user_data(event));
    render();
}

static bool source_stop_network(void)
{
    if (!stop_online_now(2000)) return false;
    if (active_audio_view == ONLINE) active_audio_view = HOME;
    return true;
}

static void source_stop_local(void)
{
    local_stop();
    if (active_audio_view == LOCAL) active_audio_view = HOME;
}

static bool source_gate_bluetooth(bool enabled)
{
    if (bt_job != BT_JOB_NONE) {
        panel_audio_bt_async_cancel();
        bt_job = BT_JOB_NONE;
    }
    if (bt_transport_pending()) bt_complete(NULL);
    if (!panel_audio_bt_power(enabled)) return false;
    audio_refresh_bt();
    if (!enabled && active_audio_view == BLUETOOTH) active_audio_view = HOME;
    return true;
}

static bool source_select_output(bool aux)
{
    if (!aux) {
        if (source_known && selected_source == PANEL_AUDIO_DIGITAL) return true;
        return audio_select_digital();
    }
    source_known = audio_ensure_initialized() &&
        panel_audio_select(PANEL_AUDIO_AUX);
    if (source_known) selected_source = PANEL_AUDIO_AUX;
    return source_known;
}

static bool prepare_source(panel_source_target target)
{
    const panel_source_ops ops = {
        source_stop_network, source_stop_local, source_gate_bluetooth, source_select_output
    };
    panel_source_result result = panel_source_prepare(target, &ops);
    if (result == PANEL_SOURCE_READY) {
        control_error = audio_message = network_error = NULL;
        return true;
    }
    if (result == PANEL_SOURCE_BT_FAILED)
        audio_message = target == PANEL_SOURCE_BLUETOOTH ? "蓝牙启动失败，请重试" : "无法关闭蓝牙音源，请重试";
    else if (result == PANEL_SOURCE_STOP_FAILED)
        audio_message = "等待当前音源停止，请重试";
    else audio_message = "音源切换失败，请重试";
    network_error = audio_message;
    return false;
}

static bool playback_active_source(enum view target)
{
    return active_audio_view == target && source_known;
}

/* One playback presentation and control path shared by home and lock screen.
 * AUX has no transport controls; use its actual amplifier volume instead. */
typedef struct {
    const char *title, *detail;
    bool visible, controls, playing, aux;
} playback_view;

static playback_view playback_now(void)
{
    playback_view info = {.title="未在播放", .detail="从音源选择音乐"};
    if (active_audio_view == ONLINE) {
        const cJSON *snapshot = network_state();
        const cJSON *playback = snapshot ? cJSON_GetObjectItemCaseSensitive(snapshot, "playback") : NULL;
        const char *status = field(playback, "status", "idle");
        if (!snapshot) {
            info.visible = true;
            info.title = "网易云音乐";
            info.detail = "服务未连接";
        } else if (strcmp(status, "idle") != 0) {
            static char online_detail[320];
            const char *state_text = field(playback, "message", "状态未知");
            if (!strcmp(status, "resolving")) state_text = "正在获取播放地址";
            else if (!strcmp(status, "buffering")) state_text = "正在缓冲";
            else if (!strcmp(status, "playing") || !strcmp(status, "paused")) state_text = "";
            else if (!strcmp(status, "error"))
                state_text = field(playback, "message", "无法播放");
            const char *artist = field(playback, "artist", "");
            if (*artist && *state_text) snprintf(online_detail, sizeof(online_detail), "%s · %s", artist, state_text);
            else snprintf(online_detail, sizeof(online_detail), "%s", *artist ? artist : state_text);
            info.visible = true;
            info.title = field(playback, "title", "网易云音乐");
            info.detail = online_detail;
            info.playing = !strcmp(status, "playing") || !strcmp(status, "buffering");
            bool signed_in = !strcmp(field(snapshot, "status", ""), "logged_in");
            info.controls = !strcmp(status, "resolving") || info.playing ||
                !strcmp(status, "paused") ||
                (!strcmp(status, "error") && signed_in && *field(playback, "track_id", ""));
        }
    } else if (active_audio_view == LOCAL && local_index() >= 0) {
        info.title = local_title(local_index());
        info.detail = local_error() ? "无法播放此文件" : "";
        info.visible = info.controls = true;
        info.playing = local_active() && !local_paused();
    } else if (active_audio_view == BLUETOOTH) {
        info.visible = true;
        info.title = *bt_state.title ? bt_state.title : "蓝牙音乐";
        info.detail = *bt_state.artist ? bt_state.artist :
            bt_known && bt_state.connected ? (*bt_state.device ? bt_state.device : "已连接") : "未连接";
        info.controls = source_known && bt_known && bt_state.powered && bt_state.connected && bt_state.paired;
        info.playing = info.controls && bt_is_playing();
        if (!source_known) info.detail = "音源未启用";
        else if (audio_message) info.detail = audio_message;
    } else if (active_audio_view == AUX) {
        info.visible = info.aux = true;
        info.title = "AUX 音频输入";
        info.detail = source_known ? "播放由外部设备控制" : "音源未启用";
    }
    return info;
}

static void audio_transport(lv_event_t *event)
{
    const char *name = lv_event_get_user_data(event);
    playback_view info = playback_now();
    if (!info.controls) return;
    if (active_audio_view == LOCAL) {
        if (!strcmp(name, "toggle")) local_toggle();
        else if (!strcmp(name, "previous")) local_skip(-1);
        else if (!strcmp(name, "next")) local_skip(1);
    } else if (active_audio_view == BLUETOOTH) {
        bluetooth_send_transport(name);
        return;
    } else if (active_audio_view == ONLINE) {
        if (!emit(name, "")) { render(); return; }
        render();
        return;
    }
    render();
}

static int audio_get_volume(void)
{
    return panel_audio_get_volume();
}

static int audio_volume_step(int delta)
{
    if (!audio_ensure_initialized()) return -1;
    return panel_audio_adjust_volume(delta);
}

static void audio_mute_click(lv_event_t *event)
{
    (void)event;
    bool initialized = audio_ensure_initialized();
    int muted = initialized ? panel_audio_muted() : -1;
    control_error = muted >= 0 && panel_audio_set_mute(!muted) ? NULL : "静音设置失败";
    volume = audio_get_volume();
    render();
}

static void lock_volume(lv_event_t *event)
{
    volume = audio_volume_step((int)(intptr_t)lv_event_get_user_data(event));
    control_error = volume < 0 ? "音量调整失败" : NULL;
    render();
}

static void playback_buttons(lv_obj_t *parent, int y, int height, const playback_view *info)
{
    if (info->controls) {
        bool pending = (active_audio_view == BLUETOOTH && bt_transport_pending()) ||
                       (active_audio_view == ONLINE && pending_event_id != 0);
        lv_obj_t *prev = button(parent, LV_SYMBOL_PREV, 20, y, 94, height, false, audio_transport, "previous");
        lv_obj_t *toggle = button(parent, pending ? "等待确认" :
               info->playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY, 128, y, 176, height,
               !pending, audio_transport, "toggle");
        lv_obj_t *next = button(parent, LV_SYMBOL_NEXT, 318, y, 94, height, false, audio_transport, "next");
        if (pending) {
            lv_obj_add_state(prev, LV_STATE_DISABLED);
            lv_obj_add_state(toggle, LV_STATE_DISABLED);
            lv_obj_add_state(next, LV_STATE_DISABLED);
        }
    } else if (info->aux && source_known) {
        button(parent, "−", 20, y, 94, height, false, lock_volume, (void *)(intptr_t)-1);
        button(parent, panel_audio_muted()==1 ? "取消静音" : "静音", 128, y, 176, height,
               false, audio_mute_click, NULL);
        button(parent, "+", 318, y, 94, height, false, lock_volume, (void *)(intptr_t)1);
    }
}

static void choose_playlist(lv_event_t *event)
{
    if ((playlist_refreshing && pending_event_id) || playlist_refresh_queued || playlist_pull.from_top) return;
    const char *identifier = lv_event_get_user_data(event);
    const cJSON *selected = cJSON_GetObjectItemCaseSensitive(network_state(), "selected_playlist");
    if (strcmp(identifier, field(selected, "id", "")) == 0) {
        remember_scroll();
        panel_nav_select(&navigation,identifier);
        page = TRACKS;
        panel_nav_visit(&navigation,TRACKS);
        render();
        return;
    }
    if (!emit("playlist", identifier)) { render(); return; }
    snprintf(requested_playlist, sizeof(requested_playlist), "%s", identifier);
    playlist_deadline = milliseconds() + 15000;
    if (playlist_status) { lv_label_set_text(playlist_status, "正在加载曲目…"); lv_obj_remove_flag(playlist_status, LV_OBJ_FLAG_HIDDEN); }
}

static void retry_network(lv_event_t *event)
{
    (void)event;
    if(emit("provider",network_provider)) {
        page=PLAYLISTS; panel_nav_visit(&navigation,page);
    }
    render();
}

static void choose_track(lv_event_t *event)
{
    const char *identifier = lv_event_get_user_data(event);
    if (!identifier || !*identifier || pending_event_id) {
        if (pending_event_id) network_error = "正在等待网易云服务响应";
        render();
        return;
    }
    if (!prepare_source(PANEL_SOURCE_NETWORK)) { render(); return; }
    if (!emit("play", identifier)) { render(); return; }
    active_audio_view = ONLINE;
    const cJSON *selected=cJSON_GetObjectItemCaseSensitive(network_state(),"selected_playlist");
    snprintf(playing_playlist,sizeof(playing_playlist),"%s",field(selected,"id",""));
    panel_nav_visit(&navigation,TRACKS);
    page = HOME;
    render();
}

static int json_number(const cJSON *object,const char *name,int fallback)
{
    const cJSON *v=cJSON_GetObjectItemCaseSensitive(object,name);
    return cJSON_IsNumber(v) ? v->valueint : fallback;
}

static panel_track_page track_page_view(const cJSON *snapshot)
{
    const cJSON *selected=cJSON_GetObjectItemCaseSensitive(snapshot,"selected_playlist");
    const cJSON *items=cJSON_GetObjectItemCaseSensitive(snapshot,"tracks");
    return panel_track_page_view(json_number(snapshot,"track_offset",0),
        cJSON_GetArraySize(items),json_number(snapshot,"tracks_total",json_number(selected,"count",0)),
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot,"tracks_has_previous")),
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(snapshot,"tracks_has_more")));
}

static void change_track_page(lv_event_t *event)
{
    if(pending_event_id) return;
    bool next=(intptr_t)lv_event_get_user_data(event)>0;
    const cJSON *snapshot=network_state();
    const cJSON *selected=cJSON_GetObjectItemCaseSensitive(snapshot,"selected_playlist");
    const char *id=field(selected,"id","");
    panel_track_page p=track_page_view(snapshot);
    if(!*id || (next?!p.more:!p.previous)) return;
    if(emit(next?"playlist_more":"playlist_prev",id)) {
        /* Keep the old page until a matching state replacement arrives. */
        network_error=NULL;
    }
    render();
}

static void tracks(lv_obj_t *screen)
{
    const cJSON *snapshot = network_state();
    const cJSON *selected = cJSON_GetObjectItemCaseSensitive(snapshot, "selected_playlist");
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(snapshot, "tracks");
    const cJSON *playback = cJSON_GetObjectItemCaseSensitive(snapshot, "playback");
    panel_track_page p=track_page_view(snapshot);
    int count=p.loaded;
    const char *playback_status = field(playback, "status", "idle");
    button(screen, LV_SYMBOL_LEFT, 24, 20, 60, 58, false, navigate, (void *)(intptr_t)PLAYLISTS);
    bool paged=panel_track_page_paged(p);
    label(screen,field(selected,"name","歌单"),100,28,paged?220:356,font_title,TEXT);
    if(paged) {
        char summary[48]; panel_track_page_range(p,summary,sizeof(summary));
        lv_obj_t *number=label(screen,summary,324,34,132,font_small,MUTED);
        lv_obj_set_style_text_align(number,LV_TEXT_ALIGN_RIGHT,0);
    }
    const char *message = network_error;
    if (!message && playback && !strcmp(playback_status,"error"))
        message=field(playback,"message","无法播放");
    if(message) label(screen,message,24,83,432,font_small,MUTED);
    int list_y=message?116:84;
    lv_obj_t *list=list_area(screen,list_y);
    if(paged) lv_obj_set_height(list,344-list_y);
    if(!count) label(list,"这份歌单没有曲目",0,20,432,font_body,MUTED);
    for (int index = 0; index < count; ++index) {
        const cJSON *item = cJSON_GetArrayItem(items, index);
        const char *identifier = field(item, "id", "");
        lv_obj_t *row = list_row(list, field(item, "title", "曲目"), field(item, "artist", ""),
                                 index, *identifier ? choose_track : NULL, (void *)identifier);
        if (*identifier && strcmp(playback_status, "idle") &&
            !strcmp(field(playback, "track_id", ""), identifier)) {
            lv_obj_set_style_bg_color(row, color(SECONDARY), 0);
            lv_obj_t *title = lv_obj_get_child(row, 0);
            if (title) lv_obj_set_style_text_color(title, color(ACCENT), 0);
        }
    }
    if(paged) {
        lv_obj_t *prev=button(screen,"上一页",24,347,208,58,false,change_track_page,(void *)(intptr_t)-1);
        lv_obj_t *next=button(screen,"下一页",248,347,208,58,false,change_track_page,(void *)(intptr_t)1);
        if(!p.previous || pending_event_id) lv_obj_add_state(prev,LV_STATE_DISABLED);
        if(!p.more || pending_event_id) lv_obj_add_state(next,LV_STATE_DISABLED);
    }
    restore_scroll(list,TRACKS);
    dock(screen,TAB_LIBRARY);
}

static void remember_scroll(void)
{
    if (!scroll_list) return;
    panel_nav_save_scroll(&navigation,scroll_owner,lv_obj_get_scroll_y(scroll_list));
    scroll_list=NULL;
}

static void restore_scroll(lv_obj_t *list, enum view owner)
{
    scroll_list=list; scroll_owner=owner;
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list,panel_nav_scroll_y(&navigation,owner),LV_ANIM_OFF);
}

static void playlist_card(lv_obj_t *list, const cJSON *item, int index)
{
    const char *id = field(item, "id", "");
    bool daily = !strcmp(id, "daily-recommendation") ||
                 !strcmp(field(item, "kind", ""), "daily-recommendation");
    lv_obj_t *row = card(list, 0, index * 76, 432, 68);
    if (daily) {
        lv_obj_set_style_bg_color(row, color(SECONDARY), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, color(ACCENT), 0);
    }
    lv_obj_t *cover = card(row, 9, 9, 50, 50);
    lv_obj_set_style_radius(cover, 14, 0);
    lv_obj_set_style_bg_color(cover, color(daily ? BG : SECONDARY), 0);
    lv_obj_set_style_clip_corner(cover, true, 0);
    lv_obj_t *placeholder = label(cover, LV_SYMBOL_AUDIO, 0, 0, 50, &lv_font_montserrat_20, ACCENT);
    lv_obj_set_style_text_align(placeholder, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(placeholder);
    const char *path = field(item, "cover_file", "");
    int w, h;
    if (playlist_cover_dimensions(path, &w, &h)) {
        char src[sizeof(PLAYLIST_COVER_ROOT) + 71];
        snprintf(src, sizeof(src), "S:%s", path);
        lv_image_header_t info;
        if (lv_image_decoder_get_info(src, &info) == LV_RESULT_OK &&
            info.w == (uint32_t)w && info.h == (uint32_t)h) {
            lv_obj_t *image = lv_image_create(cover);
            lv_image_set_src(image, src);
            if (lv_image_get_src(image)) {
                int width = w >= h ? 50 : (50 * w + h / 2) / h;
                int height = h >= w ? 50 : (50 * h + w / 2) / w;
                lv_obj_set_size(image, width, height);
                lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
                lv_obj_center(image);
                lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
            } else lv_obj_delete(image);
        }
    }
    lv_obj_t *title = label(row, field(item, "name", "歌单"), 72, 4, 326, font_body, TEXT);
    lv_obj_set_height(title, 31); /* allow two lines; longer names get an ellipsis */
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(item, "count");
    char detail[96];
    const char *tag = daily ? "每日推荐" : "歌单";
    const cJSON *count_known=cJSON_GetObjectItemCaseSensitive(item,"count_known");
    if (!cJSON_IsFalse(count_known) && cJSON_IsNumber(size) && size->valueint > 0)
        snprintf(detail, sizeof(detail), "%s · %d 首", tag, size->valueint);
    else snprintf(detail, sizeof(detail), "%s", tag);
    label(row, detail, 72, 38, 326, font_small, daily ? ACCENT : MUTED);
    if (*id) {
        label(row, LV_SYMBOL_RIGHT, 400, 24, 24, &lv_font_montserrat_20, MUTED);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row, color(daily ? 0x394b3e : SECONDARY), LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, choose_playlist, LV_EVENT_CLICKED, (void *)id);
        /* Let the whole card be one touch target and preserve scrolling. */
        lv_obj_remove_flag(cover, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void resume_login(lv_event_t *event)
{
    (void)event;
    if (!panel_auth_qr_active(field(network_state(),"status",""))) return;
    login_return=PLAYLISTS; go(LOGIN);
}

static void refresh_playlists(void *unused)
{
    (void)unused;
    playlist_refresh_queued = false;
    if (page != PLAYLISTS || pending_event_id ||
        strcmp(field(network_state(), "status", ""), "logged_in")) return;
    if (emit("provider", network_provider)) {
        playlist_refreshing = true;
        requested_playlist[0] = 0;
    }
    render();
}

/* LVGL's elastic scroll can finish without a list SCROLL_END after
 * release/reset. Consume the armed gesture at the physical input release
 * or SCROLL_THROW_BEGIN, and use the main-loop pointer state as fallback. */
static void playlist_pull_finish(void)
{
    bool tracked = playlist_pull.from_top;
    bool trigger = panel_pull_end(&playlist_pull);
    if (!tracked || page != PLAYLISTS || screen_blank || panel_off) return;
    if (!pending_event_id && playlist_status) lv_obj_add_flag(playlist_status, LV_OBJ_FLAG_HIDDEN);
    if (trigger && !pending_event_id && !playlist_refresh_queued) {
        playlist_refresh_queued = true;
        if (lv_async_call(refresh_playlists, NULL) != LV_RESULT_OK) playlist_refresh_queued = false;
    }
}

static void playlist_pointer_released(lv_event_t *event)
{
    (void)event;
    playlist_pull_finish();
}

static void playlist_pull_poll(void)
{
    if (!playlist_pull.from_top) return;
    if (page != PLAYLISTS || screen_blank || panel_off) {
        (void)panel_pull_end(&playlist_pull);
        return;
    }
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER &&
            lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) return;
    playlist_pull_finish();
}

static void playlist_pull_event(lv_event_t *event)
{
    lv_obj_t *list = lv_event_get_target(event);
    lv_event_code_t code = lv_event_get_code(event);
    lv_indev_t *indev = lv_indev_active();
    bool pressed = indev && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED;
    int y = lv_obj_get_scroll_y(list);
    if (code == LV_EVENT_SCROLL_BEGIN) {
        panel_pull_begin(&playlist_pull, y, pressed && !pending_event_id && !playlist_refresh_queued);
    } else if (code == LV_EVENT_SCROLL && playlist_status) {
        if (panel_pull_update(&playlist_pull, y, pressed)) {
            lv_label_set_text(playlist_status, playlist_pull.armed ? "松开刷新" : "下拉刷新");
            lv_obj_remove_flag(playlist_status, LV_OBJ_FLAG_HIDDEN);
        } else if (pressed && playlist_pull.from_top && !pending_event_id) {
            lv_obj_add_flag(playlist_status, LV_OBJ_FLAG_HIDDEN);
        }
    } else if (code == LV_EVENT_SCROLL_THROW_BEGIN || (code == LV_EVENT_SCROLL_END && !pressed)) {
        playlist_pull_finish();
    }
}

static void playlists(lv_obj_t *screen)
{
    button(screen, LV_SYMBOL_LEFT, 24, 20, 60, 58, false, navigate, (void *)(intptr_t)SOURCES);
    label(screen, network_title(), 100, 28, 356, font_title, TEXT);
    const cJSON *snapshot = network_state();
    const char *status = field(snapshot, "status", "");
    bool signed_in = !strcmp(status, "logged_in");
    if (!signed_in) {
        const char *message = network_error ? network_error :
            !snapshot ? (music_service_stale && !pending_event_id ? "网易云服务未连接，请重试" : "正在连接网易云服务…") :
            !strcmp(status,"restoring") ? "正在恢复登录状态，请稍候…" :
            field(snapshot, "message", "正在检查登录状态，请稍候");
        lv_obj_t *text = label(screen, message, 24, 128, 432, font_body, MUTED);
        lv_obj_set_height(text, LV_SIZE_CONTENT);
        lv_label_set_long_mode(text, LV_LABEL_LONG_WRAP);
        const cJSON *capabilities = cJSON_GetObjectItemCaseSensitive(snapshot, "capabilities");
        if (snapshot && panel_auth_can_scan(status,cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(capabilities,"login"))))
            button(screen, "扫码登录", 24, 224, 432, 64, true, action, "login");
        else if (snapshot && panel_auth_qr_active(status))
            button(screen, "继续扫码", 24, 224, 432, 64, true, resume_login, NULL);
        else if (!strcmp(status,"restoring"))
            button(screen, "重新验证", 24, 224, 432, 64, false, retry_network, NULL);
        else button(screen, "重新连接", 24, 224, 432, 64, true, retry_network, NULL);
        dock(screen,TAB_LIBRARY);
        return;
    }
    const char *message = field(snapshot, "message", "");
    const char *caption = network_error ? network_error : (playlist_refreshing && pending_event_id) ? "正在刷新歌单…" :
        *requested_playlist ? "正在加载曲目…" : *message ? message : NULL;
    lv_obj_t *list = list_area(screen, caption ? 116 : 84);
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(snapshot, "playlists");
    int count = cJSON_GetArraySize(items);
    if (!count) label(list, field(snapshot, "message", "暂无歌单"), 0, 20, 432, font_body, MUTED);
    for (int index = 0; index < count; ++index)
        playlist_card(list, cJSON_GetArrayItem(items, index), index);
    /* Even an empty or short library needs 1 px of vertical extent so LVGL
     * recognises a downward elastic drag, without a visible extra row. */
    lv_obj_update_layout(list);
    if (lv_obj_get_scroll_bottom(list) <= 0) {
        lv_obj_t *extent = lv_obj_create(list);
        lv_obj_remove_style_all(extent);
        lv_obj_set_pos(extent, 0, lv_obj_get_height(list));
        lv_obj_set_size(extent, 1, 1);
        lv_obj_remove_flag(extent, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLL_ELASTIC);
    playlist_pull = (panel_pull_refresh_t){0};
    playlist_status = label(screen, caption ? caption : "", 24, 83, 432, font_small, MUTED);
    lv_obj_set_style_text_align(playlist_status, LV_TEXT_ALIGN_CENTER, 0);
    if (!caption) lv_obj_add_flag(playlist_status, LV_OBJ_FLAG_HIDDEN);
    restore_scroll(list, PLAYLISTS);
    lv_obj_add_event_cb(list, playlist_pull_event, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(list, playlist_pull_event, LV_EVENT_SCROLL, NULL);
    lv_obj_add_event_cb(list, playlist_pull_event, LV_EVENT_SCROLL_THROW_BEGIN, NULL);
    lv_obj_add_event_cb(list, playlist_pull_event, LV_EVENT_SCROLL_END, NULL);
    dock(screen,TAB_LIBRARY);
}

static void choose_local(lv_event_t *event)
{
    if (!prepare_source(PANEL_SOURCE_LOCAL)) { render(); return; }
    active_audio_view = LOCAL;
    panel_nav_visit(&navigation,LOCAL);
    local_play((int)(intptr_t)lv_event_get_user_data(event));
    page = HOME;
    render();
}

static void local_library(lv_obj_t *screen)
{
    heading(screen, "TF 卡", SOURCES);
    int count = local_count();
    if (!count) {
        label(screen, "未找到可播放的音频", 24, 132, 432, font_body, TEXT);
        label(screen, "插入含有音乐的 TF 卡后重试", 24, 178, 432, font_small, MUTED);
        button(screen, "重新扫描", 24, 236, 432, 64, false, rescan_local, NULL);
        dock(screen,TAB_LIBRARY);
        return;
    }
    if (audio_message) label(screen, audio_message, 24, 102, 432, font_small, MUTED);
    lv_obj_t *list = list_area(screen, audio_message ? 138 : 110);
    for (int index = 0; index < count; ++index) {
        lv_obj_t *row=list_row(list, local_title(index), "", index, choose_local, (void *)(intptr_t)index);
        if (active_audio_view==LOCAL && index==local_index()) {
            lv_obj_set_style_bg_color(row,color(SECONDARY),0);
            lv_obj_t *title=lv_obj_get_child(row,0);
            if(title) lv_obj_set_style_text_color(title,color(ACCENT),0);
        }
    }
    restore_scroll(list,LOCAL);
    dock(screen,TAB_LIBRARY);
}

static void thin_divider(lv_obj_t *screen,int y)
{
    lv_obj_t *line=card(screen,0,y,480,1);
    lv_obj_set_style_radius(line,0,0);
    lv_obj_set_style_bg_color(line,color(SECONDARY),0);
    lv_obj_remove_flag(line,LV_OBJ_FLAG_CLICKABLE);
}

static void dock(lv_obj_t *screen, enum panel_tab active)
{
    static const char *names[] = {"播放","曲库","音频","设置"};
    static const char *icons[] = {LV_SYMBOL_PLAY,LV_SYMBOL_AUDIO,LV_SYMBOL_VOLUME_MID,LV_SYMBOL_SETTINGS};
    lv_obj_t *bar=card(screen,0,410,480,70);
    lv_obj_set_style_radius(bar,0,0);
    lv_obj_set_style_bg_color(bar,color(BG),0);
    thin_divider(screen,409);
    for (int i=0;i<4;i++) {
        lv_obj_t *item=card(bar,i*120,0,120,70);
        lv_obj_add_flag(item,LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_opa(item,LV_OPA_TRANSP,0);
        lv_obj_set_style_bg_opa(item,LV_OPA_COVER,LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(item,color(PRESSED),LV_STATE_PRESSED);
        uint32_t ink=i==(int)active?ACCENT:TEXT;
        lv_obj_t *icon=label(item,icons[i],0,8,120,&lv_font_montserrat_20,ink);
        lv_obj_set_style_text_align(icon,LV_TEXT_ALIGN_CENTER,0);
        lv_obj_t *caption=label(item,names[i],0,35,120,font_small,ink);
        lv_obj_set_style_text_align(caption,LV_TEXT_ALIGN_CENTER,0);
        if(i==(int)active) {
            lv_obj_t *indicator=card(item,49,62,22,4);
            lv_obj_set_style_radius(indicator,2,0);
            lv_obj_set_style_bg_color(indicator,color(ACCENT),0);
            lv_obj_remove_flag(indicator,LV_OBJ_FLAG_CLICKABLE);
        }
        lv_obj_add_event_cb(item,tab_click,LV_EVENT_CLICKED,(void *)(intptr_t)i);
    }
}

static void sources(lv_obj_t *screen)
{
    label(screen,"曲库与音源",24,23,432,font_title,TEXT);
    label(screen,network_error ? network_error : "选择音源，浏览不会中断播放",24,64,432,font_small,MUTED);
    icon_tile(screen,LV_SYMBOL_AUDIO,"网易云音乐",playback_active_source(ONLINE)?"正在使用":"在线音乐",
              24,100,208,142,playback_active_source(ONLINE),choose_provider,"netease");
    icon_tile(screen,LV_SYMBOL_SD_CARD,"TF 卡",playback_active_source(LOCAL)?"正在使用":"本地音乐",
              248,100,208,142,playback_active_source(LOCAL),navigate,(void *)(intptr_t)LOCAL);
    icon_tile(screen,LV_SYMBOL_BLUETOOTH,"蓝牙",playback_active_source(BLUETOOTH)?"正在使用":"手机音乐",
              24,254,208,142,playback_active_source(BLUETOOTH),navigate,(void *)(intptr_t)BLUETOOTH);
    icon_tile(screen,LV_SYMBOL_USB,"AUX",playback_active_source(AUX)?"正在使用":"外部输入",
              248,254,208,142,playback_active_source(AUX),navigate,(void *)(intptr_t)AUX);
    dock(screen,TAB_LIBRARY);
}

static const char *current_source_name(void)
{
    switch(active_audio_view) {
        case ONLINE: return "网易云音乐";
        case LOCAL: return "TF 卡";
        case BLUETOOTH: return "蓝牙";
        case AUX: return "AUX";
        default: return "未选择音源";
    }
}

static const char *current_playlist_id(void)
{
    const cJSON *playback=cJSON_GetObjectItemCaseSensitive(network_state(),"playback");
    const char *status=field(playback,"status","idle");
    return strcmp(status,"idle") ? field(playback,"playlist_id",playing_playlist) : "";
}

static void open_current_list(lv_event_t *event)
{
    (void)event;
    if (active_audio_view==LOCAL) { go(LOCAL); return; }
    if (active_audio_view!=ONLINE) { go(SOURCES); return; }
    const char *id=current_playlist_id();
    const cJSON *selected=cJSON_GetObjectItemCaseSensitive(network_state(),"selected_playlist");
    if (!*id) { go(PLAYLISTS); return; }
    if (!strcmp(id,field(selected,"id",""))) {
        panel_nav_select(&navigation,id);
        go(TRACKS);
        return;
    }
    /* The provider exposes playlist metadata, not a live playback queue.
     * Return to the originating playlist through metadata selection only. */
    if (!emit("playlist",id)) { render(); return; }
    snprintf(requested_playlist,sizeof(requested_playlist),"%s",id);
    playlist_deadline=milliseconds()+15000;
    go(PLAYLISTS);
}

enum { PLAYER_COVER_SIZE = 174 };

static bool render_cover_file(lv_obj_t *frame,const char *path)
{
    int w,h;
    if(!playlist_cover_dimensions(path,&w,&h)) return false;
    char src[sizeof(PLAYLIST_COVER_ROOT)+71];
    snprintf(src,sizeof(src),"S:%s",path);
    lv_image_header_t decoder_info;
    if(lv_image_decoder_get_info(src,&decoder_info)!=LV_RESULT_OK ||
       decoder_info.w!=(uint32_t)w || decoder_info.h!=(uint32_t)h) return false;
    lv_obj_t *image=lv_image_create(frame);
    lv_image_set_src(image,src);
    if (!lv_image_get_src(image)) { lv_obj_delete(image); return false; }
    lv_obj_set_size(image,w>=h?PLAYER_COVER_SIZE:PLAYER_COVER_SIZE*w/h,
                    h>=w?PLAYER_COVER_SIZE:PLAYER_COVER_SIZE*h/w);
    lv_image_set_inner_align(image,LV_IMAGE_ALIGN_STRETCH);
    lv_obj_center(image);
    return true;
}

/* Only render artwork belonging to the current track. */
static bool player_cover(lv_obj_t *frame)
{
    if (active_audio_view!=ONLINE) return false;
    const cJSON *snapshot=network_state();
    const cJSON *playback=cJSON_GetObjectItemCaseSensitive(snapshot,"playback");
    const char *track_id=field(playback,"track_id","");
    return *track_id && !strcmp(track_id,field(snapshot,"current_cover_track_id","")) &&
           render_cover_file(frame,field(snapshot,"current_cover_file",""));
}

static lv_obj_t *progress_value, *progress_caption, *progress_end_caption;
static bool progress_seekable;

static bool player_position(int *elapsed,int *duration)
{
    *elapsed=-1; *duration=-1;
    if (active_audio_view==LOCAL) return local_progress(elapsed,duration);
    if (active_audio_view==BLUETOOTH) {
        if (bt_known && bt_state.position_known && bt_state.position_ms<=INT32_MAX)
            *elapsed=(int)bt_state.position_ms;
        if (bt_known && bt_state.duration_known && bt_state.duration_ms<=INT32_MAX)
            *duration=(int)bt_state.duration_ms;
    } else if (active_audio_view==ONLINE) {
        const cJSON *playback=cJSON_GetObjectItemCaseSensitive(network_state(),"playback");
        const cJSON *position=cJSON_GetObjectItemCaseSensitive(playback,"position_ms");
        if(cJSON_IsNumber(position) && position->valuedouble>=0 && position->valuedouble<=INT32_MAX)
            *elapsed=(int)position->valuedouble;
        const cJSON *length=cJSON_GetObjectItemCaseSensitive(playback,"duration_ms");
        if(cJSON_IsNumber(length) && length->valuedouble>0 && length->valuedouble<=INT32_MAX)
            *duration=(int)length->valuedouble;
    }
    return *elapsed>=0 && *duration>0;
}

static void time_text(char *out,size_t size,int ms)
{
    if(ms<0) { snprintf(out,size,"--:--"); return; }
    unsigned sec=(unsigned)ms/1000;
    snprintf(out,size,"%u:%02u",sec/60,sec%60);
}

static bool progress_received;
static bool seek_pending;
static int seek_track, seek_value;
static uint64_t seek_deadline;

static void seek_preview(lv_event_t *event)
{
    lv_obj_t *slider=lv_event_get_target(event);
    if (!progress_caption || active_audio_view!=LOCAL || !progress_received ||
        !lv_obj_has_state(slider,LV_STATE_PRESSED)) return;
    int pos,duration;
    if(!local_progress(&pos,&duration) || duration<=0) return;
    int value=lv_slider_get_value(slider);
    char a[24],b[24],line[80];
    time_text(a,sizeof(a),(int)((int64_t)duration*value/1000));
    time_text(b,sizeof(b),duration);
    snprintf(line,sizeof(line),"%s",a);
    lv_label_set_text(progress_caption,line);
    if(progress_end_caption) lv_label_set_text(progress_end_caption,b);
}

static void refresh_progress(void)
{
    if(page!=HOME || !progress_caption || !progress_value) return;
    int pos,duration;
    bool known=player_position(&pos,&duration);
    if (active_audio_view != LOCAL || local_index()!=seek_track) seek_pending=false;
    if(progress_seekable && lv_obj_has_state(progress_value,LV_STATE_PRESSED)) return;
    if(seek_pending && !known && milliseconds()<seek_deadline) {
        lv_label_set_text(progress_caption,"正在定位…");
        lv_obj_add_state(progress_value,LV_STATE_DISABLED);
        lv_slider_set_value(progress_value,seek_value,LV_ANIM_OFF);
        return;
    }
    seek_pending=false;
    char a[24],b[24],line[112];
    time_text(a,sizeof(a),pos); time_text(b,sizeof(b),duration);
    if (known) snprintf(line,sizeof(line),"%s",a);
    else snprintf(line,sizeof(line),"--:--");
    lv_label_set_text(progress_caption,line);
    if(progress_end_caption) lv_label_set_text(progress_end_caption,b);
    if (progress_seekable) {
        if (lv_obj_has_state(progress_value,LV_STATE_PRESSED)) return;
        if(known) lv_obj_remove_state(progress_value,LV_STATE_DISABLED);
        else lv_obj_add_state(progress_value,LV_STATE_DISABLED);
        lv_slider_set_value(progress_value,known?(int32_t)((int64_t)pos*1000/duration):0,LV_ANIM_OFF);
    } else {
        /* No synthetic zero-position bar when the source has no time data. */
        if (known) lv_obj_remove_flag(progress_value,LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(progress_value,LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(progress_value,known?(int32_t)((int64_t)pos*1000/duration):0,LV_ANIM_OFF);
    }
    progress_received=known;
}

static void seek_local(lv_event_t *event)
{
    if(active_audio_view!=LOCAL || !progress_received) return;
    int pos,duration;
    if(!local_progress(&pos,&duration) || duration<=0) return;
    int value=lv_slider_get_value(lv_event_get_target(event));
    if(!local_seek((int)((int64_t)duration*value/1000))) {
        control_error="当前无法定位";
        render();
        return;
    }
    control_error=NULL;
    seek_pending=true;
    seek_track=local_index();
    seek_value=value;
    seek_deadline=milliseconds()+2500;
    refresh_progress();
}

static void repeat_local(lv_event_t *event)
{
    (void)event;
    if(active_audio_view!=LOCAL) return;
    enum local_repeat_mode mode=local_repeat();
    local_repeat_set(mode==LOCAL_REPEAT_OFF?LOCAL_REPEAT_ALL:
                     mode==LOCAL_REPEAT_ALL?LOCAL_REPEAT_ONE:LOCAL_REPEAT_OFF);
    render();
}

static void volume_slider_release(lv_event_t *event)
{
    int desired=(lv_slider_get_value(lv_event_get_target(event))*PANEL_AUDIO_VOLUME_MAX+50)/100;
    if(!audio_ensure_initialized()) { control_error="音量不可用"; render(); return; }
    int current=panel_audio_volume();
    control_error=current>=0 && panel_audio_set_volume(desired-current)>=0?NULL:"音量设置失败";
    volume=audio_get_volume();
    render();
}

static lv_obj_t *source_volume_slider(lv_obj_t *parent,int x,int y,int width)
{
    int level=panel_audio_volume();
    lv_obj_t *slider=lv_slider_create(parent);
    lv_obj_set_pos(slider,x,y);
    lv_obj_set_size(slider,width,10);
    lv_obj_set_ext_click_area(slider,24);
    lv_obj_set_style_bg_color(slider,color(SECONDARY),LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider,color(ACCENT),LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider,color(ACCENT),LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider,8,LV_PART_KNOB);
    lv_slider_set_range(slider,0,100);
    lv_slider_set_value(slider,level>=0?(level*100+PANEL_AUDIO_VOLUME_MAX/2)/PANEL_AUDIO_VOLUME_MAX:0,LV_ANIM_OFF);
    if(level<0) lv_obj_add_state(slider,LV_STATE_DISABLED);
    lv_obj_add_event_cb(slider,volume_slider_release,LV_EVENT_RELEASED,NULL);
    return slider;
}

/* Original code-native artwork. Muted concentric tones, record label
 * and spindle: no external image, album claim, or music asset. */
static lv_obj_t *art_circle(lv_obj_t *parent,int x,int y,int size,uint32_t fill)
{
    lv_obj_t *circle=card(parent,x,y,size,size);
    lv_obj_set_style_radius(circle,LV_RADIUS_CIRCLE,0);
    lv_obj_set_style_bg_color(circle,color(fill),0);
    lv_obj_remove_flag(circle,LV_OBJ_FLAG_CLICKABLE);
    return circle;
}

static void player_default_art(lv_obj_t *frame,int size)
{
    lv_obj_set_style_bg_color(frame,color(0x263936),0);
    int disc=size*82/100, at=(size-disc)/2;
    (void)art_circle(frame,at,at,disc,0x151f23);
    /* Each ring is transparent except its one-pixel groove. */
    for(int pct=87;pct>=47;pct-=10) {
        int diameter=disc*pct/100;
        lv_obj_t *ring=art_circle(frame,(size-diameter)/2,(size-diameter)/2,diameter,0x151f23);
        lv_obj_set_style_bg_opa(ring,LV_OPA_TRANSP,0);
        lv_obj_set_style_border_width(ring,1,0);
        lv_obj_set_style_border_color(ring,color(0x344c4d),0);
    }
    int center=disc*38/100;
    (void)art_circle(frame,(size-center)/2,(size-center)/2,center,0x8db7aa);
    int spindle=6;
    (void)art_circle(frame,(size-spindle)/2,(size-spindle)/2,spindle,0x263936);
}

static lv_obj_t *center_text(lv_obj_t *screen,const char *text,int y,
                             const lv_font_t *font,uint32_t ink)
{
    lv_obj_t *out=label(screen,text,24,y,432,font,ink);
    lv_obj_set_style_text_align(out,LV_TEXT_ALIGN_CENTER,0);
    return out;
}

static bool player_has_track(const playback_view *info)
{
    switch(active_audio_view) {
    case LOCAL: return local_index()>=0;
    case ONLINE: {
        const cJSON *p=cJSON_GetObjectItemCaseSensitive(network_state(),"playback");
        return *field(p,"track_id","") && strcmp(field(p,"status","idle"),"idle");
    }
    case BLUETOOTH: return info->controls;
    default: return false;
    }
}

/* Minimal header and transport glyphs. Full 58px hit targets hide their
 * containers until pressed; the play button is intentionally the sole fill. */
static lv_obj_t *glyph_hit(lv_obj_t *screen,const char *symbol,int x,int y,int size,
                           lv_event_cb_t event,void *data,bool filled)
{
    lv_obj_t *hit=button(screen,symbol,x,y,size,size,filled,event,data);
    lv_obj_set_style_radius(hit,LV_RADIUS_CIRCLE,0);
    if(!filled) {
        lv_obj_set_style_bg_opa(hit,LV_OPA_TRANSP,0);
        lv_obj_set_style_bg_opa(hit,LV_OPA_COVER,LV_STATE_PRESSED);
    }
    return hit;
}

static lv_obj_t *lock_hit(lv_obj_t *screen)
{
    lv_obj_t *hit=glyph_hit(screen,"",398,0,58,lock_screen,NULL,false);
    lv_obj_t *body=card(hit,19,25,20,18);
    lv_obj_set_style_bg_opa(body,LV_OPA_TRANSP,0);
    lv_obj_set_style_border_width(body,2,0);
    lv_obj_set_style_border_color(body,color(TEXT),0);
    lv_obj_set_style_radius(body,3,0);
    lv_obj_remove_flag(body,LV_OBJ_FLAG_CLICKABLE);
    static const lv_point_precise_t shackle[]={{0,12},{0,6},{2,2},{6,0},{10,2},{12,6},{12,12}};
    lv_obj_t *line=lv_line_create(hit);
    lv_line_set_points(line,shackle,sizeof(shackle)/sizeof(shackle[0]));
    lv_obj_set_pos(line,23,14);
    lv_obj_set_style_line_width(line,2,0); lv_obj_set_style_line_color(line,color(TEXT),0);
    lv_obj_set_style_line_rounded(line,true,0);
    lv_obj_remove_flag(line,LV_OBJ_FLAG_CLICKABLE);
    return hit;
}

static const char *player_source_symbol(void)
{
    switch(active_audio_view) {
    case ONLINE: return LV_SYMBOL_AUDIO;
    case LOCAL: return LV_SYMBOL_SD_CARD;
    case BLUETOOTH: return LV_SYMBOL_BLUETOOTH;
    case AUX: return LV_SYMBOL_USB;
    default: return LV_SYMBOL_PLAY;
    }
}

static void player_header(lv_obj_t *screen,bool active)
{
    label(screen,active?player_source_symbol():LV_SYMBOL_PLAY,24,20,28,&lv_font_montserrat_20,TEXT);
    label(screen,active?current_source_name():"播放",61,16,268,font_body,TEXT);
    if(active) glyph_hit(screen,LV_SYMBOL_LIST,330,0,58,open_current_list,NULL,false);
    lock_hit(screen);
    thin_divider(screen,58);
}

/* Decorative original vector waveform: overlapping fine, phase-shifted
 * closed curves; not an audio signal or external artwork. */
static void player_wave(lv_obj_t *screen)
{
    enum { CURVES=11, POINTS=97 };
    static lv_point_precise_t points[CURVES][POINTS];
    static bool ready;
    if(!ready) {
        for(int k=0;k<CURVES;k++) for(int i=0;i<POINTS;i++) {
            double t=6.28318530718*i/(POINTS-1);
            double p=(double)k*0.20;
            double radius=56+8*sin(3*t+p);
            points[k][i].x=(int)(82+1.14*radius*cos(t)+2*cos(p));
            points[k][i].y=(int)(70+radius*sin(t)+2*sin(p));
        }
        ready=true;
    }
    for(int k=0;k<CURVES;k++) {
        lv_obj_t *line=lv_line_create(screen);
        lv_line_set_points(line,points[k],POINTS);
        lv_obj_set_pos(line,158,66);
        lv_obj_set_style_line_width(line,1,0);
        lv_obj_set_style_line_color(line,color(ACCENT),0);
        lv_obj_set_style_line_opa(line,LV_OPA_60,0);
        lv_obj_remove_flag(line,LV_OBJ_FLAG_CLICKABLE|LV_OBJ_FLAG_SCROLLABLE);
    }
}

static void source_choice(lv_obj_t *screen,const char *symbol,const char *text,int x,int y,
                          lv_event_cb_t event,void *data)
{
    lv_obj_t *choice=card(screen,x,y,207,58);
    lv_obj_set_style_radius(choice,12,0);
    lv_obj_set_style_bg_color(choice,color(PRESSED),LV_STATE_PRESSED);
    lv_obj_add_flag(choice,LV_OBJ_FLAG_CLICKABLE);
    label(choice,symbol,52,19,26,&lv_font_montserrat_20,TEXT);
    label(choice,text,87,14,112,font_body,TEXT);
    lv_obj_add_event_cb(choice,event,LV_EVENT_CLICKED,data);
}

static void player_empty(lv_obj_t *screen,const playback_view *info)
{
    bool aux=active_audio_view==AUX && source_known;
    player_wave(screen);
    const char *title=aux?"AUX 已启用":active_audio_view==BLUETOOTH?"蓝牙未连接":"选择音源";
    if(active_audio_view==BLUETOOTH && !bt_known) title="蓝牙服务不可用";
    if(active_audio_view==ONLINE && !network_state()) title="网易云未连接";
    if(control_error) title=control_error;
    else if(active_audio_view==BLUETOOTH && audio_message) title=audio_message;
    (void)info;
    lv_obj_t *text=center_text(screen,title,222,font_body,TEXT);
    lv_obj_set_height(text,32);
    source_choice(screen,LV_SYMBOL_AUDIO,"网易云",28,260,choose_provider,"netease");
    source_choice(screen,LV_SYMBOL_BLUETOOTH,"蓝牙",245,260,navigate,(void *)(intptr_t)BLUETOOTH);
    source_choice(screen,LV_SYMBOL_SD_CARD,"TF 卡",28,329,navigate,(void *)(intptr_t)LOCAL);
    source_choice(screen,LV_SYMBOL_USB,"AUX",245,329,navigate,(void *)(intptr_t)AUX);
}

static void home(lv_obj_t *screen)
{
    playback_view info=playback_now();
    bool has_track=player_has_track(&info);
    player_header(screen,has_track);
    if(!has_track) {
        player_empty(screen,&info);
        dock(screen,TAB_PLAYER);
        return;
    }
    lv_obj_t *cover=card(screen,31,80,PLAYER_COVER_SIZE,PLAYER_COVER_SIZE);
    lv_obj_set_style_radius(cover,4,0); lv_obj_set_style_clip_corner(cover,true,0);
    if(!player_cover(cover)) player_default_art(cover,PLAYER_COVER_SIZE);
    lv_obj_t *title=label(screen,info.title,231,113,225,font_title,TEXT);
    lv_obj_set_height(title,76);
    const char *detail=control_error?control_error:info.detail;
    if(*detail) {
        lv_obj_t *artist=label(screen,detail,231,190,225,font_body,MUTED);
        lv_obj_set_height(artist,54);
    }
    if(active_audio_view==LOCAL && !*info.detail && !control_error) {
        enum local_repeat_mode mode=local_repeat();
        button(screen,mode==LOCAL_REPEAT_ONE?"单曲":mode==LOCAL_REPEAT_ALL?"循环":"顺序",
               231,197,104,58,false,repeat_local,NULL);
    }
    progress_caption=label(screen,"",31,286,225,font_small,MUTED);
    progress_end_caption=label(screen,"",348,286,101,font_small,MUTED);
    lv_obj_set_style_text_align(progress_end_caption,LV_TEXT_ALIGN_RIGHT,0);
    progress_seekable=active_audio_view==LOCAL;
    progress_value=progress_seekable?lv_slider_create(screen):lv_bar_create(screen);
    lv_obj_set_pos(progress_value,31,273);
    lv_obj_set_size(progress_value,418,6);
    lv_obj_set_style_bg_color(progress_value,color(SECONDARY),LV_PART_MAIN);
    lv_obj_set_style_bg_color(progress_value,color(ACCENT),LV_PART_INDICATOR);
    if(progress_seekable) {
        lv_obj_set_style_bg_color(progress_value,color(TEXT),LV_PART_KNOB);
        lv_obj_set_style_pad_all(progress_value,6,LV_PART_KNOB);
        lv_obj_set_ext_click_area(progress_value,26);
        lv_slider_set_range(progress_value,0,1000);
        lv_obj_add_event_cb(progress_value,seek_preview,LV_EVENT_VALUE_CHANGED,NULL);
        lv_obj_add_event_cb(progress_value,seek_local,LV_EVENT_RELEASED,NULL);
    } else lv_bar_set_range(progress_value,0,1000);
    refresh_progress();
    if(info.controls) {
        bool pending=(active_audio_view==BLUETOOTH && bt_transport_pending()) ||
                     (active_audio_view==ONLINE && pending_event_id!=0);
        lv_obj_t *prev=glyph_hit(screen,LV_SYMBOL_PREV,91,322,58,audio_transport,"previous",false);
        lv_obj_t *toggle=glyph_hit(screen,pending?"等待":info.playing?"":LV_SYMBOL_PLAY,
                                  203,313,74,audio_transport,"toggle",true);
        if(info.playing && !pending) {
            for(int i=0;i<2;i++) {
                lv_obj_t *stem=card(toggle,25+i*18,22,6,30);
                lv_obj_set_style_radius(stem,3,0);
                lv_obj_set_style_bg_color(stem,color(ON_ACCENT),0);
                lv_obj_remove_flag(stem,LV_OBJ_FLAG_CLICKABLE);
            }
        }
        lv_obj_t *next=glyph_hit(screen,LV_SYMBOL_NEXT,331,322,58,audio_transport,"next",false);
        if(pending) {
            lv_obj_add_state(prev,LV_STATE_DISABLED);
            lv_obj_add_state(toggle,LV_STATE_DISABLED);
            lv_obj_add_state(next,LV_STATE_DISABLED);
        }
    } else {
        button(screen,"选择音源",96,324,288,58,true,navigate,(void *)(intptr_t)SOURCES);
    }
    dock(screen,TAB_PLAYER);
}

static void login(lv_obj_t *screen)
{
    heading(screen, "扫码登录", login_return);
    const cJSON *snapshot = network_state();
    const char *status=field(snapshot,"status","");
    const cJSON *cap=cJSON_GetObjectItemCaseSensitive(snapshot,"capabilities");
    bool active_qr=panel_auth_qr_active(status);
    bool can_scan=panel_auth_can_scan(status,cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(cap,"login")));
    const char *url = active_qr ? field(snapshot, "qr_url", "") : "";
    const char *image = active_qr ? field(snapshot, "qr_image", "") : "";
    if (*url) {
        lv_obj_t *qr = lv_qrcode_create(screen);
        lv_qrcode_set_size(qr, 232);
        lv_qrcode_set_dark_color(qr, color(0x111111));
        lv_qrcode_set_light_color(qr, color(0xffffff));
        lv_qrcode_update(qr, url, strlen(url));
        lv_obj_set_pos(qr, 124, 101);
        lv_obj_set_style_border_width(qr, 12, 0);
        lv_obj_set_style_border_color(qr, color(0xffffff), 0);
    } else if (*image && strcmp(image, "/tmp/panel-client/login.png") == 0) {
        lv_obj_t *qr = lv_image_create(screen);
        lv_image_set_src(qr, "S:/tmp/panel-client/login.png");
        lv_obj_set_pos(qr, 116, 101);
    } else {
        lv_obj_t *placeholder = card(screen, 112, 101, 256, 232);
        lv_obj_t *waiting = label(placeholder, (pending_event_id || active_qr) ? "正在获取二维码" : can_scan ? "请刷新二维码" : "正在验证登录状态", 16, 98, 224, font_body, TEXT);
        lv_obj_set_style_text_align(waiting, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_obj_t *message = label(screen,
                             network_error ? network_error : field(snapshot, "message", music_service_stale ? "网易云服务未连接" : "网易云设备端接入尚未授权"),
                             24, 352, 432, font_small, MUTED);
    lv_obj_set_style_text_align(message, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_height(message,44);
    lv_label_set_long_mode(message, LV_LABEL_LONG_WRAP);
    if (can_scan || active_qr) button(screen, "刷新二维码", 112, 402, 256, 58, true, action, "login");
    else button(screen, "重新连接", 112, 402, 256, 58, false, retry_network, NULL);
}

static void brightness_adjust(lv_event_t *event)
{
    int delta=(int)(intptr_t)lv_event_get_user_data(event);
    brightness=panel_set_brightness(delta,&brightness_before);
    control_error=brightness<0?"亮度调整失败":NULL;
    render();
}

static void equalizer_adjust(lv_event_t *event)
{
    int which=(int)(intptr_t)lv_event_get_user_data(event);
    bool treble=abs(which)==2;
    control_error=audio_ensure_initialized() && panel_audio_set_tone(treble,which>0?1:-1)>=0
        ? NULL : "音效调整失败";
    render();
}

static void equalizer_preset(lv_event_t *event)
{
    int preset=(int)(intptr_t)lv_event_get_user_data(event);
    int bass=preset==1?11:8, treble=preset==2?10:8;
    bool ok=audio_ensure_initialized();
    int current_bass=panel_audio_tone(false), current_treble=panel_audio_tone(true);
    if(ok && current_bass>=0 && current_treble>=0) {
        ok=panel_audio_set_tone(false,bass-current_bass)>=0;
        if(ok) ok=panel_audio_set_tone(true,treble-current_treble)>=0;
    } else ok=false;
    control_error=ok?NULL:"音效档位调整失败";
    render();
}

static void equalizer_page(lv_obj_t *screen)
{
    heading(screen,"低音与高音",TUNING);
    for(int i=0;i<2;++i) {
        lv_obj_t *row=card(screen,24,90+i*114,432,106);
        label(row,i?"高音":"低音",20,7,220,font_body,TEXT);
        int level=panel_audio_tone(i != 0);
        char value[32];
        if(level<0) snprintf(value,sizeof(value),"未初始化");
        else if(level==8) snprintf(value,sizeof(value),"中性");
        else snprintf(value,sizeof(value),"档位 %d",level);
        lv_obj_t *caption=label(row,value,110,56,212,font_body,ACCENT);
        lv_obj_set_style_text_align(caption,LV_TEXT_ALIGN_CENTER,0);
        button(row,"−",20,39,80,58,false,equalizer_adjust,(void *)(intptr_t)-(i+1));
        button(row,"+",332,39,80,58,false,equalizer_adjust,(void *)(intptr_t)(i+1));
    }
    label(screen,control_error?control_error:"预设仅改变实际高低音档位",24,317,432,font_small,MUTED);
    button(screen,"标准",24,344,136,58,false,equalizer_preset,NULL);
    button(screen,"低音增强",172,344,136,58,false,equalizer_preset,(void *)(intptr_t)1);
    button(screen,"清亮",320,344,136,58,false,equalizer_preset,(void *)(intptr_t)2);
    dock(screen,TAB_AUDIO);
}

static void tuning(lv_obj_t *screen)
{
    label(screen,"音频设置",24,22,432,font_title,TEXT);
    label(screen,"内部功放 · 实际输出",24,64,432,font_small,MUTED);
    lv_obj_t *card1=card(screen,24,98,432,158);
    label(card1,active_audio_view==AUX?"AUX 模拟音量":"功放音量",20,13,300,font_body,TEXT);
    volume=audio_get_volume();
    char value[24];
    if (volume<0) snprintf(value,sizeof(value),"未知"); else snprintf(value,sizeof(value),"%d%%",volume);
    lv_obj_t *caption=label(card1,value,318,12,94,font_body,ACCENT);
    lv_obj_set_style_text_align(caption,LV_TEXT_ALIGN_RIGHT,0);
    button(card1,"−",20,49,58,58,false,lock_volume,(void *)(intptr_t)-1);
    source_volume_slider(card1,99,74,236);
    button(card1,"+",354,49,58,58,false,lock_volume,(void *)(intptr_t)1);
    label(card1,panel_audio_muted()==1?"当前静音":control_error?control_error:"松手后应用音量",20,122,390,font_small,MUTED);
    button(screen,panel_audio_muted()==1?"解除静音":"静音",24,268,432,58,false,audio_mute_click,NULL);
    button(screen,"低音与高音 · 音效",24,338,432,64,true,navigate,(void *)(intptr_t)EQUALIZER);
    dock(screen,TAB_AUDIO);
}

static void set_timeout(lv_event_t *event)
{
    unsigned next=(unsigned)(intptr_t)lv_event_get_user_data(event);
    idle_save_failed=managed && !getenv("PANEL_PREVIEW_TOUCH_FD") && !panel_idle_timeout_save(next);
    if(!idle_save_failed) idle_seconds=next;
    render();
}

static void timeout_page(lv_obj_t *screen)
{
    heading(screen,"自动锁屏",SETTINGS);
    label(screen,idle_save_failed?"保存失败，请重试":"空闲时进入时钟锁屏",24,87,432,font_small,MUTED);
    static const unsigned choices[]={30,60,120,0};
    static const char *names[]={"30 秒","1 分钟","2 分钟","关闭"};
    for(int i=0;i<4;i++)
        button(screen,names[i],24+(i%2)*224,130+(i/2)*94,208,82,choices[i]==idle_seconds,
               set_timeout,(void *)(intptr_t)choices[i]);
    dock(screen,TAB_SYSTEM);
}

static void display_page(lv_obj_t *screen)
{
    heading(screen,"显示",SETTINGS);
    lv_obj_t *row=card(screen,24,110,432,210);
    label(row,"屏幕亮度",20,18,392,font_body,TEXT);
    brightness=panel_brightness();
    char value[24];
    if(brightness<0) snprintf(value,sizeof(value),"未知"); else snprintf(value,sizeof(value),"%d%%",brightness);
    lv_obj_t *caption=label(row,value,20,69,392,font_clock,ACCENT);
    lv_obj_set_style_text_font(caption,font_title,0);
    lv_obj_set_style_text_align(caption,LV_TEXT_ALIGN_CENTER,0);
    button(row,"−",20,134,184,64,false,brightness_adjust,(void *)(intptr_t)-10);
    button(row,"+",228,134,184,64,false,brightness_adjust,(void *)(intptr_t)10);
    label(screen,control_error?control_error:"亮度调整使用设备实际读回",24,348,432,font_small,MUTED);
    dock(screen,TAB_SYSTEM);
}

static void about_page(lv_obj_t *screen)
{
    heading(screen,"关于设备",SETTINGS);
    lv_obj_t *info=card(screen,24,105,432,284);
    label(info,"YZ61 V3.2",20,20,392,font_title,TEXT);
    label(info,"型号 · 背景音乐控制面板",20,67,392,font_small,MUTED);
    label(info,"君正 X1830 · MIPS32r2",20,107,392,font_body,TEXT);
    label(info,"显示屏 480 × 480",20,155,392,font_body,TEXT);
    label(info,"Linux 3.10.14",20,203,392,font_body,TEXT);
    label(info,"本机替换界面",20,247,392,font_small,MUTED);
    dock(screen,TAB_SYSTEM);
}

static void settings_row(lv_obj_t *list,const char *icon,const char *title,const char *detail,
                         int index,enum view target)
{
    lv_obj_t *row=card(list,0,index*76,432,68);
    lv_obj_t *badge=card(row,10,10,48,48);
    lv_obj_set_style_bg_color(badge,color(SECONDARY),0);
    lv_obj_set_style_radius(badge,14,0);
    lv_obj_t *symbol=label(badge,icon,0,0,48,&lv_font_montserrat_20,ACCENT);
    lv_obj_set_style_text_align(symbol,LV_TEXT_ALIGN_CENTER,0); lv_obj_center(symbol);
    label(row,title,74,5,308,font_body,TEXT);
    label(row,detail,74,37,308,font_small,MUTED);
    label(row,LV_SYMBOL_RIGHT,394,24,24,&lv_font_montserrat_20,MUTED);
    lv_obj_add_flag(row,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(row,color(PRESSED),LV_STATE_PRESSED);
    lv_obj_add_event_cb(row,navigate,LV_EVENT_CLICKED,(void *)(intptr_t)target);
}

static void settings(lv_obj_t *screen)
{
    label(screen,"系统设置",24,22,432,font_title,TEXT);
    if(!managed) button(screen,"结束",356,12,100,58,false,action,"exit");
    lv_obj_t *list=list_area(screen,82);
    settings_row(list,LV_SYMBOL_WIFI,"Wi-Fi","无线网络",0,WIFI);
    settings_row(list,LV_SYMBOL_BLUETOOTH,"蓝牙","设备名称与配对",1,BT_MANAGE);
    settings_row(list,LV_SYMBOL_EYE_OPEN,"显示","屏幕亮度",2,DISPLAY);
    char idle[48];
    if(idle_seconds) snprintf(idle,sizeof(idle),"空闲 %u 秒",idle_seconds); else snprintf(idle,sizeof(idle),"已关闭");
    settings_row(list,LV_SYMBOL_BELL,"自动锁屏",idle,3,TIMEOUT);
    settings_row(list,LV_SYMBOL_FILE,"关于设备","YZ61 V3.2",4,ABOUT);
    if(!strcmp(field(network_state(),"status",""),"logged_in"))
        settings_row(list,LV_SYMBOL_AUDIO,"网易云账户","退出登录",5,LOGOUT);
    restore_scroll(list,SETTINGS);
    dock(screen,TAB_SYSTEM);
}

static void confirm_logout(lv_obj_t *screen)
{
    heading(screen, "退出账号", SETTINGS);
    label(screen, "退出网易云音乐？", 24, 141, 432, font_title, TEXT);
    label(screen, "下次登录需要重新扫码", 24, 203, 432, font_body, MUTED);
    button(screen, "取消", 24, 338, 208, 68, true, navigate, (void *)(intptr_t)SETTINGS);
    button(screen, "确认退出", 248, 338, 208, 68, false, action, "logout");
}

static void choose_boot_result(bool new_ui)
{
    if (choose_exit_at) return;
    if (choose_only) {
        exit_status = new_ui ? EXIT_BOOT_NEW : 0;
        page = BOOT_WAIT;
        choose_exit_at = milliseconds() + 300;
        render();
    } else if (new_ui) {
        page = HOME;
        lv_display_trigger_activity(NULL);
        render();
    } else {
        running = 0;
    }
}

static void choose_boot_click(lv_event_t *event)
{
    choose_boot_result((intptr_t)lv_event_get_user_data(event) != 0);
}

static void choose_boot_wait(lv_obj_t *screen)
{
    lv_obj_t *welcome = label(screen, "Welcome", 24, 136, 432, font_title, TEXT);
    lv_obj_set_style_text_align(welcome, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *hint = label(screen, exit_status == EXIT_BOOT_NEW ? "正在启动新版界面…" : "正在启动原厂界面…",
                           24, 219, 432, font_body, MUTED);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
}

static void choose_boot(lv_obj_t *screen)
{
    label(screen, "Welcome", 24, 42, 432, font_title, TEXT);
    label(screen, "选择本次开机使用的界面", 24, 99, 432, font_body, MUTED);
    button(screen, "新版界面（默认）", 24, 165, 432, 86, true, choose_boot_click, (void *)(intptr_t)1);
    button(screen, "原厂界面", 24, 270, 432, 86, false, choose_boot_click, NULL);
    boot_countdown = label(screen, "5 秒后自动进入新版", 24, 406, 432, font_small, MUTED);
    lv_obj_set_style_text_align(boot_countdown, LV_TEXT_ALIGN_CENTER, 0);
}

static void update_clock(lv_timer_t *timer)
{
    (void)timer;
    if (page == BOOT_CHOICE) {
        uint64_t now = milliseconds();
        if (now >= boot_deadline) {
            choose_boot_result(true);
        } else if (boot_countdown) {
            char text[64];
            snprintf(text, sizeof(text), "%u 秒后自动进入新版",
                     (unsigned)((boot_deadline - now + 999) / 1000));
            lv_label_set_text(boot_countdown, text);
        }
        return;
    }
    if (page == BOOT_WAIT) return;
    refresh_progress();
    reconcile_online_playback();
    if (pending_event_id && milliseconds() >= pending_event_deadline) {
        pending_event_id = 0;
        playlist_refreshing = false;
        requested_playlist[0] = 0;
        network_error = "网易云服务响应超时，请重试";
        if (page == HOME || page == LOCKED || page == SOURCES || page == LOGIN ||
            page == TRACKS || page == PLAYLISTS) { render(); return; }
    }
    if (*requested_playlist && milliseconds() >= playlist_deadline) {
        requested_playlist[0] = 0;
        if (playlist_status) { lv_label_set_text(playlist_status, "加载超时，请重试"); lv_obj_remove_flag(playlist_status, LV_OBJ_FLAG_HIDDEN); }
    }
    if (page != LOGIN && page != LOCKED && page != WIFI_PASSWORD && page != BLUETOOTH_NAME && idle_seconds &&
        lv_display_get_inactive_time(NULL) >= idle_seconds * 1000) {
        lock_screen(NULL);
        return;
    }
    if (page != LOCKED || !clock_time || !clock_date) return;
    time_t now = time(NULL);
    struct tm calendar;
    localtime_r(&now, &calendar);
    char text[96];
    strftime(text, sizeof(text), "%H:%M", &calendar);
    if (strcmp(lv_label_get_text(clock_time), text)) lv_label_set_text(clock_time, text);
    static const char *weekdays[] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
    snprintf(text, sizeof(text), "%d 年 %d 月 %d 日  %s", calendar.tm_year + 1900,
             calendar.tm_mon + 1, calendar.tm_mday, weekdays[calendar.tm_wday]);
    if (strcmp(lv_label_get_text(clock_date), text)) lv_label_set_text(clock_date, text);
}

static void screensaver(lv_obj_t *screen)
{
    playback_view info = playback_now();
    /* A lock screen is a glanceable clock, not a second full player. The
     * current track and basic controls remain available during playback. */
    bool show_player = info.visible && (info.controls || info.playing || info.aux);
    int clock_top = show_player ? 29 : 116;
    clock_time = label(screen, "--:--", 24, clock_top, 432, font_clock, TEXT);
    lv_obj_set_style_text_align(clock_time, LV_TEXT_ALIGN_CENTER, 0);
    clock_date = label(screen, "", 24, clock_top + 120, 432, font_small, MUTED);
    lv_obj_set_style_text_align(clock_date, LV_TEXT_ALIGN_CENTER, 0);
    if (show_player) {
        lv_obj_t *playing = card(screen, 24, 203, 432, 148);
        label(playing, info.title, 20, 10, 392, font_body, TEXT);
        label(playing, control_error ? control_error : info.detail,
              20, 44, 392, font_small, MUTED);
        playback_buttons(playing, 78, 64, &info);
    } else if (info.visible) {
        lv_obj_t *status = label(screen, info.detail, 24, 310, 432, font_small, MUTED);
        lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
    }
    /* No transparent overlay over controls and no implicit clock tap. */
    button(screen, "轻触解锁", 120, 392, 240, 64, false, unlock, NULL);
    update_clock(NULL);
}

static void render(void)
{
    lv_obj_t *screen = lv_screen_active();
    remember_scroll();
    clock_time = NULL;
    clock_date = NULL;
    playlist_status = NULL;
    progress_caption=progress_end_caption=progress_value=NULL;
    boot_countdown = NULL;
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, color(BG), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    switch (page) {
        case LOCKED: screensaver(screen); break;
        case LOGIN: login(screen); break;
        case SETTINGS: settings(screen); break;
        case DISPLAY: display_page(screen); break;
        case TIMEOUT: timeout_page(screen); break;
        case ABOUT: about_page(screen); break;
        case TRACKS: tracks(screen); break;
        case SOURCES: sources(screen); break;
        case PLAYLISTS: playlists(screen); break;
        case TUNING: tuning(screen); break;
        case LOCAL: local_library(screen); break;
        case LOGOUT: confirm_logout(screen); break;
        case BLUETOOTH: bluetooth_page(screen); break;
        case BT_MANAGE: bluetooth_manage_page(screen); break;
        case BLUETOOTH_NAME: bluetooth_name_page(screen); break;
        case AUX: aux_page(screen); break;
        case WIFI: wifi_page(screen); break;
        case WIFI_PASSWORD: wifi_password_page(screen); break;
        case HOME: home(screen); break;
        case BOOT_CHOICE: choose_boot(screen); break;
        case BOOT_WAIT: choose_boot_wait(screen); break;
        case EQUALIZER: equalizer_page(screen); break;
        case ONLINE: home(screen); break;
    }
}

static void update_state(lv_timer_t *timer)
{
    (void)timer;
    if (choose_only || page == BOOT_CHOICE || page == WIFI_PASSWORD || page == WIFI || page == BLUETOOTH_NAME || page == BT_MANAGE) return;
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) return;
    if (scroll_list && lv_obj_is_scrolling(scroll_list)) return;
    /* The metadata service refreshes state.json mtime every five seconds, even if
     * the JSON is unchanged. This catches a stopped service without
     * inventing a playing state from a stale file. */
    struct stat stats;
    bool exists = stat(STATE_PATH, &stats) == 0;
    uint64_t now = milliseconds();
    if (exists && (!music_service_seen_ms || stats.st_mtime != music_service_mtime)) {
        music_service_mtime = stats.st_mtime;
        music_service_seen_ms = now;
        time_t wall = time(NULL);
        if (wall > music_service_mtime && wall - music_service_mtime > 20)
            music_service_seen_ms = now > 20000 ? now - 20000 : 1;
    }
    bool stale = !exists || !music_service_seen_ms || now - music_service_seen_ms > 16000;
    bool liveness_changed = stale != music_service_stale;
    music_service_stale = stale;
    if (stale) {
        if (liveness_changed) render();
        return;
    }
    FILE *file = fopen(STATE_PATH, "r");
    if (!file) return;
    char contents[sizeof(state_contents)];
    size_t count = fread(contents, 1, sizeof(contents) - 1, file);
    bool oversized = count == sizeof(contents) - 1 && fgetc(file) != EOF;
    fclose(file);
    if (oversized) return;
    contents[count] = 0;
    if (strcmp(contents, state_contents) == 0) { if (liveness_changed) render(); return; }
    cJSON *next = cJSON_Parse(contents);
    if (!cJSON_IsObject(next)) { cJSON_Delete(next); return; }
    cJSON *old_playback=cJSON_GetObjectItemCaseSensitive(state,"playback");
    cJSON *new_playback=cJSON_GetObjectItemCaseSensitive(next,"playback");
    if (cJSON_IsObject(old_playback) && cJSON_IsObject(new_playback)) {
        cJSON *old_pos=cJSON_DetachItemFromObjectCaseSensitive(old_playback,"position_ms");
        cJSON *new_pos=cJSON_DetachItemFromObjectCaseSensitive(new_playback,"position_ms");
        bool position_only=!liveness_changed && cJSON_Compare(state,next,true);
        if(position_only) {
            cJSON_Delete(old_pos);
            if(new_pos) cJSON_AddItemToObject(old_playback,"position_ms",new_pos);
            memcpy(state_contents,contents,count+1);
            cJSON_Delete(next);
            refresh_progress();
            return;
        }
        if(old_pos) cJSON_AddItemToObject(old_playback,"position_ms",old_pos);
        if(new_pos) cJSON_AddItemToObject(new_playback,"position_ms",new_pos);
    }
    bool matches = network_matches(next);
    const cJSON *selection = cJSON_GetObjectItemCaseSensitive(next, "selected_playlist");
    const cJSON *old_selection=cJSON_GetObjectItemCaseSensitive(state,"selected_playlist");
    bool same_playlist=matches && *field(selection,"id","") &&
        !strcmp(field(old_selection,"id",""),field(selection,"id",""));
    bool page_changed=same_playlist &&
        json_number(state,"track_offset",0)!=json_number(next,"track_offset",0);
    bool requested = matches && *requested_playlist &&
                     !strcmp(requested_playlist, field(selection, "id", ""));
    bool waiting = page == LOCKED && unlocked_page == PLAYLISTS;
    /* Destroy widgets before freeing the state strings referenced by their rows. */
    remember_scroll();
    lv_obj_clean(lv_screen_active());
    cJSON_Delete(state);
    state = next;
    memcpy(state_contents, contents, count + 1);
    const cJSON *ack = cJSON_GetObjectItemCaseSensitive(next, "event_ack");
    bool acknowledged = pending_event_id && cJSON_IsNumber(ack) &&
        ack->valuedouble == (double)pending_event_id;
    if (acknowledged) {
        pending_event_id = 0;
        playlist_refreshing = false;
        network_error = NULL;
    }
    const char *status = matches ? field(next, "status", "unconfigured") : "";
    if (!strcmp(status, "logged_in") && page == LOGIN) { page=PLAYLISTS; panel_nav_visit(&navigation,page); }
    if (requested) {
        panel_nav_select(&navigation,requested_playlist);
        panel_nav_save_scroll(&navigation,TRACKS,0);
        if (page == PLAYLISTS) page = TRACKS;
        if (waiting) unlocked_page = TRACKS;
        if (navigation.library==PLAYLISTS) panel_nav_visit(&navigation,TRACKS);
        requested_playlist[0] = 0;
    } else if (matches && *field(selection,"id","")) {
        panel_nav_select(&navigation,field(selection,"id",""));
        if(page_changed) panel_nav_save_scroll(&navigation,TRACKS,0);
    }
    if (matches && panel_auth_can_scan(status,true) && navigation.library==TRACKS) {
        panel_nav_visit(&navigation,PLAYLISTS); if(page==TRACKS) page=PLAYLISTS;
    }
    render();
}

static bool set_screen_blank(bool blank)
{
    if (!panel_screen_set_blank(blank)) {
        fprintf(stderr, "Could not switch the panel backlight\n");
        return false;
    }
    screen_blank = blank;
    panel_touch_set_blocked(blank);
    if (!blank) lv_display_trigger_activity(NULL);
    return true;
}

static void handle_power_key(enum panel_power_press press)
{
    if (reboot_requested) return;
    if (press == PANEL_POWER_SHORT && !panel_off) {
        int blank = panel_screen_blank();
        if (blank >= 0) (void)set_screen_blank(!blank);
    } else if (press == PANEL_POWER_LONG && managed && !getenv("PANEL_PREVIEW_TOUCH_FD")) {
        if (panel_off) {
            fprintf(stderr, "Power key: restarting panel\n");
            reboot_requested = panel_power_reboot();
            if (!reboot_requested) fprintf(stderr, "Could not request panel restart\n");
            return;
        }
        if (!set_screen_blank(true)) return;
        fprintf(stderr, "Power key: panel off\n");
        panel_off = true;
        restore_amp = panel_audio_muted() == 0;
        if (!panel_audio_set_mute(true) && restore_amp)
            fprintf(stderr, "Could not mute the amplifier while powering off the panel\n");
        local_stop();
        online_stop_pending = active_audio_view == ONLINE || network_playback_running();
        panel_audio_bt_async_cancel();
        off_bt_job = panel_audio_bt_async_disconnect();
    }
}

static void poll_powered_off(uint64_t now)
{
    if (now < off_next_poll) return;
    off_next_poll = now + 250;
    if (off_bt_job) {
        panel_audio_bt_result_t result;
        off_bt_job = panel_audio_bt_async_poll(&result) == 0;
    }
    if (pending_event_id &&
        (state_file_ack() == pending_event_id || now >= pending_event_deadline))
        pending_event_id = 0;
    if (online_stop_pending && !pending_event_id && emit("stop", "")) online_stop_pending = false;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--choose-only") == 0) {
        managed = true;
        choose_only = true;
        page = BOOT_CHOICE;
    } else if (argc == 2 && strcmp(argv[1], "--managed") == 0) {
        managed = true;
        cold_audio_pending = !getenv("PANEL_PREVIEW_TOUCH_FD");
    } else if (argc == 2 && strcmp(argv[1], "--boot-menu") == 0) {
        managed = true;
        cold_audio_pending = !getenv("PANEL_PREVIEW_TOUCH_FD");
        page = BOOT_CHOICE;
    } else if (argc == 3 && strcmp(argv[1], "--seconds") == 0) {
        unsigned seconds = (unsigned)strtoul(argv[2], NULL, 10);
        if (seconds) deadline = milliseconds() + (uint64_t)seconds * 1000;
    }
    signal(SIGTERM, stop);
    signal(SIGINT, stop);
    signal(SIGPIPE, SIG_IGN);
    if (managed && !choose_only && !getenv("PANEL_PREVIEW_TOUCH_FD")) idle_seconds = panel_idle_timeout_load();
    mkdir("/tmp/panel-client", 0700);
    if (!panel_touch_open()) return 1;
    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *display = lv_linux_fbdev_create();
    lv_linux_fbdev_set_file(display, "/dev/fb0");
    lv_linux_fbdev_set_force_refresh(display, true);
    if (lv_display_get_horizontal_resolution(display) != 480 ||
        lv_display_get_vertical_resolution(display) != 480) {
        fprintf(stderr, "Expected a 480x480 framebuffer\n");
        return 1;
    }
    panel_touch_attach();
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER)
            lv_indev_add_event_cb(indev, playlist_pointer_released, LV_EVENT_RELEASED, NULL);
    font_small = lv_tiny_ttf_create_file("S:/usr/lib/fonts/PingFang-Regular.ttf", 18);
    font_body = lv_tiny_ttf_create_file("S:/usr/lib/fonts/PingFang-Regular.ttf", 24);
    font_title = lv_tiny_ttf_create_file("S:/usr/lib/fonts/PingFang-Regular.ttf", 32);
    font_clock = lv_tiny_ttf_create_file("S:/usr/lib/fonts/PingFang-Regular.ttf", 96);
    if (!font_small || !font_body || !font_title || !font_clock) {
        fprintf(stderr, "The installed device font could not be opened\n");
        return 1;
    }
    ((lv_font_t *)font_small)->fallback = &lv_font_montserrat_20;
    ((lv_font_t *)font_body)->fallback = &lv_font_montserrat_20;
    ((lv_font_t *)font_title)->fallback = &lv_font_montserrat_20;
    state = cJSON_CreateObject();
    /* The managed UI owns the amplifier even before an audio source is
     * selected. Complete the actual cold-start writes before showing volume.
     * Never touch the amplifier in the chooser or a factory UI preview. */
    if (cold_audio_pending && page == HOME && !audio_ensure_initialized())
        fprintf(stderr, "Amplifier startup initialization failed; retry on explicit audio control\n");
    render();
    if (page == BOOT_CHOICE) boot_deadline = milliseconds() + BOOT_CHOICE_SECONDS * 1000;
    update_state(NULL);
    lv_timer_create(update_state, 500, NULL);
    lv_timer_create(update_clock, 1000, NULL);
    if (!choose_only) {
        if (managed && !getenv("PANEL_PREVIEW_TOUCH_FD")) panel_audio_agent_start();
        if (panel_screen_blank() > 0) (void)set_screen_blank(false);
        if (!panel_power_open()) perror("Could not open the panel power key");
    }
    fprintf(stderr, "Panel UI ready at %llu ms\n", (unsigned long long)milliseconds());
    struct timespec delay = {.tv_nsec = 10000000};
    while (running && (!deadline || milliseconds() < deadline)) {
        if (choose_exit_at && milliseconds() >= choose_exit_at) break;
        if (choose_only) { lv_timer_handler(); nanosleep(&delay, NULL); continue; }
        uint64_t now = milliseconds();
        if (page != BOOT_CHOICE && page != BOOT_WAIT) handle_power_key(panel_power_poll(now));
        if (panel_off) {
            poll_powered_off(now);
            nanosleep(&delay, NULL);
            continue;
        }
        if (local_poll() && (page == HOME || page == LOCKED || page == LOCAL)) render();
        wifi_poll_ui();
        audio_poll_ui();
        lv_timer_handler();
        playlist_pull_poll();
        nanosleep(&delay, NULL);
    }
    if (!panel_off) (void)stop_online_now(800);
    panel_audio_bt_async_cancel();
    panel_audio_agent_stop();
    local_stop();
    panel_wifi_close();
    panel_restore_brightness(brightness_before);
    if (!reboot_requested) {
        if (restore_amp) (void)panel_audio_set_mute(false);
        if (screen_blank) (void)set_screen_blank(false);
    }
    panel_power_close();
    lv_deinit();
    cJSON_Delete(state);
    return exit_status;
}
