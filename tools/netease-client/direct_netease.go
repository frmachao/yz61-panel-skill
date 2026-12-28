package main

// Metadata-only adaptation of the community (not official) NetEase plugin:
// https://github.com/lymzzyh/ypm-plugin-netease/blob/main/client.js
// https://github.com/lymzzyh/ypm-plugin-netease/blob/main/index.js
// Copyright (c) 2026 lymzzyh, MIT; see LICENSE.ypm-plugin-netease.
// Compatibility with the consumer-client protocol can change. QR confirmation
// and account verification are mandatory; security challenges are not bypassed.
// Playback URLs are fetched only for the selected track and streamed to the
// local MPlayer through a tokenized loopback proxy. No generic upstream route
// or library mutation is exposed.

import (
	"bytes"
	"context"
	"crypto/aes"
	"crypto/md5" // protocol checksum, not a security primitive
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"
)

const directHost = "direct.netease.invalid"
const neteaseOrigin = "https://interfacepc.music.163.com"
const directDailyID = "daily-recommendation"
const directTrackArtPrefix = "track-art-"
const directTrackArtLimit = 256
const directQRLife = 120 * time.Second
const directMetaLimit = 2 * 1024 * 1024

var directDigits = regexp.MustCompile(`^[0-9]{1,24}$`)
var directCookieName = regexp.MustCompile(`^[A-Za-z0-9_]{1,64}$`)
var directCoverHost = regexp.MustCompile(`^p[0-9]{1,3}\.music\.126\.net$`)
var directCoverPath = regexp.MustCompile(`(?i)\.(jpg|jpeg|png)$`)

var directPaths = map[string]bool{
	"/api/login/qrcode/unikey":          true,
	"/api/login/qrcode/client/login":    true,
	"/api/w/nuser/account/get":          true,
	"/api/user/playlist":                true,
	"/api/v6/playlist/detail":           true,
	"/api/v3/song/detail":               true,
	"/api/v3/discovery/recommend/songs": true,
	"/api/song/enhance/player/url/v1":   true,
}

type directSession struct {
	DeviceID string            `json:"device_id"`
	UserID   string            `json:"user_id,omitempty"`
	Nickname string            `json:"nickname,omitempty"`
	Cookies  map[string]string `json:"cookies,omitempty"`
}

type directQR struct {
	id, key          string
	expires, checked time.Time
	status           string
}
type directCover struct {
	playlist, image string
	until           time.Time
}
type directTrack struct {
	item  track
	image string
}
type directTransport struct {
	mu                sync.Mutex
	upstream          http.RoundTripper
	artwork           http.RoundTripper
	audio             http.RoundTripper
	file              string
	saved             directSession
	verified          bool
	qr                directQR
	playlists         map[string]bool
	playlistCounts    map[string]int
	countValidated    map[string]bool
	pageID            string
	pageIDs           []string
	pageTotal         int
	pageDaily         []directTrack
	coverIDs          map[string]string
	covers            map[string]directCover
	trackArtwork      map[string]string
	trackArtworkOrder []string
	daily             []directTrack
	dailyUntil        time.Time
}

