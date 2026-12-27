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
		if _, err = g.thumbnail(context.Background(), opaque); err == nil {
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
