package main

// Online playback keeps the NetEase result URL (which can be an HTTPS CDN
// address) in this process.  MPlayer on the device has no TLS support, so a
// tokenized loopback HTTP endpoint streams the audio body to it.  The CDN
// request never carries account cookies and only allow-listed music.126.net
// URLs (and redirects within that list) are fetched.

import (
	"bufio"
	"context"
	"crypto/subtle"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	audioQuoteLimit    = 48 << 20
	audioResolveWindow = 10 * time.Second
	audioQuitGrace     = 800 * time.Millisecond
	audioStreamPrefix  = "/stream/"
	audioStreamSuffix  = ".mp3"
)

var directAudioHost = regexp.MustCompile(`^[a-z0-9](?:[a-z0-9-]{0,30}[a-z0-9])?\.music\.126\.net$`)
var directAudioPath = regexp.MustCompile(`(?i)\.(mp3|m4a|aac|flac|ogg|wav)$`)

// audioSource is the private answer to a track-URL lookup.  It stays inside
// the backend and is never written to state.json.
type audioSource struct {
	URL  string `json:"url"`
	Type string `json:"type,omitempty"`
	Size int64  `json:"size,omitempty"`
}

// playbackState is the UI-facing snapshot.  Status only changes on real
// transitions from the managed MPlayer process or the NetEase request.
type playbackState struct {
	Status     string `json:"status"`
	TrackID    string `json:"track_id,omitempty"`
	Title      string `json:"title,omitempty"`
	Artist     string `json:"artist,omitempty"`
	PlaylistID string `json:"playlist_id,omitempty"`
	DurationMs int64  `json:"duration_ms,omitempty"`
	PositionMs *int64 `json:"position_ms,omitempty"` // actual local MPlayer sample
	Message    string `json:"message,omitempty"`
}

type audioOpener interface {
	openAudio(context.Context, audioSource) (*http.Response, error)
}

func directAudioURL(s string) string {
	if len(s) < 1 || len(s) > 2048 || strings.ContainsAny(s, "\r\n\t ") {
		return ""
	}
	u, err := url.Parse(s)
	if err != nil || (u.Scheme != "http" && u.Scheme != "https") || u.User != nil ||
		u.Opaque != "" || u.RawPath != "" || u.Fragment != "" || u.Host == "" {
		return ""
	}
	if !directAudioHost.MatchString(strings.ToLower(u.Hostname())) {
		return ""
	}
	if port := u.Port(); port != "" &&
		!((u.Scheme == "http" && port == "80") || (u.Scheme == "https" && port == "443")) {
		return ""
	}
	if !directAudioPath.MatchString(u.Path) || len(u.RawQuery) > 1024 {
		return ""
	}
	return u.String()
}

func audioContentTypeOkay(value string) bool {
	base := strings.ToLower(strings.TrimSpace(strings.Split(value, ";")[0]))
	if base == "" {
		return true
	}
	return strings.HasPrefix(base, "audio/") ||
		base == "application/octet-stream" || base == "binary/octet-stream"
}

func directTrialInfo(value any) bool {
	if value == nil {
		return false
	}
	if text, ok := value.(string); ok {
		return text != "" && text != "null"
	}
	if flag, ok := value.(bool); ok {
		return flag
	}
	return true
}

func (d *directTransport) resolveAudio(ctx context.Context, id string) (audioSource, error) {
	if !directDigits.MatchString(id) {
		return audioSource{}, dErr(400, "无效曲目编号")
	}
	// Prefer MP3 at the highest level this MIPS panel is comfortable decoding,
	// then fall back to standard. A freeTrialInfo entry is only a preview
	// segment and must never be treated as playable audio.
	for _, level := range []string{"exhigh", "standard"} {
		value, err := d.accountCall(ctx, "/api/song/enhance/player/url/v1", map[string]any{
			"ids":        "[" + id + "]",
			"level":      level,
			"encodeType": "mp3",
		})
		if err != nil {
			return audioSource{}, err
		}
		for _, raw := range dArray(value["data"]) {
			item := dObject(raw)
			if dID(item["id"]) != id {
				continue
			}
			if directTrialInfo(item["freeTrialInfo"]) || dCode(item) != 200 {
				continue
			}
			source := directAudioURL(dText(item["url"]))
			if source == "" {
				continue
			}
			if parsed, err := url.Parse(source); err == nil && parsed.Scheme == "http" {
				parsed.Scheme = "https"
				if upgraded := directAudioURL(parsed.String()); upgraded != "" {
					source = upgraded
				}
			}
			size := dNum(item["size"])
			if size < 0 || size > audioQuoteLimit {
				return audioSource{}, dErr(404, "此歌曲暂不可播放")
			}
			return audioSource{URL: source, Type: dText(item["type"]), Size: size}, nil
		}
	}
	return audioSource{}, dErr(404, "此歌曲暂不可播放")
}

