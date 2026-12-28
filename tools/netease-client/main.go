package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"io"
	"log"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unicode/utf8"
)

const defaultDir = "/tmp/panel-client"

type state struct {
	Provider            string        `json:"provider"`
	Status              string        `json:"status"`
	Message             string        `json:"message,omitempty"`
	QRURL               string        `json:"qr_url,omitempty"`
	Nickname            string        `json:"nickname,omitempty"`
	Providers           []descriptor  `json:"providers"`
	Capabilities        capabilities  `json:"capabilities"`
	PlaybackReady       bool          `json:"playback_ready"`
	PlaybackReason      string        `json:"playback_reason,omitempty"`
	Playback            playbackState `json:"playback"`
	CurrentCoverFile    string        `json:"current_cover_file,omitempty"`
	CurrentCoverTrackID string        `json:"current_cover_track_id,omitempty"`
	Playlists           []playlist    `json:"playlists"`
	Tracks              []track       `json:"tracks"`
	Selected            *playlist     `json:"selected_playlist,omitempty"`
	TrackOffset         int           `json:"track_offset"`
	TracksLoaded        int           `json:"tracks_loaded"`
	TracksTotal         int           `json:"tracks_total"`
	TracksHasMore       bool          `json:"tracks_has_more"`
	TracksHasPrevious   bool          `json:"tracks_has_previous"`
	EventAck            uint64        `json:"event_ack"`
}
type event struct {
	ID       uint64 `json:"id"`
	Provider string `json:"provider,omitempty"`
	Action   string `json:"action"`
	Resource string `json:"resource,omitempty"`
}
type bridge struct {
	g                                                         *gateway
	s                                                         state
	loginID                                                   string
	loginUntil                                                time.Time
	last                                                      []byte
	dir                                                       string
	lastWrite                                                 time.Time
	coverCancel                                               context.CancelFunc
	coverJobs                                                 []coverJob
	coverSlot                                                 chan struct{}
	coverResults                                              <-chan coverResult
	coverPollAt                                               time.Time
	dailyCoverJob                                             *coverJob
	dailyCoverAt                                              time.Time
	currentCoverTrackID, currentCoverOpaque, currentCoverPath string
	currentCoverJob                                           *coverJob
	stream                                                    *audioStream
	player                                                    *audioPlayer
	queue                                                     []track
	queueAt                                                   int
	playerStarter                                             func(string) (*audioPlayer, error)
}