func directRandom(n int) (string, error) {
	b := make([]byte, n)
	if _, e := rand.Read(b); e != nil {
		return "", e
	}
	return base64.RawURLEncoding.EncodeToString(b), nil
}
func directDevice() (string, error) {
	b := make([]byte, 16)
	if _, e := rand.Read(b); e != nil {
		return "", e
	}
	return hex.EncodeToString(b), nil
}
func directReadSession(file string) (directSession, error) {
	var s directSession
	if !filepath.IsAbs(file) {
		return s, errors.New("NetEase session path must be absolute")
	}
	st, e := os.Lstat(file)
	if os.IsNotExist(e) {
		s.DeviceID, e = directDevice()
		return s, e
	}
	if e != nil || !st.Mode().IsRegular() || st.Mode().Perm()&0077 != 0 || st.Size() > 64*1024 {
		return s, errors.New("invalid private NetEase session file")
	}
	f, e := os.Open(file)
	if e != nil {
		return s, errors.New("cannot open NetEase session")
	}
	defer f.Close()
	dec := json.NewDecoder(io.LimitReader(f, 64*1024+1))
	dec.DisallowUnknownFields()
	if dec.Decode(&s) != nil || dec.Decode(new(any)) != io.EOF || len(s.DeviceID) != 32 {
		return directSession{}, errors.New("invalid NetEase session")
	}
	if _, e = hex.DecodeString(s.DeviceID); e != nil {
		return directSession{}, errors.New("invalid NetEase device session")
	}
	s.Cookies = directCookies(s.Cookies)
	if !directDigits.MatchString(s.UserID) || s.Cookies["MUSIC_U"] == "" {
		s.UserID = ""
		s.Nickname = ""
		s.Cookies = nil
	}
	return s, nil
}
func directCookies(input map[string]string) map[string]string {
	out := map[string]string{}
	for k, v := range input {
		if len(out) >= 32 || !directCookieName.MatchString(k) || len(v) > 8192 || strings.ContainsAny(v, "\r\n;\t ") {
			continue
		}
		if (&http.Cookie{Name: k, Value: v}).Valid() != nil {
			continue
		}
		out[k] = v
	}
	return out
}
func (d *directTransport) persist() error {
	dir := filepath.Dir(d.file)
	if e := os.MkdirAll(dir, 0700); e != nil {
		return errors.New("cannot create private NetEase session directory")
	}
	st, e := os.Lstat(dir)
	if e != nil || !st.IsDir() || st.Mode().Perm()&0077 != 0 {
		return errors.New("NetEase session directory must be private")
	}
	f, e := os.CreateTemp(dir, ".netease-session-")
	if e != nil {
		return errors.New("cannot create NetEase session")
	}
	path := f.Name()
	defer os.Remove(path)
	if e = f.Chmod(0600); e == nil {
		e = json.NewEncoder(f).Encode(d.saved)
	}
	if e == nil {
		e = f.Sync()
	}
	ce := f.Close()
	if e == nil {
		e = ce
	}
	if e == nil {
		e = os.Rename(path, d.file)
	}
	if e != nil {
		return errors.New("cannot save NetEase session")
	}
	return nil
}
func newDirectTransport(c config) (http.RoundTripper, error) {
	roots, e := x509.SystemCertPool()
	if e != nil || roots == nil {
		roots = x509.NewCertPool()
	}
	if c.CAFile != "" {
		pem, e := os.ReadFile(c.CAFile)
		if e != nil || !roots.AppendCertsFromPEM(pem) {
			return nil, errors.New("invalid NetEase CA bundle")
		}
	}
	base := &http.Transport{DialContext: (&net.Dialer{Timeout: 6 * time.Second, KeepAlive: 20 * time.Second}).DialContext, TLSClientConfig: &tls.Config{RootCAs: roots, MinVersion: tls.VersionTLS12}, TLSHandshakeTimeout: 6 * time.Second, ResponseHeaderTimeout: 9 * time.Second, IdleConnTimeout: 20 * time.Second, MaxIdleConns: 2, MaxIdleConnsPerHost: 1, MaxResponseHeaderBytes: 32768}
	art := base.Clone()
	art.MaxConnsPerHost = 1
	audio := base.Clone()
	audio.MaxConnsPerHost = 2
	audio.MaxIdleConnsPerHost = 2
	return makeDirectTransport(c.SessionFile, base, art, audio)
}
func makeDirectTransport(file string, upstream, artwork, audio http.RoundTripper) (*directTransport, error) {
	s, e := directReadSession(file)
	if e != nil {
		return nil, e
	}
	return &directTransport{upstream: upstream, artwork: artwork, audio: audio, file: file, saved: s, playlists: map[string]bool{}, coverIDs: map[string]string{}, covers: map[string]directCover{}}, nil
}
func directEncrypt(path string, payload map[string]any) (string, error) {
	raw, e := json.Marshal(payload)
	if e != nil {
		return "", e
	}
	text := string(raw)
	sum := md5.Sum([]byte("nobody" + path + "use" + text + "md5forencrypt"))
	sep := "-36cd479b6b5-"
	plain := []byte(path + sep + text + sep + hex.EncodeToString(sum[:]))
	block, e := aes.NewCipher([]byte("e82ckenh8dichen8"))
	if e != nil {
		return "", e
	}
	pad := aes.BlockSize - len(plain)%aes.BlockSize
	plain = append(plain, bytes.Repeat([]byte{byte(pad)}, pad)...)
	dst := make([]byte, len(plain))
	for i := 0; i < len(plain); i += aes.BlockSize {
		block.Encrypt(dst[i:i+aes.BlockSize], plain[i:i+aes.BlockSize])
	}
	return strings.ToUpper(hex.EncodeToString(dst)), nil
}

type directError struct {
	status  int
	message string
}

