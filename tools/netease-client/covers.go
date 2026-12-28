package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"image"
	_ "image/jpeg"
	"image/png"
	"io"
	"mime"
	"net/url"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"
)

const (
	coverSide         = 96
	maxCoverBytes     = 1024 * 1024
	maxCoverPixels    = 1024 * 1024
	maxThumbnailBytes = 64 * 1024
	coverCacheLimit   = 60
	dailyCoverRefresh = 5 * time.Minute
)

type coverJob struct{ playlistID, opaque, trackID string }
type coverResult struct {
	playlistID, path, trackID, opaque string
	total                             *int
}

// Only the documented relative route and a single opaque ID are allowed.
// This also rejects URLs, traversal attempts, extra query parameters and fragments.
func coverID(path string) (string, bool) {
	if len(path) == 0 || len(path) > 384 {
		return "", false
	}
	u, err := url.Parse(path)
	if err != nil || u.Scheme != "" || u.Host != "" || u.User != nil || u.Opaque != "" || u.Fragment != "" || u.Path != "covers" || u.RawPath != "" {
		return "", false
	}
	q, err := url.ParseQuery(u.RawQuery)
	if err != nil || len(q) != 1 || len(q["id"]) != 1 || !validID(q.Get("id")) {
		return "", false
	}
	return q.Get("id"), true
}

// Playlist IDs remain stable when their first track and artwork change.
func (g *gateway) coverVersion(ctx context.Context, id string) (string, *int, error) {
	ctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	r, err := g.request(ctx, "HEAD", "covers", url.Values{"id": {id}})
	if err != nil {
		return "", nil, err
	}
	resp, err := g.artwork.Do(r)
	if err != nil {
		return "", nil, errors.New("cover unavailable")
	}
	defer resp.Body.Close()
	var total *int
	if n, err := strconv.Atoi(resp.Header.Get("X-Playlist-Count")); err == nil && n >= 0 {
		total = &n
	}
	tag := resp.Header.Get("ETag")
	if resp.StatusCode != 200 || len(tag) != 66 || tag[0] != '"' || tag[65] != '"' {
		return "", total, errors.New("cover unavailable")
	}
	if _, err := hex.DecodeString(tag[1:65]); err != nil {
		return "", total, errors.New("invalid cover version")
	}
	return tag, total, nil
}

func (g *gateway) thumbnail(ctx context.Context, id, version string) ([]byte, error) {
	ctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	r, err := g.request(ctx, "GET", "covers", url.Values{"id": {id}})
	if err != nil {
		return nil, err
	}
	r.Header.Set("Accept", "image/png, image/jpeg")
	resp, err := g.artwork.Do(r)
	if err != nil {
		return nil, errors.New("cover unavailable")
	}
	defer resp.Body.Close()
	typ, _, err := mime.ParseMediaType(resp.Header.Get("Content-Type"))
	if err != nil || resp.StatusCode != 200 || (typ != "image/png" && typ != "image/jpeg") {
		return nil, errors.New("unsupported artwork")
	}
	if version != "" && resp.Header.Get("ETag") != version {
		return nil, errors.New("cover changed while downloading")
	}
	if resp.ContentLength > maxCoverBytes {
		return nil, errors.New("cover too large")
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, maxCoverBytes+1))
	if err != nil || len(raw) > maxCoverBytes {
		return nil, errors.New("cover too large or incomplete")
	}
	c, format, err := image.DecodeConfig(bytes.NewReader(raw))
	if err != nil || (format != "png" && format != "jpeg") || c.Width < 1 || c.Height < 1 || c.Width > 2048 || c.Height > 2048 || c.Width > maxCoverPixels/c.Height {
		return nil, errors.New("unsupported artwork dimensions")
	}
	src, decoded, err := image.Decode(bytes.NewReader(raw))
	if err != nil || decoded != format || ctx.Err() != nil {
		return nil, errors.New("artwork decode failed")
	}
	// Center crop to square; sample four source pixels for inexpensive smoothing.
	bounds := src.Bounds()
	size := bounds.Dx()
	if bounds.Dy() < size {
		size = bounds.Dy()
	}
	x0 := bounds.Min.X + (bounds.Dx()-size)/2
	y0 := bounds.Min.Y + (bounds.Dy()-size)/2
	dst := image.NewRGBA(image.Rect(0, 0, coverSide, coverSide))
	for y := 0; y < coverSide; y++ {
		for x := 0; x < coverSide; x++ {
			var rgba [4]uint32
			for sy := 0; sy < 2; sy++ {
				for sx := 0; sx < 2; sx++ {
					xx := x0 + (x*2+sx)*size/(coverSide*2)
					yy := y0 + (y*2+sy)*size/(coverSide*2)
					r, g, b, a := src.At(xx, yy).RGBA()
					rgba[0] += r
					rgba[1] += g
					rgba[2] += b
					rgba[3] += a
				}
			}
			at := dst.PixOffset(x, y)
			for i, v := range rgba {
				dst.Pix[at+i] = uint8(v / 4 >> 8)
			}
		}
	}
	var out bytes.Buffer
	e := png.Encoder{CompressionLevel: png.BestSpeed}
	if err = e.Encode(&out, dst); err != nil || out.Len() > maxThumbnailBytes || ctx.Err() != nil {
		return nil, errors.New("thumbnail encode failed")
	}
	return out.Bytes(), nil
}

