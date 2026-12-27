#define _POSIX_C_SOURCE 200809L
#include "lvgl.h"
#include "cJSON.h"
#include "panel_local.h"
#include "panel_power.h"
#include "panel_settings.h"
#include "panel_touch.h"
#include "panel_playlist_cover.h"
#include <errno.h>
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

#define BG 0x121815
#define SURFACE 0x1d2822
#define SECONDARY 0x29372e
#define TEXT 0xf0f6ee
#define MUTED 0xa2b4a7
#define ACCENT 0xc3f0c4
#define ON_ACCENT 0x102218

enum view { HOME, LOGIN, SETTINGS, LOCKED, TRACKS, SOURCES, PLAYLISTS, TUNING, LOCAL, LOGOUT, BOOT_CHOICE, BLUETOOTH, AUX, WIFI, WIFI_PASSWORD, BOOT_WAIT, EQUALIZER, BLUETOOTH_NAME, ONLINE };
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
static void audio_enter(enum view target);
static bool audio_select_digital(void);
static bool stop_online_now(unsigned wait_ms);
static void wifi_enter(void);
static int brightness_before = -1;
static int volume = -1;
static int brightness = -1;
static const char *control_error;
static lv_obj_t *tuning_values[2];
static lv_obj_t *tuning_message;
static int login_return = PLAYLISTS;
static char requested_playlist[512];
static uint64_t playlist_deadline;
static lv_obj_t *playlist_status;
static lv_obj_t *playlist_list;
static int32_t playlist_scroll_y;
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
    lv_label_set_long_mode(object, LV_LABEL_LONG_DOT);
    return object;
}

