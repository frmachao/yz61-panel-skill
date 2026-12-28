package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"image/png"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestCoverPath(t *testing.T) {
	if id, ok := coverID("covers?id=opaque-123"); !ok || id != "opaque-123" {
		t.Fatal("valid route rejected")
	}
	for _, path := range []string{"https://cdn.invalid/covers?id=token", "//cdn.invalid/covers?id=token", "/covers?id=token", "../covers?id=token", "%63overs?id=token", "covers?id=token&id=other", "covers?id=token&url=bad", "covers?id=../x", "covers?id=token#fragment", "covers?id=%ZZ"} {
		if _, ok := coverID(path); ok {
			t.Fatalf("unsafe cover path accepted: %s", path)
		}
	}
}
func TestCoverWorker(t *testing.T) {
	// Artificial image fixture; no remote music or artwork is fetched in this test.
	src := image.NewRGBA(image.Rect(0, 0, 180, 120))
	for y := 0; y < 120; y++ {
		for x := 0; x < 180; x++ {
			src.Set(x, y, color.RGBA{R: uint8(x), G: uint8(y), B: 91, A: 255})
		}
	}
	var pngData, jpegData bytes.Buffer
	_ = png.Encode(&pngData, src)
	_ = jpeg.Encode(&jpegData, src, nil)
	var requests atomic.Int32
	allowCover := make(chan struct{})
	started := make(chan struct{}, 1)
	g := mockMetadataClient(t, func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/providers/netease/playlists":
			// Deliberately put daily at the end of 33 ordinary entries.
			items := []map[string]any{}
			for i := 0; i < 33; i++ {
				items = append(items, map[string]any{"id": fmt.Sprintf("playlist-%d", i), "name": "普通歌单", "count": 1, "type": "playlist"})
			}
			items = append(items, map[string]any{"id": "daily-recommendation", "name": "每日推荐", "type": "daily", "count": 10, "cover_path": "covers?id=daily-cover", "cover_file": "/etc/passwd"})
			items[0]["cover_path"] = "covers?id=second-cover"
			items[1]["cover_path"] = "https://untrusted.invalid/secret"
			_ = json.NewEncoder(w).Encode(map[string]any{"playlists": items})
		case "/covers":
			if id := r.URL.Query().Get("id"); id == "daily-cover" || id == "second-cover" {
				w.Header().Set("ETag", directImageVersion(id))
				if r.Method == "HEAD" {
					return
				}
			}
			requests.Add(1)
			switch r.URL.Query().Get("id") {
			case "daily-cover":
				select {
				case started <- struct{}{}:
				default:
				}
				select {
				case <-allowCover:
				case <-r.Context().Done():
					return
				}
				w.Header().Set("Content-Type", "image/png")
				w.Write(pngData.Bytes())
			case "second-cover":
				w.Header().Set("Content-Type", "image/jpeg")
				w.Write(jpegData.Bytes())
			case "bad-cover":
				w.Header().Set("Content-Type", "image/png")
				w.Write([]byte("not an image"))
			case "redirect-cover":
				http.Redirect(w, r, "https://untrusted.invalid/", 302)
			default:
				w.WriteHeader(404)
			}
		default:
			w.WriteHeader(404)
		}
	})
	root := t.TempDir()
	var err error
	b := bridge{g: g, dir: root, s: blank("netease", nil, 0)}
	defer b.cancelCovers()
	if err = b.account(); err != nil {
		t.Fatal(err)
	}
	if len(b.s.Playlists) != 30 || b.s.Playlists[0].ID != "daily-recommendation" || b.s.Playlists[0].Type != "daily" || b.s.Playlists[0].Count != 10 || b.s.Playlists[0].CoverFile != "" {
		t.Fatalf("daily incorrectly represented: %+v", b.s.Playlists[0])
	}
	select {
	case <-started:
	case <-time.After(3 * time.Second):
		t.Fatal("cover worker not started")
	}
	// The first remote cover is blocked, but control events and state writes still work.
	b.handle(event{ID: 99, Action: "stop"})
	if err = b.publish(); err != nil || b.s.EventAck != 99 {
		t.Fatal("cover fetch blocked control")
	}
	close(allowCover)
	deadline := time.Now().Add(5 * time.Second)
	for b.coverResults != nil && time.Now().Before(deadline) {
		b.pollCovers()
		time.Sleep(50 * time.Millisecond)
	}
	if b.coverResults != nil {
		t.Fatal("cover worker stalled")
	}
	for i := 0; i < 2; i++ {
		path := b.s.Playlists[i].CoverFile
		if filepath.Dir(path) != filepath.Join(root, "covers") || len(filepath.Base(path)) != 68 || !cachedThumbnail(path) {
			t.Fatalf("invalid thumbnail path or contents: %s", path)
		}
		info, _ := os.Lstat(path)
		if !info.Mode().IsRegular() || info.Size() > 65536 {
			t.Fatal("invalid thumbnail file")
		}
	}
	if b.s.Playlists[2].CoverFile != "" || requests.Load() != 2 {
		t.Fatal("unsafe cover path fetched")
	}
	if err = b.publish(); err != nil {
		t.Fatal(err)
	}
	raw, _ := os.ReadFile(filepath.Join(root, "state.json"))
	if strings.Contains(string(raw), "cover_path") || strings.Contains(string(raw), "/etc/passwd") || !strings.Contains(string(raw), "cover_file") {
		t.Fatal("untrusted path leaked into state")
	}
	// Malformed and redirecting artwork should produce no thumbnail.
	for _, opaque := range []string{"bad-cover", "redirect-cover", "missing"} {
		if _, err = g.thumbnail(context.Background(), opaque, ""); err == nil {
			t.Fatal("bad cover accepted")
		}
	}
	// Fetch same IDs again: the bounded local cache avoids re-downloading both images.
	before := requests.Load()
	if err = b.account(); err != nil {
		t.Fatal(err)
	}
	deadline = time.Now().Add(3 * time.Second)
	for b.coverResults != nil && time.Now().Before(deadline) {
		b.pollCovers()
		time.Sleep(50 * time.Millisecond)
	}
	if requests.Load() != before || b.s.Playlists[0].CoverFile == "" {
		t.Fatal("cover cache not reused")
	}
}