func cacheName(provider, id string) string {
	sum := sha256.Sum256([]byte(provider + "\x00" + id))
	return hex.EncodeToString(sum[:]) + ".png"
}
func cacheFilename(dir, provider, id string) string {
	return filepath.Join(dir, cacheName(provider, id))
}
func cachedThumbnail(path string) bool {
	info, err := os.Lstat(path)
	if err != nil || !info.Mode().IsRegular() || info.Size() < 24 || info.Size() > maxThumbnailBytes {
		return false
	}
	f, err := os.Open(path)
	if err != nil {
		return false
	}
	defer f.Close()
	c, format, err := image.DecodeConfig(io.LimitReader(f, maxThumbnailBytes))
	return err == nil && format == "png" && c.Width == coverSide && c.Height == coverSide
}
func writeThumbnail(dir, path string, data []byte) error {
	f, err := os.CreateTemp(dir, ".cover-")
	if err != nil {
		return err
	}
	name := f.Name()
	defer os.Remove(name)
	if _, err = f.Write(data); err != nil {
		f.Close()
		return err
	}
	if err = f.Close(); err != nil {
		return err
	}
	return os.Rename(name, path)
}
func pruneCovers(dir string) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	type cached struct {
		name  string
		stamp time.Time
	}
	var files []cached
	for _, entry := range entries {
		name := entry.Name()
		if len(name) != 68 || !strings.HasSuffix(name, ".png") {
			continue
		}
		if _, err := hex.DecodeString(name[:64]); err != nil {
			continue
		}
		info, err := entry.Info()
		if err == nil && info.Mode().IsRegular() {
			files = append(files, cached{name, info.ModTime()})
		}
	}
	sort.Slice(files, func(i, j int) bool { return files[i].stamp.After(files[j].stamp) })
	if len(files) > coverCacheLimit {
		for _, file := range files[coverCacheLimit:] {
			_ = os.Remove(filepath.Join(dir, file.name))
		}
	}
}
func trackCoverTag(opaque string) string {
	if !strings.HasPrefix(opaque, directTrackArtPrefix) {
		return ""
	}
	hexID := strings.TrimPrefix(opaque, directTrackArtPrefix)
	if len(hexID) != 64 {
		return ""
	}
	if _, err := hex.DecodeString(hexID); err != nil {
		return ""
	}
	return `"` + hexID + `"`
}

