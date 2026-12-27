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
	t          *testing.T
	paths      []string
	polls      int
	imageCalls int
	audioCalls int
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
	case "/api/user/playlist":
		if dText(data["uid"]) != "9007199254740993" {
			f.t.Fatal("account id lost")
		}
		reply = `{"code":200,"playlist":[{"id":123,"name":"fixture playlist","trackCount":2,"coverImgUrl":"https://p1.music.126.net/playlist.jpg"}],"more":false}`
	case "/api/v6/playlist/detail":
		reply = `{"code":200,"playlist":{"tracks":[{"id":456,"name":"fixture track","dt":1000,"ar":[{"name":"fixture artist"}],"al":{"picUrl":"http://p1.music.126.net/first.jpg"},"url":"https://example.invalid/do-not-stream"}],"trackIds":[{"id":456},{"id":457}]}}`
	case "/api/v3/song/detail":
		reply = `{"code":200,"songs":[{"id":457,"name":"second fixture"}]}`
	case "/api/v3/discovery/recommend/songs":
		reply = `{"code":200,"data":{"dailySongs":[{"id":789,"name":"fixture daily","al":{"picUrl":"https://p1.music.126.net/daily.jpg"}}]}}`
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
