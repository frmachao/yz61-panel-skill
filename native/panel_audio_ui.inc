/* Included after the shared LVGL helpers in panel_client.c. */
#include "panel_audio.h"

static panel_audio_state_t bt_state;
static bool bt_known;
static bool source_known;
static panel_audio_source_t selected_source;
static const char *audio_message;
static uint64_t bt_next_poll;
enum bt_job_kind { BT_JOB_NONE, BT_JOB_STATUS, BT_JOB_COMMAND };
static enum bt_job_kind bt_job;
static uint64_t bt_job_deadline, bt_pending_deadline, bt_track_follow_until;
static const char *bt_pending_command;
static char bt_pending_device[128];
static char bt_last_target[128];
static uint64_t bt_play_retry_at;
static unsigned bt_attempts;
static bool bt_feedback_dirty;

static bool bt_transport_pending(void) { return bt_pending_command != NULL; }
static bool bt_is_playing(void)
{
    return !strcmp(bt_state.status, "playing") || (!*bt_state.status && bt_state.streaming);
}

static bool bt_status_confirms_command(void)
{
    if (!bt_known || !bt_state.connected || !bt_pending_command ||
        strcmp(bt_state.device_path, bt_pending_device)) return false;
    if (!strcmp(bt_pending_command, "Play")) return bt_is_playing();
    if (!strcmp(bt_pending_command, "Pause"))
        return !strcmp(bt_state.status, "paused") || !strcmp(bt_state.status, "stopped") ||
               (!*bt_state.status && !bt_state.streaming);
    return false; /* Next/Previous are confirmed by the method reply. */
}

static void bt_complete(const char *error)
{
    /* AVRCP Next/Previous reply often arrives before Track changes. Keep
     * fetching metadata quickly even after enabling the transport again. */
    if (bt_pending_command && (!strcmp(bt_pending_command, "Next") ||
                               !strcmp(bt_pending_command, "Previous")))
        bt_track_follow_until = milliseconds() + 3000;
    bt_pending_command = NULL;
    bt_pending_device[0] = 0;
    audio_message = error;
    bt_feedback_dirty = true;
}

static unsigned bt_poll_delay(uint64_t now)
{
    if (bt_transport_pending() || now < bt_track_follow_until) return 200;
    /* While a phone player is attached, track changes initiated on the
     * phone should also reach the visible panel promptly. */
    return bt_known && bt_state.connected && *bt_state.player ? 500 : 3000;
}

static bool bt_start_job(enum bt_job_kind kind, const char *target, const char *command)
{
    if (!panel_audio_bt_async_start(target, command)) return false;
    bt_job = kind;
    bt_job_deadline = milliseconds() + (kind == BT_JOB_COMMAND ? 4500 : 2500);
    return true;
}

static bool audio_ensure_initialized(void)
{
    if (!cold_audio_pending) return true;
    if (!panel_audio_initialize()) return false;
    cold_audio_pending = false;
    return true;
}

static bool audio_select_digital(void)
{
    /* Cold initialization already sets the digital source before unmuting. */
    bool initializing = cold_audio_pending;
    source_known = audio_ensure_initialized() &&
        (initializing || panel_audio_select(PANEL_AUDIO_DIGITAL));
    if (source_known) selected_source = PANEL_AUDIO_DIGITAL;
    audio_message = source_known ? NULL : "音源切换失败";
    return source_known;
}

static void audio_refresh_bt(void)
{
    if (bt_job == BT_JOB_STATUS) { panel_audio_bt_async_cancel(); bt_job = BT_JOB_NONE; }
    bt_known = panel_audio_status(&bt_state);
    bt_next_poll = milliseconds() + bt_poll_delay(milliseconds());
}

static void audio_enter(enum view target)
{
    if (target != BLUETOOTH && target != AUX) return;
    local_stop();
    (void)stop_online_now(1500);
    audio_message = NULL;
    if (target == BLUETOOTH) {
        if (!source_known || selected_source != PANEL_AUDIO_DIGITAL) audio_select_digital();
        /* A delayed BlueZ response must not stall touch or power-key polling. */
        bt_next_poll = 0;
    } else {
        source_known = audio_ensure_initialized() && panel_audio_select(PANEL_AUDIO_AUX);
        if (source_known) selected_source = PANEL_AUDIO_AUX;
        else audio_message = "AUX 音源切换失败";
    }
}

