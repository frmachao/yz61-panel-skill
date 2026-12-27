#define _POSIX_C_SOURCE 200809L
#include "panel_wifi.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef CTRL_PATH
#define CTRL_PATH "/var/run/wpa_supplicant/wlan0"
#endif
#ifndef LOCK_PATH
#define LOCK_PATH "/tmp/panel-wifi.lock"
#endif
#define REPLY_SIZE 16384
#ifndef CONNECT_TIMEOUT
#define CONNECT_TIMEOUT 28
#endif

enum operation { REFRESH, SCAN, JOIN, JOIN_SAVED, JOIN_HIDDEN, RECONNECT, FORGET };
struct result {
    panel_wifi_status status;
    int count, saved_count;
    bool saved_complete;
    panel_wifi_network networks[PANEL_WIFI_MAX_NETWORKS];
    panel_wifi_saved saved[PANEL_WIFI_MAX_SAVED];
    char message[128];
};
struct request {
    enum operation op;
    int id;
    panel_wifi_network network;
    char password[65];
    bool provided;
};
struct ctrl {
    int fd;
    char dir[64], path[108];
    bool scan_done;
};

static struct result current = {.status.id = -1};
static struct result incoming;
static pid_t worker;
static int pipe_read = -1;
static size_t received;
static const char *busy_message;

static void wipe(void *data, size_t size)
{
    volatile unsigned char *p = data;
    while (size--) *p++ = 0;
}

static long long monotonic_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
    struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}

static void close_ctrl(struct ctrl *c)
{
    if (c->fd >= 0) close(c->fd);
    if (*c->path) unlink(c->path);
    if (*c->dir) rmdir(c->dir);
    c->fd = -1;
}

static bool open_ctrl(struct ctrl *c)
{
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    strcpy(c->dir, "/tmp/panel-wifi-XXXXXX");
    if (!mkdtemp(c->dir)) { c->dir[0] = 0; return false; }
    snprintf(c->path, sizeof(c->path), "%s/ctrl", c->dir);
    struct sockaddr_un local = {.sun_family = AF_UNIX};
    struct sockaddr_un remote = {.sun_family = AF_UNIX};
    strcpy(local.sun_path, c->path);
    strcpy(remote.sun_path, CTRL_PATH);
    c->fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (c->fd < 0 || fcntl(c->fd, F_SETFD, FD_CLOEXEC) < 0 || bind(c->fd, (void *)&local, sizeof(local)) ||
        connect(c->fd, (void *)&remote, sizeof(remote))) {
        close_ctrl(c); return false;
    }
    return true;
}

static int recv_message(struct ctrl *c, char *reply, size_t size, long long until)
{
    for (;;) {
        long long time_left = until - monotonic_ms();
        if (time_left <= 0) return -1;
        struct pollfd p = {.fd = c->fd, .events = POLLIN};
        int ready = poll(&p, 1, (int)time_left);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || !(p.revents & POLLIN)) return -1;
        ssize_t n = recv(c->fd, reply, size - 1, MSG_TRUNC);
        if (n < 0 || (size_t)n >= size) return -1;
        reply[n] = '\0';
        if (reply[0] == '<') {
            if (strstr(reply, "CTRL-EVENT-SCAN-RESULTS")) c->scan_done = true;
            return 0;
        }
        return (int)n;
    }
}

static bool send_cmd(struct ctrl *c, const char *cmd, char *reply, size_t size)
{
    size_t n = strlen(cmd);
    if (send(c->fd, cmd, n, MSG_DONTWAIT) != (ssize_t)n) return false;
    long long until = monotonic_ms() + 2000;
    for (;;) {
        int result = recv_message(c, reply, size, until);
        if (result > 0) return true;
        if (result < 0) return false;
    }
}

static bool ok(struct ctrl *c, const char *cmd)
{
    char reply[256];
    return send_cmd(c, cmd, reply, sizeof(reply)) && !strcmp(reply, "OK\n");
}

static bool id_cmd(struct ctrl *c, const char *verb, int id, const char *suffix)
{
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "%s %d%s%s", verb, id, suffix ? " " : "", suffix ? suffix : "");
    bool result = ok(c, cmd);
    wipe(cmd, sizeof(cmd));
    return result;
}

