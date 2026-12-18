package poolindex

import (
	"compress/gzip"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"

	"cashstratumapi/internal/poolindex/tail"
)

func readAll(t *testing.T, p string) string {
	t.Helper()
	b, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func gzipTo(t *testing.T, p, s string) {
	t.Helper()
	f, err := os.Create(p)
	if err != nil {
		t.Fatal(err)
	}
	zw := gzip.NewWriter(f)
	if _, err := zw.Write([]byte(s)); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
}

// compress replaces a rotated plain file by its .gz, as a rotator does.
func compress(t *testing.T, p string) {
	t.Helper()
	gzipTo(t, p+".gz", readAll(t, p))
	if err := os.Remove(p); err != nil {
		t.Fatal(err)
	}
}

// baseline indexes text as one log file of the same install, in memory.
func baseline(t *testing.T, e *env, text string) View {
	t.Helper()
	p := filepath.Join(t.TempDir(), "cashstratum.log")
	if err := os.WriteFile(p, []byte(text), 0o644); err != nil {
		t.Fatal(err)
	}
	ix, err := Open(Options{Root: e.root, LogPath: p, Memory: true})
	if err != nil {
		t.Fatal(err)
	}
	defer ix.Close()
	return ix.Snapshot()
}

// comparable drops what legitimately differs between one file and a
// rotated set: byte positions.
func comparable(v View) View {
	v.Cursor = tail.Cursor{}
	for i := range v.Blocks {
		v.Blocks[i].Offset = 0
	}
	return v
}

func sameView(t *testing.T, got, want View) {
	t.Helper()
	got, want = comparable(got), comparable(want)
	if sessions(got) != sessions(want) || solvedBlocks(got) != solvedBlocks(want) {
		t.Fatalf("sessions %d/%d blocks %d/%d", sessions(got), sessions(want), solvedBlocks(got), solvedBlocks(want))
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("views differ:\n%+v\n%+v", got, want)
	}
}

func TestRenameWhileClosedResumesWithoutRescan(t *testing.T) {
	for _, gz := range []bool{false, true} {
		t.Run(map[bool]string{false: "plain", true: "gzip"}[gz], func(t *testing.T) {
			e := newEnv(t)
			e.open().Close()
			a, _, _ := extra(201, 4, 9001)
			appendFile(t, e.log, a)
			rot := e.log + ".20261213"
			if err := os.Rename(e.log, rot); err != nil {
				t.Fatal(err)
			}
			// The daemon writes the old inode until it reopens its log path.
			late, _, _ := extra(202, 3, 9002)
			appendFile(t, rot, late)
			c, _, _ := extra(203, 5, 9003)
			appendFile(t, e.log, c)
			whole := readAll(t, rot) + readAll(t, e.log)
			if gz {
				compress(t, rot)
			}

			ix := e.open()
			info := ix.Info()
			if info.Rescanned || info.Resumed != "cashstratum.log.20261213" || info.Reason != "" {
				t.Fatalf("info %+v", info)
			}
			if want := int64(strings.Count(a+late+c, "\n")); info.Lines != want {
				t.Fatalf("lines %d want %d", info.Lines, want)
			}
			sameView(t, ix.Snapshot(), baseline(t, e, whole))
			ix.Close()

			// The next open is an ordinary warm open on the live file.
			ix = e.open()
			defer ix.Close()
			if ix.Info().Rescanned || ix.Info().Lines != 0 || ix.Info().Resumed != "" {
				t.Fatalf("info %+v", ix.Info())
			}
			sameView(t, ix.Snapshot(), baseline(t, e, whole))
		})
	}
}

func TestRenameWhileRunningFollowsBothFiles(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	ix := e.open()
	if ix.Info().Rescanned {
		t.Fatalf("setup rescanned: %+v", ix.Info())
	}
	a, _, _ := extra(211, 4, 9001)
	appendFile(t, e.log, a)
	ix.Sync()
	b, _, _ := extra(212, 2, 9002)
	appendFile(t, e.log, b)
	rot := e.log + ".20261213"
	if err := os.Rename(e.log, rot); err != nil {
		t.Fatal(err)
	}
	// Renamed; until the pool reopens its path it keeps writing the old
	// inode and the path is missing.
	ix.Sync()
	late, _, _ := extra(213, 3, 9003)
	appendFile(t, rot, late)
	ix.Sync()
	late2, _, _ := extra(214, 2, 9004)
	appendFile(t, rot, late2)
	// Reopened: everything goes to the new file from here on.
	c, _, _ := extra(215, 5, 9005)
	appendFile(t, e.log, c)
	ix.Sync()
	e.now = e.now.Add(70 * time.Second)
	ix.Sync()
	ix.Sync()
	if ix.Info().Rescanned || ix.Info().Reason != "" {
		t.Fatalf("info %+v", ix.Info())
	}
	want := baseline(t, e, readAll(t, rot)+readAll(t, e.log))
	sameView(t, ix.Snapshot(), want)
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	// Compressing the drained file later changes nothing on the next open.
	compress(t, rot)
	ix = e.open()
	defer ix.Close()
	if ix.Info().Rescanned || ix.Info().Lines != 0 {
		t.Fatalf("info %+v", ix.Info())
	}
	sameView(t, ix.Snapshot(), want)
}

func TestRestartWhileLogPathMissing(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	rot := e.log + ".20261214"
	if err := os.Rename(e.log, rot); err != nil {
		t.Fatal(err)
	}
	a, _, _ := extra(221, 3, 9001)
	appendFile(t, rot, a)
	ix := e.open()
	if ix.Info().Rescanned || ix.Info().Resumed == "" {
		t.Fatalf("info %+v", ix.Info())
	}
	ix.Close()
	// Still no live log, the rotated file keeps growing, and is reopened
	// from where the last run stopped.
	b, _, _ := extra(222, 2, 9002)
	appendFile(t, rot, b)
	ix = e.open()
	if ix.Info().Rescanned || ix.Info().Lines != int64(strings.Count(b, "\n")) {
		t.Fatalf("info %+v", ix.Info())
	}
	c, _, _ := extra(223, 4, 9003)
	appendFile(t, e.log, c)
	ix.Sync()
	got := ix.Snapshot()
	ix.Close()
	sameView(t, got, baseline(t, e, readAll(t, rot)+readAll(t, e.log)))
}

func TestColdReadOverRotatedSet(t *testing.T) {
	e := newEnv(t)
	more, _, _ := extra(231, 6, 9001, 9002)
	appendFile(t, e.log, more)
	whole := readAll(t, e.log)
	want := baseline(t, e, whole)

	lines := strings.SplitAfter(whole, "\n")
	third := len(lines) / 3
	gzipTo(t, e.log+".20261211.gz", strings.Join(lines[:third], ""))
	if err := os.WriteFile(e.log+".20261212", []byte(strings.Join(lines[third:2*third], "")), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(e.log, []byte(strings.Join(lines[2*third:], "")), 0o644); err != nil {
		t.Fatal(err)
	}
	// Not part of the set.
	if err := os.WriteFile(e.log+".old", []byte(strings.Join(lines[:third], "")), 0o644); err != nil {
		t.Fatal(err)
	}

	ix := e.open()
	if !ix.Info().Rescanned || !strings.Contains(ix.Info().Reason, "no usable cache") {
		t.Fatalf("info %+v", ix.Info())
	}
	if ix.Info().Bytes != int64(len(whole)) {
		t.Fatalf("bytes %d want %d", ix.Info().Bytes, len(whole))
	}
	sameView(t, ix.Snapshot(), want)
	ix.Close()

	// A warm open never decompresses the rotated files: a broken .gz is
	// not even noticed.
	if err := os.WriteFile(e.log+".20261211.gz", []byte("not gzip"), 0o644); err != nil {
		t.Fatal(err)
	}
	ix = e.open()
	defer ix.Close()
	if ix.Info().Rescanned || ix.Info().Lines != 0 {
		t.Fatalf("info %+v", ix.Info())
	}
	sameView(t, ix.Snapshot(), want)

	// A forced rescan reads the set again and says which file failed.
	ix.Close()
	ix2 := e.open(func(o *Options) { o.ForceRescan = true })
	defer ix2.Close()
	if r := ix2.Info().Reason; !strings.Contains(r, "forced") || !strings.Contains(r, "20261211") {
		t.Fatalf("reason %q", r)
	}
}

func TestCursorFileGoneRescansWithReason(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	if err := os.Rename(e.log, e.log+".bak"); err != nil {
		t.Fatal(err)
	}
	s, auth, _ := extra(241, 3, 9001)
	appendFile(t, e.log, s)
	ix := e.open()
	defer ix.Close()
	if !ix.Info().Rescanned || !strings.Contains(ix.Info().Reason, "not among the rotated logs") {
		t.Fatalf("info %+v", ix.Info())
	}
	if sessions(ix.Snapshot()) != auth {
		t.Fatalf("sessions %d", sessions(ix.Snapshot()))
	}
}

func TestReaderFollowsWriter(t *testing.T) {
	e := newEnv(t)
	w := e.open(func(o *Options) { o.Mode = ModeWriter })
	defer w.Close()
	for _, mode := range []Mode{ModeAuto, ModeReader} {
		r := e.open(func(o *Options) { o.Mode = mode })
		if r.Info().Mode != ModeReader || r.Info().Lines != 0 || r.tl != nil {
			t.Fatalf("%v: info %+v", mode, r.Info())
		}
		sameView(t, r.Snapshot(), w.Snapshot())

		s, _, _ := extra(uint64(251+mode), 4, 9001+int(mode))
		appendFile(t, e.log, s)
		if err := w.Sync(); err != nil {
			t.Fatal(err)
		}
		if ch, err := r.Refresh(); err != nil || !ch {
			t.Fatalf("refresh %v %v", ch, err)
		}
		sameView(t, r.Snapshot(), w.Snapshot())
		if ch, _ := r.Refresh(); ch {
			t.Fatal("refresh without writer progress reported a change")
		}

		// The writer compacts: new snapshot and journal, both by rename.
		w.mu.Lock()
		if err := w.compact(); err != nil {
			t.Fatal(err)
		}
		w.mu.Unlock()
		s2, _, _ := extra(uint64(261+mode), 2)
		appendFile(t, e.log, s2)
		w.Sync()
		if _, err := r.Refresh(); err != nil {
			t.Fatal(err)
		}
		sameView(t, r.Snapshot(), w.Snapshot())

		// A value set on the reader survives a reload.
		h := w.Snapshot().Blocks[0].Height
		r.SetBlockReward(h, 123)
		w.mu.Lock()
		w.compact()
		w.mu.Unlock()
		r.Refresh()
		if b := blockAt(r.Snapshot(), h); b == nil || b.Reward != 123 {
			t.Fatalf("local reward lost: %+v", b)
		}
		if r.lines != 0 {
			t.Fatalf("reader parsed %d log lines", r.lines)
		}
		r.Close()
	}
}

func TestReaderToleratesWriterRebuild(t *testing.T) {
	e := newEnv(t)
	w := e.open()
	r := e.open()
	defer r.Close()
	n := sessions(r.Snapshot())
	if n == 0 {
		t.Fatal("empty fixture")
	}
	w.Close()
	// A writer that rebuilds removes the cache files first.
	os.Remove(filepath.Join(e.cacheDir(), snapshotName))
	os.Remove(filepath.Join(e.cacheDir(), journalName))
	if _, err := r.Refresh(); err != nil || sessions(r.Snapshot()) != n {
		t.Fatalf("refresh %v sessions %d", err, sessions(r.Snapshot()))
	}
	w = e.open(func(o *Options) { o.Mode = ModeWriter })
	defer w.Close()
	if ch, err := r.Refresh(); err != nil || !ch || sessions(r.Snapshot()) != n {
		t.Fatalf("refresh %v %v sessions %d", ch, err, sessions(r.Snapshot()))
	}
}

func TestReaderBeforeFirstSnapshot(t *testing.T) {
	e := newEnv(t)
	dir := e.cacheDir()
	if err := os.MkdirAll(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	lk, err := tryLock(filepath.Join(dir, "lock"))
	if err != nil || lk == nil {
		t.Fatal("lock", err)
	}
	r := e.open()
	if r.Info().Mode != ModeReader || r.Info().Reason == "" || sessions(r.Snapshot()) != 0 {
		t.Fatalf("info %+v", r.Info())
	}
	r.Close()
	lk.Close()
	w := e.open()
	defer w.Close()
	if w.Info().Mode != ModeWriter {
		t.Fatalf("info %+v", w.Info())
	}
}

func TestCacheDirIgnoresRootSpelling(t *testing.T) {
	t.Setenv("XDG_CACHE_HOME", filepath.Join(t.TempDir(), "cache"))
	parent := t.TempDir()
	root := filepath.Join(parent, "cashstratum")
	if err := os.Mkdir(root, 0o755); err != nil {
		t.Fatal(err)
	}
	link := filepath.Join(t.TempDir(), "pool")
	if err := os.Symlink(root, link); err != nil {
		t.Fatal(err)
	}
	t.Chdir(parent)
	want := CacheDirFor(root)
	for _, r := range []string{root + "/", root + "//", filepath.Join(root, "logs", ".."), "cashstratum", "./cashstratum/", link, link + "/"} {
		if got := CacheDirFor(r); got != want {
			t.Fatalf("%q: %s want %s", r, got, want)
		}
	}
	if CacheDirFor(parent) == want {
		t.Fatal("different roots share a cache")
	}
}

func TestEachLineStopsAtTornLine(t *testing.T) {
	p := filepath.Join(t.TempDir(), "x.sharelog")
	long := strings.Repeat("y", 300<<10)
	body := "a\n\nbb\n" + long + "\ntorn"
	if err := os.WriteFile(p, []byte(body), 0o644); err != nil {
		t.Fatal(err)
	}
	f, err := os.Open(p)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	var got []string
	end := eachLine(f, 2, int64(len(body)), func(l string) { got = append(got, l) })
	if end != int64(len(body)-len("torn")) || len(got) != 2 || got[0] != "bb" || got[1] != long {
		t.Fatalf("end %d lines %d", end, len(got))
	}
	if end2 := eachLine(f, end, int64(len(body)), func(string) { t.Fatal("torn line delivered") }); end2 != end {
		t.Fatalf("end2 %d", end2)
	}
}