static void bluetooth_pair(lv_event_t *event)
{
    (void)event;
    bool enable = !bt_known || !panel_audio_pairing_open(&bt_state);
    if (enable && !panel_audio_agent_ready()) audio_message = "配对服务未就绪，请稍后重试";
    else audio_message = panel_audio_pairing(enable) ? NULL : "配对设置失败";
    audio_refresh_bt();
    render();
}

static void bluetooth_disconnect(lv_event_t *event)
{
    (void)event;
    audio_message = panel_audio_disconnect() ? NULL : "断开失败";
    audio_refresh_bt();
    render();
}

static void bt_send_pending(void)
{
    if (!bt_transport_pending() || !bt_known || !bt_state.paired ||
        strcmp(bt_state.device_path, bt_pending_device) || bt_job != BT_JOB_NONE) return;
    bool play = !strcmp(bt_pending_command, "Play");
    if (bt_attempts && (!play || bt_attempts >= 2 || milliseconds() < bt_play_retry_at)) return;
    const char *control = bt_state.control_connected ? bt_state.device_path : NULL;
    const char *target = *bt_state.player ? bt_state.player : control;
    if (bt_attempts && control && strcmp(bt_last_target, control)) target = control;
    if (!target) return;
    if (!bt_start_job(BT_JOB_COMMAND, target, bt_pending_command)) {
        bt_complete("蓝牙控制启动失败");
        return;
    }
    snprintf(bt_last_target, sizeof(bt_last_target), "%s", target);
    ++bt_attempts;
}

static void bluetooth_send_transport(const char *action)
{
    if (bt_transport_pending() || !bt_known || !bt_state.paired || !bt_state.connected ||
        !source_known || selected_source != PANEL_AUDIO_DIGITAL) return;
    const char *command = NULL;
    if (!strcmp(action, "toggle"))
        command = bt_is_playing() ? "Pause" : "Play";
    else if (!strcmp(action, "previous")) command = "Previous";
    else if (!strcmp(action, "next")) command = "Next";
    if (!command) return;
    /* A status-only query is expendable. Never queue another transport
     * request while one is awaiting acknowledgement. */
    if (bt_job == BT_JOB_STATUS) { panel_audio_bt_async_cancel(); bt_job = BT_JOB_NONE; }
    bt_pending_command = command;
    snprintf(bt_pending_device, sizeof(bt_pending_device), "%s", bt_state.device_path);
    bt_attempts = 0;
    bt_last_target[0] = 0;
    bt_play_retry_at = 0;
    bt_pending_deadline = milliseconds() + 10000;
    audio_message = "正在等待手机确认";
    bt_send_pending();
    render(); /* Real status stays unchanged, pending button is visible now. */
}

static void bluetooth_transport(lv_event_t *event)
{
    bluetooth_send_transport(lv_event_get_user_data(event));
}

static void retry_source(lv_event_t *event)
{
    (void)event;
    audio_enter(page);
    render();
}

static void audio_volume_button(lv_event_t *event)
{
    intptr_t delta = (intptr_t)lv_event_get_user_data(event);
    if (!delta) {
        int muted = panel_audio_muted();
        audio_message = muted >= 0 && panel_audio_set_mute(!muted) ? NULL : "静音设置失败";
    } else {
        audio_message = panel_audio_adjust_volume((int)delta) >= 0 ? NULL : "音量设置失败";
    }
    render();
}

static void audio_volume_row(lv_obj_t *screen, int y)
{
    int volume = panel_audio_get_volume();
    int muted = panel_audio_muted();
    char value[24];
    if (volume < 0) snprintf(value, sizeof(value), "未知");
    else snprintf(value, sizeof(value), "%d%%", volume);
    button(screen, "−", 24, y, 80, 58, false, audio_volume_button, (void *)(intptr_t)-1);
    lv_obj_t *v = label(screen, value, 114, y+15, 103, font_body, TEXT);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
    button(screen, muted == 1 ? "解除静音" : "静音", 226, y, 140, 58, false, audio_volume_button, NULL);
    button(screen, "+", 376, y, 80, 58, false, audio_volume_button, (void *)(intptr_t)1);
}

static char bluetooth_name_draft[PANEL_AUDIO_ALIAS_MAX + 1];
static lv_obj_t *bluetooth_name_input;
static lv_obj_t *bluetooth_name_hint;

static const char *bluetooth_adapter_name(void)
{
    if (*bt_state.adapter_alias) return bt_state.adapter_alias;
    if (*bt_state.adapter_name) return bt_state.adapter_name;
    return "名称未知";
}