func (d *directTransport) openAudio(ctx context.Context, source audioSource) (*http.Response, error) {
	target := directAudioURL(source.URL)
	if target == "" {
		return nil, dErr(502, "播放地址无效")
	}
	for hop := 0; hop < 4; hop++ {
		req, err := http.NewRequestWithContext(ctx, "GET", target, nil)
		if err != nil {
			return nil, dErr(502, "播放地址无效")
		}
		req.Header.Set("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/124.0.0.0 Safari/537.36")
		req.Header.Set("Referer", "https://music.163.com/")
		req.Header.Set("Accept", "*/*")
		req.Header.Set("Accept-Encoding", "identity")
		resp, err := d.audio.RoundTrip(req)
		if err != nil {
			return nil, dErr(502, "音频流暂时不可用")
		}
		if resp.StatusCode == 301 || resp.StatusCode == 302 || resp.StatusCode == 303 ||
			resp.StatusCode == 307 || resp.StatusCode == 308 {
			location := resp.Header.Get("Location")
			resp.Body.Close()
			base, parseErr := url.Parse(target)
			next, nextErr := base.Parse(location)
			if location == "" || parseErr != nil || nextErr != nil {
				return nil, dErr(502, "播放地址无效")
			}
			target = directAudioURL(next.String())
			if target == "" {
				return nil, dErr(502, "播放地址无效")
			}
			continue
		}
		if resp.StatusCode != 200 || resp.ContentLength > audioQuoteLimit ||
			!audioContentTypeOkay(resp.Header.Get("Content-Type")) {
			resp.Body.Close()
			return nil, dErr(502, "音频流暂时不可用")
		}
		return resp, nil
	}
	return nil, dErr(502, "播放地址重定向过多")
}

func (g *gateway) resolveAudio(ctx context.Context, id string) (audioSource, error) {
	request, err := g.request(ctx, "POST", "playback/resolve", url.Values{"id": {id}})
	if err != nil {
		return audioSource{}, err
	}
	resp, err := g.api.Do(request)
	if err != nil {
		return audioSource{}, errors.New("NetEase playback service unreachable")
	}
	defer resp.Body.Close()
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		_, _ = io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
		return audioSource{}, apiError{resp.StatusCode}
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 8193))
	if err != nil || len(raw) > 8192 {
		return audioSource{}, errors.New("invalid playback response")
	}
	var source audioSource
	if json.Unmarshal(raw, &source) != nil || source.URL == "" {
		return audioSource{}, errors.New("invalid playback response")
	}
	return source, nil
}

// audioStream serves exactly one resolved track on an ephemeral loopback
// listener.  The opaque token changes for every track and every stop, so a
// stale MPlayer URL cannot outlive the current playback.
type audioStream struct {
	g      *gateway
	server *http.Server
	ln     net.Listener

	mu     sync.Mutex
	token  string
	source audioSource
	epoch  context.Context
	stop   context.CancelFunc
	closed bool
}

func newAudioStream(g *gateway) (*audioStream, error) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return nil, err
	}
	s := &audioStream{g: g, ln: ln}
	s.server = &http.Server{Handler: http.HandlerFunc(s.serve), ReadHeaderTimeout: 5 * time.Second}
	go func() { _ = s.server.Serve(ln) }()
	return s, nil
}

func (s *audioStream) set(source audioSource) (string, error) {
	token, err := directRandom(24)
	if err != nil {
		return "", err
	}
	epoch, stop := context.WithCancel(context.Background())
	s.mu.Lock()
	oldStop := s.stop
	s.token, s.source, s.epoch, s.stop = token, source, epoch, stop
	s.mu.Unlock()
	if oldStop != nil {
		oldStop()
	}
	return "http://" + s.ln.Addr().String() + audioStreamPrefix + token + audioStreamSuffix, nil
}

