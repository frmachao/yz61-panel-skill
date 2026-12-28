package main

import (
	"bytes"
	"testing"
	"time"
)

type progressPipe struct{ bytes.Buffer }

func (*progressPipe) Close() error { return nil }

func TestReportedPosition(t *testing.T) {
	for _, line := range []string{"ANS_TIME_POSITION=NaN", "ANS_TIME_POSITION=-1", "ANS_TIME_POSITION=+Inf", "ANS_TIME_POSITION=1e10", "unrelated"} {
		if _, ok := reportedPosition(line); ok {
			t.Fatalf("accepted %q", line)
		}
	}
	if n, ok := reportedPosition("ANS_TIME_POSITION=23.5"); !ok || n != 23500 {
		t.Fatalf("got %d %v", n, ok)
	}
	pipe := &progressPipe{}
	p := &audioPlayer{in: pipe, started: true, lines: make(chan string, 2), exited: make(chan error, 1)}
	b := bridge{player: p, s: state{Playback: playbackState{Status: "playing", DurationMs: 50000}}}
	b.pollPlayback()
	if pipe.String() != "pausing_keep_force get_time_pos\n" {
		t.Fatalf("unexpected query %q", pipe.String())
	}
	p.lines <- "ANS_TIME_POSITION=23.5"
	b.pollPlayback()
	if b.s.Playback.PositionMs == nil || *b.s.Playback.PositionMs != 23500 {
		t.Fatal("missing sample")
	}
	p.lines <- "ANS_TIME_POSITION=80.0"
	b.pollPlayback()
	if *b.s.Playback.PositionMs != 23500 {
		t.Fatal("accepted out of range sample")
	}
	b.s.Playback.Status = "paused"
	p.positionQueryAt = time.Time{}
	pipe.Reset()
	b.pollPlayback()
	if pipe.Len() != 0 || *b.s.Playback.PositionMs != 23500 {
		t.Fatal("paused player queried or last sample lost")
	}
	b.s.Playback.Status = "playing"
	p.positionSampleAt = time.Now().Add(-6 * time.Second)
	b.pollPlayback()
	if b.s.Playback.PositionMs != nil {
		t.Fatal("stale sample still shown")
	}
}