static int hexval(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = (unsigned char)tolower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool is_psk(const char *s)
{
    if (strlen(s) != 64) return false;
    for (int i = 0; i < 64; ++i) if (hexval((unsigned char)s[i]) < 0) return false;
    return true;
}

/* The control interface uses printable SSID bytes, including \\xNN escaping.
 * Retain a hex representation for SET_NETWORK rather than trusting display text. */
static bool decode_ssid(const char *s, char out[33], char hex[65])
{
    static const char digits[] = "0123456789abcdef";
    size_t n = 0;
    for (; *s; ++s) {
        if (n == 32) goto fail;
        unsigned char ch = (unsigned char)*s;
        if (ch == '\\' && s[1]) {
            ++s;
            ch = (unsigned char)*s;
            if (ch == 'x' && s[1] && s[2] && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
                ch = (unsigned char)(hexval(s[1]) * 16 + hexval(s[2]));
                s += 2;
            } else if (ch == 'n') ch = '\n';
            else if (ch == 'r') ch = '\r';
            else if (ch == 't') ch = '\t';
            else if (ch == 'e') ch = 27;
        }
        /* Control bytes are not safe to display or pass to wpa_passphrase. */
        if (ch < 32 || ch == 127) goto fail;
        out[n] = (char)ch;
        hex[2 * n] = digits[ch >> 4];
        hex[2 * n + 1] = digits[ch & 15];
        ++n;
    }
    out[n] = 0;
    hex[2 * n] = 0;
    return n > 0;
fail:
    out[0] = 0;
    hex[0] = 0;
    return false;
}

static char *next_field(char **cursor, char separator)
{
    if (!*cursor) return NULL;
    char *result = *cursor;
    char *end = strchr(result, separator);
    if (end) { *end = '\0'; *cursor = end + 1; }
    else *cursor = NULL;
    return result;
}

static int network_id(const char *s)
{
    char *end;
    long id = strtol(s, &end, 10);
    return *s && (!*end || !strcmp(end, "\n")) && id >= 0 && id <= INT_MAX ? (int)id : -1;
}

static bool refresh_status(struct ctrl *c, struct result *r)
{
    char reply[REPLY_SIZE];
    panel_wifi_status status = {.id = -1};
    if (!send_cmd(c, "STATUS", reply, sizeof(reply)) || !strstr(reply, "wpa_state=")) {
        r->status = status; return false;
    }
    status.available = true;
    char *rest = reply, *line;
    while ((line = next_field(&rest, '\n'))) {
        char *value = strchr(line, '=');
        if (!value) continue;
        *value++ = 0;
        if (!strcmp(line, "wpa_state")) snprintf(status.state, sizeof(status.state), "%s", value);
        else if (!strcmp(line, "id")) status.id = network_id(value);
        else if (!strcmp(line, "ssid")) decode_ssid(value, status.ssid, status.ssid_hex);
        else if (!strcmp(line, "ip_address")) snprintf(status.ip, sizeof(status.ip), "%s", value);
    }
    status.connected = !strcmp(status.state, "COMPLETED");
    if (!status.connected) status.ip[0] = 0;
    r->status = status;
    return true;
}

static int saved_id_for(const struct result *r, const char *hex)
{
    for (int i = 0; i < r->saved_count; ++i) {
        const panel_wifi_saved *s = &r->saved[i];
        if (!strcmp(s->ssid_hex, hex) && *hex) return s->id;
    }
    return -1;
}

static void update_saved_links(struct result *r)
{
    for (int i = 0; i < r->count; ++i)
        r->networks[i].saved_id = saved_id_for(r, r->networks[i].ssid_hex);
}

static bool refresh_saved(struct ctrl *c, struct result *r)
{
    char reply[REPLY_SIZE];
    r->saved_count = 0;
    r->saved_complete = false;
    if (!send_cmd(c, "LIST_NETWORKS", reply, sizeof(reply)) ||
        strncmp(reply, "network id", 10)) return false;
    size_t size = strlen(reply);
    bool complete = size > 0 && size < 4000 && reply[size - 1] == '\n';
    char *rest = strchr(reply, '\n');
    if (!rest) return false;
    ++rest;
    char *line;
    while ((line = next_field(&rest, '\n')) && *line) {
        char *cols = line;
        char *id = next_field(&cols, '\t');
        char *ssid = next_field(&cols, '\t');
        char *bssid = next_field(&cols, '\t');
        char *flags = next_field(&cols, '\t');
        int number = network_id(id ? id : "");
        if (!ssid || !bssid || !flags || number < 0) { complete = false; continue; }
        if (strstr(flags, "P2P-PERSISTENT")) continue;
        if (r->saved_count == PANEL_WIFI_MAX_SAVED) { complete = false; break; }
        panel_wifi_saved *item = &r->saved[r->saved_count++];
        memset(item, 0, sizeof(*item));
        item->id = number;
        if (!decode_ssid(ssid, item->ssid, item->ssid_hex)) strcpy(item->ssid, "未命名网络");
        item->disabled = strstr(flags, "DISABLED") != NULL;
        item->connected = r->status.connected && item->id == r->status.id;
    }
    r->saved_complete = complete;
    update_saved_links(r);
    return complete;
}

static panel_wifi_security security_type(const char *flags)
{
    if (strstr(flags, "PSK")) return PANEL_WIFI_PSK;
    if (strstr(flags, "WPA") || strstr(flags, "WEP") || strstr(flags, "RSN") ||
        strstr(flags, "SAE") || strstr(flags, "OWE") || strstr(flags, "EAP")) return PANEL_WIFI_UNSUPPORTED;
    return PANEL_WIFI_OPEN;
}

static int stronger(const void *p, const void *q)
{
    const panel_wifi_network *a = p, *b = q;
    return b->signal_dbm - a->signal_dbm;
}

static bool scan_networks(struct ctrl *c, struct result *r)
{
    char reply[REPLY_SIZE];
    bool attached = ok(c, "ATTACH");
    c->scan_done = false;
    if (!send_cmd(c, "SCAN", reply, sizeof(reply)) ||
        (strcmp(reply, "OK\n") && strncmp(reply, "FAIL-BUSY", 9))) return false;
    if (attached) {
        long long until = monotonic_ms() + 10000;
        while (!c->scan_done && recv_message(c, reply, sizeof(reply), until) >= 0) {}
        (void)ok(c, "DETACH");
    } else sleep_ms(4000);
    if (!send_cmd(c, "SCAN_RESULTS", reply, sizeof(reply)) || strncmp(reply, "bssid", 5)) return false;
    r->count = 0;
    char *rest = strchr(reply, '\n');
    if (!rest) return true;
    ++rest;
    char *line;
    while ((line = next_field(&rest, '\n')) && *line) {
        char *cols = line;
        char *bssid = next_field(&cols, '\t');
        char *freq = next_field(&cols, '\t');
        char *signal = next_field(&cols, '\t');
        char *flags = next_field(&cols, '\t');
        char *ssid = cols;
        panel_wifi_network item = {.saved_id = -1};
        if (!bssid || !freq || !signal || !flags || !ssid ||
            !decode_ssid(ssid, item.ssid, item.ssid_hex)) continue;
        char *end;
        long strength = strtol(signal, &end, 10);
        if (!*signal || *end || strength < -250 || strength > 100) continue;
        item.signal_dbm = (int)strength;
        item.security = security_type(flags);
        int duplicate = -1, weakest = 0;
        for (int i = 0; i < r->count; ++i) {
            if (r->networks[i].signal_dbm < r->networks[weakest].signal_dbm) weakest = i;
            if (!strcmp(item.ssid_hex, r->networks[i].ssid_hex) && item.security == r->networks[i].security) duplicate = i;
        }
        if (duplicate >= 0) {
            if (item.signal_dbm > r->networks[duplicate].signal_dbm) r->networks[duplicate] = item;
        } else if (r->count < PANEL_WIFI_MAX_NETWORKS) r->networks[r->count++] = item;
        else if (item.signal_dbm > r->networks[weakest].signal_dbm) r->networks[weakest] = item;
    }
    qsort(r->networks, r->count, sizeof(r->networks[0]), stronger);
    update_saved_links(r);
    return true;
}

static bool write_all(int fd, const void *data, size_t size)
{
    const char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n; size -= (size_t)n;
    }
    return true;
}

