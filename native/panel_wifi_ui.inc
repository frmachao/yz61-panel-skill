/* Native Wi-Fi settings. Included after panel_client's common view helpers. */
#include "panel_wifi.h"
#include <ctype.h>

static bool wifi_show_saved;
static bool wifi_visited;
static const char *wifi_ui_error;
enum wifi_input_view { WIFI_INPUT_PASSWORD, WIFI_INPUT_HIDDEN_NAME, WIFI_INPUT_HIDDEN_PASSWORD, WIFI_INPUT_SAVED, WIFI_INPUT_FORGET };
static enum wifi_input_view wifi_input_view;
static int wifi_selected = -1;
static int wifi_saved_selected = -1;
static char wifi_hidden_ssid[33];
static lv_obj_t *wifi_password_input;
static lv_obj_t *wifi_password_hint;

static void wifi_enter(void)
{
    wifi_ui_error = NULL;
    if (panel_wifi_busy()) return;
    bool started = wifi_visited ? panel_wifi_refresh() : panel_wifi_scan();
    if (started) wifi_visited = true;
    else wifi_ui_error = "无法启动 Wi-Fi 操作，请重试";
}

static void wifi_poll_ui(void)
{
    if (panel_wifi_poll() && page == WIFI) render();
}

static void wifi_scan_clicked(lv_event_t *event)
{
    (void)event;
    wifi_show_saved = false;
    wifi_ui_error = NULL;
    if (!panel_wifi_busy() && !panel_wifi_scan()) wifi_ui_error = "扫描未启动，请重试";
    render();
}

static void wifi_toggle_saved(lv_event_t *event)
{
    (void)event;
    wifi_show_saved = !wifi_show_saved;
    render();
}

static void wifi_choose_saved(lv_event_t *event)
{
    if (panel_wifi_busy()) return;
    wifi_saved_selected = (int)(intptr_t)lv_event_get_user_data(event);
    wifi_input_view = WIFI_INPUT_SAVED;
    page = WIFI_PASSWORD;
    render();
}

static void wifi_choose_hidden(lv_event_t *event)
{
    (void)event;
    if (panel_wifi_busy()) return;
    wifi_hidden_ssid[0] = 0;
    wifi_input_view = WIFI_INPUT_HIDDEN_NAME;
    page = WIFI_PASSWORD;
    render();
}

static void wifi_reconnect_clicked(lv_event_t *event)
{
    (void)event;
    if (panel_wifi_busy()) return;
    wifi_ui_error = panel_wifi_reconnect() ? NULL : "重连未启动，请重试";
    render();
}

static void wifi_choose_network(lv_event_t *event)
{
    if (panel_wifi_busy()) return;
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    const panel_wifi_network *network = panel_wifi_get_network(index);
    if (!network) return;
    wifi_ui_error = NULL;
    if (network->security == PANEL_WIFI_PSK) {
        wifi_selected = index;
        wifi_input_view = WIFI_INPUT_PASSWORD;
        page = WIFI_PASSWORD;
        render();
    } else if (network->security == PANEL_WIFI_OPEN || network->saved_id >= 0) {
        if (!panel_wifi_connect(index, NULL)) wifi_ui_error = "连接未启动，请重试";
        render();
    }
}