func (s *audioStream) clear() {
	epoch, stop := context.WithCancel(context.Background())
	s.mu.Lock()
	oldStop := s.stop
	s.token, s.source, s.epoch, s.stop = "", audioSource{}, epoch, stop
	s.mu.Unlock()
	if oldStop != nil {
		oldStop()
	}
}

func (s *audioStream) close() {
	s.mu.Lock()
	stop := s.stop
	s.mu.Unlock()
	if stop != nil {
		stop()
	}
	_ = s.server.Close()
}

func (s *audioStream) serve(w http.ResponseWriter, r *http.Request) {
	if r.Method != "GET" || r.URL.RawQuery != "" {
		http.NotFound(w, r)
		return
	}
	if !strings.HasPrefix(r.URL.Path, audioStreamPrefix) {
		http.NotFound(w, r)
		return
	}
	token := strings.TrimSuffix(strings.TrimPrefix(r.URL.Path, audioStreamPrefix), audioStreamSuffix)
	if len(token) != 32 {
		http.NotFound(w, r)
		return
	}
	s.mu.Lock()
	valid := s.token != "" && subtle.ConstantTimeCompare([]byte(token), []byte(s.token)) == 1
	source, epoch := s.source, s.epoch
	s.mu.Unlock()
	if !valid {
		http.NotFound(w, r)
		return
	}
	if s.g.audio == nil {
		http.Error(w, "audio unavailable", http.StatusServiceUnavailable)
		return
	}
	ctx, cancel := context.WithCancel(r.Context())
	defer cancel()
	unlink := context.AfterFunc(epoch, cancel)
	defer unlink()
	resp, err := s.g.audio.openAudio(ctx, source)
	if err != nil {
		http.Error(w, "audio unavailable", http.StatusBadGateway)
		return
	}
	defer resp.Body.Close()
	kind := strings.TrimSpace(strings.Split(resp.Header.Get("Content-Type"), ";")[0])
	if kind == "" {
		kind = "audio/mpeg"
	}
	w.Header().Set("Content-Type", kind)
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Accept-Ranges", "none")
	if resp.ContentLength > 0 {
		w.Header().Set("Content-Length", strconv.FormatInt(resp.ContentLength, 10))
	}
	w.WriteHeader(http.StatusOK)
	flusher, _ := w.(http.Flusher)
	buffer := make([]byte, 32*1024)
	written := int64(0)
	for {
		n, readErr := resp.Body.Read(buffer)
		if n > 0 {
			written += int64(n)
			if written > audioQuoteLimit {
				return
			}
			if _, writeErr := w.Write(buffer[:n]); writeErr != nil {
				return
			}
			if flusher != nil {
				flusher.Flush()
			}
		}
		if readErr != nil || ctx.Err() != nil {
			return
		}
	}
}

// audioPlayer is the single MPlayer process owned by this backend. Its stdin
// is the MPlayer slave command channel and its stdout contains the real
// "Starting playback..." line used to confirm decoding began.
type audioPlayer struct {
	cmd              *exec.Cmd
	in               io.WriteCloser
	lines            chan string
	exited           chan error
	done             chan struct{}
	once             sync.Once
	bad              bool
	started          bool
	positionQueryAt  time.Time
	positionSampleAt time.Time
	positionMisses   int
}

func startAudioPlayer(streamURL string) (*audioPlayer, error) {
	cmd := exec.Command("/usr/bin/mplayer",
		"-noconfig", "all", "-slave", "-nolirc", "-novideo",
		"-ao", "alsa:device=speaker", "-quiet",
		"-cache", "1024", "-cache-min", "20", streamURL)
	cmd.SysProcAttr = playerSysProcAttr()
	stdin, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		_ = stdin.Close()
		return nil, err
	}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		_ = stdin.Close()
		return nil, err
	}
	p := &audioPlayer{
		cmd: cmd, in: stdin, lines: make(chan string, 64),
		exited: make(chan error, 1), done: make(chan struct{}),
	}
	go func() {
		scanner := bufio.NewScanner(stdout)
		scanner.Buffer(make([]byte, 4096), 256*1024)
		for scanner.Scan() {
			select {
			case p.lines <- scanner.Text():
			case <-p.done:
				return
			}
		}
	}()
	go func() { p.exited <- cmd.Wait() }()
	return p, nil
}