/* wpa_passphrase derives the hex PSK with the existing device utility. Its
 * password arrives on a private stdin pipe, never in argv or the environment. */
static bool derive_psk(const char *ssid, const char *password, char psk[65])
{
    if (is_psk(password)) { strcpy(psk, password); return true; }
    size_t n = strlen(password);
    if (n < 8 || n > 63 || strpbrk(password, "\r\n")) return false;
    int input[2], output[2];
    if (pipe(input)) return false;
    if (pipe(output)) { close(input[0]); close(input[1]); return false; }
    pid_t pid = fork();
    if (pid == 0) {
        close(input[1]); close(output[0]);
        if (dup2(input[0], STDIN_FILENO) < 0 || dup2(output[1], STDOUT_FILENO) < 0) _exit(1);
        close(input[0]); close(output[1]);
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, STDERR_FILENO); close(null); }
        execl("/usr/sbin/wpa_passphrase", "wpa_passphrase", ssid, (char *)NULL);
        _exit(1);
    }
    close(input[0]); close(output[1]);
    if (pid < 0) { close(input[1]); close(output[0]); return false; }
    bool wrote = write_all(input[1], password, n) && write_all(input[1], "\n", 1);
    close(input[1]);
    char text[1024] = {0};
    size_t count = 0;
    long long until = monotonic_ms() + 5000;
    while (wrote && count < sizeof(text) - 1) {
        long long left = until - monotonic_ms();
        if (left <= 0) { wrote = false; break; }
        struct pollfd p = {.fd = output[0], .events = POLLIN};
        if (poll(&p, 1, (int)left) <= 0) { wrote = false; break; }
        ssize_t got = read(output[0], text + count, sizeof(text) - 1 - count);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) { wrote = false; break; }
        if (!got) break;
        count += (size_t)got;
    }
    close(output[0]);
    if (!wrote || count == sizeof(text) - 1) kill(pid, SIGKILL);
    int status;
    bool result = false;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (wrote && waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        /* Ignore the commented plaintext passphrase emitted by the utility. */
        char *line = strstr(text, "\n\tpsk=");
        if (line) {
            line += 6;
            char *end = strchr(line, '\n');
            if (end) *end = 0;
            if (is_psk(line)) { strcpy(psk, line); result = true; }
        }
    }
    wipe(text, sizeof(text));
    return result;
}