func TestForegroundInterruptsArtwork(t *testing.T) {
	var data bytes.Buffer
	_ = png.Encode(&data, image.NewRGBA(image.Rect(0, 0, 1, 1)))
	var calls atomic.Int32
	started := make(chan struct{})
	cancelled := make(chan struct{})
	g := mockMetadataClient(t, func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/providers/netease/playlists":
			w.Write([]byte(`{"playlists":[{"id":"p","name":"Playlist","count":1,"cover_path":"covers?id=img"}]}`))
		case "/covers":
			w.Header().Set("ETag", directImageVersion("fixture"))
			if r.Method == "HEAD" {
				return
			}
			if calls.Add(1) == 1 {
				close(started)
				<-r.Context().Done()
				close(cancelled)
				w.WriteHeader(404)
				return
			}
			w.Header().Set("Content-Type", "image/png")
			w.Write(data.Bytes())
		case "/providers/netease/playlists/p/tracks":
			select {
			case <-cancelled:
			case <-time.After(time.Second):
				t.Error("foreground route did not cancel background work")
			}
			w.Write([]byte(`{"tracks":[{"id":"t","title":"Track metadata"}]}`))
		default:
			w.WriteHeader(404)
		}
	})
	b := bridge{g: g, dir: t.TempDir(), s: blank("netease", nil, 0)}
	defer b.cancelCovers()
	if err := b.account(); err != nil {
		t.Fatal(err)
	}
	select {
	case <-started:
	case <-time.After(time.Second):
		t.Fatal("cover did not start")
	}
	b.handle(event{ID: 11, Action: "playlist", Resource: "p"})
	if b.s.EventAck != 11 || len(b.s.Tracks) != 1 {
		t.Fatal("foreground metadata did not complete")
	}
	deadline := time.Now().Add(4 * time.Second)
	for b.coverResults != nil && time.Now().Before(deadline) {
		b.pollCovers()
		time.Sleep(50 * time.Millisecond)
	}
	if calls.Load() != 2 || b.s.Playlists[0].CoverFile == "" || len(b.coverJobs) != 0 {
		t.Fatal("interrupted cover was not resumed")
	}
}

