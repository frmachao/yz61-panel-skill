package main

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"strings"
	"sync"
	"testing"
)

type fakeAudioOpen struct {
	body  []byte
	calls int
}

func (f *fakeAudioOpen) openAudio(ctx context.Context, source audioSource) (*http.Response, error) {
	f.calls++
	return &http.Response{
		StatusCode: 200, ContentLength: int64(len(f.body)),
		Header: http.Header{"Content-Type": {"audio/mpeg"}},
		Body:   io.NopCloser(bytes.NewReader(f.body)),
	}, nil
}

type fakePlayer struct {
	player   *audioPlayer
	mu       sync.Mutex
	commands []string
}

type fakePlayerWriter struct{ owner *fakePlayer }

func (w *fakePlayerWriter) Write(p []byte) (int, error) {
	w.owner.mu.Lock()
	w.owner.commands = append(w.owner.commands, string(p))
	w.owner.mu.Unlock()
	if strings.Contains(string(p), "quit") {
		select {
		case w.owner.player.exited <- nil:
		default:
		}
	}
	return len(p), nil
}
func (w *fakePlayerWriter) Close() error { return nil }

func newFakePlayer() *fakePlayer {
	fp := &fakePlayer{}
	fp.player = &audioPlayer{
		in: &fakePlayerWriter{owner: fp}, lines: make(chan string, 64),
		exited: make(chan error, 1), done: make(chan struct{}),
	}
	return fp
}

func (f *fakePlayer) sent() string {
	f.mu.Lock()
	defer f.mu.Unlock()
	return strings.Join(f.commands, "")
}

type playbackFixture struct {
	b        *bridge
	stream   *audioStream
	audio    *fakeAudioOpen
	resolves map[string]int
	fail     map[string]int
	spawns   []*fakePlayer
	urls     []string
}

func newPlaybackFixture(t *testing.T, audio *fakeAudioOpen, fail map[string]int) *playbackFixture {
	t.Helper()
	f := &playbackFixture{audio: audio, resolves: map[string]int{}, fail: fail}
	if f.fail == nil {
		f.fail = map[string]int{}
	}
	g := mockMetadataClient(t, func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/playback/resolve" {
			t.Errorf("unexpected route %s", r.URL.Path)
			w.WriteHeader(404)
			return
		}
		id := r.URL.Query().Get("id")
		f.resolves[id]++
		if code := f.fail[id]; code != 0 {
			w.WriteHeader(code)
			return
		}
		_ = json.NewEncoder(w).Encode(audioSource{
			URL:  "http://m801.music.126.net/fixture-" + id + ".mp3",
			Type: "mp3", Size: int64(len(audio.body)),
		})
	})
	g.audio = audio
	stream, err := newAudioStream(g)
	if err != nil {
		t.Fatal(err)
	}
	f.stream = stream
	available := true
	b := &bridge{
		g: g, dir: t.TempDir(), stream: stream,
		s: state{
			Provider: "netease", Status: "logged_in",
			Capabilities:  capabilities{Login: true, Playlists: true, Playback: true, Standalone: true},
			PlaybackReady: true, Playback: playbackState{Status: "idle"},
			Selected: &playlist{ID: "list-1", Name: "Fixture", Count: 2, Type: "playlist"},
			Tracks: []track{
				{Provider: "netease", ID: "456", Title: "First fixture", Artist: "Artist A", Duration: 1000, PlaybackAvailable: &available},
				{Provider: "netease", ID: "457", Title: "Second fixture", Artist: "Artist B", Duration: 2000, PlaybackAvailable: &available},
			},
		},
	}
	b.playerStarter = func(url string) (*audioPlayer, error) {
		if !strings.HasPrefix(url, "http://127.0.0.1:") || !strings.HasSuffix(url, ".mp3") {
			t.Errorf("unexpected loopback stream URL %q", url)
		}
		fp := newFakePlayer()
		f.spawns = append(f.spawns, fp)
		f.urls = append(f.urls, url)
		return fp.player, nil
	}
	f.b = b
	return f
}