static void bluetooth_name_open(lv_event_t *event)
{
    (void)event;
    audio_refresh_bt();
    snprintf(bluetooth_name_draft, sizeof(bluetooth_name_draft), "%s",
        *bt_state.adapter_alias ? bt_state.adapter_alias : bt_state.adapter_name);
    page = BLUETOOTH_NAME;
    render();
}

static void bluetooth_name_changed(lv_event_t *event)
{
    const char *text = lv_textarea_get_text(lv_event_get_target(event));
    if (strlen(text) <= PANEL_AUDIO_ALIAS_MAX)
        snprintf(bluetooth_name_draft, sizeof(bluetooth_name_draft), "%s", text);
}

static void bluetooth_name_cancel(lv_event_t *event)
{
    (void)event;
    bluetooth_name_input = NULL;
    bluetooth_name_hint = NULL;
    bluetooth_name_draft[0] = 0;
    audio_refresh_bt();
    page = BLUETOOTH;
    render();
}

static void bluetooth_name_save(lv_event_t *event)
{
    (void)event;
    if (!bluetooth_name_input) return;
    const char *text = lv_textarea_get_text(bluetooth_name_input);
    if (!panel_audio_alias_valid(text)) {
        lv_label_set_text(bluetooth_name_hint, "名称不能为空，且最多 248 字节");
        return;
    }
    snprintf(bluetooth_name_draft, sizeof(bluetooth_name_draft), "%s", text);
    if (!panel_audio_set_alias(bluetooth_name_draft)) {
        lv_label_set_text(bluetooth_name_hint, "保存或回读失败，请重试");
        return;
    }
    audio_message = "蓝牙名称已保存";
    bluetooth_name_cancel(NULL);
}

static void bluetooth_name_keyboard(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_READY) bluetooth_name_save(event);
    else if (code == LV_EVENT_CANCEL) bluetooth_name_cancel(event);
}