/* BusyBox udhcpc already runs on the target. Renew only wlan0's existing
 * process, identified by its complete NUL-delimited arguments, not a shell. */
static void renew_wlan0(void)
{
    DIR *dir = opendir("/proc");
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        int id = network_id(entry->d_name);
        if (id <= 1) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/cmdline", id);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char args[256] = {0};
        ssize_t n = read(fd, args, sizeof(args) - 1);
        close(fd);
        if (n < 1 || n >= (ssize_t)sizeof(args) - 1) continue;
        const char *base = strrchr(args, '/');
        base = base ? base + 1 : args;
        if (strcmp(base, "udhcpc")) continue;
        size_t used = strlen(args) + 1;
        while (used < (size_t)n) {
            char *arg = args + used;
            size_t len = strlen(arg);
            used += len + 1;
            if (strcmp(arg, "-i") || used >= (size_t)n) continue;
            if (!strcmp(args + used, "wlan0")) { kill(id, SIGUSR1); break; }
        }
    }
    closedir(dir);
}

static bool wait_for_network(struct ctrl *c, struct result *r, int id, int seconds)
{
    long long until = monotonic_ms() + seconds * 1000LL;
    do {
        if (refresh_status(c, r) && r->status.connected && (id < 0 || r->status.id == id)) return true;
        sleep_ms(600);
    } while (monotonic_ms() < until);
    return false;
}

static bool restore_flags(struct ctrl *c, const panel_wifi_saved *saved, int count, int selected)
{
    bool success = true;
    for (int i = 0; i < count; ++i) {
        if (saved[i].id == selected) continue;
        if (saved[i].disabled) {
            if (!id_cmd(c, "DISABLE_NETWORK", saved[i].id, NULL)) success = false;
        } else if (!id_cmd(c, "ENABLE_NETWORK", saved[i].id, "no-connect")) success = false;
    }
    return success;
}

static bool restore_old(struct ctrl *c, struct result *r, const panel_wifi_saved *saved,
                        int count, int previous, int new_id, bool selected_attempted)
{
    bool success = true;
    if (new_id >= 0 && !id_cmd(c, "REMOVE_NETWORK", new_id, NULL)) success = false;
    if (!selected_attempted) return success;
    if (previous >= 0) {
        if (!id_cmd(c, "SELECT_NETWORK", previous, NULL)) success = false;
        if (!restore_flags(c, saved, count, previous)) success = false;
        if (!wait_for_network(c, r, previous, 12)) success = false;
        else renew_wlan0();
    } else {
        if (!ok(c, "DISCONNECT")) success = false;
        if (!restore_flags(c, saved, count, -1)) success = false;
    }
    return success;
}