func (p *audioPlayer) send(command string) bool {
	if p == nil || p.in == nil {
		return false
	}
	_, err := io.WriteString(p.in, command+"\n")
	return err == nil
}

func (p *audioPlayer) quit() {
	if p == nil {
		return
	}
	p.once.Do(func() { close(p.done) })
	_ = p.send("quit\n")
	_ = p.in.Close()
	select {
	case <-p.exited:
	case <-time.After(audioQuitGrace):
		_ = p.cmd.Process.Kill()
		<-p.exited
	}
}

func playbackMessage(err error) string {
	var apiErr apiError
	if errors.As(err, &apiErr) {
		switch apiErr.code {
		case 400:
			return "无法获取播放地址"
		case 401, 403:
			return "登录已失效，请重新扫码"
		case 404:
			return "此歌曲暂不可播放"
		default:
			return "网易云音乐请求失败，请稍后重试"
		}
	}
	return "网易云音乐暂时不可用，请稍后重试"
}

func (b *bridge) playbackError(message string) {
	b.stopPlaybackProcess()
	b.s.Playback.Status = "error"
	b.s.Playback.Message = message
}

func (b *bridge) stopPlaybackProcess() {
	if b.player != nil {
		b.player.quit()
		b.player = nil
	}
	if b.stream != nil {
		b.stream.clear()
	}
}

func (b *bridge) resetPlayback() {
	b.stopPlaybackProcess()
	b.queue = nil
	b.queueAt = 0
	b.s.Playback = playbackState{Status: "idle"}
}

func (b *bridge) spawnPlayer(streamURL string) (*audioPlayer, error) {
	if b.playerStarter != nil {
		return b.playerStarter(streamURL)
	}
	return startAudioPlayer(streamURL)
}

func (b *bridge) playTrack(id string) {
	if b.s.Status != "logged_in" || b.s.Provider != "netease" {
		return
	}
	index := -1
	for i := range b.s.Tracks {
		if b.s.Tracks[i].ID == id {
			index = i
			break
		}
	}
	if index < 0 {
		return
	}
	b.queue = append([]track(nil), b.s.Tracks...)
	b.queueAt = index
	b.startQueueIndex(index)
}

func (b *bridge) startQueueIndex(index int) {
	if index < 0 || index >= len(b.queue) {
		return
	}
	if b.player != nil {
		b.player.quit()
		b.player = nil
	}
	if b.stream != nil {
		b.stream.clear()
	}
	b.queueAt = index
	selected := b.queue[index]
	playlistID := ""
	if b.s.Selected != nil {
		playlistID = b.s.Selected.ID
	}
	b.s.Playback = playbackState{
		Status: "resolving", TrackID: selected.ID, Title: selected.Title,
		Artist: selected.Artist, PlaylistID: playlistID, DurationMs: selected.Duration,
	}
	// Show processing before the synchronous NetEase URL request. EventAck is
	// intentionally unchanged until the request has a real answer.
	_ = b.publish()
	ctx, cancel := context.WithTimeout(context.Background(), audioResolveWindow)
	source, err := b.g.resolveAudio(ctx, selected.ID)
	cancel()
	if err != nil {
		var apiErr apiError
		if errors.As(err, &apiErr) && (apiErr.code == 401 || apiErr.code == 403) {
			b.fail(err)
			return
		}
		b.playbackError(playbackMessage(err))
		return
	}
	if b.stream == nil {
		b.playbackError("播放服务不可用")
		return
	}
	streamURL, err := b.stream.set(source)
	if err != nil {
		b.playbackError("播放服务不可用")
		return
	}
	player, err := b.spawnPlayer(streamURL)
	if err != nil {
		if b.stream != nil {
			b.stream.clear()
		}
		b.playbackError("无法启动播放器")
		return
	}
	b.player = player
	b.s.Playback.Status = "buffering"
	b.s.Playback.Message = ""
}

// Accept only a real local slave response. No position is estimated from
// wall-clock time, and missing/invalid responses stay unavailable.
func reportedPosition(line string) (int64, bool) {
	const prefix = "ANS_TIME_POSITION="
	if !strings.HasPrefix(line, prefix) {
		return 0, false
	}
	seconds, err := strconv.ParseFloat(strings.TrimSpace(strings.TrimPrefix(line, prefix)), 64)
	if err != nil || !(seconds >= 0 && seconds <= 86400) {
		return 0, false
	}
	return int64(seconds * 1000), true
}