func (f *playbackFixture) stop(t *testing.T) {
	t.Helper()
	f.b.resetPlayback()
	f.stream.close()
}

func TestPlaybackStateMachine(t *testing.T) {
	audio := &fakeAudioOpen{body: bytes.Repeat([]byte("ID3fixture"), 128)}
	f := newPlaybackFixture(t, audio, nil)
	defer f.stop(t)
	b := f.b
	b.playTrack("456")
	if b.s.Playback.Status != "buffering" || b.s.Playback.TrackID != "456" ||
		b.s.Playback.Title != "First fixture" || len(f.spawns) != 1 || b.queueAt != 0 {
		t.Fatalf("playback did not start: %+v", b.s.Playback)
	}
	f.spawns[0].player.lines <- "Starting playback..."
	b.pollPlayback()
	if b.s.Playback.Status != "playing" {
		t.Fatal("buffering did not become playing from real MPlayer status")
	}
	// The exact URL is private to the player, but its token must be fetchable.
	url := f.urls[0]
	response, err := http.Get(url)
	if err != nil {
		t.Fatal(err)
	}
	body, _ := io.ReadAll(response.Body)
	response.Body.Close()
	if response.StatusCode != 200 || !bytes.Equal(body, audio.body) {
		t.Fatalf("loopback stream mismatch: status %d bytes %d", response.StatusCode, len(body))
	}
	b.togglePlayback()
	if b.s.Playback.Status != "paused" || !strings.Contains(f.spawns[0].sent(), "pause 1") {
		t.Fatal("pause command not sent")
	}
	b.togglePlayback()
	if b.s.Playback.Status != "playing" || !strings.Contains(f.spawns[0].sent(), "pause 0") {
		t.Fatal("resume command not sent")
	}
	oldURL := url
	b.stepPlayback(1)
	if len(f.spawns) != 2 || b.queueAt != 1 || b.s.Playback.TrackID != "457" ||
		b.s.Playback.Status != "buffering" {
		t.Fatalf("next track not started: %+v", b.s.Playback)
	}
	if !strings.Contains(f.spawns[0].sent(), "quit") {
		t.Fatal("previous MPlayer was not stopped")
	}
	if resp, err := http.Get(oldURL); err == nil {
		resp.Body.Close()
		if resp.StatusCode != 404 {
			t.Fatal("stale stream token remained valid")
		}
	}
	f.spawns[1].player.lines <- "Starting playback..."
	b.pollPlayback()
	f.spawns[1].player.exited <- nil
	b.pollPlayback()
	if len(f.spawns) != 3 || b.queueAt != 0 || b.s.Playback.Status != "buffering" {
		t.Fatalf("natural end did not advance queue: %+v", b.s.Playback)
	}
	b.stopPlayback()
	if b.s.Playback.Status != "idle" || b.player != nil || b.queue != nil {
		t.Fatal("stop did not clear playback")
	}
	if !strings.Contains(f.spawns[2].sent(), "quit") {
		t.Fatal("current MPlayer was not stopped")
	}
	if resp, err := http.Get(f.urls[2]); err == nil {
		resp.Body.Close()
		if resp.StatusCode != 404 {
			t.Fatal("cleared stream token remained valid")
		}
	}
}

func TestPlaybackResolutionErrorsAndRetry(t *testing.T) {
	audio := &fakeAudioOpen{body: []byte("fixture-audio")}
	f := newPlaybackFixture(t, audio, map[string]int{"456": 404})
	defer f.stop(t)
	b := f.b
	b.playTrack("456")
	if b.s.Playback.Status != "error" || b.s.Playback.Message != "此歌曲暂不可播放" ||
		len(f.spawns) != 0 {
		t.Fatalf("unplayable track state: %+v", b.s.Playback)
	}
	if b.s.EventAck != 0 {
		t.Fatal("playTrack must leave event ack to its caller")
	}
	// Retry via the same transport control once the service has a URL.
	f.fail["456"] = 0
	b.togglePlayback()
	if b.s.Playback.Status != "buffering" || len(f.spawns) != 1 {
		t.Fatalf("toggle did not retry the failed current track: %+v", b.s.Playback)
	}
}