static void join_network(struct ctrl *c, struct result *r, const struct request *request)
{
    if (!r->saved_complete) { strcpy(r->message, "无法确认已保存网络，未改动配置"); return; }
    panel_wifi_saved saved[PANEL_WIFI_MAX_SAVED];
    int saved_count = r->saved_count;
    memcpy(saved, r->saved, sizeof(saved));
    int previous = r->status.connected ? r->status.id : -1;
    int target = request->id, new_id = -1;
    bool selected_attempted = false;
    char psk[65] = {0};
    const char *failure = "连接失败";
    if (request->op == JOIN || request->op == JOIN_HIDDEN) {
        target = request->op == JOIN_HIDDEN || request->provided ? -1 : saved_id_for(r, request->network.ssid_hex);
        if (target < 0) {
            panel_wifi_security security = request->network.security;
            if (security == PANEL_WIFI_UNSUPPORTED) { strcpy(r->message, "暂不支持此网络的认证方式"); return; }
            if (security == PANEL_WIFI_PSK && !derive_psk(request->network.ssid, request->password, psk)) {
                strcpy(r->message, "密码需为 8–63 字符或 64 位十六进制"); return;
            }
            char reply[256];
            if (!send_cmd(c, "ADD_NETWORK", reply, sizeof(reply)) || (target = network_id(reply)) < 0) {
                failure = "无法新增网络"; goto failed;
            }
            new_id = target;
            char value[96];
            snprintf(value, sizeof(value), "ssid %s", request->network.ssid_hex);
            if (!id_cmd(c, "SET_NETWORK", target, value)) { failure = "无法设置网络名称"; goto failed; }
            if (!id_cmd(c, "SET_NETWORK", target, security == PANEL_WIFI_OPEN ? "key_mgmt NONE" : "key_mgmt WPA-PSK")) {
                failure = "无法设置认证方式"; goto failed;
            }
            if (request->op == JOIN_HIDDEN && !id_cmd(c, "SET_NETWORK", target, "scan_ssid 1")) {
                failure = "无法设置隐藏网络"; goto failed;
            }
            if (security == PANEL_WIFI_PSK) {
                snprintf(value, sizeof(value), "psk %s", psk);
                bool done = id_cmd(c, "SET_NETWORK", target, value);
                wipe(value, sizeof(value)); wipe(psk, sizeof(psk));
                if (!done) { failure = "密码设置失败"; goto failed; }
            }
        }
    } else {
        bool exists = false;
        for (int i = 0; i < saved_count; ++i) if (saved[i].id == target) exists = true;
        if (!exists) { strcpy(r->message, "已保存网络不存在，请刷新"); return; }
    }
    if (previous == target) { strcpy(r->message, "此网络已连接"); return; }
    selected_attempted = true;
    if (!id_cmd(c, "SELECT_NETWORK", target, NULL)) { failure = "无法选择网络"; goto failed; }
    if (!wait_for_network(c, r, target, CONNECT_TIMEOUT)) { failure = "连接超时，请检查密码"; goto failed; }
    if (!restore_flags(c, saved, saved_count, target)) { failure = "无法恢复原有网络选项"; goto failed; }
    bool persisted = ok(c, "SAVE_CONFIG");
    renew_wlan0();
    /* The association is established; the existing DHCP client may still be
     * negotiating an address. Never infer Internet access from this alone. */
    sleep_ms(1200);
    (void)refresh_status(c, r);
    (void)refresh_saved(c, r);
    strcpy(r->message, persisted ? "Wi-Fi 已连接并保存" : "Wi-Fi 已连接，但未能保存配置");
    return;
failed:
    wipe(psk, sizeof(psk));
    /* A timed-out reply must not be mistaken for a rollback response. */
    close_ctrl(c);
    bool recovered = open_ctrl(c) && restore_old(c, r, saved, saved_count, previous, new_id, selected_attempted);
    (void)refresh_status(c, r);
    (void)refresh_saved(c, r);
    snprintf(r->message, sizeof(r->message), "%s；%s", failure,
             recovered ? (selected_attempted ? "已恢复原网络配置" : "未改动原网络") : "请检查原网络连接");
}

