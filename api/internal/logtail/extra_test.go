package logtail

import (
	"context"
	"io"
	"log"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

// logRecorder collects Logf messages from the tailer goroutine.
type logRecorder struct {
	mu   sync.Mutex
	msgs []string
}

func (r *logRecorder) logf(format string, args ...any) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.msgs = append(r.msgs, format)
}

func (r *logRecorder) has(sub string) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	for _, m := range r.msgs {
		if strings.Contains(m, sub) {
			return true
		}
	}
	return false
}

func waitFor(t *testing.T, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", what)
		}
		time.Sleep(5 * time.Millisecond)
	}
}

// start runs the tailer and returns a stop func that cancels it and waits
// for Run to return.
func start(tl *Tailer) (stop func()) {
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		tl.Run(ctx)
		close(done)
	}()
	return func() {
		cancel()
		<-done
	}
}

func appendTo(t *testing.T, path, s string) {
	t.Helper()
	f, err := os.OpenFile(path, os.O_APPEND|os.O_WRONLY|os.O_CREATE, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if _, err := f.WriteString(s); err != nil {
		t.Fatal(err)
	}
}

func TestRun_MissingFileRetriesThenRecovers(t *testing.T) {
	path := filepath.Join(t.TempDir(), "ckpool.log")
	rec := &logRecorder{}
	lines := make(chan string, 8)
	tl := New(path, func(l string) { lines <- l })
	tl.Logf = rec.logf
	stop := start(tl)
	defer stop()

	waitFor(t, "unreadable log message", func() bool { return rec.has("unreadable") })
	if tl.Healthy() {
		t.Fatal("tailer must not be healthy while the file is missing")
	}

	appendTo(t, path, "")
	waitForHealthy(t, tl, 5*time.Second)
	appendTo(t, path, "hello\r\nworld\n")
	got := waitForLines(t, lines, 2, 5*time.Second)
	if got[0] != "hello" || got[1] != "world" {
		t.Fatalf("lines = %q, want hello/world with terminators stripped", got)
	}
}

func TestRun_StopsWhileFileMissing(t *testing.T) {
	tl := New(filepath.Join(t.TempDir(), "absent.log"), nil)
	tl.Logf = func(string, ...any) {}
	stop := start(tl)
	time.Sleep(30 * time.Millisecond)
	stop()
}

func TestRun_NilOnLineDiscards(t *testing.T) {
	path := filepath.Join(t.TempDir(), "ckpool.log")
	appendTo(t, path, "old\n")
	tl := New(path, nil)
	tl.Logf = func(string, ...any) {}
	stop := start(tl)
	defer stop()
	waitForHealthy(t, tl, 5*time.Second)
	appendTo(t, path, "a line\nanother\n")
	time.Sleep(3 * PollInterval)
	if !tl.Healthy() {
		t.Fatal("tailer should stay healthy while discarding lines")
	}
}

func TestRun_TruncationInPlaceResumesFromStart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "ckpool.log")
	appendTo(t, path, "first line of the history\nsecond line of the history\n")
	rec := &logRecorder{}
	lines := make(chan string, 8)
	tl := New(path, func(l string) { lines <- l })
	tl.Logf = rec.logf
	stop := start(tl)
	defer stop()
	waitForHealthy(t, tl, 5*time.Second)
	// Let the poll loop record the file size before shrinking it.
	time.Sleep(3 * PollInterval)

	if err := os.Truncate(path, 0); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "truncation message", func() bool { return rec.has("truncated") })
	appendTo(t, path, "after\n")
	got := waitForLines(t, lines, 1, 5*time.Second)
	if got[0] != "after" {
		t.Fatalf("got %q, want the line written after truncation", got)
	}
}

func TestRun_FileRemovedGoesUnhealthyThenRecovers(t *testing.T) {
	path := filepath.Join(t.TempDir(), "ckpool.log")
	appendTo(t, path, "x\n")
	lines := make(chan string, 8)
	tl := New(path, func(l string) { lines <- l })
	tl.Logf = func(string, ...any) {}
	tl.Drain = 50 * time.Millisecond
	stop := start(tl)
	defer stop()
	waitForHealthy(t, tl, 5*time.Second)

	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "unhealthy after removal", func() bool { return !tl.Healthy() })

	// A different file appears at the path: it is a rotation, so it is read
	// from its start.
	appendTo(t, path, "fresh\n")
	if got := waitForLines(t, lines, 1, 5*time.Second); got[0] != "fresh" {
		t.Fatalf("got %q, want fresh", got)
	}
}

