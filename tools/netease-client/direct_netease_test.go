package main

import (
	"bytes"
	"context"
	"crypto/aes"
	"crypto/md5"
	"encoding/hex"
	"encoding/json"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

type directFixture struct {
	t             *testing.T
	paths         []string
	polls         int
	imageCalls    int
	dailyReply    string
	playlistReply string
	accountReply  string
	listReply     string
	detailLookup  bool
	audioCalls    int
}

func (f *directFixture) RoundTrip(r *http.Request) (*http.Response, error) {
	if r.URL.Host != "interfacepc.music.163.com" || r.Method != "POST" {
		f.t.Fatal("unexpected upstream route")
	}
	path := strings.Replace(r.URL.Path, "/eapi/", "/api/", 1)
	if !directPaths[path] {
		f.t.Fatal("unsupported upstream")
	}
	f.paths = append(f.paths, path)
	raw, _ := io.ReadAll(r.Body)
	r.Body.Close()
	q, e := url.ParseQuery(string(raw))
	if e != nil {
		f.t.Fatal(e)
	}
	encrypted, e := hex.DecodeString(q.Get("params"))
	if e != nil || len(encrypted)%aes.BlockSize != 0 {
		f.t.Fatal("invalid encrypted request")
	}
	block, _ := aes.NewCipher([]byte("e82ckenh8dichen8"))
	plain := make([]byte, len(encrypted))
	for i := 0; i < len(plain); i += aes.BlockSize {
		block.Decrypt(plain[i:i+aes.BlockSize], encrypted[i:i+aes.BlockSize])
	}
	pad := int(plain[len(plain)-1])
	if pad < 1 || pad > 16 {
		f.t.Fatal("padding")
	}
	plain = plain[:len(plain)-pad]
	parts := strings.Split(string(plain), "-36cd479b6b5-")
	if len(parts) != 3 || parts[0] != path {
		f.t.Fatal("protocol path")
	}
	checksum := md5.Sum([]byte("nobody" + path + "use" + parts[1] + "md5forencrypt"))
	if hex.EncodeToString(checksum[:]) != parts[2] {
		f.t.Fatal("protocol checksum")
	}
	var data map[string]any
	dec := json.NewDecoder(strings.NewReader(parts[1]))
	dec.UseNumber()
	if dec.Decode(&data) != nil {
		f.t.Fatal("protocol payload")
	}
	header := dObject(data["header"])
	if len(dText(header["deviceId"])) != 32 {
		f.t.Fatal("device id")
	}
	h := make(http.Header)
	var reply string
	switch path {
	case "/api/login/qrcode/unikey":
		reply = `{"code":200,"unikey":"fake-qr-key"}`
		if r.Header.Get("Cookie") == "" {
			f.t.Fatal("missing request metadata")
		}
	case "/api/login/qrcode/client/login":
		f.polls++
		if f.polls == 1 {
			reply = `{"code":802}`
		} else {
			reply = `{"code":803,"cookie":"raw-cookie-ignored"}`
			h.Add("Set-Cookie", "MUSIC_U=fake-session-token; Secure; HttpOnly")
		}
	case "/api/w/nuser/account/get":
		if !strings.Contains(r.Header.Get("Cookie"), "MUSIC_U=fake-session-token") {
			f.t.Fatal("session absent")
		}
		reply = `{"code":200,"profile":{"userId":9007199254740993,"nickname":"fixture-user","phone":"private-example"}}`
		if f.accountReply != "" {
			reply = f.accountReply
		}
	case "/api/user/playlist":
		if dText(data["uid"]) != "9007199254740993" {
			f.t.Fatal("account id lost")
		}
		reply = `{"code":200,"playlist":[{"id":123,"name":"fixture playlist","trackCount":2,"coverImgUrl":"https://p1.music.126.net/playlist.jpg"}],"more":false}`
		if f.listReply != "" {
			reply = f.listReply
		}
	case "/api/v6/playlist/detail":
		if f.detailLookup && dNum(data["n"]) != maxPlaylistTracks {
			f.t.Fatal("background/detail metadata shape differs")
		}
		reply = `{"code":200,"playlist":{"tracks":[{"id":456,"name":"fixture track","dt":1000,"ar":[{"name":"fixture artist"}],"al":{"picUrl":"http://p1.music.126.net/first.jpg"},"url":"https://example.invalid/do-not-stream"}],"trackIds":[{"id":456},{"id":457}]}}`
		if f.playlistReply != "" {
			reply = f.playlistReply
		}
	case "/api/v3/song/detail":
		reply = `{"code":200,"songs":[{"id":457,"name":"second fixture"}]}`
		if f.detailLookup {
			var ids []map[string]string
			if json.Unmarshal([]byte(dText(data["c"])), &ids) != nil {
				f.t.Fatal("invalid detail IDs")
			}
			songs := []map[string]any{}
			for _, v := range ids {
				songs = append(songs, map[string]any{"id": v["id"], "name": "fixture track"})
			}
			encoded, _ := json.Marshal(map[string]any{"code": 200, "songs": songs})
			reply = string(encoded)
		}
	case "/api/v3/discovery/recommend/songs":
		reply = `{"code":200,"data":{"dailySongs":[{"id":789,"name":"fixture daily","al":{"picUrl":"https://p1.music.126.net/daily.jpg"}}]}}`
		if f.dailyReply != "" {
			reply = f.dailyReply
		}
	case "/api/song/enhance/player/url/v1":
		if dText(data["ids"]) != "[456]" || dText(data["encodeType"]) != "mp3" {
			f.t.Fatal("playback request parameters")
		}
		switch dText(data["level"]) {
		case "exhigh":
			// Preview-only response must be skipped, then standard is requested.
			reply = `{"code":200,"data":[{"id":456,"url":"http://m801.music.126.net/20261227/trial.mp3","type":"mp3","size":4096,"code":200,"freeTrialInfo":{"start":0,"end":30}}]}`
		case "standard":
			reply = `{"code":200,"data":[{"id":456,"url":"http://m801.music.126.net/20261227/fixture.mp3","type":"mp3","size":4096,"code":200,"freeTrialInfo":null}]}`
		default:
			f.t.Fatal("unexpected playback level")
		}
	}
	return &http.Response{StatusCode: 200, Header: h, Body: io.NopCloser(strings.NewReader(reply))}, nil
}

type directAudioFixture struct{ f *directFixture }

func (a directAudioFixture) RoundTrip(r *http.Request) (*http.Response, error) {
	a.f.audioCalls++
	if r.URL.Host != "m801.music.126.net" || r.URL.Scheme != "https" ||
		r.Header.Get("Cookie") != "" || r.Header.Get("Authorization") != "" {
		a.f.t.Fatal("audio escaped allowlist or got cookie")
	}
	data := bytes.Repeat([]byte{0xff, 0xfb, 0x90, 0x64}, 1024)
	return &http.Response{StatusCode: 200, Header: http.Header{"Content-Type": {"audio/mpeg"}},
		Body: io.NopCloser(bytes.NewReader(data)), ContentLength: int64(len(data))}, nil
}

type directImageFixture struct{ f *directFixture }

func (i directImageFixture) RoundTrip(r *http.Request) (*http.Response, error) {
	i.f.imageCalls++
	if r.URL.Host != "p1.music.126.net" || r.URL.Scheme != "https" || r.Header.Get("Cookie") != "" || r.Header.Get("Authorization") != "" {
		i.f.t.Fatal("artwork escaped allowlist or got cookie")
	}
	if r.URL.Path != "/first.jpg" && r.URL.Path != "/daily.jpg" {
		i.f.t.Fatal("not first track artwork")
	}
	return &http.Response{StatusCode: 200, Header: http.Header{"Content-Type": {"image/jpg"}}, Body: io.NopCloser(bytes.NewReader([]byte{0xff, 0xd8, 0xff, 0xd9}))}, nil
}
func directReq(t *testing.T, d *directTransport, method, path string) (int, []byte) {
	t.Helper()
	r, e := http.NewRequestWithContext(context.Background(), method, "https://"+directHost+path, nil)
	if e != nil {
		t.Fatal(e)
	}
	resp, e := d.RoundTrip(r)
	if e != nil {
		t.Fatal(e)
	}
	defer resp.Body.Close()
	b, _ := io.ReadAll(resp.Body)
	for _, secret := range []string{"fake-session-token", "private-example", "do-not-stream", "raw-cookie-ignored"} {
		if bytes.Contains(b, []byte(secret)) {
			t.Fatal("private or audio data exposed")
		}
	}
	return resp.StatusCode, b
}
func TestDirectNetEaseMetadata(t *testing.T) {
	dir := t.TempDir()
	if e := os.Chmod(dir, 0700); e != nil {
		t.Fatal(e)
	}
	file := filepath.Join(dir, "session.json")
	f := &directFixture{t: t}
	d, e := makeDirectTransport(file, f, directImageFixture{f}, directAudioFixture{f})
	if e != nil {
		t.Fatal(e)
	}
	_, raw := directReq(t, d, "GET", "/providers")
	if !bytes.Contains(raw, []byte(`"playback":true`)) || len(f.paths) != 0 {
		t.Fatal("provider playback capability not advertised or used remote data")
	}
	status, raw := directReq(t, d, "POST", "/providers/netease/login")
	var session loginResponse
	if status != 200 || json.Unmarshal(raw, &session) != nil || session.QRURL != "https://music.163.com/login?codekey=fake-qr-key" {
		t.Fatal("QR fixture failed")
	}
	poll := "/providers/netease/login/" + session.SessionID
	_, raw = directReq(t, d, "GET", poll)
	json.Unmarshal(raw, &session)
	if session.Status != "authorizing" {
		t.Fatal("scan status")
	}
	d.qr.checked = time.Time{}
	status, raw = directReq(t, d, "GET", poll)
	json.Unmarshal(raw, &session)
	if status != 200 || session.Status != "logged_in" || session.QRURL != "" {
		t.Fatal("verified login failed")
	}
	info, e := os.Stat(file)
	if e != nil || info.Mode().Perm() != 0600 {
		t.Fatal("session not private")
	}
	status, raw = directReq(t, d, "GET", "/providers/netease/playlists")
	var lists playlistsResponse
	if status != 200 || json.Unmarshal(raw, &lists) != nil || len(lists.Playlists) != 2 || lists.Playlists[0].ID != directDailyID {
		t.Fatal("playlist metadata")
	}
	for _, path := range f.paths {
		if path == "/api/v6/playlist/detail" || path == "/api/v3/discovery/recommend/songs" {
			t.Fatal("list must lazy-load artwork and daily")
		}
	}
	status, raw = directReq(t, d, "GET", "/"+lists.Playlists[1].CoverPath)
	if status != 200 || !bytes.HasPrefix(raw, []byte{0xff, 0xd8, 0xff}) {
		t.Fatal("cover metadata")
	}
	status, raw = directReq(t, d, "GET", "/providers/netease/playlists/123/tracks")
	var songs tracksResponse
	if status != 200 || json.Unmarshal(raw, &songs) != nil || len(songs.Tracks) != 2 || songs.Tracks[0].PlaybackAvailable == nil || !*songs.Tracks[0].PlaybackAvailable {
		t.Fatal("track metadata or missing-track detail")
	}
	status, raw = directReq(t, d, "GET", "/providers/netease/playlists/"+directDailyID+"/tracks")
	if status != 200 || json.Unmarshal(raw, &songs) != nil || len(songs.Tracks) != 1 || songs.Tracks[0].ID != "789" {
		t.Fatal("daily metadata")
	}
	previous := len(f.paths)
	status, _ = directReq(t, d, "POST", "/playback/resolve")
	if status != 400 || len(f.paths) != previous {
		t.Fatal("playback route without an id exposed")
	}
	status, raw = directReq(t, d, "POST", "/playback/resolve?id=456")
	var source audioSource
	if status != 200 || json.Unmarshal(raw, &source) != nil ||
		source.URL != "https://m801.music.126.net/20261227/fixture.mp3" || source.Size != 4096 {
		t.Fatal("playback URL resolution")
	}
	if len(f.paths) != previous+2 || f.paths[len(f.paths)-1] != "/api/song/enhance/player/url/v1" {
		t.Fatal("playback URL did not use the allowlisted endpoint with trial fallback")
	}
	audioResponse, e := d.openAudio(context.Background(), source)
	if e != nil {
		t.Fatal(e)
	}
	audioBytes, _ := io.ReadAll(audioResponse.Body)
	audioResponse.Body.Close()
	if audioResponse.StatusCode != 200 || len(audioBytes) != 4096 || f.audioCalls != 1 {
		t.Fatal("audio stream not fetched from allowlisted CDN")
	}
	status, _ = directReq(t, d, "POST", "/playback/resolve?id=abc")
	if status != 400 || len(f.paths) != previous+2 {
		t.Fatal("non-numeric track id accepted")
	}
	restarted, e := makeDirectTransport(file, f, directImageFixture{f}, directAudioFixture{f})
	if e != nil {
		t.Fatal(e)
	}
	status, raw = directReq(t, restarted, "GET", "/providers")
	if status != 200 || !bytes.Contains(raw, []byte(`"status":"logged_in"`)) {
		t.Fatal("private session not restored")
	}
	status, _ = directReq(t, d, "POST", "/providers/netease/logout")
	if status != 200 {
		t.Fatal("logout")
	}
	status, _ = directReq(t, d, "GET", "/"+lists.Playlists[1].CoverPath)
	if status != 404 {
		t.Fatal("cover token survives logout")
	}
	saved, e := directReadSession(file)
	if e != nil || saved.UserID != "" || len(saved.Cookies) != 0 {
		t.Fatal("logout persistence")
	}
}
func TestDirectCoverAllowlist(t *testing.T) {
	if directImage("http://p1.music.126.net/art.jpg") != "https://p1.music.126.net/art.jpg?param=160y160" {
		t.Fatal("valid image rejected")
	}
	for _, s := range []string{"https://p1.music.126.net/a.mp3", "https://p1.music.126.net.evil.invalid/a.jpg", "https://user@p1.music.126.net/a.jpg", "http://127.0.0.1/a.jpg", "https://p1.music.126.net:8080/a.jpg"} {
		if directImage(s) != "" {
			t.Fatal("unsafe artwork accepted")
		}
	}
}

// All account/session material below is generated for the fixture in t.TempDir.
// This does not read a device session or send any real provider request.
func syntheticSavedBridge(t *testing.T, f *directFixture) (*bridge, *directTransport) {
	t.Helper()
	dir := t.TempDir()
	if err := os.Chmod(dir, 0700); err != nil {
		t.Fatal(err)
	}
	file := filepath.Join(dir, "synthetic-session.json")
	seed, err := makeDirectTransport(file, f, directImageFixture{f}, nil)
	if err != nil {
		t.Fatal(err)
	}
	seed.saved.UserID = "9007199254740993"
	seed.saved.Cookies = map[string]string{"MUSIC_U": "fake-session-token"}
	if err := seed.persist(); err != nil {
		t.Fatal(err)
	}
	restarted, err := makeDirectTransport(file, f, directImageFixture{f}, nil)
	if err != nil {
		t.Fatal(err)
	}
	b := &bridge{g: newMetadataClient(restarted), dir: t.TempDir(), s: blank("netease", nil, 0)}
	b.s.Status = "restoring"
	t.Cleanup(b.cancelCovers)
	return b, restarted
}

func TestRestoreSavedSession(t *testing.T) {
	f := &directFixture{t: t, accountReply: `{"code":503}`}
	b, d := syntheticSavedBridge(t, f)
	if err := b.publish(); err != nil {
		t.Fatal(err)
	}
	read, err := os.ReadFile(filepath.Join(b.dir, "state.json"))
	if err != nil || !bytes.Contains(read, []byte(`"status":"restoring"`)) {
		t.Fatal("startup state not restoring")
	}
	b.refresh()
	if b.s.Status != "restoring" || b.s.PlaybackReady || b.s.QRURL != "" || refreshInterval(b.s.Status) != 5*time.Second {
		t.Fatalf("temporary error became signed-out: %s", b.s.Status)
	}
	// A stale scan tap cannot start QR when a saved login is still unresolved.
	b.login()
	if b.s.Status != "restoring" || b.s.QRURL != "" || d.saved.Cookies["MUSIC_U"] == "" {
		t.Fatal("temporary failure lost the saved login or created QR")
	}
	for _, path := range f.paths {
		if path != "/api/w/nuser/account/get" {
			t.Fatalf("unintended login route: %s", path)
		}
	}
	// A malformed success response also cannot prove session expiry.
	f.accountReply = `{"code":200}`
	b.handle(event{ID: 1, Action: "provider", Resource: "netease"})
	if b.s.Status != "restoring" || d.saved.Cookies["MUSIC_U"] == "" {
		t.Fatal("malformed response discarded saved session")
	}
	f.accountReply = ""
	// Explicit reselect/reconnect retries immediately, without starting QR.
	b.handle(event{ID: 2, Action: "provider", Resource: "netease"})
	if b.s.Status != "logged_in" || !b.s.PlaybackReady || b.s.QRURL != "" || len(b.s.Playlists) != 2 || b.s.EventAck != 2 {
		t.Fatal("saved session did not recover")
	}
	deadline := time.Now().Add(4 * time.Second)
	for b.coverResults != nil && time.Now().Before(deadline) {
		b.coverPollAt = time.Time{}
		b.pollCovers()
		time.Sleep(5 * time.Millisecond)
	}
	if b.coverResults != nil {
		t.Fatal("synthetic cover worker stalled")
	}
	for _, path := range f.paths {
		if strings.Contains(path, "/login/qrcode/") {
			t.Fatal("restore entered QR flow")
		}
	}
}

func TestRestoreDefinitiveStates(t *testing.T) {
	for _, tc := range []struct {
		name, reply, status string
		kept                bool
	}{
		{"expired", `{"code":401}`, "unauthorized", false},
		{"security check", `{"code":405}`, "verification_required", true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			f := &directFixture{t: t, accountReply: tc.reply}
			b, d := syntheticSavedBridge(t, f)
			b.refresh()
			if b.s.Status != tc.status || b.s.PlaybackReady || b.s.QRURL != "" || (d.saved.Cookies["MUSIC_U"] != "") != tc.kept {
				t.Fatalf("unexpected definitive state: %s", b.s.Status)
			}
			saved, err := directReadSession(d.file)
			if err != nil || (saved.Cookies["MUSIC_U"] != "") != tc.kept {
				t.Fatal("session persistence changed incorrectly")
			}
			if tc.kept {
				b.login()
				if b.s.Status != "verification_required" || b.s.QRURL != "" {
					t.Fatal("security verification entered QR flow")
				}
			}
		})
	}
	f := &directFixture{t: t}
	d, err := makeDirectTransport(filepath.Join(t.TempDir(), "empty-session.json"), f, directImageFixture{f}, nil)
	if err != nil {
		t.Fatal(err)
	}
	b := bridge{g: newMetadataClient(d), dir: t.TempDir(), s: blank("netease", nil, 0)}
	b.s.Status = "restoring"
	b.refresh()
	if b.s.Status != "unconfigured" || b.s.PlaybackReady || len(f.paths) != 0 {
		t.Fatal("empty session is not definitively signed out")
	}
	d.qr = directQR{id: "synthetic-expired", status: "waiting", expires: time.Now().Add(-time.Minute)}
	b.refresh()
	if b.s.Status != "unconfigured" {
		t.Fatal("expired QR stuck in restoring")
	}
}

