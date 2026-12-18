package poolindex

import (
	"bytes"
	"compress/gzip"
	"context"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestModeString(t *testing.T) {
	for m, want := range map[Mode]string{ModeAuto: "auto", ModeWriter: "writer", ModeReader: "reader"} {
		if m.String() != want {
			t.Fatalf("%d: %q", m, m.String())
		}
	}
}

func TestCacheDirForVariants(t *testing.T) {
	root := t.TempDir()
	xdg := t.TempDir()
	t.Setenv("XDG_CACHE_HOME", xdg)
	if d := CacheDirFor(root); !strings.HasPrefix(d, filepath.Join(xdg, "cashtop")) {
		t.Fatalf("xdg: %s", d)
	}

	home := t.TempDir()
	t.Setenv("XDG_CACHE_HOME", "")
	t.Setenv("HOME", home)
	if d := CacheDirFor(root); !strings.HasPrefix(d, filepath.Join(home, ".cache", "cashtop")) {
		t.Fatalf("home: %s", d)
	}

	// Without a home directory the temp dir stands in.
	t.Setenv("HOME", "")
	if d := CacheDirFor(root); !strings.HasPrefix(d, filepath.Join(os.TempDir(), ".cache", "cashtop")) {
		t.Fatalf("no home: %s", d)
	}

	// A symlinked spelling shares the cache; a missing root keeps its
	// cleaned absolute form.
	link := filepath.Join(t.TempDir(), "link")
	if err := os.Symlink(root, link); err != nil {
		t.Fatal(err)
	}
	if CacheDirFor(link) != CacheDirFor(root) {
		t.Fatal("symlink spelling should share the cache")
	}
	missing := filepath.Join(root, "nope", "..", "gone")
	if CacheDirFor(missing) != CacheDirFor(filepath.Join(root, "gone")) {
		t.Fatal("missing roots are cleaned")
	}
}

func TestOpenCacheDirUnusable(t *testing.T) {
	e := newEnv(t)
	blocker := filepath.Join(t.TempDir(), "file")
	if err := os.WriteFile(blocker, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	ix := e.open(func(o *Options) { o.CacheDir = filepath.Join(blocker, "sub") })
	if !strings.Contains(ix.Info().Reason, "cache unavailable") || ix.Info().Persistent {
		t.Fatalf("info %+v", ix.Info())
	}
	ix.Close()

	// The lock path is a directory, so it cannot be opened as a file.
	dir := t.TempDir()
	if err := os.Mkdir(filepath.Join(dir, "lock"), 0o700); err != nil {
		t.Fatal(err)
	}
	ix = e.open(func(o *Options) { o.CacheDir = dir })
	defer ix.Close()
	if !strings.Contains(ix.Info().Reason, "cache unavailable") {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestOpenWriterErrLockedAndRoundStoreError(t *testing.T) {
	e := newEnv(t)
	w := e.open()
	defer w.Close()
	if _, err := Open(Options{Root: e.root, Mode: ModeWriter}); !errors.Is(err, ErrLocked) {
		t.Fatalf("got %v", err)
	}

	e2 := newEnv(t)
	file := filepath.Join(t.TempDir(), "store")
	if err := os.WriteFile(file, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := Open(Options{Root: e2.root, RoundStore: file}); err == nil {
		t.Fatal("expected a round store error")
	}
}

func TestOpenMemoryForced(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory, o.ForceRescan = true, true })
	defer ix.Close()
	if ix.Info().Reason != "forced" || ix.Info().Persistent {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestOpenForcedWithCache(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	ix := e.open(func(o *Options) { o.ForceRescan = true })
	defer ix.Close()
	if ix.Info().Reason != "forced" || !ix.Info().Rescanned {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestLogDirectoryRemovedRescansEmpty(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	if err := os.RemoveAll(filepath.Dir(e.log)); err != nil {
		t.Fatal(err)
	}
	ix := e.open()
	defer ix.Close()
	if !ix.Info().Rescanned || !strings.Contains(ix.Info().Reason, "log changed since the cursor was saved") {
		t.Fatalf("info %+v", ix.Info())
	}
}

// truncatedGz writes a gzip stream whose body is cut off after n bytes.
func truncatedGz(t *testing.T, p, s string) {
	t.Helper()
	var buf bytes.Buffer
	zw := gzip.NewWriter(&buf)
	zw.Write([]byte(s))
	zw.Close()
	b := buf.Bytes()
	if err := os.WriteFile(p, b[:len(b)*2/3], 0o644); err != nil {
		t.Fatal(err)
	}
}

func TestResumeRotatedGzShorterThanCursor(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	whole := readAll(t, e.log)
	if len(whole) < 5000 {
		t.Fatalf("fixture too small: %d", len(whole))
	}
	// The compressed member keeps the head the cursor hashed but lost the rest.
	if err := os.Rename(e.log, e.log+".20261213.bak"); err != nil {
		t.Fatal(err)
	}
	os.Remove(e.log + ".20261213.bak")
	gzipTo(t, e.log+".20261213.gz", whole[:4200])
	s, _, _ := extra(301, 2, 9001)
	appendFile(t, e.log, s)
	ix := e.open()
	defer ix.Close()
	if !ix.Info().Rescanned || !strings.Contains(ix.Info().Reason, "is shorter than the cursor") {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestColdReadSkipsUnreadableMembers(t *testing.T) {
	e := newEnv(t)
	more, _, _ := extra(311, 6, 9001)
	appendFile(t, e.log, more)
	whole := readAll(t, e.log)
	lines := strings.SplitAfter(whole, "\n")
	half := len(lines) / 2
	// A body that breaks mid-stream, and a member that cannot be opened at all.
	truncatedGz(t, e.log+".20261210.gz", strings.Join(lines[:half], ""))
	gzipTo(t, e.log+".20261211.gz", "x")
	if err := os.WriteFile(e.log+".20261212", []byte("data\n"), 0o000); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(e.log+".20261213", []byte(strings.Join(lines[half:], "")), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(e.log); err != nil {
		t.Fatal(err)
	}
	ix := e.open()
	defer ix.Close()
	r := ix.Info().Reason
	if !strings.Contains(r, "20261210") || (os.Geteuid() != 0 && !strings.Contains(r, "20261212")) {
		t.Fatalf("reason %q", r)
	}
	if ix.Info().Rescanned != true {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestResumeFromPlainRotatedAtOffset(t *testing.T) {
	// A saved cursor in a rotated member that is not the newest: the live
	// log exists too and the member is read from the offset, then handed on.
	e := newEnv(t)
	e.open().Close()
	a, _, _ := extra(321, 3, 9001)
	appendFile(t, e.log, a)
	if err := os.Rename(e.log, e.log+".20261201"); err != nil {
		t.Fatal(err)
	}
	b, _, _ := extra(322, 3, 9002)
	if err := os.WriteFile(e.log+".20261202", []byte(b), 0o644); err != nil {
		t.Fatal(err)
	}
	c, _, _ := extra(323, 3, 9003)
	appendFile(t, e.log, c)
	ix := e.open()
	defer ix.Close()
	if ix.Info().Rescanned || ix.Info().Resumed != "cashstratum.log.20261201" {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestRunAndSyncAndSetters(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Tail.Poll = time.Millisecond; o.WorkEvery = time.Millisecond })
	s, auth, _ := extra(331, 3, 9001)
	before := sessions(ix.Snapshot())
	appendFile(t, e.log, s)
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() { ix.Run(ctx); close(done) }()
	deadline := time.Now().Add(10 * time.Second)
	for sessions(ix.Snapshot()) < before+auth && time.Now().Before(deadline) {
		time.Sleep(5 * time.Millisecond)
	}
	cancel()
	<-done
	if sessions(ix.Snapshot()) != before+auth {
		t.Fatal("Run did not index the appended lines")
	}

	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	ix.SetTip(0)
	ix.SetTip(777)
	ix.SetTip(777)
	if ix.Snapshot().Tip != 777 {
		t.Fatal("tip")
	}
	h := ix.Snapshot().Blocks[0].Height
	ix.SetBlockStatus(h, "pending")
	ix.SetBlockReward(h, 5)
	ix.SetBlockReward(h, 5)
	ix.SetBlockHash(h, "abc")
	ix.SetBlockHash(h, "abc")
	ix.SetBlockHash(h+100000, "zzz")
	ix.Close()
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	ix.Close()
}

func TestRunAndSyncAsReader(t *testing.T) {
	e := newEnv(t)
	w := e.open()
	defer w.Close()
	r := e.open(func(o *Options) { o.Mode = ModeReader; o.Tail.Poll = time.Millisecond })
	defer r.Close()
	if err := r.Sync(); err != nil {
		t.Fatal(err)
	}
	r.SetTip(4242)
	if r.Snapshot().Tip != 4242 {
		t.Fatal("reader tip")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Millisecond)
	defer cancel()
	r.Run(ctx)
}

func TestRunDefaultPollCancelled(t *testing.T) {
	e := newEnv(t)
	ix := e.open()
	defer ix.Close()
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	ix.Run(ctx)
}