// Artwork follows an exact playback track ID, not the selected playlist's
// first cover. Schedule only one current-track request, ahead of playlist work.
func (b *bridge) syncCurrentCover() {
	id, opaque := b.s.Playback.TrackID, ""
	if b.s.Status == "logged_in" && b.s.Playback.Status != "idle" && validID(id) {
		for _, list := range [][]track{b.queue, b.s.Tracks} {
			for _, t := range list {
				if t.ID == id && trackCoverTag(t.coverOpaque) != "" {
					opaque = t.coverOpaque
					break
				}
			}
			if opaque != "" {
				break
			}
		}
	} else {
		id = ""
	}
	if id != b.currentCoverTrackID || opaque != b.currentCoverOpaque {
		b.cancelCovers()
		b.currentCoverTrackID, b.currentCoverOpaque, b.currentCoverPath = id, opaque, ""
		b.currentCoverJob = nil
		if id != "" && opaque != "" {
			b.currentCoverJob = &coverJob{trackID: id, opaque: opaque}
		}
		b.resumeCovers()
	}
	b.s.CurrentCoverFile, b.s.CurrentCoverTrackID = "", ""
	if id != "" && b.currentCoverPath != "" {
		b.s.CurrentCoverFile, b.s.CurrentCoverTrackID = b.currentCoverPath, id
	}
}
func (b *bridge) cancelCovers() {
	if b.coverCancel != nil {
		b.coverCancel()
		b.coverCancel = nil
	}
	b.coverResults = nil
	b.coverPollAt = time.Time{}
}
func (b *bridge) queueCovers(jobs []coverJob) {
	b.cancelCovers()
	b.coverJobs = jobs
	b.dailyCoverJob = nil
	for _, job := range jobs {
		if job.playlistID == directDailyID {
			j := job
			b.dailyCoverJob = &j
			b.dailyCoverAt = time.Now().Add(dailyCoverRefresh)
			break
		}
	}
	b.resumeCovers()
}
func (b *bridge) resumeCovers() {
	if b.s.Status != "logged_in" || b.coverResults != nil {
		return
	}
	if b.dailyCoverJob != nil && !time.Now().Before(b.dailyCoverAt) {
		queued := false
		for _, job := range b.coverJobs {
			if job.playlistID == directDailyID {
				queued = true
				break
			}
		}
		if !queued {
			b.coverJobs = append([]coverJob{*b.dailyCoverJob}, b.coverJobs...)
		}
		b.dailyCoverAt = time.Now().Add(dailyCoverRefresh)
	}
	jobs := append([]coverJob(nil), b.coverJobs...)
	if b.currentCoverJob != nil {
		jobs = append([]coverJob{*b.currentCoverJob}, jobs...)
	}
	if len(jobs) == 0 {
		return
	}
	dir, err := filepath.Abs(filepath.Join(b.dir, "covers"))
	if err != nil || os.MkdirAll(dir, 0700) != nil {
		return
	}
	if info, err := os.Lstat(dir); err != nil || !info.IsDir() {
		return
	}
	ctx, cancel := context.WithCancel(context.Background())
	b.coverCancel = cancel
	results := make(chan coverResult, 31)
	b.coverResults = results
	g, provider := b.g, b.s.Provider
	if b.coverSlot == nil {
		b.coverSlot = make(chan struct{}, 1)
	}
	slot := b.coverSlot
	// One bounded fetch/decode at a time; the bridge remains free to handle control events.
	go func() {
		defer close(results)
		select {
		case slot <- struct{}{}:
		case <-ctx.Done():
			return
		}
		defer func() { <-slot }()
		defer pruneCovers(dir)
		pruneCovers(dir)
		for _, job := range jobs {
			if ctx.Err() != nil {
				return
			}
			result := coverResult{playlistID: job.playlistID, trackID: job.trackID, opaque: job.opaque}
			version, key := "", job.opaque
			if job.trackID != "" {
				version = trackCoverTag(job.opaque)
			}
			if job.playlistID != "" {
				var err error
				version, result.total, err = g.coverVersion(ctx, job.opaque)
				if ctx.Err() != nil {
					return
				}
				if err != nil {
					// Missing artwork must not keep the previous cover.
					select {
					case results <- result:
					case <-ctx.Done():
						return
					}
					continue
				}
				key = "playlist-art:" + version
			}
			path := cacheFilename(dir, provider, key)
			if !cachedThumbnail(path) {
				data, err := g.thumbnail(ctx, job.opaque, version)
				if ctx.Err() != nil {
					return
				}
				if err == nil && writeThumbnail(dir, path, data) == nil {
					result.path = path
				}
			} else {
				result.path = path
			}
			if result.path != "" {
				now := time.Now()
				_ = os.Chtimes(path, now, now)
				pruneCovers(dir)
				if !cachedThumbnail(path) {
					result.path = ""
				}
			}
			// Report ordinary failures as completed as well, so they do not retry on every metadata refresh.
			select {
			case results <- result:
			case <-ctx.Done():
				return
			}
		}
	}()
}
func (b *bridge) pollCovers() {
	if b.coverResults == nil || time.Now().Before(b.coverPollAt) {
		return
	}
	b.coverPollAt = time.Now().Add(850 * time.Millisecond)
	// Batch ready results to avoid repainting repeatedly in quick succession.
	for {
		select {
		case r, ok := <-b.coverResults:
			if !ok {
				b.cancelCovers()
				return
			}
			if r.trackID != "" {
				if r.trackID == b.currentCoverTrackID && r.opaque == b.currentCoverOpaque {
					b.currentCoverPath = r.path
					b.currentCoverJob = nil
				}
				continue
			}
			if r.playlistID == directDailyID {
				b.dailyCoverAt = time.Now().Add(dailyCoverRefresh)
			}
			for i, job := range b.coverJobs {
				if job.playlistID == r.playlistID {
					b.coverJobs = append(b.coverJobs[:i], b.coverJobs[i+1:]...)
					break
				}
			}
			for i := range b.s.Playlists {
				if b.s.Playlists[i].ID == r.playlistID {
					b.s.Playlists[i].CoverFile = r.path
					if r.total != nil {
						b.s.Playlists[i].Count = *r.total
						b.s.Playlists[i].CountKnown = true
					}
					break
				}
			}
			if b.s.Selected != nil && b.s.Selected.ID == r.playlistID {
				b.s.Selected.CoverFile = r.path
				// Keep selected total fixed to the current metadata page snapshot.
			}
		default:
			return
		}
	}
}
