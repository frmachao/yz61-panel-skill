package main

import (
	"fmt"
	"net/http"
	"testing"
)

// The panel refresh button uses the existing same-provider event. It must
// read current counts through the metadata route, not reset the audio queue.
func TestSameProviderPlaylistRefresh(t *testing.T) {
	count, calls := 3, 0
	g := mockMetadataClient(t, func(w http.ResponseWriter, r *http.Request) {
		if r.Method != "GET" || r.URL.Path != "/providers/netease/playlists" {
			t.Errorf("unexpected refresh request %s %s", r.Method, r.URL.Path)
			w.WriteHeader(404)
			return
		}
		calls++
		fmt.Fprintf(w, `{"playlists":[{"id":"test-list","name":"Metadata fixture","count":%d,"type":"playlist"}],"nickname":"Fixture"}`, count)
	})
	b := bridge{g: g, dir: t.TempDir(), s: blank("netease", []descriptor{{
		ID: "netease", Available: true, Status: "logged_in",
		Capabilities: capabilities{Playlists: true, Playback: true},
	}}, 0)}
	b.s.Status = "logged_in"
	b.s.Playback.Status = "playing"
	b.queue = []track{{ID: "fixture-track"}}
	b.queueAt = 0
	b.handle(event{ID: 1, Action: "provider", Resource: "netease", Provider: "netease"})
	if calls != 1 || len(b.s.Playlists) != 1 || b.s.Playlists[0].Count != 3 {
		t.Fatal("initial playlist metadata not loaded")
	}
	count = 7
	b.handle(event{ID: 2, Action: "provider", Resource: "netease", Provider: "netease"})
	if calls != 2 || b.s.EventAck != 2 || b.s.Playlists[0].Count != 7 {
		t.Fatal("same-provider refresh did not publish new count and ack")
	}
	if b.s.Playback.Status != "playing" || len(b.queue) != 1 || b.queue[0].ID != "fixture-track" || b.queueAt != 0 {
		t.Fatal("metadata refresh altered playback queue")
	}
}