func blank(provider string, providers []descriptor, ack uint64) state {
	return state{Provider: provider, Status: "unconfigured", Providers: providers, Playback: playbackState{Status: "idle"}, Playlists: []playlist{}, Tracks: []track{}, EventAck: ack}
}
func clip(s string, max int) string {
	s = strings.Map(func(r rune) rune {
		if r < 32 || r == 127 {
			return ' '
		}
		return r
	}, s)
	if len(s) <= max {
		return s
	}
	s = s[:max]
	for !utf8.ValidString(s) {
		s = s[:len(s)-1]
	}
	return s
}
func (b *bridge) descriptor() (descriptor, bool) {
	for _, d := range b.s.Providers {
		if d.ID == b.s.Provider {
			return d, true
		}
	}
	return descriptor{}, false
}
func (b *bridge) applyDescriptor(d descriptor) {
	b.s.Capabilities = d.Capabilities
	b.s.PlaybackReady = d.Available && d.Capabilities.Playback && b.s.Status == "logged_in"
	b.s.PlaybackReason = ""
	if !d.Capabilities.Playback {
		b.s.PlaybackReason = "当前音乐源不支持在线播放"
	} else if !d.Available {
		b.s.PlaybackReason = clip(d.Reason, 240)
	} else if b.s.Status != "logged_in" {
		switch b.s.Status {
		case "restoring":
			b.s.PlaybackReason = "正在恢复登录状态"
		case "disconnected", "error":
			b.s.PlaybackReason = "连接恢复后可在线播放"
		case "verification_required":
			b.s.PlaybackReason = "请在官方客户端完成安全验证"
		default:
			b.s.PlaybackReason = "登录后可在线播放"
		}
	}
}
func (b *bridge) fail(err error) {
	// Never use remote error text; a response could contain session details.
	b.cancelCovers()
	b.s.PlaybackReady = false
	b.s.QRURL = ""
	b.loginID = ""
	b.s.Status = "disconnected"
	b.s.Message = "网易云音乐服务暂不可达，请检查网络"
	var a apiError
	if errors.As(err, &a) {
		b.s.Status = "error"
		b.s.Message = "网易云音乐请求失败，请稍后重试"
		if a.code == 401 || a.code == 403 {
			b.s.Status = "unauthorized"
			b.s.Message = "登录已失效，请重新扫码"
			if a.code == 403 {
				b.s.Status = "verification_required"
				b.s.Message = "请在网易云官方客户端完成安全验证，再重试"
			}
			b.s.Playlists = []playlist{}
			b.s.Tracks = []track{}
			b.s.Selected = nil
			b.s.Nickname = ""
			for i := range b.s.Providers {
				if b.s.Providers[i].ID == b.s.Provider {
					b.s.Providers[i].Status = b.s.Status
				}
			}
			b.stopPlaybackProcess()
			b.queue = nil
			if b.s.Playback.Status != "" && b.s.Playback.Status != "idle" {
				b.s.Playback.Status = "error"
				b.s.Playback.Message = b.s.Message
			}
		}
	}
}
func (b *bridge) fetchProviders() error {
	var v providersResponse
	if err := b.g.call("GET", "providers", &v); err != nil {
		return err
	}
	var out []descriptor
	for _, d := range v.Providers {
		if d.ID != "netease" || len(out) >= 1 {
			continue
		}
		d.Name = clip(d.Name, 180)
		d.Reason = clip(d.Reason, 240)
		d.Capabilities.Standalone = d.Available
		out = append(out, d)
	}
	if len(out) == 0 {
		return apiError{502}
	}
	b.s.Providers = out
	return nil
}
func (b *bridge) account() error {
	var v playlistsResponse
	if err := b.g.call("GET", "providers/"+b.s.Provider+"/playlists", &v); err != nil {
		return err
	}
	out := []playlist{}
	jobs := []coverJob{}
	seen := map[string]bool{}
	// Preserve any real daily entry even if the gateway returns it after many playlists.
	for _, daily := range []bool{true, false} {
		for _, item := range v.Playlists {
			isDaily := b.s.Provider == "netease" && item.Type == "daily"
			if daily != isDaily || !validID(item.ID) || seen[item.ID] || len(out) >= 30 {
				continue
			}
			seen[item.ID] = true
			kind := "playlist"
			if isDaily {
				kind = "daily"
			}
			count := item.Count
			if count < 0 {
				count = 0
			}
			out = append(out, playlist{ID: item.ID, Name: clip(item.Name, 200), Count: count, CountKnown: item.CountKnown == nil || *item.CountKnown, Type: kind})
			if opaque, ok := coverID(item.CoverPath); ok {
				jobs = append(jobs, coverJob{playlistID: item.ID, opaque: opaque})
			}
		}
	}
	b.s.Playlists = out
	b.s.Nickname = clip(v.Nickname, 160)
	b.s.Status = "logged_in"
	b.queueCovers(jobs)
	for i := range b.s.Providers {
		if b.s.Providers[i].ID == b.s.Provider {
			b.s.Providers[i].Status = "logged_in"
		}
	}
	b.s.QRURL = ""
	b.loginID = ""
	b.s.Message = ""
	if v.Partial {
		b.s.Message = "部分歌单暂不可用"
	}
	if d, ok := b.descriptor(); ok {
		b.applyDescriptor(d)
	}
	return nil
}
func (b *bridge) choose(id string) {
	if !validID(id) {
		return
	}
	found := false
	for _, d := range b.s.Providers {
		if d.ID == id {
			found = true
			break
		}
	}
	if !found {
		if id == "netease" && b.s.Provider == id {
			// The native UI may open this source before the first provider response.
			b.s.Status = "restoring"
			b.s.Message = "正在连接网易云音乐…"
			b.refresh()
			return
		}
		b.s.Message = "未知音乐源"
		return
	}
	if id == b.s.Provider {
		if b.loginID != "" && (b.s.Status == "waiting" || b.s.Status == "authorizing") {
			return
		}
		switch b.s.Status {
		case "restoring", "disconnected", "error", "verification_required":
			// Retry immediately rather than displaying a stale provider status.
			b.refresh()
			return
		}
		// Re-entering the same source from the UI reloads the library but keeps
		// the current queue and playback (the bridge owns both).
		saved := b.s.Playback
		queue, at := b.queue, b.queueAt
		b.cancelCovers()
		b.loginID = ""
		b.s = blank(id, b.s.Providers, b.s.EventAck)
		b.s.Playback, b.queue, b.queueAt = saved, queue, at
		b.syncAccount()
		return
	}
	b.resetPlayback()
	b.cancelCovers()
	b.loginID = ""
	b.s = blank(id, b.s.Providers, b.s.EventAck)
	b.syncAccount()
}
func (b *bridge) syncAccount() {
	d, ok := b.descriptor()
	if !ok {
		b.s.Status = "restoring"
		b.s.Message = "正在连接网易云音乐…"
		b.s.PlaybackReady = false
		return
	}
	if !d.Available {
		b.s.Status = "disconnected"
		b.s.Message = clip(d.Reason, 240)
		b.applyDescriptor(d)
		return
	}
	switch d.Status {
	case "logged_in", "ready":
		if err := b.account(); err != nil {
			b.fail(err)
		}
		return
	case "unconfigured", "configured", "signed_out", "unauthorized", "waiting", "authorizing":
		// The active QR flow is kept by refresh. If the bridge no longer has
		// its QR session, these last two states mean no saved account exists;
		// an explicit scan tap can resume the existing unexpired QR.
		b.resetPlayback()
		b.cancelCovers()
		b.s = blank(b.s.Provider, b.s.Providers, b.s.EventAck)
		b.s.Message = "请先登录音乐服务"
		if d.Status == "unauthorized" {
			b.s.Status = "unauthorized"
			b.s.Message = "登录已失效，请重新扫码"
		}
	case "verification_required":
		b.s.Status = "verification_required"
		b.s.Message = "请在网易云官方客户端完成安全验证，再重试"
	case "disconnected", "error":
		b.s.Status = d.Status
		b.s.Message = "网易云音乐服务暂不可达，请重试"
	default:
		b.s.Status = "restoring"
		b.s.Message = "正在恢复已有登录状态，请稍候…"
	}
	b.s.QRURL = ""
	b.loginID = ""
	b.applyDescriptor(d)
}
func (b *bridge) loginUpdate(v loginResponse) {
	switch v.Status {
	case "logged_in":
		if err := b.account(); err != nil {
			b.fail(err)
		}
	case "waiting", "authorizing":
		if !validID(v.SessionID) {
			b.fail(apiError{502})
			return
		}
		b.loginID = v.SessionID
		if v.ExpiresIn > 0 && v.ExpiresIn <= 3600 {
			candidate := time.Now().Add(time.Duration(v.ExpiresIn) * time.Second)
			if b.loginUntil.IsZero() || candidate.Before(b.loginUntil) {
				b.loginUntil = candidate
			}
		} else if b.loginUntil.IsZero() {
			b.loginUntil = time.Now().Add(5 * time.Minute)
		}
		if v.QRURL != "" {
			u, e := url.Parse(v.QRURL)
			if e != nil || u.Scheme != "https" || u.Host != "music.163.com" || u.Path != "/login" || u.User != nil || u.Fragment != "" || len(v.QRURL) > 3000 {
				b.fail(apiError{502})
				return
			}
			q, err := url.ParseQuery(u.RawQuery)
			if err != nil || len(q) != 1 || len(q["codekey"]) != 1 || q.Get("codekey") == "" {
				b.fail(apiError{502})
				return
			}
			b.s.QRURL = v.QRURL
		}
		b.s.Status = v.Status
		b.s.Message = "请用网易云音乐扫码，并在手机确认"
	default:
		b.loginID = ""
		b.s.QRURL = ""
		b.resetPlayback()
		b.s.Status = "unconfigured"
		b.s.Message = "登录已结束，请重新扫码"
	}
}
func (b *bridge) login() {
	if b.s.Provider != "netease" {
		b.syncAccount()
		return
	}
	switch b.s.Status {
	case "unconfigured", "unauthorized", "waiting", "authorizing":
	default:
		// A stale login tap during boot/reconnect must not replace a saved session.
		b.refresh()
		if b.s.Status != "unconfigured" && b.s.Status != "unauthorized" {
			return
		}
	}
	var v loginResponse
	if err := b.g.call("POST", "providers/netease/login", &v); err != nil {
		b.fail(err)
		return
	}
	b.loginUntil = time.Time{}
	b.loginUpdate(v)
}
func (b *bridge) pollLogin() {
	if b.loginID == "" {
		return
	}
	if time.Now().After(b.loginUntil) {
		b.loginID = ""
		b.s.Status = "unconfigured"
		b.s.QRURL = ""
		b.s.Message = "二维码已过期，请重新登录"
		return
	}
	var v loginResponse
	if err := b.g.call("GET", "providers/netease/login/"+b.loginID, &v); err != nil {
		b.loginID = ""
		b.fail(err)
		return
	}
	if v.SessionID == "" {
		v.SessionID = b.loginID
	}
	b.loginUpdate(v)
}
func (b *bridge) loadPlaylist(id string) { b.loadPlaylistPage(id, 0, false) }
func (b *bridge) loadPlaylistPage(id string, offset int, reuse bool) {
	if b.s.Status != "logged_in" || !validID(id) {
		return
	}
	var selected *playlist
	for _, p := range b.s.Playlists {
		if p.ID == id {
			v := p
			selected = &v
			break
		}
	}
	if selected == nil {
		return
	}
	var v tracksResponse
	path := "providers/" + b.s.Provider + "/playlists/" + id + "/tracks"
	if reuse {
		path += "/" + strconv.Itoa(offset)
	}
	if err := b.g.call("GET", path, &v); err != nil {
		if reuse {
			b.s.Message = "无法加载歌单这一页，请重新打开歌单"
			return
		}
		b.fail(err)
		return
	}
	out := []track{}
	for _, t := range v.Tracks {
		if !validID(t.ID) || t.Provider != "" && t.Provider != b.s.Provider || len(out) >= maxPlaylistTracks {
			continue
		}
		t.Provider = b.s.Provider
		t.Title = clip(t.Title, 180)
		t.Artist = clip(t.Artist, 160)
		if opaque, ok := coverID(v.CoverPaths[t.ID]); ok && trackCoverTag(opaque) != "" {
			t.coverOpaque = opaque
		}
		if t.PlaybackAvailable == nil {
			available := true
			t.PlaybackAvailable = &available
		}
		out = append(out, t)
	}
	if v.Total != nil {
		selected.Count = max(*v.Total, offset+len(out))
		selected.CountKnown = true
	} else {
		selected.Count = max(selected.Count, len(out))
	}
	for i := range b.s.Playlists {
		if b.s.Playlists[i].ID == id {
			b.s.Playlists[i].Count = selected.Count
			b.s.Playlists[i].CountKnown = selected.CountKnown
			break
		}
	}
	b.s.Selected = selected
	b.s.Tracks = out
	b.s.TrackOffset = offset
	b.s.TracksLoaded = len(out)
	b.s.TracksTotal = selected.Count
	b.s.TracksHasMore = v.HasMore
	b.s.TracksHasPrevious = offset > 0
	b.s.Message = ""
	if !v.HasMore && offset+len(out) < selected.Count {
		b.s.Message = "部分曲目元数据不可用"
	}
}
func (b *bridge) handle(e event) {
	// Ack even invalid or failed events so the UI can leave its pending state.
	defer func() { b.s.EventAck = e.ID }()
	switch e.Action {
	case "provider", "select_provider", "login", "logout", "playlist", "playlist_more", "playlist_prev":
		b.cancelCovers()
		defer b.resumeCovers()
	}
	if e.Action == "provider" || e.Action == "select_provider" {
		b.choose(e.Resource)
		return
	}
	if e.Provider != "" && e.Provider != b.s.Provider && e.Action != "stop" {
		b.s.Message = "音乐源已切换，请重试"
		return
	}
	switch e.Action {
	case "login":
		b.login()
	case "logout":
		if b.s.Provider == "netease" {
			if err := b.g.call("POST", "providers/netease/logout", nil); err != nil {
				b.fail(err)
				return
			}
			b.cancelCovers()
			b.loginID = ""
			b.resetPlayback()
			b.s = blank(b.s.Provider, b.s.Providers, b.s.EventAck)
			b.s.Message = "账号已退出"
			for i := range b.s.Providers {
				if b.s.Providers[i].ID == b.s.Provider {
					b.s.Providers[i].Status = "signed_out"
				}
			}
			if d, ok := b.descriptor(); ok {
				b.applyDescriptor(d)
			}
		}
	case "playlist":
		b.loadPlaylist(e.Resource)
	case "playlist_more", "playlist_prev":
		if b.s.Selected == nil || b.s.Selected.ID != e.Resource {
			return
		}
		if e.Action == "playlist_more" && b.s.TracksHasMore {
			b.loadPlaylistPage(e.Resource, b.s.TrackOffset+maxPlaylistTracks, true)
		}
		if e.Action == "playlist_prev" && b.s.TracksHasPrevious {
			b.loadPlaylistPage(e.Resource, max(0, b.s.TrackOffset-maxPlaylistTracks), true)
		}
	case "play":
		b.playTrack(e.Resource)
	case "toggle":
		b.togglePlayback()
	case "next":
		b.stepPlayback(1)
	case "previous":
		b.stepPlayback(-1)
	case "stop":
		b.stopPlayback()
		b.s.Message = ""
	}
}
func (b *bridge) refresh() {
	b.cancelCovers()
	defer b.resumeCovers()
	prior := b.s.Status
	if err := b.fetchProviders(); err != nil {
		b.fail(err)
		return
	}
	if b.loginID != "" && (prior == "waiting" || prior == "authorizing") {
		return
	}
	if d, ok := b.descriptor(); ok && d.Available && (d.Status == "logged_in" || d.Status == "ready") && prior == "logged_in" {
		b.applyDescriptor(d)
		return
	}
	b.syncAccount()
}