static void wifi_page(lv_obj_t *screen)
{
    const panel_wifi_status *status = panel_wifi_get_status();
    bool busy = panel_wifi_busy();
    heading(screen, "Wi-Fi", SETTINGS);
    lv_obj_t *reconnect = button(screen, "重新连接", 306, 21, 150, 58, false, wifi_reconnect_clicked, NULL);
    if (busy || !status->available) lv_obj_add_state(reconnect, LV_STATE_DISABLED);
    lv_obj_t *summary = card(screen, 24, 90, 432, 80);
    char text[96];
    snprintf(text, sizeof(text), "%s", status->connected ? status->ssid :
             status->available ? "未连接 Wi-Fi" : busy ? "正在检查 Wi-Fi…" : "Wi-Fi 服务暂不可用");
    label(summary, text, 19, 9, 394, font_body, TEXT);
    if (status->connected && *status->ip) snprintf(text, sizeof(text), "已连接 · %s", status->ip);
    else if (status->connected) snprintf(text, sizeof(text), "已关联 · 等待分配 IP");
    else snprintf(text, sizeof(text), "%s", status->available ? "选择网络连接" : "请尝试重新扫描");
    label(summary, text, 19, 43, 394, font_small, status->connected ? ACCENT : MUTED);

    lv_obj_t *scan = button(screen, "扫描附近网络", 24, 182, 210, 58, !wifi_show_saved,
                           wifi_scan_clicked, NULL);
    if (busy) lv_obj_add_state(scan, LV_STATE_DISABLED);
    button(screen, wifi_show_saved ? "返回附近网络" : "已保存网络", 246, 182, 210, 58,
           wifi_show_saved, wifi_toggle_saved, NULL);
    const char *message = wifi_ui_error ? wifi_ui_error : panel_wifi_message();
    lv_obj_t *note = label(screen, *message ? message : "请选择一个网络", 24, 248, 432, font_small, MUTED);
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_height(note, 44);
    lv_obj_t *list = list_area(screen, 297);
    int row = 0;
    if (wifi_show_saved) {
        for (int i = 0; i < panel_wifi_saved_count(); ++i) {
            const panel_wifi_saved *saved = panel_wifi_get_saved(i);
            list_row(list, saved->ssid, saved->connected ? "已连接" : "已保存", row++,
                     busy ? NULL : wifi_choose_saved, (void *)(intptr_t)saved->id);
        }
        if (!row) label(list, "暂无已保存网络", 0, 20, 432, font_body, MUTED);
    } else {
        list_row(list, "添加隐藏网络", "手动输入网络名称", row++, busy ? NULL : wifi_choose_hidden, NULL);
        for (int i = 0; i < panel_wifi_count(); ++i) {
            const panel_wifi_network *network = panel_wifi_get_network(i);
            bool connected = status->connected && !strcmp(network->ssid_hex, status->ssid_hex);
            bool supported = network->security != PANEL_WIFI_UNSUPPORTED || network->saved_id >= 0;
            const char *security = network->security == PANEL_WIFI_OPEN ? "开放网络" :
                network->security == PANEL_WIFI_PSK ? "需密码" : supported ? "已保存认证" : "认证方式不支持";
            snprintf(text, sizeof(text), "%s · %d dBm%s", connected ? "已连接" : security,
                     network->signal_dbm, !connected && network->saved_id >= 0 ? " · 已保存" : "");
            list_row(list, network->ssid, text, row++, busy || !supported || connected ? NULL : wifi_choose_network,
                     (void *)(intptr_t)i);
        }
        if (row == 1) label(list, busy ? "正在获取网络列表…" : "未找到网络，请重新扫描", 0, 104, 432, font_body, MUTED);
    }
}

/* Compact touch keyboard: case, digits and all printable ASCII punctuation.
 * The connect button is deliberately separate from character keys. */
