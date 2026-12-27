package main

import (
	"context"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

type bridgeMockTransport func(*http.Request) (*http.Response, error)

func (f bridgeMockTransport) RoundTrip(r *http.Request) (*http.Response, error) { return f(r) }
func mockMetadataClient(t *testing.T, handler http.HandlerFunc) *gateway {
	t.Helper()
	return newMetadataClient(bridgeMockTransport(func(r *http.Request) (*http.Response, error) {
		if r.URL.Scheme != "https" || r.URL.Host != "direct.netease.invalid" || r.Header.Get("Authorization") != "" {
			t.Error("unexpected destination or authorization header")
			return nil, fmt.Errorf("invalid mock request")
		}
		w := httptest.NewRecorder()
		handler(w, r)
		resp := w.Result()
		resp.Request = r
		return resp, nil
	}))
}
func TestMetadataRoutes(t *testing.T) {
	calls := 0
	g := mockMetadataClient(t, func(w http.ResponseWriter, r *http.Request) {
		calls++
		if r.URL.Path == "/providers" {
			http.Redirect(w, r, "https://untrusted.invalid/", 302)
			return
		}
		io.WriteString(w, `{}`)
	})
	for _, test := range []struct {
		method, path string
		query        url.Values
	}{{"POST", "playback/resolve", nil}, {"GET", "playback/resolve", url.Values{"id": {"456"}}}, {"POST", "playback/resolve", url.Values{"id": {"../x"}}}, {"POST", "playback/resolve", url.Values{"id": {"456"}, "x": {"1"}}}, {"GET", "stream", url.Values{"id": {"abc"}}}, {"GET", "providers/local/playlists", nil}, {"GET", "providers/netease/playlists/../tracks", nil}, {"GET", "https://untrusted.invalid/", nil}, {"GET", "covers", url.Values{"id": {"abc"}, "url": {"https://untrusted.invalid"}}}, {"POST", "covers", url.Values{"id": {"abc"}}}, {"GET", "providers/netease/logout", nil}} {
		if _, err := g.request(context.Background(), test.method, test.path, test.query); err == nil {
			t.Errorf("unexpectedly allowed %s %s", test.method, test.path)
		}
	}
	if calls != 0 {
		t.Fatal("disallowed route touched transport")
	}
	if _, err := g.request(context.Background(), "POST", "playback/resolve", url.Values{"id": {"456"}}); err != nil {
		t.Fatal("allowed playback route refused")
	}
	if err := g.call("GET", "providers", nil); err == nil || calls != 1 {
		t.Fatal("redirect escaped metadata transport")
	}
}
func TestMetadataState(t *testing.T) {
	calls := 0
	g := mockMetadataClient(t, func(w http.ResponseWriter, r *http.Request) {
		calls++
		w.Header().Set("Content-Type", "application/json")
		switch r.URL.Path {
		case "/providers":
			io.WriteString(w, `{"providers":[{"id":"netease","name":"网易云音乐","available":true,"status":"signed_out","capabilities":{"login":true,"playlists":true,"playback":true}},{"id":"local","name":"Other","available":true,"capabilities":{"playback":true}}]}`)
		case "/providers/netease/login":
			io.WriteString(w, `{"session_id":"test-session","status":"waiting","qr_url":"https://music.163.com/login?codekey=test","expires_in":120}`)
		case "/providers/netease/login/test-session":
			io.WriteString(w, `{"session_id":"test-session","status":"logged_in"}`)
		case "/providers/netease/playlists":
			io.WriteString(w, `{"playlists":[{"id":"list-1","name":"测试歌单","count":1,"type":"playlist"}],"nickname":"Tester"}`)
		case "/providers/netease/playlists/list-1/tracks":
			io.WriteString(w, `{"tracks":[{"provider":"netease","id":"track-1","title":"Track metadata","artist":"Artist","playback_available":true}]}`)
		case "/providers/netease/logout":
			io.WriteString(w, `{"status":"signed_out"}`)
		default:
			t.Errorf("unexpected mock route %s", r.URL.Path)
			w.WriteHeader(404)
		}
	})
	b := bridge{g: g, dir: t.TempDir(), s: blank("netease", nil, 0)}
	b.refresh()
	if b.s.Status != "unconfigured" || len(b.s.Providers) != 1 || !b.s.Providers[0].Capabilities.Playback || b.s.PlaybackReady {
		t.Fatal("playback capability not advertised")
	}
	b.handle(event{ID: 1, Action: "login"})
	if b.s.Status != "waiting" || b.s.QRURL == "" || b.s.EventAck != 1 {
		t.Fatal("login not started")
	}
	b.pollLogin()
	if b.s.Status != "logged_in" || b.s.QRURL != "" || len(b.s.Playlists) != 1 {
		t.Fatal("login not completed")
	}
	if !b.s.PlaybackReady {
		t.Fatal("logged in but not playback-ready")
	}
	b.handle(event{ID: 2, Action: "playlist", Resource: "list-1"})
	if len(b.s.Tracks) != 1 || b.s.Selected == nil || b.s.Tracks[0].PlaybackAvailable == nil || !*b.s.Tracks[0].PlaybackAvailable {
		t.Fatal("playable tracks invalid")
	}
	before := calls
	b.handle(event{ID: 3, Action: "stop"})
	if b.s.EventAck != 3 || !b.s.Capabilities.Playback || !b.s.PlaybackReady || b.s.Playback.Status != "idle" {
		t.Fatal("idle stop changed playback state")
	}
	if calls != before {
		t.Fatal("playback event called provider")
	}
	b.handle(event{ID: 4, Action: "provider", Resource: "local"})
	if b.s.Provider != "netease" || calls != before {
		t.Fatal("other provider route not denied")
	}
	if err := b.publish(); err != nil {
		t.Fatal(err)
	}
	raw, _ := os.ReadFile(filepath.Join(b.dir, "state.json"))
	if strings.Contains(string(raw), "now_playing") || !strings.Contains(string(raw), `"playback_ready":true`) ||
		!strings.Contains(string(raw), `"playback":{"status":"idle"}`) || !strings.Contains(string(raw), `"event_ack":4`) {
		t.Fatal("UI playback state invalid")
	}
	b.handle(event{ID: 5, Action: "logout"})
	if b.s.Status != "unconfigured" || len(b.s.Tracks) != 0 || len(b.s.Playlists) != 0 {
		t.Fatal("logout retained private metadata")
	}
	b.fail(apiError{401})
	if b.s.Status != "unauthorized" || b.s.PlaybackReady {
		t.Fatal("authorization failure not reflected")
	}
}
func TestDirectConfig(t *testing.T) {
	p := filepath.Join(t.TempDir(), "config.json")
	raw := `{"mode":"direct","session_file":"/tmp/test-session.json"}`
	_ = os.WriteFile(p, []byte(raw), 0644)
	if _, err := readConfig(p); err == nil {
		t.Fatal("public configuration accepted")
	}
	_ = os.Chmod(p, 0600)
	if _, err := readConfig(p); err != nil {
		t.Fatal(err)
	}
	for _, invalid := range []string{`{"mode":"direct","session_file":"relative"}`, `{"mode":"remote","session_file":"/tmp/test-session.json"}`, `{"base_url":"https://example.test/","token":"test-only"}`, `{"mode":"direct","session_file":"/tmp/test-session.json","token":"test-only"}`} {
		_ = os.WriteFile(p, []byte(invalid), 0600)
		if _, err := readConfig(p); err == nil {
			t.Fatal("legacy or invalid configuration accepted")
		}
	}
}