func TestPlaylistTrackCounts(t *testing.T) {
	ids, rows := []map[string]any{}, []map[string]any{}
	for i := 0; i < 125; i++ {
		id := 1000 + i
		ids = append(ids, map[string]any{"id": id})
		if i != 5 {
			rows = append(rows, map[string]any{"id": id, "name": "fixture track"})
		}
	}
	raw, _ := json.Marshal(map[string]any{"code": 200, "playlist": map[string]any{"trackCount": 125, "tracks": rows, "trackIds": ids}})
	f := &directFixture{t: t, playlistReply: string(raw)}
	b, _ := syntheticSavedBridge(t, f)
	b.refresh()
	deadline := time.Now().Add(4 * time.Second)
	for b.coverResults != nil && time.Now().Before(deadline) {
		b.coverPollAt = time.Time{}
		b.pollCovers()
		time.Sleep(5 * time.Millisecond)
	}
	if b.coverResults != nil {
		t.Fatal("cover worker stalled")
	}
	if len(b.s.Playlists) != 2 || b.s.Playlists[0].Count != 1 || b.s.Playlists[1].Count != 125 {
		t.Fatalf("metadata counts incorrect: %+v", b.s.Playlists)
	}
	b.loadPlaylist("123")
	if b.s.Selected == nil || b.s.Selected.Count != 125 || len(b.s.Tracks) != maxPlaylistTracks-1 || b.s.Playlists[1].Count != 125 {
		t.Fatalf("count should include total 125, 29 loaded, missing metadata; selected=%+v loaded=%d", b.s.Selected, len(b.s.Tracks))
	}
	if err := b.publish(); err != nil {
		t.Fatal(err)
	}
	stateJSON, err := os.ReadFile(filepath.Join(b.dir, "state.json"))
	if err != nil {
		t.Fatal(err)
	}
	var actual state
	if json.Unmarshal(stateJSON, &actual) != nil || actual.Selected.Count != 125 || len(actual.Tracks) != maxPlaylistTracks-1 {
		t.Fatal("published total/loaded mismatch")
	}
	b.loadPlaylist(directDailyID)
	if b.s.Selected == nil || b.s.Selected.Count != 1 || len(b.s.Tracks) != 1 {
		t.Fatal("daily detail/count inconsistent")
	}
}