static void reconnect_network(struct ctrl *c, struct result *r)
{
    const char *cmd = r->status.connected ? "REASSOCIATE" : "RECONNECT";
    if (!ok(c, cmd)) { strcpy(r->message, "无法重新连接，原配置未改动"); return; }
    sleep_ms(800);
    bool connected = wait_for_network(c, r, -1, CONNECT_TIMEOUT);
    if (connected) { renew_wlan0(); sleep_ms(1000); }
    (void)refresh_status(c, r);
    (void)refresh_saved(c, r);
    strcpy(r->message, connected && r->status.connected ? "已重新连接" : "重连超时，原配置未改动");
}

static void forget_network(struct ctrl *c, struct result *r, const struct request *request)
{
    if (!r->saved_complete) { strcpy(r->message, "无法确认已保存网络，未改动配置"); return; }
    bool found = false;
    for (int i = 0; i < r->saved_count; ++i) {
        const panel_wifi_saved *item = &r->saved[i];
        if (item->id == request->id && !strcmp(item->ssid_hex, request->network.ssid_hex)) found = true;
    }
    if (!found) { strcpy(r->message, "网络配置已变化，请刷新后重试"); return; }
    bool removed = id_cmd(c, "REMOVE_NETWORK", request->id, NULL);
    if (!removed) {
        /* A timeout may mean the daemon removed the profile but did not reply. */
        close_ctrl(c);
        if (open_ctrl(c)) { (void)refresh_status(c, r); (void)refresh_saved(c, r); }
        strcpy(r->message, "无法确认移除结果，请检查已保存网络");
        return;
    }
    bool persisted = ok(c, "SAVE_CONFIG");
    sleep_ms(800);
    (void)refresh_status(c, r);
    (void)refresh_saved(c, r);
    /* The original credential is deliberately never read, so a failed SAVE
     * cannot be silently rolled back. The in-memory profile was removed. */
    strcpy(r->message, persisted ? "已忘记网络" : "已移除但写入失败，重启可能恢复");
}

static void perform(struct result *r, const struct request *request)
{
    struct ctrl c;
    int lock = open(LOCK_PATH, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB)) {
        if (lock >= 0) close(lock);
        strcpy(r->message, "有另一项 Wi-Fi 操作正在进行"); return;
    }
    if (!open_ctrl(&c)) {
        r->status = (panel_wifi_status){.id = -1};
        strcpy(r->message, "Wi-Fi 服务暂不可用"); close(lock); return;
    }
    bool available = refresh_status(&c, r);
    if (available) (void)refresh_saved(&c, r);
    if (!available) strcpy(r->message, "Wi-Fi 服务暂不可用");
    else if (request->op == SCAN) {
        bool scanned = scan_networks(&c, r);
        (void)refresh_status(&c, r);
        update_saved_links(r);
        strcpy(r->message, scanned ? "扫描完成" : "扫描失败，请重试");
    } else if (request->op == JOIN || request->op == JOIN_SAVED || request->op == JOIN_HIDDEN) join_network(&c, r, request);
    else if (request->op == RECONNECT) reconnect_network(&c, r);
    else if (request->op == FORGET) forget_network(&c, r, request);
    else strcpy(r->message, r->status.connected ? "已连接" : "尚未连接 Wi-Fi");
    close_ctrl(&c);
    close(lock);
}