func (e directError) Error() string         { return e.message }
func dErr(status int, message string) error { return directError{status, message} }
func dObject(v any) map[string]any          { m, _ := v.(map[string]any); return m }
func dArray(v any) []any                    { a, _ := v.([]any); return a }
func dText(v any) string                    { s, _ := v.(string); return s }
func dID(v any) string {
	s := dText(v)
	if n, ok := v.(json.Number); ok {
		s = string(n)
	}
	if !directDigits.MatchString(s) {
		return ""
	}
	return s
}
func dNum(v any) int64 {
	s := dText(v)
	if n, ok := v.(json.Number); ok {
		s = string(n)
	}
	n, _ := strconv.ParseInt(s, 10, 64)
	return n
}
func dCode(v map[string]any) int { return int(dNum(v["code"])) }
func dClip(s string, n int) string {
	r := []rune(s)
	if len(r) > n {
		return string(r[:n])
	}
	return s
}
func (d *directTransport) call(ctx context.Context, path string, params map[string]any, jar map[string]string, raw bool) (map[string]any, map[string]string, error) {
	if !directPaths[path] {
		return nil, nil, dErr(400, "unsupported metadata endpoint")
	}
	requestID := make([]byte, 2)
	if _, e := rand.Read(requestID); e != nil {
		return nil, nil, dErr(503, "request unavailable")
	}
	cookies := directCookies(jar)
	header := map[string]any{"os": "pc", "appver": "3.1.11", "deviceId": d.saved.DeviceID, "versioncode": "140", "osver": "Microsoft-Windows-10-Professional-build-19045-64bit", "channel": "netease", "resolution": "1920x1080", "__csrf": cookies["__csrf"], "requestId": fmt.Sprintf("%d_%d", time.Now().UnixMilli(), (int(requestID[0])*256+int(requestID[1]))%10000)}
	for k, v := range cookies {
		if _, exists := header[k]; !exists {
			header[k] = v
		}
	}
	params["header"] = header
	encrypted, e := directEncrypt(path, params)
	if e != nil {
		return nil, nil, dErr(503, "request unavailable")
	}
	body := url.Values{"params": {encrypted}}.Encode()
	req, e := http.NewRequestWithContext(ctx, "POST", neteaseOrigin+strings.Replace(path, "/api/", "/eapi/", 1), strings.NewReader(body))
	if e != nil {
		return nil, nil, dErr(503, "request unavailable")
	}
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	req.Header.Set("Referer", "https://music.163.com/")
	req.Header.Set("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/124.0.0.0 Safari/537.36")
	for k, v := range header {
		if s, ok := v.(string); ok {
			req.AddCookie(&http.Cookie{Name: k, Value: s})
		}
	}
	resp, e := d.upstream.RoundTrip(req)
	if e != nil {
		return nil, nil, dErr(503, "网易云暂时无法连接")
	}
	defer resp.Body.Close()
	if resp.StatusCode == 401 {
		return nil, nil, dErr(401, "登录已失效")
	}
	if resp.StatusCode != 200 {
		return nil, nil, dErr(503, "网易云服务暂时不可用")
	}
	data, e := io.ReadAll(io.LimitReader(resp.Body, directMetaLimit+1))
	if e != nil || len(data) > directMetaLimit {
		return nil, nil, dErr(503, "网易云响应过大或不完整")
	}
	var result map[string]any
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.UseNumber()
	if dec.Decode(&result) != nil || result == nil {
		return nil, nil, dErr(503, "网易云响应无法识别")
	}
	code := dCode(result)
	if code == -462 || code == 405 {
		return nil, nil, dErr(403, "需要在网易云官方客户端完成安全验证")
	}
	if !raw && code != 200 {
		if code == 301 || code == 302 || code == 401 {
			return nil, nil, dErr(401, "登录已失效")
		}
		return nil, nil, dErr(503, "网易云元数据请求失败")
	}
	for _, c := range resp.Cookies() {
		if c.MaxAge < 0 || c.Value == "" {
			delete(cookies, c.Name)
		} else {
			cookies[c.Name] = c.Value
		}
	}
	return result, directCookies(cookies), nil
}
func (d *directTransport) clearLibrary() {
	d.playlists = map[string]bool{}
	d.playlistCounts = nil
	d.countValidated = nil
	d.pageID, d.pageIDs, d.pageDaily = "", nil, nil
	d.coverIDs = map[string]string{}
	d.covers = map[string]directCover{}
	d.trackArtwork = nil
	d.trackArtworkOrder = nil
	d.daily = nil
	d.dailyUntil = time.Time{}
}
func (d *directTransport) logout() error {
	d.saved.UserID = ""
	d.saved.Nickname = ""
	d.saved.Cookies = nil
	d.verified = false
	d.qr = directQR{}
	d.clearLibrary()
	return d.persist()
}
func (d *directTransport) verify(ctx context.Context, jar map[string]string) error {
	result, cookies, e := d.call(ctx, "/api/w/nuser/account/get", map[string]any{}, jar, false)
	if e != nil {
		return e
	}
	p := dObject(result["profile"])
	uid := dID(p["userId"])
	if cookies["MUSIC_U"] == "" {
		return dErr(401, "登录已失效")
	}
	if uid == "" {
		// A malformed successful response is not proof that the saved login expired.
		return dErr(503, "暂时无法确认网易云账号")
	}
	old := d.saved
	d.saved.UserID = uid
	d.saved.Cookies = cookies
	d.saved.Nickname = dClip(dText(p["nickname"]), 100)
	if e = d.persist(); e != nil {
		d.saved = old
		return dErr(503, "无法保存本地登录会话")
	}
	if uid != old.UserID {
		d.clearLibrary()
	}
	d.verified = true
	return nil
}
func (d *directTransport) authenticated(ctx context.Context) error {
	if d.saved.Cookies["MUSIC_U"] == "" {
		return dErr(401, "请先扫码登录")
	}
	if !d.verified {
		if e := d.verify(ctx, d.saved.Cookies); e != nil {
			if statusOf(e) == 401 {
				_ = d.logout()
			}
			return e
		}
	}
	return nil
}
func statusOf(e error) int {
	var v directError
	if errors.As(e, &v) {
		return v.status
	}
	return 503
}
func (d *directTransport) accountCall(ctx context.Context, path string, params map[string]any) (map[string]any, error) {
	if e := d.authenticated(ctx); e != nil {
		return nil, e
	}
	v, cookies, e := d.call(ctx, path, params, d.saved.Cookies, false)
	if e != nil {
		if statusOf(e) == 401 {
			_ = d.logout()
		}
		return nil, e
	}
	changed := len(cookies) != len(d.saved.Cookies)
	for k, v := range cookies {
		if d.saved.Cookies[k] != v {
			changed = true
			break
		}
	}
	if changed {
		old := d.saved.Cookies
		d.saved.Cookies = cookies
		if d.persist() != nil {
			d.saved.Cookies = old
			return nil, dErr(503, "无法更新本地会话")
		}
	}
	return v, nil
}
func (d *directTransport) qrView() loginResponse {
	v := loginResponse{SessionID: d.qr.id, Status: d.qr.status}
	if !d.qr.expires.IsZero() {
		left := time.Until(d.qr.expires)
		if left > 0 {
			v.ExpiresIn = int(left.Seconds())
		}
	}
	if d.qr.status == "waiting" || d.qr.status == "authorizing" {
		v.QRURL = "https://music.163.com/login?codekey=" + url.QueryEscape(d.qr.key)
	}
	return v
}
func (d *directTransport) login(ctx context.Context) (loginResponse, error) {
	if d.saved.Cookies["MUSIC_U"] != "" {
		e := d.verify(ctx, d.saved.Cookies)
		if e == nil {
			id, _ := directRandom(24)
			d.qr = directQR{id: id, status: "logged_in"}
			return d.qrView(), nil
		}
		if statusOf(e) != 401 {
			return loginResponse{}, e
		}
		_ = d.logout()
	}
	if (d.qr.status == "waiting" || d.qr.status == "authorizing") && time.Now().Before(d.qr.expires) {
		return d.qrView(), nil
	}
	if e := d.persist(); e != nil {
		return loginResponse{}, dErr(503, "无法保存本地会话")
	}
	v, _, e := d.call(ctx, "/api/login/qrcode/unikey", map[string]any{"type": 3}, nil, false)
	if e != nil {
		return loginResponse{}, e
	}
	key := dText(v["unikey"])
	if len(key) < 1 || len(key) > 256 || strings.ContainsAny(key, "\r\n\t ") {
		return loginResponse{}, dErr(503, "二维码暂不可用")
	}
	id, e := directRandom(24)
	if e != nil {
		return loginResponse{}, dErr(503, "二维码暂不可用")
	}
	d.qr = directQR{id: id, key: key, expires: time.Now().Add(directQRLife), status: "waiting"}
	return d.qrView(), nil
}
func (d *directTransport) poll(ctx context.Context, id string) (loginResponse, error) {
	if id == "" || id != d.qr.id {
		return loginResponse{}, dErr(404, "未知扫码会话")
	}
	if d.qr.status == "logged_in" || d.qr.status == "expired" {
		return d.qrView(), nil
	}
	if time.Now().After(d.qr.expires) {
		d.qr.status = "expired"
		d.qr.key = ""
		return d.qrView(), nil
	}
	if time.Since(d.qr.checked) < 2*time.Second {
		return d.qrView(), nil
	}
	d.qr.checked = time.Now()
	v, cookies, e := d.call(ctx, "/api/login/qrcode/client/login", map[string]any{"key": d.qr.key, "type": 3}, nil, true)
	if e != nil {
		return loginResponse{}, e
	}
	switch dCode(v) {
	case 800:
		d.qr.status = "expired"
		d.qr.key = ""
	case 801:
		d.qr.status = "waiting"
	case 802:
		d.qr.status = "authorizing"
	case 803:
		if e = d.verify(ctx, cookies); e != nil {
			return loginResponse{}, e
		}
		d.qr.status = "logged_in"
		d.qr.key = ""
	default:
		return loginResponse{}, dErr(503, "扫码暂未完成，请在官方客户端确认")
	}
	return d.qrView(), nil
}
func (d *directTransport) providerList(ctx context.Context) providersResponse {
	status, reason := "configured", "面板直连（非官方第三方协议）；支持在线播放"
	if d.saved.Cookies["MUSIC_U"] != "" {
		if err := d.authenticated(ctx); err == nil {
			status = "logged_in"
		} else {
			switch statusOf(err) {
			case 401:
				status, reason = "unauthorized", "登录已失效，请重新扫码"
			case 403:
				status, reason = "verification_required", "请在网易云官方客户端完成安全验证，再重试"
			default:
				status, reason = "restoring", "正在恢复已有登录状态，网络暂不可达时将自动重试"
			}
		}
	} else if (d.qr.status == "waiting" || d.qr.status == "authorizing") && time.Now().Before(d.qr.expires) {
		status = d.qr.status
	}
	return providersResponse{Providers: []descriptor{{ID: "netease", Name: "网易云音乐", Available: true, Status: status, Capabilities: capabilities{Login: true, Playlists: true, Standalone: true, Playback: true}, Reason: reason}}}
}
func directImage(v any) string {
	s := dText(v)
	if len(s) < 1 || len(s) > 1024 || strings.ContainsAny(s, "\r\n\t ") {
		return ""
	}
	u, e := url.Parse(s)
	if e != nil || (u.Scheme != "http" && u.Scheme != "https") || u.User != nil || !directCoverHost.MatchString(u.Hostname()) || (u.Port() != "" && u.Port() != "443") || !directCoverPath.MatchString(u.Path) || u.RawPath != "" {
		return ""
	}
	u.Scheme = "https"
	u.Host = u.Hostname()
	u.RawQuery = "param=160y160"
	u.Fragment = ""
	return u.String()
}
func directMapTrack(v any) directTrack {
	m := dObject(v)
	id := dID(m["id"])
	if id == "" {
		return directTrack{}
	}
	album := dObject(m["al"])
	if album == nil {
		album = dObject(m["album"])
	}
	artists := dArray(m["ar"])
	if artists == nil {
		artists = dArray(m["artists"])
	}
	names := []string{}
	for _, a := range artists {
		if name := dText(dObject(a)["name"]); name != "" {
			names = append(names, name)
		}
	}
	duration := dNum(m["dt"])
	if duration <= 0 {
		duration = dNum(m["duration"])
	}
	image := directImage(album["picUrl"])
	if image == "" {
		image = directImage(m["coverImgUrl"])
	}
	yes := true
	return directTrack{item: track{Provider: "netease", ID: id, Title: dClip(dText(m["name"]), 160), Artist: dClip(strings.Join(names, " / "), 160), Duration: duration, PlaybackAvailable: &yes}, image: image}
}
func (d *directTransport) coverPath(id string) string {
	if old := d.coverIDs[id]; old != "" {
		return "covers?id=" + old
	}
	if len(d.coverIDs) >= 128 {
		return ""
	}
	opaque, e := directRandom(24)
	if e != nil {
		return ""
	}
	d.coverIDs[id] = opaque
	d.covers[opaque] = directCover{playlist: id}
	return "covers?id=" + opaque
}
func (d *directTransport) list(ctx context.Context) (playlistsResponse, error) {
	if e := d.authenticated(ctx); e != nil {
		return playlistsResponse{}, e
	}
	v, e := d.accountCall(ctx, "/api/user/playlist", map[string]any{"uid": d.saved.UserID, "limit": 100, "offset": 0, "includeVideo": false})
	if e != nil {
		return playlistsResponse{}, e
	}
	// Explicit library reload revalidates first-track artwork even inside the TTL.
	d.dailyUntil = time.Time{}
	for id, cover := range d.covers {
		cover.until = time.Time{}
		d.covers[id] = cover
	}
	unknown := false
	items := []playlistWire{{CountKnown: &unknown, ID: directDailyID, Name: "每日推荐", Type: "daily", Count: d.playlistCounts[directDailyID], CoverPath: d.coverPath(directDailyID)}}
	seen := map[string]bool{directDailyID: true}
	counts := map[string]int{}
	if n, ok := d.playlistCounts[directDailyID]; ok {
		counts[directDailyID] = n
	}
	for _, v := range dArray(v["playlist"]) {
		m := dObject(v)
		id := dID(m["id"])
		if id == "" || seen[id] {
			continue
		}
		seen[id] = true
		counts[id] = max(0, int(dNum(m["trackCount"])))
		items = append(items, playlistWire{CountKnown: &unknown, ID: id, Name: dClip(dText(m["name"]), 160), Count: int(dNum(m["trackCount"])), Type: "playlist", CoverPath: d.coverPath(id)})
	}
	d.playlists = seen
	d.playlistCounts = counts
	d.countValidated = map[string]bool{}
	d.pageID, d.pageIDs, d.pageDaily = "", nil, nil
	partial, _ := v["more"].(bool)
	return playlistsResponse{Playlists: items, Nickname: d.saved.Nickname, Partial: partial}, nil
}
func (d *directTransport) tracks(ctx context.Context, id string, limit int) ([]directTrack, error) {
	return d.trackPage(ctx, id, 0, limit, false, false)
}
func (d *directTransport) trackPage(ctx context.Context, id string, offset, limit int, paged, reuse bool) ([]directTrack, error) {
	if !d.playlists[id] {
		return nil, dErr(404, "未知歌单")
	}
	if paged && reuse {
		if d.pageID != id {
			return nil, dErr(409, "歌单已切换，请重新打开")
		}
		if id == directDailyID {
			return d.pageDaily[min(offset, len(d.pageDaily)):min(offset+limit, len(d.pageDaily))], nil
		}
		return d.trackDetails(ctx, d.pageIDs[min(offset, len(d.pageIDs)):min(offset+limit, len(d.pageIDs))], map[string]directTrack{})
	}
	if id == directDailyID {
		if time.Now().Before(d.dailyUntil) {
			if paged {
				d.pageID, d.pageDaily, d.pageTotal = id, append([]directTrack(nil), d.daily...), d.playlistCounts[id]
				return d.pageDaily[:min(limit, len(d.pageDaily))], nil
			}
			return d.daily, nil
		}
		v, e := d.accountCall(ctx, "/api/v3/discovery/recommend/songs", map[string]any{})
		if e != nil {
			return nil, e
		}
		out := []directTrack{}
		songs := dArray(dObject(v["data"])["dailySongs"])
		d.playlistCounts[directDailyID] = len(songs)
		d.countValidated[directDailyID] = true
		for _, v := range songs {
			if x := directMapTrack(v); x.item.ID != "" {
				out = append(out, x)
			}
		}
		d.daily = out
		d.dailyUntil = time.Now().Add(5 * time.Minute)
		if paged {
			d.pageID, d.pageDaily, d.pageTotal = id, append([]directTrack(nil), out...), d.playlistCounts[id]
			return d.pageDaily[:min(limit, len(d.pageDaily))], nil
		}
		return out, nil
	}
	if !directDigits.MatchString(id) {
		return nil, dErr(404, "未知歌单")
	}
	v, e := d.accountCall(ctx, "/api/v6/playlist/detail", map[string]any{"id": id, "n": maxPlaylistTracks, "s": 0})
	if e != nil {
		return nil, e
	}
	p := dObject(v["playlist"])
	if p == nil {
		return nil, dErr(404, "歌单暂不可用")
	}
	known := map[string]directTrack{}
	out := []directTrack{}
	for _, item := range dArray(p["tracks"]) {
		x := directMapTrack(item)
		if x.item.ID != "" {
			known[x.item.ID] = x
			out = append(out, x)
		}
	}
	ids := []string{}
	seen := map[string]bool{}
	for _, v := range dArray(p["trackIds"]) {
		id := dID(dObject(v)["id"])
		if id != "" && !seen[id] {
			ids = append(ids, id)
			seen[id] = true
		}
	}
	if len(ids) == 0 {
		for _, x := range out {
			if !seen[x.item.ID] {
				ids = append(ids, x.item.ID)
				seen[x.item.ID] = true
			}
		}
	}
	// Some provider detail responses report trackCount below the actual ID
	// list. Reconcile all observed metadata; preserve a larger reported total
	// when the returned ID list is only partial. Do this for cover HEAD too.
	reported := d.playlistCounts[id]
	if p["trackCount"] != nil {
		reported = max(0, int(dNum(p["trackCount"])))
	}
	d.playlistCounts[id] = max(reported, len(ids), len(known))
	d.countValidated[id] = true
	if paged {
		d.pageID, d.pageIDs, d.pageTotal = id, ids, d.playlistCounts[id]
	}
	return d.trackDetails(ctx, ids[:min(limit, len(ids))], known)
}
func (d *directTransport) trackDetails(ctx context.Context, ids []string, known map[string]directTrack) ([]directTrack, error) {
	missing := []map[string]string{}
	for _, id := range ids {
		if known[id].item.ID == "" {
			missing = append(missing, map[string]string{"id": id})
		}
	}
	if len(missing) > 0 {
		raw, _ := json.Marshal(missing)
		detail, e := d.accountCall(ctx, "/api/v3/song/detail", map[string]any{"c": string(raw)})
		if e != nil {
			return nil, e
		}
		for _, v := range dArray(detail["songs"]) {
			x := directMapTrack(v)
			if x.item.ID != "" {
				known[x.item.ID] = x
			}
		}
	}
	out := []directTrack{}
	for _, id := range ids {
		if x := known[id]; x.item.ID != "" {
			out = append(out, x)
		}
	}
	return out, nil
}