static lv_obj_t *card(lv_obj_t *parent, int x, int y, int width, int height)
{
    lv_obj_t *object = lv_obj_create(parent);
    lv_obj_remove_style_all(object);
    lv_obj_set_pos(object, x, y);
    lv_obj_set_size(object, width, height);
    lv_obj_set_style_radius(object, 22, 0);
    lv_obj_set_style_bg_color(object, color(SURFACE), 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_remove_flag(object, LV_OBJ_FLAG_SCROLLABLE);
    return object;
}

static void render(void);
static void audio_transport(lv_event_t *event);
static int audio_volume_step(int delta);
static int audio_get_volume(void);
static void select_network_provider(const char *provider);
static bool pause_bluetooth_for_other_audio(void);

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

static void change_idle(lv_event_t *event)
{
    (void)event;
    unsigned next = idle_seconds == PANEL_IDLE_DEFAULT ? 60 : idle_seconds == 60 ? 120 :
                    idle_seconds == 120 ? 0 : PANEL_IDLE_DEFAULT;
    idle_save_failed = managed && !getenv("PANEL_PREVIEW_TOUCH_FD") && !panel_idle_timeout_save(next);
    if (!idle_save_failed) idle_seconds = next;
    render();
}

static void navigate(lv_event_t *event)
{
    enum view target = (enum view)(intptr_t)lv_event_get_user_data(event);
    page = target;
    if (page == SETTINGS) idle_save_failed = false;
    if (page == TUNING) {
        control_error = NULL;
        volume = audio_get_volume();
        brightness = panel_brightness();
    }
    if (page == LOCAL) local_scan();
    if (page == WIFI) wifi_enter();
    if (page == BLUETOOTH || page == AUX) { active_audio_view = page; audio_enter(page); }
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
    lv_obj_set_style_radius(object, 20, 0);
    lv_obj_set_style_bg_color(object, color(accent ? 0xa5dba9 : 0x394b3e), LV_STATE_PRESSED);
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
    button(screen, LV_SYMBOL_LEFT, 24, 21, 60, 58, false, navigate, (void *)(intptr_t)back);
    label(screen, title, 104, 29, 352, font_title, TEXT);
}

static lv_obj_t *list_area(lv_obj_t *screen, int y)
{
    lv_obj_t *list = lv_obj_create(screen);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 24, y);
    lv_obj_set_size(list, 432, 456 - y);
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
    lv_obj_t *row = card(list, 0, index * 84, 432, 74);
    label(row, title, 20, *detail ? 9 : 20, event ? 354 : 392, font_body, TEXT);
    if (*detail) label(row, detail, 20, 42, event ? 354 : 392, font_small, MUTED);
    if (event) {
        label(row, LV_SYMBOL_RIGHT, 389, 27, 24, &lv_font_montserrat_20, MUTED);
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
    if (!network_playback_running() && active_audio_view != ONLINE) return true;
    if (pending_event_id) { network_error = "正在等待网易云服务响应"; return false; }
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
    if (pending_event_id) { network_error = "正在等待网易云服务响应"; return; }
    requested_playlist[0] = 0;
    if (!emit("provider", network_provider)) return;
    page = PLAYLISTS;
}

static void choose_provider(lv_event_t *event)
{
    select_network_provider(lv_event_get_user_data(event));
    render();
}

static bool pause_bluetooth_for_other_audio(void)
{
    if (bt_transport_pending()) { network_error = "请等待蓝牙操作完成"; return false; }
    audio_refresh_bt();
    if (!bt_known) {
        if (active_audio_view != BLUETOOTH) return true;
        network_error = "无法确认蓝牙已停止，请先断开蓝牙";
        return false;
    }
    if (!bt_state.connected) return true;
    if (!bt_is_playing() && (!strcmp(bt_state.status, "paused") || !strcmp(bt_state.status, "stopped"))) return true;
    if ((*bt_state.player || bt_state.control_connected) && panel_audio_bt_command("Pause")) {
        audio_refresh_bt();
        if (!bt_state.connected || !strcmp(bt_state.status, "paused") ||
            !strcmp(bt_state.status, "stopped")) return true;
    }
    network_error = "请先暂停手机蓝牙音乐或断开连接";
    return false;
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
            else if (!strcmp(status, "playing")) state_text = "正在播放";
            else if (!strcmp(status, "paused")) state_text = "已暂停";
            else if (!strcmp(status, "error"))
                state_text = field(playback, "message", "无法播放");
            const char *artist = field(playback, "artist", "");
            if (*artist) snprintf(online_detail, sizeof(online_detail), "%s · %s", artist, state_text);
            else snprintf(online_detail, sizeof(online_detail), "%s", state_text);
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
        info.detail = local_error() ? "无法播放此文件" : local_paused() ? "TF 卡 · 已暂停" :
            local_active() ? "TF 卡 · 正在播放" : "TF 卡 · 已停止";
        info.visible = info.controls = true;
        info.playing = local_active() && !local_paused();
    } else if (active_audio_view == BLUETOOTH) {
        info.visible = true;
        info.title = *bt_state.title ? bt_state.title : "蓝牙音乐";
        info.detail = *bt_state.artist ? bt_state.artist :
            bt_known && bt_state.connected ? (*bt_state.device ? bt_state.device : "已连接") : "未连接";
        info.controls = source_known && bt_known && bt_state.connected && bt_state.paired;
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

static void lock_volume_buttons(lv_obj_t *parent, int y)
{
    char middle[40];
    int v=audio_get_volume();
    if (panel_audio_muted()==1) snprintf(middle,sizeof(middle),"取消静音");
    else if (v>=0) snprintf(middle,sizeof(middle),"静音 · %d%%",v);
    else snprintf(middle,sizeof(middle),"静音");
    button(parent,"−",20,y,94,58,false,lock_volume,(void *)(intptr_t)-1);
    button(parent,middle,128,y,176,58,false,audio_mute_click,NULL);
    button(parent,"+",318,y,94,58,false,lock_volume,(void *)(intptr_t)1);
}

static void playback_buttons(lv_obj_t *parent, int y, const playback_view *info)
{
    if (info->controls) {
        bool pending = (active_audio_view == BLUETOOTH && bt_transport_pending()) ||
                       (active_audio_view == ONLINE && pending_event_id != 0);
        lv_obj_t *prev = button(parent, LV_SYMBOL_PREV, 20, y, 94, 64, false, audio_transport, "previous");
        lv_obj_t *toggle = button(parent, pending ? "等待确认" :
               info->playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY, 128, y, 176, 64,
               !pending, audio_transport, "toggle");
        lv_obj_t *next = button(parent, LV_SYMBOL_NEXT, 318, y, 94, 64, false, audio_transport, "next");
        if (pending) {
            lv_obj_add_state(prev, LV_STATE_DISABLED);
            lv_obj_add_state(toggle, LV_STATE_DISABLED);
            lv_obj_add_state(next, LV_STATE_DISABLED);
        }
    } else if (info->aux && source_known) {
        button(parent, "−", 20, y, 94, 64, false, lock_volume, (void *)(intptr_t)-1);
        button(parent, panel_audio_muted()==1 ? "取消静音" : "静音", 128, y, 176, 64,
               false, audio_mute_click, NULL);
        button(parent, "+", 318, y, 94, 64, false, lock_volume, (void *)(intptr_t)1);
    }
}

static void choose_playlist(lv_event_t *event)
{
    const char *identifier = lv_event_get_user_data(event);
    const cJSON *selected = cJSON_GetObjectItemCaseSensitive(network_state(), "selected_playlist");
    if (strcmp(identifier, field(selected, "id", "")) == 0) {
        page = TRACKS;
        render();
        return;
    }
    if (!emit("playlist", identifier)) { render(); return; }
    snprintf(requested_playlist, sizeof(requested_playlist), "%s", identifier);
    playlist_deadline = milliseconds() + 15000;
    if (playlist_status) lv_label_set_text(playlist_status, "正在加载曲目…");
}

static void retry_network(lv_event_t *event)
{
    (void)event;
    select_network_provider(network_provider);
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
    if (!pause_bluetooth_for_other_audio()) { render(); return; }
    local_stop();
    if (!audio_select_digital()) {
        network_error = audio_message ? audio_message : "音源切换失败";
        render();
        return;
    }
    if (!emit("play", identifier)) { render(); return; }
    active_audio_view = ONLINE;
    page = HOME;
    render();
}

static void tracks(lv_obj_t *screen)
{
    const cJSON *snapshot = network_state();
    const cJSON *selected = cJSON_GetObjectItemCaseSensitive(snapshot, "selected_playlist");
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(snapshot, "tracks");
    const cJSON *playback = cJSON_GetObjectItemCaseSensitive(snapshot, "playback");
    int count = cJSON_GetArraySize(items);
    const char *playback_status = field(playback, "status", "idle");
    heading(screen, field(selected, "name", "歌单"), PLAYLISTS);
    char summary[64];
    if (count > 0) snprintf(summary, sizeof(summary), "%d 首 · 轻触播放", count);
    else snprintf(summary, sizeof(summary), "这份歌单没有曲目");
    const char *message = network_error ? network_error : summary;
    if (!network_error && playback && !strcmp(playback_status, "error"))
        message = field(playback, "message", "无法播放");
    label(screen, message, 24, 99, 432, font_small, MUTED);
    lv_obj_t *list = list_area(screen, 140);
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
}

static void remember_playlist_scroll(void)
{
    if (playlist_list) {
        playlist_scroll_y = lv_obj_get_scroll_y(playlist_list);
        if (playlist_scroll_y < 0) playlist_scroll_y = 0;
        playlist_list = NULL;
    }
}

static void playlist_card(lv_obj_t *list, const cJSON *item, int index)
{
    const char *id = field(item, "id", "");
    bool daily = !strcmp(id, "daily-recommendation") ||
                 !strcmp(field(item, "kind", ""), "daily-recommendation");
    lv_obj_t *row = card(list, 0, index * 100, 432, 92);
    if (daily) {
        lv_obj_set_style_bg_color(row, color(SECONDARY), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, color(ACCENT), 0);
    }
    lv_obj_t *cover = card(row, 8, 8, 76, 76);
    lv_obj_set_style_radius(cover, 14, 0);
    lv_obj_set_style_bg_color(cover, color(daily ? BG : SECONDARY), 0);
    lv_obj_set_style_clip_corner(cover, true, 0);
    lv_obj_t *placeholder = label(cover, LV_SYMBOL_AUDIO, 0, 0, 76, &lv_font_montserrat_20, ACCENT);
    lv_obj_set_style_text_align(placeholder, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(placeholder);
    bool has_cover = false;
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
                int width = w >= h ? 76 : (76 * w + h / 2) / h;
                int height = h >= w ? 76 : (76 * h + w / 2) / w;
                lv_obj_set_size(image, width, height);
                lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
                lv_obj_center(image);
                lv_obj_remove_flag(image, LV_OBJ_FLAG_CLICKABLE);
                has_cover = true;
            } else lv_obj_delete(image);
        }
    }
    lv_obj_t *title = label(row, field(item, "name", "歌单"), 96, 7, 292, font_body, TEXT);
    lv_obj_set_height(title, 52); /* allow two lines; longer names get an ellipsis */
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    const cJSON *size = cJSON_GetObjectItemCaseSensitive(item, "count");
    char detail[96];
    const char *tag = daily ? "每日推荐" : "歌单";
    if (cJSON_IsNumber(size) && size->valueint > 0)
        snprintf(detail, sizeof(detail), "%s · %d 首%s", tag, size->valueint,
                 has_cover ? "" : " · 暂无封面");
    else snprintf(detail, sizeof(detail), "%s%s", tag, has_cover ? "" : " · 暂无封面");
    label(row, detail, 96, 65, 292, font_small, daily ? ACCENT : MUTED);
    if (*id) {
        label(row, LV_SYMBOL_RIGHT, 400, 36, 24, &lv_font_montserrat_20, MUTED);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_bg_color(row, color(daily ? 0x394b3e : SECONDARY), LV_STATE_PRESSED);
        lv_obj_add_event_cb(row, choose_playlist, LV_EVENT_CLICKED, (void *)id);
        /* Let the whole card be one touch target and preserve scrolling. */
        lv_obj_remove_flag(cover, LV_OBJ_FLAG_CLICKABLE);
    }
}