// Exercise the real metadata adapter and bridge together using only synthetic
// metadata and randomly colored PNG fixtures; no remote music/artwork requests.
func TestDailyCoverRefresh(t *testing.T) {
	f := &directFixture{t: t}
	artworkCalls := map[string]int{}
	art := bridgeMockTransport(func(r *http.Request) (*http.Response, error) {
		if r.Method != "GET" || r.URL.Host != "p1.music.126.net" || r.URL.Scheme != "https" {
			t.Fatalf("unexpected synthetic artwork request: %s %s", r.Method, r.URL.Host)
		}
		artworkCalls[r.URL.Path]++
		colors := map[string]color.RGBA{
			"/first.jpg":   {G: 200, A: 255},
			"/daily.jpg":   {R: 210, A: 255},
			"/next.jpg":    {B: 220, A: 255},
			"/changed.jpg": {G: 130, B: 100, A: 255},
		}
		pixel, ok := colors[r.URL.Path]
		if !ok {
			t.Fatalf("unexpected synthetic artwork path: %s", r.URL.Path)
		}
		src := image.NewRGBA(image.Rect(0, 0, 1, 1))
		src.SetRGBA(0, 0, pixel)
		var data bytes.Buffer
		if err := png.Encode(&data, src); err != nil {
			t.Fatal(err)
		}
		return &http.Response{StatusCode: 200, Header: http.Header{"Content-Type": {"image/png"}}, Body: io.NopCloser(bytes.NewReader(data.Bytes()))}, nil
	})
	d, err := makeDirectTransport(filepath.Join(t.TempDir(), "synthetic-session.json"), f, art, nil)
	if err != nil {
		t.Fatal(err)
	}
	d.saved.UserID = "9007199254740993"
	d.saved.Cookies = map[string]string{"MUSIC_U": "fake-session-token"}
	d.verified = true
	b := bridge{g: newMetadataClient(d), dir: t.TempDir(), s: blank("netease", nil, 0)}
	defer b.cancelCovers()
	drain := func() {
		t.Helper()
		deadline := time.Now().Add(4 * time.Second)
		for b.coverResults != nil && time.Now().Before(deadline) {
			b.coverPollAt = time.Time{}
			b.pollCovers()
			time.Sleep(5 * time.Millisecond)
		}
		if b.coverResults != nil {
			t.Fatal("cover worker stalled")
		}
	}
	forceRefresh := func() {
		t.Helper()
		// Simulate elapsed five-minute interval without real waiting. This is
		// the periodic refresh path used while the library remains on screen.
		b.dailyCoverAt, d.dailyUntil = time.Time{}, time.Time{}
		b.refresh()
		drain()
	}
	colorAt := func(path string) color.RGBA {
		t.Helper()
		file, err := os.Open(path)
		if err != nil {
			t.Fatal(err)
		}
		defer file.Close()
		im, err := png.Decode(file)
		if err != nil {
			t.Fatal(err)
		}
		return color.RGBAModel.Convert(im.At(0, 0)).(color.RGBA)
	}
	if err := b.account(); err != nil {
		t.Fatal(err)
	}
	drain()
	if len(b.s.Playlists) != 2 || b.s.Playlists[0].ID != directDailyID {
		t.Fatal("missing daily entry")
	}
	first, ordinary := b.s.Playlists[0].CoverFile, b.s.Playlists[1].CoverFile
	dailySelection := b.s.Playlists[0]
	b.s.Selected = &dailySelection
	if colorAt(first).R != 210 || colorAt(ordinary).G != 200 || artworkCalls["/daily.jpg"] != 1 || artworkCalls["/first.jpg"] != 1 {
		t.Fatal("incorrect initial cover")
	}
	before := len(f.paths)
	b.refresh()
	drain()
	if len(f.paths) != before || artworkCalls["/daily.jpg"] != 1 {
		t.Fatal("daily metadata or artwork polled before deadline")
	}
	forceRefresh()
	if b.s.Playlists[0].CoverFile != first || artworkCalls["/daily.jpg"] != 1 {
		t.Fatal("unchanged daily cover should reuse cached pixels")
	}
	// Simulate obsolete cover versions accumulated across many days. The
	// existing bounded LRU must retain currently used art and prune old files.
	for i := 0; i < coverCacheLimit+5; i++ {
		path := cacheFilename(filepath.Join(b.dir, "covers"), "netease", fmt.Sprintf("obsolete-%d", i))
		if err := os.WriteFile(path, []byte("old"), 0600); err != nil {
			t.Fatal(err)
		}
		stamp := time.Unix(int64(i)+1, 0)
		if err := os.Chtimes(path, stamp, stamp); err != nil {
			t.Fatal(err)
		}
	}
	f.dailyReply = `{"code":200,"data":{"dailySongs":[{"id":790,"name":"next synthetic daily","al":{"picUrl":"https://p1.music.126.net/next.jpg"}}]}}`
	forceRefresh()
	entries, err := os.ReadDir(filepath.Join(b.dir, "covers"))
	if err != nil || len(entries) > coverCacheLimit {
		t.Fatalf("cover cache unbounded: %d files, error %v", len(entries), err)
	}

	next := b.s.Playlists[0].CoverFile
	if next == first || colorAt(next).B != 220 || artworkCalls["/next.jpg"] != 1 || b.s.Selected.CoverFile != next {
		t.Fatal("changed daily cover did not replace state and pixels")
	}
	if b.s.Playlists[1].CoverFile != ordinary || artworkCalls["/first.jpg"] != 1 {
		t.Fatal("ordinary playlist cover was refreshed unnecessarily")
	}
	f.dailyReply = `{"code":200,"data":{"dailySongs":[{"id":791,"name":"no artwork"}]}}`
	forceRefresh()
	if b.s.Playlists[0].CoverFile != "" || b.s.Selected.CoverFile != "" {
		t.Fatal("missing daily cover must clear stale artwork")
	}
	f.dailyReply = `{"code":503}`
	forceRefresh()
	if b.s.Playlists[0].CoverFile != "" {
		t.Fatal("metadata error should not revive stale artwork")
	}
	f.dailyReply = `{"code":200,"data":{"dailySongs":[{"id":790,"name":"restored artwork","al":{"picUrl":"https://p1.music.126.net/next.jpg"}}]}}`
	forceRefresh()
	if b.s.Playlists[0].CoverFile != next || artworkCalls["/next.jpg"] != 1 {
		t.Fatal("restored artwork should recover using valid existing cache")
	}
	// Pull-to-refresh re-enters the same provider before either TTL expires.
	f.dailyReply = `{"code":200,"data":{"dailySongs":[{"id":793,"name":"new daily","al":{"picUrl":"https://p1.music.126.net/daily.jpg"}}]}}`
	f.playlistReply = `{"code":200,"playlist":{"tracks":[{"id":900,"name":"new first","al":{"picUrl":"https://p1.music.126.net/changed.jpg"}}],"trackIds":[{"id":900}]}}`
	b.s.Playback = playbackState{Status: "paused", TrackID: "456"}
	b.queue = []track{{ID: "456"}}
	b.handle(event{ID: 80, Action: "provider", Resource: "netease"})
	drain()
	if b.s.Playlists[0].CoverFile != first || colorAt(b.s.Playlists[1].CoverFile).G != 130 || b.s.Playlists[1].CoverFile == ordinary {
		t.Fatal("explicit refresh did not revalidate daily and ordinary first-track artwork")
	}
	if artworkCalls["/daily.jpg"] != 1 || artworkCalls["/changed.jpg"] != 1 || b.s.Playback.TrackID != "456" || b.s.Playback.Status != "paused" || len(b.queue) != 1 {
		t.Fatal("refresh redownloaded unchanged artwork or changed playback")
	}
	b.handle(event{ID: 81, Action: "provider", Resource: "netease"})
	drain()
	if artworkCalls["/changed.jpg"] != 1 {
		t.Fatal("ordinary artwork cache not reused")
	}
	f.playlistReply = `{"code":200,"playlist":{"tracks":[{"id":901,"name":"no art"}],"trackIds":[{"id":901}]}}`
	b.handle(event{ID: 82, Action: "provider", Resource: "netease"})
	drain()
	if b.s.Playlists[1].CoverFile != "" {
		t.Fatal("ordinary missing artwork retained stale image")
	}
}