// Keep track-art tokens separate from the ordinary playlist-cover registry.
// Tokens are derived from normalized artwork metadata, never a playable URL.
func (d *directTransport) trackCoverPath(image string) string {
	if image == "" {
		return ""
	}
	version := directImageVersion(image)
	id := directTrackArtPrefix + version[1:65]
	if d.trackArtwork == nil {
		d.trackArtwork = make(map[string]string)
	}
	if _, exists := d.trackArtwork[id]; !exists {
		if len(d.trackArtworkOrder) >= directTrackArtLimit {
			delete(d.trackArtwork, d.trackArtworkOrder[0])
			d.trackArtworkOrder = d.trackArtworkOrder[1:]
		}
		d.trackArtwork[id] = image
		d.trackArtworkOrder = append(d.trackArtworkOrder, id)
	}
	return "covers?id=" + id
}
func (d *directTransport) imageFor(ctx context.Context, id string) (string, error) {
	if image := d.trackArtwork[id]; image != "" {
		return image, nil
	}
	cover, ok := d.covers[id]
	if !ok || !d.playlists[cover.playlist] {
		return "", dErr(404, "封面不可用")
	}
	if cover.playlist != directDailyID && time.Now().Before(cover.until) {
		if cover.image == "" {
			return "", dErr(404, "封面不可用")
		}
		return cover.image, nil
	}
	tracks, e := d.tracks(ctx, cover.playlist, 1)
	if e != nil {
		return "", e
	}
	cover.image = ""
	if len(tracks) > 0 {
		cover.image = tracks[0].image
	}
	cover.until = time.Now().Add(5 * time.Minute)
	d.covers[id] = cover
	if cover.image == "" {
		return "", dErr(404, "封面不可用")
	}
	return cover.image, nil
}
func directImageVersion(image string) string {
	sum := sha256.Sum256([]byte(image))
	return `"` + hex.EncodeToString(sum[:]) + `"`
}
func (d *directTransport) fetchImage(ctx context.Context, image string) (string, []byte, error) {
	image = directImage(image)
	if image == "" {
		return "", nil, dErr(404, "封面不可用")
	}
	req, e := http.NewRequestWithContext(ctx, "GET", image, nil)
	if e != nil {
		return "", nil, dErr(404, "封面不可用")
	}
	req.Header.Set("Accept", "image/jpeg,image/png")
	resp, e := d.artwork.RoundTrip(req)
	if e != nil {
		return "", nil, dErr(404, "封面不可用")
	}
	defer resp.Body.Close()
	kind := strings.TrimSpace(strings.ToLower(strings.Split(resp.Header.Get("Content-Type"), ";")[0]))
	// NetEase CDN uses image/jpg for valid JPEG responses.
	if kind == "image/jpg" {
		kind = "image/jpeg"
	}
	if resp.StatusCode != 200 || (kind != "image/jpeg" && kind != "image/png") {
		return "", nil, dErr(404, "封面不可用")
	}
	data, e := io.ReadAll(io.LimitReader(resp.Body, 512*1024+1))
	if e != nil || len(data) > 512*1024 {
		return "", nil, dErr(404, "封面不可用")
	}
	if kind == "image/jpeg" && !bytes.HasPrefix(data, []byte{0xff, 0xd8, 0xff}) || kind == "image/png" && !bytes.HasPrefix(data, []byte{0x89, 'P', 'N', 'G', 13, 10, 26, 10}) {
		return "", nil, dErr(404, "封面不可用")
	}
	return kind, data, nil
}
func directResponse(r *http.Request, status int, kind string, data []byte) *http.Response {
	h := make(http.Header)
	h.Set("Content-Type", kind)
	h.Set("Cache-Control", "no-store")
	h.Set("Content-Length", strconv.Itoa(len(data)))
	length := len(data)
	if r.Method == "HEAD" {
		data = nil
	}
	return &http.Response{StatusCode: status, Status: fmt.Sprintf("%d %s", status, http.StatusText(status)), Header: h, Body: io.NopCloser(bytes.NewReader(data)), ContentLength: int64(length), Request: r}
}
func directJSON(r *http.Request, v any, e error) *http.Response {
	status := 200
	if e != nil {
		status = statusOf(e)
		v = map[string]string{"error": "netease_metadata", "message": e.Error()}
	}
	data, _ := json.Marshal(v)
	return directResponse(r, status, "application/json", data)
}
func (d *directTransport) RoundTrip(r *http.Request) (*http.Response, error) {
	if r.Body != nil {
		defer r.Body.Close()
	}
	if r.URL.Scheme != "https" || r.URL.Host != directHost || r.URL.User != nil || r.URL.RawPath != "" || r.URL.Fragment != "" || r.URL.Opaque != "" {
		return directJSON(r, nil, dErr(404, "无效的本地接口")), nil
	}
	ctx := r.Context()
	path := r.URL.Path
	method := r.Method
	if path == "/covers" && (method == "GET" || method == "HEAD") {
		q, e := url.ParseQuery(r.URL.RawQuery)
		if e != nil || len(q) != 1 || len(q["id"]) != 1 || !validID(q.Get("id")) {
			return directJSON(r, nil, dErr(400, "无效封面编号")), nil
		}
		d.mu.Lock()
		image, e := d.imageFor(ctx, q.Get("id"))
		coverPlaylist := d.covers[q.Get("id")].playlist
		count := d.playlistCounts[coverPlaylist]
		countOK := d.countValidated[coverPlaylist]
		d.mu.Unlock()
		if e != nil {
			resp := directJSON(r, nil, e)
			if method == "HEAD" && countOK {
				resp.Header.Set("X-Playlist-Count", strconv.Itoa(count))
			}
			return resp, nil
		}
		version := directImageVersion(image)
		// HEAD revalidates the image identity from metadata, without hitting the artwork CDN.
		if method == "HEAD" {
			resp := directResponse(r, 200, "application/octet-stream", nil)
			if countOK {
				resp.Header.Set("X-Playlist-Count", strconv.Itoa(count))
			}
			resp.Header.Set("ETag", version)
			return resp, nil
		}
		kind, data, e := d.fetchImage(ctx, image)
		if e != nil {
			return directJSON(r, nil, e), nil
		}
		d.mu.Lock()
		_, stillValid := d.covers[q.Get("id")]
		stillValid = stillValid || d.trackArtwork[q.Get("id")] != ""
		d.mu.Unlock()
		if !stillValid {
			return directJSON(r, nil, dErr(404, "封面不可用")), nil
		}
		resp := directResponse(r, 200, kind, data)
		resp.Header.Set("ETag", version)
		return resp, nil
	}
	if path == "/playback/resolve" && method == "POST" {
		q, e := url.ParseQuery(r.URL.RawQuery)
		if e != nil || len(q) != 1 || len(q["id"]) != 1 || !directDigits.MatchString(q.Get("id")) {
			return directJSON(r, nil, dErr(400, "无效曲目编号")), nil
		}
		d.mu.Lock()
		source, e := d.resolveAudio(ctx, q.Get("id"))
		d.mu.Unlock()
		return directJSON(r, source, e), nil
	}
	if r.URL.RawQuery != "" {
		return directJSON(r, nil, dErr(400, "无效的本地接口")), nil
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	var value any
	var e error
	switch {
	case method == "GET" && path == "/providers":
		value = d.providerList(ctx)
	case method == "POST" && path == "/providers/netease/login":
		value, e = d.login(ctx)
	case method == "GET" && strings.HasPrefix(path, "/providers/netease/login/"):
		value, e = d.poll(ctx, strings.TrimPrefix(path, "/providers/netease/login/"))
	case method == "POST" && path == "/providers/netease/logout":
		e = d.logout()
		value = map[string]string{"status": "signed_out"}
	case method == "GET" && path == "/providers/netease/playlists":
		value, e = d.list(ctx)
	case method == "GET" && strings.HasPrefix(path, "/providers/netease/playlists/"):
		parts := strings.Split(strings.TrimPrefix(path, "/providers/netease/playlists/"), "/")
		if len(parts) < 2 || len(parts) > 3 || parts[1] != "tracks" || !validID(parts[0]) {
			e = dErr(404, "无此元数据接口")
			break
		}
		id, offset := parts[0], 0
		if len(parts) == 3 {
			var err error
			offset, err = strconv.Atoi(parts[2])
			if err != nil || offset < 0 || offset%maxPlaylistTracks != 0 {
				e = dErr(400, "无效页码")
				break
			}
		}
		var raw []directTrack
		raw, e = d.trackPage(ctx, id, offset, maxPlaylistTracks, true, len(parts) == 3)
		if e != nil {
			break
		}
		out := []track{}
		paths := map[string]string{}
		for _, x := range raw {
			out = append(out, x.item)
			if path := d.trackCoverPath(x.image); path != "" {
				paths[x.item.ID] = path
			}
		}
		total := max(d.pageTotal, len(out)+offset)
		available := len(d.pageIDs)
		if id == directDailyID {
			available = len(d.pageDaily)
		}
		value = tracksResponse{Tracks: out, CoverPaths: paths, Total: &total, Offset: offset, HasMore: offset+maxPlaylistTracks < available}

	default:
		e = dErr(404, "无此元数据接口")
	}
	return directJSON(r, value, e), nil
}