static void playlists(lv_obj_t *screen)
{
    heading(screen, network_title(), SOURCES);
    const cJSON *snapshot = network_state();
    const char *status = field(snapshot, "status", "");
    bool signed_in = !strcmp(status, "logged_in");
    if (!signed_in) {
        const char *message = network_error ? network_error :
            !snapshot ? (music_service_stale && !pending_event_id ? "网易云服务未连接，请重试" : "正在连接网易云服务…") :
            field(snapshot, "message", "登录后查看你的歌单");
        lv_obj_t *text = label(screen, message, 24, 128, 432, font_body, MUTED);
        lv_label_set_long_mode(text, LV_LABEL_LONG_WRAP);
        const cJSON *capabilities = cJSON_GetObjectItemCaseSensitive(snapshot, "capabilities");
        if (snapshot &&
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(capabilities, "login")) &&
            strcmp(status, "disconnected") && strcmp(status, "unauthorized"))
            button(screen, "扫码登录", 24, 224, 432, 64, true, action, "login");
        else button(screen, "重新连接", 24, 224, 432, 64, true, retry_network, NULL);
        return;
    }
    char account[256];
    snprintf(account, sizeof(account), "%s · 轻触歌单", field(snapshot, "nickname", "已登录"));
    const char *caption = network_error ? network_error : *requested_playlist ? "正在加载曲目…" : account;
    playlist_status = label(screen, caption, 24, 100, 432, font_small, MUTED);
    lv_obj_t *list = list_area(screen, 139);
    playlist_list = list;
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(snapshot, "playlists");
    int count = cJSON_GetArraySize(items);
    if (!count) label(list, field(snapshot, "message", "暂无歌单"), 0, 20, 432, font_body, MUTED);
    for (int index = 0; index < count; ++index)
        playlist_card(list, cJSON_GetArrayItem(items, index), index);
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list, playlist_scroll_y, LV_ANIM_OFF);
}

