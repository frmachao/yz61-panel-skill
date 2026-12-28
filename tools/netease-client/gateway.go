package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

// The synthetic base never resolves over a network. All requests use the in-process
// metadata-only transport; the adapter owns official NetEase HTTPS and session storage.
const directBase = "https://direct.netease.invalid/"

type config struct {
	Mode        string `json:"mode"`
	SessionFile string `json:"session_file"`
	CAFile      string `json:"ca_file,omitempty"`
}
type gateway struct {
	api, artwork *http.Client
	audio        audioOpener
}
type apiError struct{ code int }

func (e apiError) Error() string { return fmt.Sprintf("metadata HTTP %d", e.code) }
func validateConfig(c config) error {
	if c.Mode != "direct" || !filepath.IsAbs(c.SessionFile) || c.CAFile != "" && !filepath.IsAbs(c.CAFile) {
		return errors.New("direct mode requires an absolute session file path")
	}
	return nil
}
func readConfig(path string) (config, error) {
	var c config
	f, err := os.Open(path)
	if err != nil {
		return c, errors.New("cannot open direct configuration")
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil || !st.Mode().IsRegular() || st.Mode().Perm()&0077 != 0 || st.Size() > 16384 {
		return c, errors.New("direct configuration must be a private regular file")
	}
	d := json.NewDecoder(io.LimitReader(f, 16385))
	d.DisallowUnknownFields()
	if d.Decode(&c) != nil || d.Decode(new(any)) != io.EOF {
		return c, errors.New("invalid direct configuration")
	}
	return c, validateConfig(c)
}
func createGateway(c config) (*gateway, error) {
	if err := validateConfig(c); err != nil {
		return nil, err
	}
	rt, err := newDirectTransport(c)
	if err != nil {
		return nil, errors.New("NetEase metadata adapter unavailable")
	}
	if rt == nil {
		return nil, errors.New("NetEase metadata adapter unavailable")
	}
	return newMetadataClient(rt), nil
}
func newMetadataClient(rt http.RoundTripper) *gateway {
	denyRedirect := func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }
	g := &gateway{api: &http.Client{Transport: rt, Timeout: 16 * time.Second, CheckRedirect: denyRedirect}, artwork: &http.Client{Transport: rt, Timeout: 20 * time.Second, CheckRedirect: denyRedirect}}
	if opener, ok := rt.(audioOpener); ok {
		g.audio = opener
	}
	return g
}
func validID(s string) bool {
	if len(s) == 0 || len(s) > 256 || s == "." || s == ".." {
		return false
	}
	for _, c := range s {
		if !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strings.ContainsRune("._~-", c)) {
			return false
		}
	}
	return true
}
func allowedMetadataRoute(method, path string, query url.Values) bool {
	if path == "covers" {
		return (method == "GET" || method == "HEAD") && len(query) == 1 && len(query["id"]) == 1 && validID(query.Get("id"))
	}
	if path == "playback/resolve" {
		return method == "POST" && len(query) == 1 && len(query["id"]) == 1 && validID(query.Get("id"))
	}
	if len(query) != 0 {
		return false
	}
	if path == "providers" {
		return method == "GET"
	}
	if path == "providers/netease/login" || path == "providers/netease/logout" {
		return method == "POST"
	}
	if path == "providers/netease/playlists" {
		return method == "GET"
	}
	parts := strings.Split(path, "/")
	if len(parts) == 4 && parts[0] == "providers" && parts[1] == "netease" && parts[2] == "login" {
		return method == "GET" && validID(parts[3])
	}
	if len(parts) == 6 && parts[0] == "providers" && parts[1] == "netease" && parts[2] == "playlists" && validID(parts[3]) && parts[4] == "tracks" && method == "GET" {
		offset, err := strconv.Atoi(parts[5])
		return err == nil && offset >= 0 && offset%maxPlaylistTracks == 0
	}
	return len(parts) == 5 && parts[0] == "providers" && parts[1] == "netease" && parts[2] == "playlists" && validID(parts[3]) && parts[4] == "tracks" && method == "GET"
}
func (g *gateway) request(ctx context.Context, method, path string, query url.Values) (*http.Request, error) {
	if !allowedMetadataRoute(method, path, query) {
		return nil, errors.New("metadata-only route refused")
	}
	u := directBase + path
	if len(query) > 0 {
		u += "?" + query.Encode()
	}
	r, err := http.NewRequestWithContext(ctx, method, u, nil)
	if err != nil {
		return nil, errors.New("invalid metadata request")
	}
	r.Header.Set("Accept", "application/json")
	return r, nil
}
func (g *gateway) call(method, path string, out any) error {
	r, err := g.request(context.Background(), method, path, nil)
	if err != nil {
		return err
	}
	resp, err := g.api.Do(r)
	if err != nil {
		return errors.New("NetEase metadata service unreachable")
	}
	defer resp.Body.Close()
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return apiError{resp.StatusCode}
	}
	b, err := io.ReadAll(io.LimitReader(resp.Body, 512*1024+1))
	if err != nil || len(b) > 512*1024 {
		return errors.New("metadata response too large or incomplete")
	}
	if out != nil && json.Unmarshal(b, out) != nil {
		return errors.New("invalid metadata response")
	}
	return nil
}

type capabilities struct {
	Login      bool `json:"login"`
	Playlists  bool `json:"playlists"`
	Playback   bool `json:"playback"`
	Standalone bool `json:"standalone"`
}
type descriptor struct {
	ID           string       `json:"id"`
	Name         string       `json:"name"`
	Available    bool         `json:"available"`
	Status       string       `json:"status,omitempty"`
	Capabilities capabilities `json:"capabilities"`
	Reason       string       `json:"reason,omitempty"`
}
type playlist struct {
	ID         string `json:"id"`
	Name       string `json:"name"`
	Count      int    `json:"count"`
	CountKnown bool   `json:"count_known"`
	Type       string `json:"type"`
	CoverFile  string `json:"cover_file,omitempty"`
}

// Wire metadata never accepts a cover_file path from the gateway.
type playlistWire struct {
	ID         string `json:"id"`
	Name       string `json:"name"`
	Count      int    `json:"count"`
	CountKnown *bool  `json:"count_known,omitempty"`
	Type       string `json:"type"`
	CoverPath  string `json:"cover_path"`
}
type track struct {
	Provider          string `json:"provider,omitempty"`
	ID                string `json:"id"`
	Title             string `json:"title"`
	Artist            string `json:"artist"`
	Duration          int64  `json:"duration_ms,omitempty"`
	PlaybackAvailable *bool  `json:"playback_available,omitempty"`
	coverOpaque       string // private metadata; retained in track/queue copies, never written to state
}
type providersResponse struct {
	Providers []descriptor `json:"providers"`
}
type playlistsResponse struct {
	Playlists []playlistWire `json:"playlists"`
	Nickname  string         `json:"nickname"`
	Partial   bool           `json:"partial"`
}

const maxPlaylistTracks = 30

type tracksResponse struct {
	Offset     int               `json:"offset"`
	HasMore    bool              `json:"has_more"`
	Total      *int              `json:"total,omitempty"`
	Tracks     []track           `json:"tracks"`
	CoverPaths map[string]string `json:"cover_paths,omitempty"`
}
type loginResponse struct {
	SessionID string `json:"session_id"`
	Status    string `json:"status"`
	QRURL     string `json:"qr_url"`
	ExpiresIn int    `json:"expires_in"`
}