func TestCurrentTrackArtwork(t *testing.T) {
	// Full metadata/thumbnail fixture only; simulate playback state without
	// calling a real player, audio resolver, network, or audio transport.
	f := &directFixture{t: t, playlistReply: `{"code":200,"playlist":{"tracks":[{"id":456,"name":"one","al":{"picUrl":"https://p1.music.126.net/first.jpg"}},{"id":457,"name":"two","al":{"picUrl":"https://p1.music.126.net/second.jpg"}},{"id":458,"name":"none"},{"id":459,"name":"same album","al":{"picUrl":"https://p1.music.126.net/second.jpg"}}],"trackIds":[{"id":456},{"id":457},{"id":458},{"id":459}]}}`}
	calls := map[string]int{}
	art := bridgeMockTransport(func(r *http.Request) (*http.Response, error) {
		if r.Method != "GET" || r.URL.Host != "p1.music.126.net" || r.URL.Scheme != "https" {
			t.Fatalf("unexpected synthetic artwork destination: %s %s", r.Method, r.URL.Host)
		}
		calls[r.URL.Path]++
		colors := map[string]color.RGBA{"/daily.jpg": {G: 200, A: 255}, "/first.jpg": {R: 220, A: 255}, "/second.jpg": {B: 210, A: 255}}
		c, ok := colors[r.URL.Path]
		if !ok {
			t.Fatal("unexpected synthetic image path")
		}
		im := image.NewRGBA(image.Rect(0, 0, 1, 1))
		im.SetRGBA(0, 0, c)
		var data bytes.Buffer
		if err := png.Encode(&data, im); err != nil {
			t.Fatal(err)
		}
		return &http.Response{StatusCode: 200, Header: http.Header{"Content-Type": {"image/png"}}, Body: io.NopCloser(bytes.NewReader(data.Bytes()))}, nil
	})
	d, err := makeDirectTransport(filepath.Join(t.TempDir(), "synthetic-session.json"), f, art, nil)
	if err != nil {
		t.Fatal(err)
	}
	d.saved.UserID = "9007199254740993"
	d.saved.Cookies = map[string]string{"MUSIC_U": "fake-session-token"}
	d.verified = true
	b := bridge{g: newMetadataClient(d), dir: t.TempDir(), s: blank("netease", nil, 0)}
	defer b.cancelCovers()
	publish := func() {
		t.Helper()
		if err := b.publish(); err != nil {
			t.Fatal(err)
		}
	}
	drain := func() {
		t.Helper()
		deadline := time.Now().Add(4 * time.Second)
		for b.coverResults != nil && time.Now().Before(deadline) {
			b.coverPollAt = time.Time{}
			b.pollCovers()
			time.Sleep(5 * time.Millisecond)
		}
		if b.coverResults != nil {
			t.Fatal("artwork worker stalled")
		}
		publish()
	}
	colorAt := func(path string) color.RGBA {
		t.Helper()
		file, err := os.Open(path)
		if err != nil {
			t.Fatal(err)
		}
		defer file.Close()
		im, err := png.Decode(file)
		if err != nil {
			t.Fatal(err)
		}
		return color.RGBAModel.Convert(im.At(0, 0)).(color.RGBA)
	}
	if err := b.account(); err != nil {
		t.Fatal(err)
	}
	drain()
	b.loadPlaylist("123")
	if len(b.s.Tracks) != 4 {
		t.Fatal("missing track metadata")
	}
	b.queue = append([]track(nil), b.s.Tracks...)
	// Browsing a different playlist must not mislabel the current queue's art.
	b.s.Tracks = nil
	b.s.Selected = &b.s.Playlists[0]
	b.s.Playback = playbackState{Status: "playing", TrackID: "456"}
	publish()
	drain()
	first := b.s.CurrentCoverFile
	if b.s.CurrentCoverTrackID != "456" || colorAt(first).R != 220 {
		t.Fatal("current artwork should be the exact track, not selected playlist")
	}
	b.s.Playback.TrackID = "457"
	publish()
	if b.s.CurrentCoverFile != "" || b.s.CurrentCoverTrackID != "" {
		t.Fatal("stale cover shown during track change")
	}
	drain()
	second := b.s.CurrentCoverFile
	if second == first || b.s.CurrentCoverTrackID != "457" || colorAt(second).B != 210 {
		t.Fatal("second current track did not get its own artwork")
	}
	b.s.Playback.TrackID = "458"
	publish()
	drain()
	if b.s.CurrentCoverFile != "" || b.s.CurrentCoverTrackID != "" {
		t.Fatal("no-image track did not get placeholder")
	}
	b.s.Playback.TrackID = "459"
	publish()
	drain()
	if b.s.CurrentCoverFile != second || b.s.CurrentCoverTrackID != "459" || calls["/second.jpg"] != 1 {
		t.Fatal("identical album artwork not reused")
	}
	raw, err := os.ReadFile(filepath.Join(b.dir, "state.json"))
	if err != nil || !bytes.Contains(raw, []byte(`"current_cover_track_id":"459"`)) || bytes.Contains(raw, []byte("p1.music.126.net")) || bytes.Contains(raw, []byte("track-art-")) {
		t.Fatal("current cover state missing or private URL/token leaked")
	}
	b.s.Playback = playbackState{Status: "idle"}
	publish()
	if b.s.CurrentCoverFile != "" || b.s.CurrentCoverTrackID != "" {
		t.Fatal("idle playback retained cover")
	}
	// Bound metadata tokens independently of the 60-PNG disk cache.
	for i := 0; i < directTrackArtLimit+10; i++ {
		d.trackCoverPath(fmt.Sprintf("https://p1.music.126.net/fixture-%d.jpg", i))
	}
	if len(d.trackArtwork) > directTrackArtLimit || len(d.trackArtworkOrder) > directTrackArtLimit {
		t.Fatal("track artwork mappings unbounded")
	}
}