static void choose_local(lv_event_t *event)
{
    if (!pause_bluetooth_for_other_audio()) { audio_message = network_error; render(); return; }
    if (!stop_online_now(2000)) {
        audio_message = network_error ? network_error : "正在停止在线播放，请重试";
        render();
        return;
    }
    if (!audio_select_digital()) { render(); return; }
    active_audio_view = LOCAL;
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
        button(screen, "重新扫描", 24, 236, 432, 64, false, navigate, (void *)(intptr_t)LOCAL);
        return;
    }
    if (audio_message) label(screen, audio_message, 24, 102, 432, font_small, MUTED);
    lv_obj_t *list = list_area(screen, audio_message ? 138 : 110);
    for (int index = 0; index < count; ++index)
        list_row(list, local_title(index), "", index, choose_local, (void *)(intptr_t)index);
}

static void sources(lv_obj_t *screen)
{
    heading(screen, "音源", HOME);
    if (network_error) label(screen, network_error, 24, 92, 432, font_small, MUTED);
    lv_obj_t *list = list_area(screen, network_error ? 126 : 111);
    list_row(list, "网易云音乐", "扫码登录 · 在线播放", 0, choose_provider, "netease");
    list_row(list, "TF 卡", "本地音乐", 1, navigate, (void *)(intptr_t)LOCAL);
    list_row(list, "蓝牙", "手机连接播放", 2, navigate, (void *)(intptr_t)BLUETOOTH);
    list_row(list, "AUX", "外部音频输入", 3, navigate, (void *)(intptr_t)AUX);
}