func TestRun_DrainFlushesPartialLineAndReadsNewFile(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "ckpool.log")
	appendTo(t, path, "seed\n")
	rec := &logRecorder{}
	lines := make(chan string, 16)
	tl := New(path, func(l string) { lines <- l })
	tl.Logf = rec.logf
	tl.Drain = 150 * time.Millisecond
	stop := start(tl)
	defer stop()
	waitForHealthy(t, tl, 5*time.Second)

	if err := os.Rename(path, path+".1"); err != nil {
		t.Fatal(err)
	}
	appendTo(t, path, "new-1\nnew-2\n")
	waitFor(t, "rotation noticed", func() bool { return rec.has("rotated") })
	// The daemon still writes to the old inode: a whole line, then a
	// fragment with no newline that only the drain flush can deliver.
	appendTo(t, path+".1", "late\n")
	time.Sleep(PollInterval)
	appendTo(t, path+".1", "tail-fragment")

	got := waitForLines(t, lines, 4, 5*time.Second)
	want := []string{"late", "tail-fragment", "new-1", "new-2"}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("lines = %q, want %q", got, want)
		}
	}
	if !rec.has("drained") {
		t.Fatal("expected a drained message")
	}
}

func TestRun_DrainWithNilOnLineAndPartial(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "ckpool.log")
	appendTo(t, path, "seed\n")
	rec := &logRecorder{}
	tl := New(path, nil)
	tl.Logf = rec.logf
	tl.Drain = 50 * time.Millisecond
	stop := start(tl)
	defer stop()
	waitForHealthy(t, tl, 5*time.Second)
	appendTo(t, path, "partial-no-newline")
	time.Sleep(2 * PollInterval)
	if err := os.Rename(path, path+".1"); err != nil {
		t.Fatal(err)
	}
	appendTo(t, path, "n\n")
	waitFor(t, "drain finished", func() bool { return rec.has("drained") })
}

func TestRun_StopsDuringDrain(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "ckpool.log")
	appendTo(t, path, "seed\n")
	rec := &logRecorder{}
	tl := New(path, nil)
	tl.Logf = rec.logf
	tl.Drain = time.Hour
	stop := start(tl)
	waitForHealthy(t, tl, 5*time.Second)
	if err := os.Rename(path, path+".1"); err != nil {
		t.Fatal(err)
	}
	appendTo(t, path, "n\n")
	waitFor(t, "rotation noticed", func() bool { return rec.has("rotated") })
	stop()
}

func TestRun_ReadErrorReopens(t *testing.T) {
	// A directory opens fine but every read fails, exercising the
	// read-error reopen path.
	dir := t.TempDir()
	rec := &logRecorder{}
	tl := New(dir, nil)
	tl.Logf = rec.logf
	stop := start(tl)
	waitFor(t, "read error message", func() bool { return rec.has("read error") })
	stop()
}

func TestRun_AlreadyCancelledReturnsImmediately(t *testing.T) {
	tl := New(filepath.Join(t.TempDir(), "x.log"), nil)
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	done := make(chan struct{})
	go func() {
		tl.Run(ctx)
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatal("Run did not return for a cancelled context")
	}
}

func TestLogf_DefaultsToStdLogger(t *testing.T) {
	prev := log.Writer()
	log.SetOutput(io.Discard)
	defer log.SetOutput(prev)
	New("x", nil).logf("hello %d", 1)
}

func TestOpenFile_MissingPath(t *testing.T) {
	tl := New(filepath.Join(t.TempDir(), "nope"), nil)
	if _, _, _, err := tl.openFile(); err == nil {
		t.Fatal("openFile on a missing path must fail")
	}
	if tl.havePrevIno {
		t.Fatal("a failed open must not record an inode")
	}
}

func TestOpenFile_NewInodeStartsAtZero(t *testing.T) {
	path := filepath.Join(t.TempDir(), "log")
	appendTo(t, path, "abc\n")
	tl := New(path, nil)
	f, _, sz, err := tl.openFile()
	if err != nil {
		t.Fatal(err)
	}
	if pos, _ := f.Seek(0, io.SeekCurrent); pos != sz || sz != 4 {
		t.Fatalf("first open should sit at EOF, pos=%d size=%d", pos, sz)
	}
	f.Close()

	if err := os.Rename(path, path+".1"); err != nil {
		t.Fatal(err)
	}
	appendTo(t, path, "new\n")
	f, _, _, err = tl.openFile()
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if pos, _ := f.Seek(0, io.SeekCurrent); pos != 0 {
		t.Fatalf("a new inode must start at offset 0, got %d", pos)
	}
}

type noSysInfo struct{ os.FileInfo }

func (noSysInfo) Sys() any { return nil }

func TestInodeOf_UnsupportedSysIsZero(t *testing.T) {
	st, err := os.Stat(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	if inodeOf(st) == 0 {
		t.Fatal("expected a real inode for a real file")
	}
	if got := inodeOf(noSysInfo{st}); got != 0 {
		t.Fatalf("inodeOf without Stat_t = %d, want 0", got)
	}
}

func TestRun_StopsWhileFileRemoved(t *testing.T) {
	path := filepath.Join(t.TempDir(), "ckpool.log")
	appendTo(t, path, "x\n")
	tl := New(path, nil)
	tl.Logf = func(string, ...any) {}
	stop := start(tl)
	waitForHealthy(t, tl, 5*time.Second)
	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "unhealthy after removal", func() bool { return !tl.Healthy() })
	stop()
}