func TestPlaylistPagination(t *testing.T) {
	makeList := func(total, reported int) string {
		ids, rows := []map[string]any{}, []map[string]any{}
		for i := 0; i < total; i++ {
			id := 1000 + i
			ids = append(ids, map[string]any{"id": id})
			if i < maxPlaylistTracks {
				rows = append(rows, map[string]any{"id": id, "name": "fixture track"})
			}
		}
		raw, _ := json.Marshal(map[string]any{"code": 200, "playlist": map[string]any{"trackCount": reported, "tracks": rows, "trackIds": ids}})
		return string(raw)
	}
	f := &directFixture{t: t, detailLookup: true, playlistReply: makeList(34, 32), listReply: `{"code":200,"playlist":[{"id":123,"name":"fixture","trackCount":32}]}`}
	b, _ := syntheticSavedBridge(t, f)
	drain := func() {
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
	b.refresh()
	if b.s.Playlists[1].CountKnown {
		t.Fatal("unvalidated stale 32 advertised")
	}
	drain()
	if !b.s.Playlists[1].CountKnown || b.s.Playlists[1].Count != 34 {
		t.Fatal("count was not corrected before opening detail")
	}
	f.playlistReply = makeList(170, 170)
	b.handle(event{ID: 1, Action: "provider", Resource: "netease"})
	drain()
	if b.s.Playlists[1].Count != 170 {
		t.Fatal("170 total not validated")
	}
	b.handle(event{ID: 2, Action: "playlist", Resource: "123"})
	b.s.Playback = playbackState{Status: "paused", TrackID: "1000"}
	b.queue = append([]track(nil), b.s.Tracks...)
	seen := map[string]bool{}
	for page, want := range []int{30, 30, 30, 30, 30, 20} {
		if b.s.TrackOffset != page*maxPlaylistTracks || b.s.TracksLoaded != want || b.s.TracksTotal != 170 || b.s.TracksHasMore != (page < 5) || b.s.TracksHasPrevious != (page > 0) {
			t.Fatalf("bad page %d: offset %d rows %d total %d more %v", page, b.s.TrackOffset, b.s.TracksLoaded, b.s.TracksTotal, b.s.TracksHasMore)
		}
		for _, row := range b.s.Tracks {
			if seen[row.ID] {
				t.Fatal("duplicate across pages")
			}
			seen[row.ID] = true
		}
		if page < 5 {
			b.handle(event{ID: uint64(3 + page), Action: "playlist_more", Resource: "123"})
			if b.s.EventAck != uint64(3+page) {
				t.Fatal("missing page ack")
			}
		}
	}
	if len(seen) != 170 || len(b.queue) != maxPlaylistTracks || b.s.Playback.Status != "paused" || b.s.Playback.TrackID != "1000" {
		t.Fatal("page missing or playback changed")
	}
	b.handle(event{ID: 20, Action: "playlist_more", Resource: directDailyID})
	if b.s.TrackOffset != 150 {
		t.Fatal("stale playlist callback changed page")
	}
	for i := 0; i < 5; i++ {
		b.handle(event{ID: uint64(21 + i), Action: "playlist_prev", Resource: "123"})
	}
	if b.s.TrackOffset != 0 || len(b.s.Tracks) != maxPlaylistTracks || b.s.Tracks[0].ID != "1000" {
		t.Fatal("previous page failed")
	}
}