static const char *const wifi_kb_lower[] = {
    "q","w","e","r","t","y","u","i","o","p","\n",
    "a","s","d","f","g","h","j","k","l","\n",
    "z","x","c","v","b","n","m","\n",
    "ABC","1#",LV_SYMBOL_LEFT," ",LV_SYMBOL_RIGHT,LV_SYMBOL_BACKSPACE,""
};
static const char *const wifi_kb_upper[] = {
    "Q","W","E","R","T","Y","U","I","O","P","\n",
    "A","S","D","F","G","H","J","K","L","\n",
    "Z","X","C","V","B","N","M","\n",
    "abc","1#",LV_SYMBOL_LEFT," ",LV_SYMBOL_RIGHT,LV_SYMBOL_BACKSPACE,""
};
static const char *const wifi_kb_symbols[] = {
    "1","2","3","4","5","6","7","8","9","0","\n",
    "!","@","#","$","%","^","&","*","(",")","\n",
    "_","-","+","=","[","]","{","}","\\","|","\n",
    ";",":","'","\"",",",".","<",">","/","?","\n",
    "abc","ABC","~","`"," ",LV_SYMBOL_LEFT,LV_SYMBOL_RIGHT,LV_SYMBOL_BACKSPACE,""
};
#define WIFI_KEY_N(n) ((n) | LV_BUTTONMATRIX_CTRL_CLICK_TRIG)
#define WIFI_KEY WIFI_KEY_N(1)
static const lv_buttonmatrix_ctrl_t wifi_kb_letters_ctrl[] = {
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY_N(2),WIFI_KEY_N(2),WIFI_KEY_N(2),WIFI_KEY_N(4),WIFI_KEY_N(2),WIFI_KEY_N(2)
};
static const lv_buttonmatrix_ctrl_t wifi_kb_symbols_ctrl[] = {
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,WIFI_KEY,
    WIFI_KEY_N(2),WIFI_KEY_N(2),WIFI_KEY,WIFI_KEY,WIFI_KEY_N(4),WIFI_KEY,WIFI_KEY,WIFI_KEY_N(2)
};
#undef WIFI_KEY
#undef WIFI_KEY_N

static void wifi_clear_input(void)
{
    /* Clear the widget before destroying it. Credentials never become globals. */
    if (wifi_password_input) lv_textarea_set_text(wifi_password_input, "");
    wifi_password_input = NULL;
    wifi_password_hint = NULL;
}

static void wifi_password_leave(void)
{
    wifi_clear_input();
    wifi_selected = -1;
    wifi_saved_selected = -1;
    wifi_hidden_ssid[0] = 0;
    page = WIFI;
    render();
}

static void wifi_password_cancel(lv_event_t *event)
{
    (void)event;
    wifi_password_leave();
}

static void wifi_password_submit(lv_event_t *event)
{
    (void)event;
    if (panel_wifi_busy() || !wifi_password_input) return;
    const char *password = lv_textarea_get_text(wifi_password_input);
    size_t len = strlen(password);
    bool valid = len >= 8 && len <= 64;
    if (len == 64) for (size_t i = 0; i < len; ++i) if (!isxdigit((unsigned char)password[i])) valid = false;
    if (!valid) {
        lv_label_set_text(wifi_password_hint, "密码需 8–63 字符或 64 位十六进制");
        return;
    }
    bool started = wifi_input_view == WIFI_INPUT_HIDDEN_PASSWORD ?
        panel_wifi_connect_hidden(wifi_hidden_ssid, password) : panel_wifi_connect(wifi_selected, password);
    if (started) { wifi_ui_error = NULL; wifi_password_leave(); return; }
    lv_label_set_text(wifi_password_hint, "连接未启动，请重试");
}

static void wifi_password_saved(lv_event_t *event)
{
    (void)event;
    if (panel_wifi_busy()) return;
    if (panel_wifi_connect(wifi_selected, NULL)) { wifi_password_leave(); return; }
    lv_label_set_text(wifi_password_hint, "连接未启动，请重试");
}

static void wifi_password_visibility(lv_event_t *event)
{
    if (!wifi_password_input) return;
    bool hidden = lv_textarea_get_password_mode(wifi_password_input);
    lv_textarea_set_password_mode(wifi_password_input, !hidden);
    lv_obj_t *caption = lv_obj_get_child(lv_event_get_target(event), 0);
    if (caption) lv_label_set_text(caption, hidden ? "隐藏" : "显示");
}