static void bluetooth_name_page(lv_obj_t *screen)
{
    button(screen, LV_SYMBOL_LEFT, 24, 21, 60, 58, false, bluetooth_name_cancel, NULL);
    label(screen, "蓝牙名称", 104, 29, 352, font_title, TEXT);
    bluetooth_name_hint = label(screen, "手机搜索时显示的名称", 24, 87, 432, font_small, MUTED);
    bluetooth_name_input = lv_textarea_create(screen);
    lv_obj_set_pos(bluetooth_name_input, 24, 113);
    lv_obj_set_size(bluetooth_name_input, 432, 58);
    lv_obj_set_style_radius(bluetooth_name_input, 16, 0);
    lv_obj_set_style_bg_color(bluetooth_name_input, color(SURFACE), 0);
    lv_obj_set_style_border_width(bluetooth_name_input, 0, 0);
    lv_obj_set_style_text_font(bluetooth_name_input, font_body, 0);
    lv_obj_set_style_text_color(bluetooth_name_input, color(TEXT), 0);
    lv_textarea_set_one_line(bluetooth_name_input, true);
    lv_textarea_set_max_length(bluetooth_name_input, PANEL_AUDIO_ALIAS_MAX);
    lv_textarea_set_placeholder_text(bluetooth_name_input, "输入本机名称");
    lv_textarea_set_text(bluetooth_name_input, bluetooth_name_draft);
    lv_obj_add_event_cb(bluetooth_name_input, bluetooth_name_changed, LV_EVENT_VALUE_CHANGED, NULL);
    button(screen, "取消", 24, 179, 208, 58, false, bluetooth_name_cancel, NULL);
    button(screen, "保存", 248, 179, 208, 58, true, bluetooth_name_save, NULL);

    lv_obj_t *kb = lv_keyboard_create(screen);
    lv_obj_set_size(kb, 456, 228);
    lv_obj_set_pos(kb, 12, 244);
    lv_obj_set_style_pad_all(kb, 3, 0);
    lv_obj_set_style_pad_row(kb, 3, 0);
    lv_obj_set_style_pad_column(kb, 3, 0);
    lv_obj_set_style_bg_color(kb, color(BG), 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_radius(kb, 0, 0);
    lv_obj_set_style_bg_color(kb, color(SECONDARY), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(kb, color(ACCENT), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, color(TEXT), LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, color(ON_ACCENT), LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_font(kb, &lv_font_montserrat_20, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 7, LV_PART_ITEMS);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_popovers(kb, false);
    lv_keyboard_set_textarea(kb, bluetooth_name_input);
    lv_obj_add_event_cb(kb, bluetooth_name_keyboard, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, bluetooth_name_keyboard, LV_EVENT_CANCEL, NULL);
}

static void bluetooth_page(lv_obj_t *screen)
{
    heading(screen, "蓝牙音乐", SOURCES);

    lv_obj_t *name = card(screen, 24, 90, 432, 72);
    label(name, "本机蓝牙名称", 16, 7, 284, font_small, MUTED);
    label(name, bluetooth_adapter_name(), 16, 35, 275, font_body, TEXT);
    lv_obj_t *edit = button(name, "修改", 310, 7, 106, 58, false, bluetooth_name_open, NULL);
    if (!bt_known) lv_obj_add_state(edit, LV_STATE_DISABLED);

    lv_obj_t *status = card(screen, 24, 168, 432, 80);
    bool pairing = bt_known && panel_audio_pairing_open(&bt_state);
    const char *title = !bt_known ? "蓝牙服务不可用" :
        !bt_state.powered ? "蓝牙已关闭" :
        bt_state.connected && !bt_state.paired ? "正在配对" :
        bt_state.connected && !bt_state.services_resolved && !bt_state.control_connected && !*bt_state.player ?
            "正在连接音频服务" :
        bt_state.connected ? (*bt_state.title ? bt_state.title : "已配对 · 已连接") :
        pairing ? "等待配对" : "未连接";
    label(status, title, 20, 10, 392, font_body, bt_known && bt_state.connected ? ACCENT : TEXT);
    char detail[256];
    if (!bt_known) snprintf(detail, sizeof(detail), "请稍后重试");
    else if (bt_state.connected) {
        const char *playback = bt_is_playing() ? "正在播放" :
          !strcmp(bt_state.status, "paused") ? "已暂停" :
          !strcmp(bt_state.status, "stopped") ? "已停止" : "已连接";
        snprintf(detail, sizeof(detail), "%s · %s", playback,
                 *bt_state.artist ? bt_state.artist :
                 *bt_state.device ? bt_state.device : "蓝牙设备");
    } else if (pairing)
        snprintf(detail, sizeof(detail), "请在手机设置中连接本机");
    else snprintf(detail, sizeof(detail), "开启配对后，在手机中搜索本机");
    label(status, !source_known || selected_source != PANEL_AUDIO_DIGITAL ?
          "数字音源未启用，请重试" : detail, 20, 45, 392, font_small, MUTED);

    button(screen, pairing ? "关闭配对" : "开启配对",
           24, 254, 208, 58, true, bluetooth_pair, NULL);
    if (!source_known || selected_source != PANEL_AUDIO_DIGITAL)
        button(screen, "重试音源", 248, 254, 208, 58, false, retry_source, NULL);
    else if (bt_known && bt_state.connected)
        button(screen, "断开连接", 248, 254, 208, 58, false, bluetooth_disconnect, NULL);
    else
        button(screen, "刷新状态", 248, 254, 208, 58, false, retry_source, NULL);

    if (bt_known && bt_state.connected && bt_state.paired && source_known && selected_source == PANEL_AUDIO_DIGITAL) {
        bool pending = bt_transport_pending();
        lv_obj_t *prev = button(screen, LV_SYMBOL_PREV, 24, 319, 100, 58, false, bluetooth_transport, "previous");
        lv_obj_t *toggle = button(screen, pending ? "等待确认" :
             bt_is_playing() ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY,
             136, 319, 208, 58, !pending, bluetooth_transport, "toggle");
        lv_obj_t *next = button(screen, LV_SYMBOL_NEXT, 356, 319, 100, 58, false, bluetooth_transport, "next");
        if (pending) {
            lv_obj_add_state(prev, LV_STATE_DISABLED);
            lv_obj_add_state(toggle, LV_STATE_DISABLED);
            lv_obj_add_state(next, LV_STATE_DISABLED);
        }
    } else {
        lv_obj_t *hint = label(screen, bt_known && bt_state.connected ?
            "正在等待蓝牙音频服务" : "连接后即可控制播放",
            24, 335, 432, font_small, MUTED);
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    }
    if (source_known && selected_source == PANEL_AUDIO_DIGITAL) audio_volume_row(screen, 383);
    if (audio_message) label(screen, audio_message, 24, 447, 432, font_small, MUTED);
}

static void aux_page(lv_obj_t *screen)
{
    heading(screen, "AUX 音频输入", SOURCES);
    bool active = source_known && selected_source == PANEL_AUDIO_AUX;
    lv_obj_t *status = card(screen, 24, 105, 432, 208);
    lv_obj_t *symbol = label(status, LV_SYMBOL_AUDIO, 0, 27, 432,
                             &lv_font_montserrat_20, ACCENT);
    lv_obj_set_style_text_align(symbol, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *title = label(status, active ? "AUX 已启用" : "AUX 未启用",
                            20, 75, 392, font_title, active ? ACCENT : TEXT);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *hint = label(status, "连接音频线后，在外部设备播放",
                          20, 128, 392, font_small, MUTED);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    hint = label(status, "本机无法检测线缆或播放状态", 20, 161, 392, font_small, MUTED);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);

    if (active) {
        label(screen, "AUX 模拟音量", 24, 329, 432, font_small, MUTED);
        audio_volume_row(screen, 365);
    } else {
        button(screen, "重试启用 AUX", 24, 349, 432, 68, true, retry_source, NULL);
    }
    if (audio_message) label(screen, audio_message, 24, 447, 432, font_small, MUTED);
}

/* Query regularly while visible; pending AVRCP state is reconciled at a
 * shorter cadence. All D-Bus work during playback runs off the UI loop. */
static void audio_poll_ui(void)
{
    uint64_t now = milliseconds();
    bool visible = page == BLUETOOTH ||
        (active_audio_view == BLUETOOTH && (page == HOME || page == LOCKED));
    if (bt_job != BT_JOB_NONE) {
        panel_audio_bt_result_t result;
        int done = panel_audio_bt_async_poll(&result);
        if (!done && now >= bt_job_deadline) {
            panel_audio_bt_async_cancel();
            done = -1;
        }
        if (done) {
            enum bt_job_kind kind = bt_job;
            bt_job = BT_JOB_NONE;
            if (done > 0) {
                if (bt_known != result.status_ok ||
                    (result.status_ok && memcmp(&bt_state, &result.state, sizeof(bt_state))))
                    bt_feedback_dirty = true;
                bt_known = result.status_ok;
                if (bt_known) bt_state = result.state;
                if (bt_transport_pending() && bt_known &&
                    (!bt_state.connected || strcmp(bt_state.device_path, bt_pending_device)))
                    bt_complete("蓝牙连接已变化，请重试");
                else if (bt_transport_pending() && bt_status_confirms_command())
                    bt_complete(NULL);
                else if (kind == BT_JOB_COMMAND && bt_transport_pending()) {
                    if (!strcmp(bt_pending_command, "Play") && bt_attempts == 1)
                        bt_play_retry_at = now + (result.command_ok ? 1800 : 0);
                    else if (!result.command_ok)
                        bt_complete("手机未接受播放控制");
                    else if (!strcmp(bt_pending_command, "Next") || !strcmp(bt_pending_command, "Previous"))
                        bt_complete(bt_known ? NULL : "已发送，播放状态未确认");
                }
            } else if (kind == BT_JOB_COMMAND) {
                bt_known = false;
                if (bt_transport_pending() && !strcmp(bt_pending_command, "Play") && bt_attempts == 1)
                    bt_play_retry_at = now;
                else bt_complete("蓝牙控制超时，正在刷新状态");
            } else {
                if (bt_known) bt_feedback_dirty = true;
                bt_known = false;
            }
            bt_next_poll = now + bt_poll_delay(now);
            if (done < 0 && kind == BT_JOB_COMMAND) bt_next_poll = now + 100;
        }
    }
    if (bt_transport_pending() && now >= bt_pending_deadline) {
        if (bt_job != BT_JOB_NONE) { panel_audio_bt_async_cancel(); bt_job = BT_JOB_NONE; }
        bt_complete(bt_attempts ? "未确认手机播放状态，请重试" : "蓝牙音频服务未就绪，请重试");
        bt_next_poll = now + 100;
    }
    bt_send_pending();
    if (bt_job == BT_JOB_NONE && (visible || bt_transport_pending()) && now >= bt_next_poll) {
        if (!bt_start_job(BT_JOB_STATUS, NULL, NULL))
            bt_next_poll = now + 500;
    }
    if (!bt_feedback_dirty || !visible) return;
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) return;
    bt_feedback_dirty = false;
    render();
}