func (b *bridge) handlePlayerLine(line string) {
	if ms, ok := reportedPosition(line); ok {
		if b.player != nil && b.player.started && (b.s.Playback.Status == "playing" || b.s.Playback.Status == "paused") {
			if b.s.Playback.DurationMs > 0 && ms > b.s.Playback.DurationMs+2000 {
				return
			}
			b.s.Playback.PositionMs = &ms
			b.player.positionSampleAt = time.Now()
			b.player.positionMisses = 0
		}
		return
	}
	lower := strings.ToLower(line)
	if strings.Contains(lower, "could not open/initialize audio device") ||
		strings.Contains(lower, "failed to initialize audio driver") ||
		strings.Contains(lower, "failed to recognize file format") {
		if b.player != nil {
			b.player.bad = true
		}
		return
	}
	if strings.HasPrefix(line, "Starting playback") {
		if b.player != nil {
			b.player.started = true
		}
		if b.s.Playback.Status == "buffering" {
			b.s.Playback.Status = "playing"
		}
	}
}

func (b *bridge) pollPlayback() {
	player := b.player
	if player == nil {
		return
	}
	for {
		select {
		case line, ok := <-player.lines:
			if !ok {
				goto drained
			}
			b.handlePlayerLine(line)
		default:
			goto drained
		}
	}
drained:
	if player.bad {
		b.playbackError("音频输出设备不可用")
		return
	}
	select {
	case err := <-player.exited:
		b.player = nil
		_ = player.in.Close()
		if b.stream != nil {
			b.stream.clear()
		}
		if err == nil && player.started {
			if len(b.queue) > 0 {
				b.startQueueIndex((b.queueAt + 1) % len(b.queue))
			} else {
				b.s.Playback = playbackState{Status: "idle"}
			}
		} else {
			// MPlayer can exit 0 without decoding anything (for example an
			// empty/invalid stream). Never advance the queue in that case.
			b.playbackError("播放中断，请重试")
		}
	default:
		// This read-only slave query refers only to the already-running local
		// player; it neither starts playback nor opens any media URL.
		// Never query on a paused player: retain its last confirmed sample.
		if player.started && b.s.Playback.Status == "playing" {
			now := time.Now()
			if b.s.Playback.PositionMs != nil && now.Sub(player.positionSampleAt) > 5*time.Second {
				b.s.Playback.PositionMs = nil
			}
			if player.positionMisses < 3 && now.Sub(player.positionQueryAt) >= 2*time.Second {
				if !player.positionQueryAt.IsZero() && player.positionSampleAt.Before(player.positionQueryAt) {
					player.positionMisses++
				}
				player.positionQueryAt = now
				if player.positionMisses < 3 && !player.send("pausing_keep_force get_time_pos") {
					player.positionMisses = 3
				}
			}
		}
	}
}

func (b *bridge) togglePlayback() {
	state := &b.s.Playback
	if b.player == nil {
		if state.Status == "error" && b.queueAt >= 0 && b.queueAt < len(b.queue) {
			b.startQueueIndex(b.queueAt)
		}
		return
	}
	switch state.Status {
	case "playing", "buffering":
		// A plain slave command keeps playing but commands issued while paused
		// unpause MPlayer. Never query right after pausing; a get_property
		// acknowledgement must use the pausing_keep_force prefix if ever added.
		if b.player.send("pause 1") {
			state.Status = "paused"
		} else {
			b.playbackError("播放器无响应，请重试")
		}
	case "paused":
		if b.player.send("pause 0") {
			state.Status = "playing"
		} else {
			b.playbackError("播放器无响应，请重试")
		}
	}
}

func (b *bridge) stepPlayback(delta int) {
	if len(b.queue) == 0 {
		if len(b.s.Tracks) == 0 {
			return
		}
		b.queue = append([]track(nil), b.s.Tracks...)
		b.queueAt = 0
	} else if b.queueAt < 0 || b.queueAt >= len(b.queue) {
		b.queueAt = 0
	}
	next := (b.queueAt + delta + len(b.queue)) % len(b.queue)
	b.startQueueIndex(next)
}

func (b *bridge) stopPlayback() {
	b.resetPlayback()
}