static void wifi_hidden_next(lv_event_t *event)
{
    const char *name = lv_textarea_get_text(wifi_password_input);
    size_t size = strlen(name);
    if (!size || size > 32) { lv_label_set_text(wifi_password_hint, "网络名称需为 1–32 字节"); return; }
    strcpy(wifi_hidden_ssid, name);
    if (lv_event_get_user_data(event)) {
        wifi_clear_input();
        wifi_input_view = WIFI_INPUT_HIDDEN_PASSWORD;
        render();
    } else if (panel_wifi_connect_hidden(wifi_hidden_ssid, NULL)) {
        wifi_ui_error = NULL;
        wifi_password_leave();
    } else lv_label_set_text(wifi_password_hint, "连接未启动，请重试");
}

static const panel_wifi_saved *wifi_saved_selection(void)
{
    for (int i = 0; i < panel_wifi_saved_count(); ++i) {
        const panel_wifi_saved *item = panel_wifi_get_saved(i);
        if (item->id == wifi_saved_selected) return item;
    }
    return NULL;
}

static void wifi_saved_connect_clicked(lv_event_t *event)
{
    (void)event;
    const panel_wifi_saved *item = wifi_saved_selection();
    if (!item || panel_wifi_busy()) return;
    bool started = item->connected ? panel_wifi_reconnect() : panel_wifi_connect_saved(item->id);
    wifi_ui_error = started ? NULL : "连接未启动，请重试";
    wifi_password_leave();
}

static void wifi_saved_forget_prompt(lv_event_t *event)
{
    (void)event;
    wifi_input_view = WIFI_INPUT_FORGET;
    render();
}

static void wifi_saved_forget_cancel(lv_event_t *event)
{
    (void)event;
    wifi_input_view = WIFI_INPUT_SAVED;
    render();
}

static void wifi_saved_forget_confirm(lv_event_t *event)
{
    (void)event;
    if (panel_wifi_busy()) return;
    wifi_ui_error = panel_wifi_forget(wifi_saved_selected) ? NULL : "无法移除该网络，请刷新";
    wifi_password_leave();
}

static void wifi_saved_page(lv_obj_t *screen)
{
    const panel_wifi_saved *item = wifi_saved_selection();
    bool confirm = wifi_input_view == WIFI_INPUT_FORGET;
    button(screen, LV_SYMBOL_LEFT, 24, 21, 60, 58, false,
           confirm ? wifi_saved_forget_cancel : wifi_password_cancel, NULL);
    label(screen, confirm ? "忘记网络？" : "已保存网络", 104, 29, 352, font_title, TEXT);
    if (!item) { label(screen, "网络已变化，请返回重新选择", 24, 140, 432, font_body, MUTED); return; }
    lv_obj_t *summary = card(screen, 24, 102, 432, 95);
    label(summary, item->ssid, 20, 15, 392, font_body, TEXT);
    label(summary, item->connected ? "当前连接" : item->disabled ? "已保存 · 未启用" : "已保存", 20, 54, 392, font_small, MUTED);
    if (confirm) {
        lv_obj_t *warning = label(screen, item->connected ? "这将断开当前 Wi-Fi。再次连接时需要重新输入密码。" :
                                  "移除已保存的配置。再次连接时需要重新输入密码。", 24, 222, 432, font_body, TEXT);
        lv_obj_set_height(warning, LV_SIZE_CONTENT);
        lv_label_set_long_mode(warning, LV_LABEL_LONG_WRAP);
        button(screen, "确认忘记", 24, 336, 432, 58, true, wifi_saved_forget_confirm, NULL);
        button(screen, "取消", 24, 406, 432, 58, false, wifi_saved_forget_cancel, NULL);
    } else {
        button(screen, item->connected ? "重新连接" : "连接", 24, 226, 432, 64, true, wifi_saved_connect_clicked, NULL);
        lv_obj_t *forget = button(screen, "忘记网络", 24, 306, 432, 64, false, wifi_saved_forget_prompt, NULL);
        if (!*item->ssid_hex) lv_obj_add_state(forget, LV_STATE_DISABLED);
    }
}