static void tile(lv_obj_t *screen, const char *symbol, const char *text, int x, enum view view)
{
    lv_obj_t *object = card(screen, x, 361, 208, 86);
    lv_obj_add_flag(object, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(object, color(SECONDARY), LV_STATE_PRESSED);
    label(object, symbol, 20, 31, 24, &lv_font_montserrat_20, ACCENT);
    label(object, text, 59, 26, 134, font_body, TEXT);
    lv_obj_add_event_cb(object, navigate, LV_EVENT_CLICKED, (void *)(intptr_t)view);
}

static void home(lv_obj_t *screen)
{
    label(screen, "音乐", 26, 30, 180, font_title, TEXT);
    button(screen, "锁屏", 296, 21, 90, 58, false, lock_screen, NULL);
    button(screen, LV_SYMBOL_SETTINGS, 398, 21, 58, 58, false, navigate, (void *)(intptr_t)SETTINGS);

    playback_view info = playback_now();
    lv_obj_t *player_card = card(screen, 24, 105, 432, 232);
    if (info.controls || (info.aux && source_known)) {
        label(player_card, info.title, 24, 30, 384, font_title, TEXT);
        label(player_card, info.detail, 24, 82, 384, font_small, MUTED);
        playback_buttons(player_card, 142, &info);
    } else {
        lv_obj_t *disc = card(player_card, 182, 32, 68, 68);
        lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(disc, color(SECONDARY), 0);
        lv_obj_t *note = label(disc, LV_SYMBOL_AUDIO, 0, 0, 30, &lv_font_montserrat_20, ACCENT);
        lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(note);
        lv_obj_t *title_label = label(player_card, info.title, 24, 122, 384, font_title, TEXT);
        lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_t *subtitle = label(player_card, info.detail, 24, 177, 384, font_small, MUTED);
        lv_obj_set_style_text_align(subtitle, LV_TEXT_ALIGN_CENTER, 0);
    }
    tile(screen, LV_SYMBOL_LIST, "音源", 24, SOURCES);
    tile(screen, LV_SYMBOL_VOLUME_MID, "音量", 248, TUNING);
}

static void login(lv_obj_t *screen)
{
    heading(screen, "扫码登录", login_return);
    const cJSON *snapshot = network_state();
    const char *url = field(snapshot, "qr_url", "");
    const char *image = field(snapshot, "qr_image", "");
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
        lv_obj_t *waiting = label(placeholder, "正在获取二维码", 16, 98, 224, font_body, TEXT);
        lv_obj_set_style_text_align(waiting, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_obj_t *message = label(screen,
                             network_error ? network_error : field(snapshot, "message", music_service_stale ? "网易云服务未连接" : "网易云设备端接入尚未授权"),
                             24, 352, 432, font_small, MUTED);
    lv_obj_set_style_text_align(message, LV_TEXT_ALIGN_CENTER, 0);
    button(screen, "刷新二维码", 112, 406, 256, 54, true, action, "login");
}

static void update_tuning_labels(void)
{
    const int values[] = {volume, brightness};
    for (int index = 0; index < 2; ++index) {
        char value[24];
        if (values[index] < 0) snprintf(value, sizeof(value), "不可用");
        else snprintf(value, sizeof(value), "%d%%", values[index]);
        lv_label_set_text(tuning_values[index], value);
    }
    lv_label_set_text(tuning_message, control_error ? control_error : "");
}

static void adjust(lv_event_t *event)
{
    int which = (int)(intptr_t)lv_event_get_user_data(event);
    if (which == 1 || which == -1) {
        volume = audio_volume_step(which);
        control_error = volume < 0 ? "音量调整失败" : NULL;
    } else {
        brightness = panel_set_brightness(which > 0 ? 10 : -10, &brightness_before);
        control_error = brightness < 0 ? "亮度调整失败" : NULL;
    }
    update_tuning_labels();
}

static void equalizer_adjust(lv_event_t *event)
{
    int which = (int)(intptr_t)lv_event_get_user_data(event);
    bool treble = abs(which) == 2;
    control_error = audio_ensure_initialized() && panel_audio_set_tone(treble, which > 0 ? 1 : -1)>=0
        ? NULL : "音效调整失败";
    render();
}
static void equalizer_page(lv_obj_t *screen)
{
    heading(screen, "音效", TUNING);
    for (int i=0; i<2; ++i) {
        lv_obj_t *row = card(screen,24,105+i*148,432,132);
        label(row,i ? "高音" : "低音",20,14,220,font_body,TEXT);
        int level=panel_audio_tone(i != 0);
        char value[32];
        if(level<0) snprintf(value,sizeof(value),"未初始化");
        else if(level==8) snprintf(value,sizeof(value),"中性");
        else snprintf(value,sizeof(value),"档位 %d",level);
        lv_obj_t *text=label(row,value,110,68,212,font_body,ACCENT);
        lv_obj_set_style_text_align(text,LV_TEXT_ALIGN_CENTER,0);
        button(row,"−",20,60,80,58,false,equalizer_adjust,(void *)(intptr_t)-(i+1));
        button(row,"+",332,60,80,58,false,equalizer_adjust,(void *)(intptr_t)(i+1));
    }
    label(screen,control_error ? control_error : "",24,423,432,font_small,MUTED);
}

static void tuning(lv_obj_t *screen)
{
    heading(screen, "声音与显示", HOME);
    lv_obj_t *row=card(screen,24,102,432,126);
    label(row,active_audio_view==AUX ? "AUX 音量" : "功放音量",20,12,228,font_body,TEXT);
    tuning_values[0]=label(row,"",252,12,160,font_title,ACCENT);
    lv_obj_set_style_text_align(tuning_values[0], LV_TEXT_ALIGN_RIGHT, 0);
    button(row,"−",20,54,94,58,false,adjust,(void *)(intptr_t)-1);
    button(row,panel_audio_muted()==1 ? "取消静音" : "静音",128,54,176,58,false,audio_mute_click,NULL);
    button(row,"+",318,54,94,58,false,adjust,(void *)(intptr_t)1);
    row=card(screen,24,242,432,126);
    label(row,"亮度",20,12,220,font_body,TEXT);
    tuning_values[1]=label(row,"",252,12,160,font_title,ACCENT);
    lv_obj_set_style_text_align(tuning_values[1], LV_TEXT_ALIGN_RIGHT, 0);
    button(row,"−",20,54,94,58,false,adjust,(void *)(intptr_t)-2);
    button(row,"+",318,54,94,58,false,adjust,(void *)(intptr_t)2);
    button(screen,"音效",24,386,432,58,false,navigate,(void *)(intptr_t)EQUALIZER);
    tuning_message=label(screen,"",24,451,432,font_small,MUTED);
    update_tuning_labels();
}

static void settings(lv_obj_t *screen)
{
    heading(screen, "设置", HOME);
    lv_obj_t *list = list_area(screen, 111);
    char caption[48];
    if (idle_save_failed) snprintf(caption, sizeof(caption), "保存失败，轻触重试");
    else if (idle_seconds) snprintf(caption, sizeof(caption), "空闲 %u 秒", idle_seconds);
    else snprintf(caption, sizeof(caption), "已关闭");
    list_row(list, "自动锁屏", caption, 0, change_idle, NULL);
    list_row(list, "声音与显示", "", 1, navigate, (void *)(intptr_t)TUNING);
    list_row(list, "Wi-Fi", "连接无线网络", 2, navigate, (void *)(intptr_t)WIFI);
    bool signed_in = !strcmp(field(network_state(), "status", ""), "logged_in");
    if (signed_in)
        list_row(list, "退出网易云账户", field(network_state(), "nickname", ""), 3, navigate, (void *)(intptr_t)LOGOUT);
    int next = signed_in ? 4 : 3;
    if (!managed) {
        list_row(list, "结束预览", "返回原机界面", next, action, "exit");
    }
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
    reconcile_online_playback();
    if (pending_event_id && milliseconds() >= pending_event_deadline) {
        pending_event_id = 0;
        requested_playlist[0] = 0;
        network_error = "网易云服务响应超时，请重试";
        if (page == HOME || page == LOCKED || page == SOURCES || page == LOGIN ||
            page == TRACKS || page == PLAYLISTS) { render(); return; }
    }
    if (*requested_playlist && milliseconds() >= playlist_deadline) {
        requested_playlist[0] = 0;
        if (playlist_status) lv_label_set_text(playlist_status, "加载超时，轻触歌单重试");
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
    int clock_top = info.visible ? 12 : 132;
    clock_time = label(screen, "--:--", 24, clock_top, 432, font_clock, TEXT);
    lv_obj_set_style_text_align(clock_time, LV_TEXT_ALIGN_CENTER, 0);
    clock_date = label(screen, "", 24, clock_top + 120, 432, font_small, MUTED);
    lv_obj_set_style_text_align(clock_date, LV_TEXT_ALIGN_CENTER, 0);
    if (info.visible) {
        lv_obj_t *playing=card(screen,24,169,432,226);
        label(playing,info.title,20,10,392,font_body,TEXT);
        const char *detail = control_error ? control_error : info.detail;
        label(playing,detail,20,43,392,font_small,MUTED);
        if (info.controls) {
            playback_buttons(playing,74,&info);
            if (source_known) lock_volume_buttons(playing,150);
        } else if (info.aux && source_known) {
            label(playing,"音量与静音",20,94,392,font_small,MUTED);
            lock_volume_buttons(playing,145);
        } else if (active_audio_view==BLUETOOTH && source_known) {
            label(playing,"请在连接设备上控制播放",20,94,392,font_small,MUTED);
            lock_volume_buttons(playing,145);
        } else {
            label(playing,"在连接设备上控制播放",20,123,392,font_small,MUTED);
        }
    }
    button(screen,"解锁",24,405,432,58,false,unlock,NULL);
    /* Touching the clock can unlock; the music card itself stays interactive. */
    lv_obj_t *wake=lv_obj_create(screen);
    lv_obj_remove_style_all(wake);
    lv_obj_set_pos(wake,0,0);
    lv_obj_set_size(wake,480,info.visible ? 165 : 397);
    lv_obj_add_flag(wake,LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(wake,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(wake,unlock,LV_EVENT_CLICKED,NULL);
    update_clock(NULL);
}

static void render(void)
{
    lv_obj_t *screen = lv_screen_active();
    remember_playlist_scroll();
    clock_time = NULL;
    clock_date = NULL;
    playlist_status = NULL;
    boot_countdown = NULL;
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, color(BG), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    switch (page) {
        case LOCKED: screensaver(screen); break;
        case LOGIN: login(screen); break;
        case SETTINGS: settings(screen); break;
        case TRACKS: tracks(screen); break;
        case SOURCES: sources(screen); break;
        case PLAYLISTS: playlists(screen); break;
        case TUNING: tuning(screen); break;
        case LOCAL: local_library(screen); break;
        case LOGOUT: confirm_logout(screen); break;
        case BLUETOOTH: bluetooth_page(screen); break;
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
    if (choose_only || page == BOOT_CHOICE || page == WIFI_PASSWORD || page == WIFI || page == BLUETOOTH_NAME) return;
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) return;
    if (playlist_list && lv_obj_is_scrolling(playlist_list)) return;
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
    bool matches = network_matches(next);
    const cJSON *selection = cJSON_GetObjectItemCaseSensitive(next, "selected_playlist");
    bool requested = matches && *requested_playlist &&
                     !strcmp(requested_playlist, field(selection, "id", ""));
    bool waiting = page == LOCKED && unlocked_page == PLAYLISTS;
    /* Destroy widgets before freeing the state strings referenced by their rows. */
    remember_playlist_scroll();
    lv_obj_clean(lv_screen_active());
    cJSON_Delete(state);
    state = next;
    memcpy(state_contents, contents, count + 1);
    const cJSON *ack = cJSON_GetObjectItemCaseSensitive(next, "event_ack");
    bool acknowledged = pending_event_id && cJSON_IsNumber(ack) &&
        ack->valuedouble == (double)pending_event_id;
    if (acknowledged) {
        pending_event_id = 0;
        network_error = NULL;
    }
    const char *status = matches ? field(next, "status", "unconfigured") : "";
    if (!strcmp(status, "logged_in") && page == LOGIN) page = PLAYLISTS;
    if (requested) {
        if (page == PLAYLISTS) page = TRACKS;
        if (waiting) unlocked_page = TRACKS;
        requested_playlist[0] = 0;
    }
    if (matches && strcmp(status, "logged_in") && page == TRACKS) page = PLAYLISTS;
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
        if (local_poll() && (page == HOME || page == LOCKED)) render();
        wifi_poll_ui();
        audio_poll_ui();
        lv_timer_handler();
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