func refreshInterval(status string) time.Duration {
	switch status {
	case "restoring", "disconnected", "error":
		return 5 * time.Second
	default:
		return 30 * time.Second
	}
}
func readEvent(dir string) event {
	f, err := os.Open(filepath.Join(dir, "event.json"))
	if err != nil {
		return event{}
	}
	defer f.Close()
	var v event
	d := json.NewDecoder(io.LimitReader(f, 8193))
	if d.Decode(&v) != nil || len(v.Resource) > 512 || d.Decode(new(any)) != io.EOF {
		return event{}
	}
	return v
}
func (b *bridge) publish() error {
	b.syncCurrentCover()
	snapshot := b.s
	body, err := json.Marshal(snapshot)
	for err == nil && len(body) >= 64000 && (len(snapshot.Tracks) > 0 || len(snapshot.Playlists) > 0) {
		if len(snapshot.Tracks) > 0 {
			snapshot.Tracks = snapshot.Tracks[:len(snapshot.Tracks)-1]
			snapshot.TracksLoaded = len(snapshot.Tracks)
		} else {
			snapshot.Playlists = snapshot.Playlists[:len(snapshot.Playlists)-1]
		}
		body, err = json.Marshal(snapshot)
	}
	if err != nil || len(body) >= 64000 {
		return errors.New("state too large")
	}
	path := filepath.Join(b.dir, "state.json")
	if bytes.Equal(body, b.last) {
		if time.Since(b.lastWrite) >= 5*time.Second {
			now := time.Now()
			if err := os.Chtimes(path, now, now); err == nil {
				b.lastWrite = now
				return nil
			}
		} else {
			return nil
		}
	}
	f, err := os.CreateTemp(b.dir, ".state-")
	if err != nil {
		return err
	}
	name := f.Name()
	defer os.Remove(name)
	if _, err = f.Write(body); err != nil {
		f.Close()
		return err
	}
	if err = f.Close(); err != nil {
		return err
	}
	if err = os.Rename(name, path); err != nil {
		return err
	}
	b.last = body
	b.lastWrite = time.Now()
	return nil
}
func run(ctx context.Context, c config, dir string) error {
	if err := os.MkdirAll(dir, 0700); err != nil {
		return err
	}
	lock, err := os.OpenFile(filepath.Join(dir, "netease.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		return errors.New("another metadata client is running")
	}
	g, err := createGateway(c)
	if err != nil {
		return err
	}
	b := bridge{g: g, dir: dir, s: blank("netease", nil, 0)}
	if stream, streamErr := newAudioStream(g); streamErr == nil {
		b.stream = stream
		defer stream.close()
	} else {
		log.Print("loopback audio stream unavailable; playback will report an error")
	}
	defer b.cancelCovers()
	defer b.resetPlayback()
	lastEvent := readEvent(dir).ID
	b.s.EventAck = lastEvent
	b.s.Status = "restoring"
	b.s.Message = "正在连接网易云音乐…"
	_ = b.publish()
	b.refresh()
	_ = b.publish()
	nextRefresh := time.Now().Add(refreshInterval(b.s.Status))
	nextLogin := time.Now()
	ticker := time.NewTicker(250 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			b.resetPlayback()
			b.s.PlaybackReady = false
			b.s.Status = "disconnected"
			b.s.Message = "网易云音乐服务已停止"
			_ = b.publish()
			return nil
		case <-ticker.C:
		}
		e := readEvent(dir)
		if e.ID != 0 && e.ID != lastEvent {
			lastEvent = e.ID
			b.handle(e)
			_ = b.publish()
		}
		b.pollPlayback()
		b.pollCovers()
		now := time.Now()
		if b.loginID != "" && !now.Before(nextLogin) {
			b.pollLogin()
			nextLogin = now.Add(3 * time.Second)
		}
		if !now.Before(nextRefresh) {
			b.refresh()
			nextRefresh = time.Now().Add(refreshInterval(b.s.Status))
		}
		_ = b.publish()
	}
}
func main() {
	runtime.GOMAXPROCS(2)
	debug.SetMemoryLimit(30 << 20)
	debug.SetGCPercent(75)
	configPath := flag.String("config", "/usr/data/panel-client/netease.json", "private direct metadata config")
	dir := flag.String("state-dir", defaultDir, "panel event and state directory")
	probe := flag.Bool("probe", false, "check the direct metadata adapter without starting the bridge")
	flag.Parse()
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer cancel()
	c, err := readConfig(*configPath)
	if err != nil {
		log.Print("direct metadata configuration unavailable; check private config file")
		os.Exit(1)
	}
	if *probe {
		g, err := createGateway(c)
		if err != nil {
			log.Print("direct metadata adapter unavailable")
			os.Exit(1)
		}
		request, err := g.request(ctx, "GET", "providers", nil)
		if err != nil {
			log.Print("direct metadata probe request invalid")
			os.Exit(1)
		}
		response, err := g.api.Do(request)
		if err != nil {
			log.Print("direct metadata probe failed")
			os.Exit(1)
		}
		defer response.Body.Close()
		log.Printf("direct metadata probe HTTP status: %d", response.StatusCode)
		if response.StatusCode != 200 {
			os.Exit(1)
		}
		return
	}
	if err := run(ctx, c, *dir); err != nil {
		log.Print("direct metadata client could not run; check configuration and local state channel")
		os.Exit(1)
	}
}