static bool start_job(struct request *request, const char *message)
{
    if (worker) return false;
    int fds[2];
    if (pipe(fds)) return false;
    if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(fds[0]); close(fds[1]); return false;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        /* No inherited display or touch descriptors: only the result pipe is
         * needed. Otherwise the worker could keep EVIOCGRAB/fb alive on exit. */
        int null = open("/dev/null", O_RDWR);
        if (null >= 0) {
            dup2(null, STDIN_FILENO); dup2(null, STDOUT_FILENO); dup2(null, STDERR_FILENO);
            if (null > STDERR_FILENO) close(null);
        }
        long limit = sysconf(_SC_OPEN_MAX);
        if (limit < 0 || limit > 65536) limit = 1024;
        for (int fd = 3; fd < limit; ++fd) if (fd != fds[1]) close(fd);
        signal(SIGPIPE, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        struct result result = current;
        perform(&result, request);
        wipe(request, sizeof(*request));
        (void)write_all(fds[1], &result, sizeof(result));
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    if (pid < 0) { close(fds[0]); return false; }
    worker = pid;
    pipe_read = fds[0];
    received = 0;
    busy_message = message;
    return true;
}

bool panel_wifi_refresh(void) { struct request r = {.op = REFRESH}; return start_job(&r, "正在刷新…"); }
bool panel_wifi_scan(void) { struct request r = {.op = SCAN}; return start_job(&r, "正在扫描 Wi-Fi…"); }
bool panel_wifi_connect_saved(int id)
{
    if (id < 0) return false;
    struct request r = {.op = JOIN_SAVED, .id = id};
    return start_job(&r, "正在连接…");
}

bool panel_wifi_connect(int index, const char *password)
{
    if (index < 0 || index >= current.count || (password && strlen(password) > 64)) return false;
    struct request r = {.op = JOIN, .id = -1, .network = current.networks[index]};
    if (password && *password) { strcpy(r.password, password); r.provided = true; }
    bool started = start_job(&r, "正在连接…");
    wipe(&r, sizeof(r));
    return started;
}

bool panel_wifi_connect_hidden(const char *ssid, const char *password)
{
    if (!ssid || !*ssid || strlen(ssid) > 32 || (password && strlen(password) > 64)) return false;
    struct request r = {.op = JOIN_HIDDEN, .id = -1};
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; ssid[i]; ++i) {
        unsigned char ch = (unsigned char)ssid[i];
        if (ch < 32 || ch == 127) return false;
        r.network.ssid[i] = (char)ch;
        r.network.ssid_hex[i * 2] = digits[ch >> 4];
        r.network.ssid_hex[i * 2 + 1] = digits[ch & 15];
    }
    r.network.saved_id = -1;
    r.network.security = password ? PANEL_WIFI_PSK : PANEL_WIFI_OPEN;
    if (password) { strcpy(r.password, password); r.provided = true; }
    bool started = start_job(&r, "正在连接隐藏网络…");
    wipe(&r, sizeof(r));
    return started;
}

bool panel_wifi_reconnect(void)
{
    struct request r = {.op = RECONNECT};
    return start_job(&r, "正在重新连接…");
}

bool panel_wifi_forget(int id)
{
    for (int i = 0; i < current.saved_count; ++i) {
        const panel_wifi_saved *s = &current.saved[i];
        if (s->id != id || !*s->ssid_hex) continue;
        struct request r = {.op = FORGET, .id = id};
        strcpy(r.network.ssid_hex, s->ssid_hex);
        return start_job(&r, "正在移除网络…");
    }
    return false;
}

bool panel_wifi_poll(void)
{
    if (!worker) return false;
    bool eof = false;
    while (received < sizeof(incoming)) {
        ssize_t n = read(pipe_read, (char *)&incoming + received, sizeof(incoming) - received);
        if (n > 0) { received += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        eof = true; break;
    }
    if (received == sizeof(incoming) || eof) {
        if (received == sizeof(incoming)) current = incoming;
        else strcpy(current.message, "Wi-Fi 操作异常结束，请刷新");
        close(pipe_read);
        pipe_read = -1;
        while (waitpid(worker, NULL, 0) < 0 && errno == EINTR) {}
        worker = 0;
        busy_message = NULL;
        received = 0;
        return true;
    }
    return false;
}

bool panel_wifi_busy(void) { return worker != 0; }
const char *panel_wifi_message(void) { return busy_message ? busy_message : current.message; }
const panel_wifi_status *panel_wifi_get_status(void) { return &current.status; }
int panel_wifi_count(void) { return current.count; }
const panel_wifi_network *panel_wifi_get_network(int index)
{
    return index >= 0 && index < current.count ? &current.networks[index] : NULL;
}
int panel_wifi_saved_count(void) { return current.saved_count; }
const panel_wifi_saved *panel_wifi_get_saved(int index)
{
    return index >= 0 && index < current.saved_count ? &current.saved[index] : NULL;
}
void panel_wifi_close(void)
{
    if (pipe_read >= 0) close(pipe_read);
    pipe_read = -1;
    /* Allow the worker to finish its bounded transaction, even if the UI exits. */
    if (worker) (void)waitpid(worker, NULL, WNOHANG);
    worker = 0;
    busy_message = NULL;
}