static void wifi_password_page(lv_obj_t *screen)
{
    if (wifi_input_view == WIFI_INPUT_SAVED || wifi_input_view == WIFI_INPUT_FORGET) { wifi_saved_page(screen); return; }
    bool hidden_name = wifi_input_view == WIFI_INPUT_HIDDEN_NAME;
    bool hidden_password = wifi_input_view == WIFI_INPUT_HIDDEN_PASSWORD;
    const panel_wifi_network *network = panel_wifi_get_network(wifi_selected);
    if (!hidden_name && !hidden_password && !network) {
        heading(screen, "Wi-Fi 密码", WIFI);
        label(screen, "网络已变化，请返回重新选择", 24, 138, 432, font_body, MUTED);
        return;
    }
    button(screen, LV_SYMBOL_LEFT, 24, 21, 60, 58, false, wifi_password_cancel, NULL);
    label(screen, hidden_name ? "添加隐藏网络" : hidden_password ? wifi_hidden_ssid : network->ssid, 104, 29, 352, font_title, TEXT);
    wifi_password_hint = label(screen, hidden_name ? "输入 SSID（区分大小写）" : "Wi-Fi 密码 · 区分大小写 · 8–63 字符", 24, 84, 432, font_small, MUTED);
    wifi_password_input = lv_textarea_create(screen);
    lv_obj_set_pos(wifi_password_input, 24, 110);
    lv_obj_set_size(wifi_password_input, hidden_name ? 432 : 322, 58);
    lv_obj_set_style_radius(wifi_password_input, 16, 0);
    lv_obj_set_style_bg_color(wifi_password_input, color(SURFACE), 0);
    lv_obj_set_style_border_width(wifi_password_input, 0, 0);
    lv_obj_set_style_text_font(wifi_password_input, font_body, 0);
    lv_obj_set_style_text_color(wifi_password_input, color(TEXT), 0);
    lv_textarea_set_one_line(wifi_password_input, true);
    lv_textarea_set_max_length(wifi_password_input, hidden_name ? 32 : 64);
    if (hidden_name) {
        lv_textarea_set_placeholder_text(wifi_password_input, "网络名称");
        button(screen, "开放网络", 24, 178, 210, 58, false, wifi_hidden_next, NULL);
        button(screen, "设置密码", 246, 178, 210, 58, true, wifi_hidden_next, (void *)(intptr_t)1);
    } else {
        lv_textarea_set_password_mode(wifi_password_input, true);
        lv_textarea_set_password_bullet(wifi_password_input, "*");
        lv_textarea_set_password_show_time(wifi_password_input, 0);
        lv_textarea_set_placeholder_text(wifi_password_input, "输入密码");
        button(screen, "显示", 358, 110, 98, 58, false, wifi_password_visibility, NULL);
        if (!hidden_password && network->saved_id >= 0) {
            button(screen, "使用已保存密码", 24, 178, 210, 58, false, wifi_password_saved, NULL);
            button(screen, "连接", 246, 178, 210, 58, true, wifi_password_submit, NULL);
        } else button(screen, "连接", 24, 178, 432, 58, true, wifi_password_submit, NULL);
    }
    lv_obj_t *kb = lv_keyboard_create(screen);
    lv_obj_set_size(kb, 456, 228);
    /* LVGL keyboards default to bottom-middle alignment. Set our absolute layout. */
    lv_obj_align(kb, LV_ALIGN_TOP_LEFT, 12, 244);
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
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_TEXT_LOWER, wifi_kb_lower, wifi_kb_letters_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_TEXT_UPPER, wifi_kb_upper, wifi_kb_letters_ctrl);
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_SPECIAL, wifi_kb_symbols, wifi_kb_symbols_ctrl);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_popovers(kb, false);
    lv_keyboard_set_textarea(kb, wifi_password_input);
}