func TestPlaybackAuthFailure(t *testing.T) {
	audio := &fakeAudioOpen{body: []byte("fixture-audio")}
	f := newPlaybackFixture(t, audio, map[string]int{"456": 401})
	defer f.stop(t)
	b := f.b
	b.playTrack("456")
	if b.s.Status != "unauthorized" || b.s.PlaybackReady || b.s.Playback.Status != "error" {
		t.Fatalf("auth failure not reflected: %+v", b.s)
	}
	if !strings.Contains(b.s.Playback.Message, "登录已失效") || len(b.queue) != 0 {
		t.Fatal("auth failure did not stop local queue")
	}
}

func TestDirectAudioAllowlist(t *testing.T) {
	for _, value := range []string{
		"http://m801.music.126.net/a.mp3",
		"https://m7.music.126.net/some/path/track.flac?auth=fixture",
	} {
		if directAudioURL(value) == "" {
			t.Fatalf("valid audio URL rejected: %s", value)
		}
	}
	for _, value := range []string{
		"https://music.126.net.evil.invalid/a.mp3",
		"https://evil.invalid/a.mp3",
		"https://p1.music.126.net/a.jpg",
		"http://user@m801.music.126.net/a.mp3",
		"http://m801.music.126.net:8080/a.mp3",
		"http://127.0.0.1/a.mp3",
		"ftp://m801.music.126.net/a.mp3",
		"http://m801.music.126.net/no-extension",
		"http://m801.music.126.net/a.mp3#fragment",
	} {
		if directAudioURL(value) != "" {
			t.Fatalf("unsafe audio URL accepted: %s", value)
		}
	}
}

func TestAudioStreamToken(t *testing.T) {
	audio := &fakeAudioOpen{body: []byte("fixture-audio")}
	f := newPlaybackFixture(t, audio, nil)
	defer f.stop(t)
	source := audioSource{URL: "http://m801.music.126.net/fixture.mp3"}
	url, err := f.stream.set(source)
	if err != nil {
		t.Fatal(err)
	}
	base := strings.TrimSuffix(url, ".mp3")
	bad := base[:len(base)-1] + "x.mp3"
	for _, test := range []struct {
		target string
		method string
		code   int
	}{
		{url, "GET", 200},
		{bad, "GET", 404},
		{url, "POST", 404},
		{url + "?x=1", "GET", 404},
	} {
		request, _ := http.NewRequest(test.method, test.target, nil)
		response, err := http.DefaultClient.Do(request)
		if err != nil {
			t.Fatal(err)
		}
		response.Body.Close()
		if response.StatusCode != test.code {
			t.Fatalf("%s %s returned %d, want %d", test.method, test.target, response.StatusCode, test.code)
		}
	}
}

func TestPlaybackExitWithoutStartIsAnError(t *testing.T) {
	audio := &fakeAudioOpen{body: []byte("fixture-audio")}
	f := newPlaybackFixture(t, audio, nil)
	defer f.stop(t)
	b := f.b
	b.playTrack("456")
	if len(f.spawns) != 1 {
		t.Fatal("no player spawned")
	}
	f.spawns[0].player.exited <- nil // no "Starting playback..." line
	b.pollPlayback()
	if b.s.Playback.Status != "error" || len(f.spawns) != 1 {
		t.Fatalf("unconfirmed exit advanced the queue: %+v", b.s.Playback)
	}
	if b.s.Playback.Message == "" {
		t.Fatal("missing playback error message")
	}
}
