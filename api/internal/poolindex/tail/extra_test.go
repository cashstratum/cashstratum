package tail

import (
	"bytes"
	"context"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"testing"
	"time"
)

func skipIfRoot(t *testing.T) {
	t.Helper()
	if os.Geteuid() == 0 {
		t.Skip("file modes are not enforced for root")
	}
}

func TestNewMissingFileWithCursor(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	if tl, err := New(p, &Cursor{}, Options{}); err != nil || tl == nil {
		t.Fatalf("zero-offset cursor on a missing file: %v", err)
	}
	if _, err := New(p, &Cursor{Offset: 5}, Options{}); !errors.Is(err, ErrCursorMismatch) {
		t.Fatalf("got %v, want ErrCursorMismatch", err)
	}
}

func TestFollowErrors(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	appendTo(t, p, "abc\n")

	closed := mustOpen(t, p)
	closed.Close()
	if _, err := Follow(p, closed, 0, Options{}); err == nil {
		t.Fatal("expected stat error for a closed file")
	}

	f := mustOpen(t, p)
	defer f.Close()
	if _, err := Follow(p, f, 100, Options{}); !errors.Is(err, ErrCursorMismatch) {
		t.Fatalf("got %v, want ErrCursorMismatch", err)
	}
}

func TestCursorEmptyAndDraining(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	tl, err := New(p, nil, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if c := tl.Cursor(); !reflect.DeepEqual(c, Cursor{}) {
		t.Fatalf("cursor of an idle tailer = %+v", c)
	}
	tl.Close()

	// Rename the file away: while the path is missing the cursor follows the
	// file being drained.
	now := time.Unix(1000, 0)
	tl, err = New(p, nil, Options{Now: func() time.Time { return now }, Drain: time.Minute})
	if err != nil {
		t.Fatal(err)
	}
	defer tl.Close()
	appendTo(t, p, "one\n")
	poll(t, tl)
	appendTo(t, p+".1", "")
	if err := os.Rename(p, p+".1"); err != nil {
		t.Fatal(err)
	}
	appendTo(t, p, "two\n")
	got := poll(t, tl)
	if !reflect.DeepEqual(texts(got), []string{"two"}) {
		t.Fatalf("got %v", texts(got))
	}
	if !tl.Draining() {
		t.Fatal("old file should be draining")
	}
	// Force cur away to observe the old file's cursor.
	cur := tl.cur
	tl.cur = nil
	c := tl.Cursor()
	tl.cur = cur
	if c.Offset != 4 {
		t.Fatalf("draining cursor offset = %d, want 4", c.Offset)
	}
}

func TestPollDrainDeadlineFinalRead(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	now := time.Unix(1000, 0)
	tl, err := New(p, nil, Options{Now: func() time.Time { return now }, Drain: time.Minute})
	if err != nil {
		t.Fatal(err)
	}
	defer tl.Close()
	appendTo(t, p, "a\n")
	poll(t, tl)
	if err := os.Rename(p, p+".1"); err != nil {
		t.Fatal(err)
	}
	appendTo(t, p, "b\n")
	poll(t, tl)
	appendTo(t, p+".1", "late\n")
	now = now.Add(2 * time.Minute)
	got := poll(t, tl)
	if !reflect.DeepEqual(texts(got), []string{"late"}) {
		t.Fatalf("got %v", texts(got))
	}
	if tl.Draining() {
		t.Fatal("drain should have ended")
	}
}

func TestPollOldReadErrorDropsOld(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	now := time.Unix(1000, 0)
	tl, err := New(p, nil, Options{Now: func() time.Time { return now }, Drain: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	defer tl.Close()
	appendTo(t, p, "a\n")
	poll(t, tl)
	os.Rename(p, p+".1")
	appendTo(t, p, "b\n")
	poll(t, tl)
	if !tl.Draining() {
		t.Fatal("expected draining")
	}
	tl.old.f.Close()
	poll(t, tl)
	if tl.Draining() {
		t.Fatal("a failing old file should be dropped")
	}
}

func TestPollStatError(t *testing.T) {
	dir := t.TempDir()
	file := filepath.Join(dir, "file")
	appendTo(t, file, "x\n")
	// A path below a regular file fails with ENOTDIR, not ENOENT.
	p := filepath.Join(file, "log")

	idle, _ := New(p, nil, Options{})
	if err := idle.Poll(func(Line) {}); err != nil {
		t.Fatalf("idle tailer should wait quietly: %v", err)
	}

	tl, _ := New(p, nil, Options{})
	f := mustOpen(t, file)
	tl.cur = &source{f: f, ino: 1}
	defer tl.Close()
	if err := tl.Poll(func(Line) {}); err == nil {
		t.Fatal("expected the stat error to surface")
	}
}

func TestPollRotationReadError(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	tl, _ := New(p, nil, Options{})
	defer tl.Close()
	appendTo(t, p, "a\n")
	poll(t, tl)
	tl.cur.f.Close()
	os.Rename(p, p+".1")
	appendTo(t, p, "b\n")
	if err := tl.Poll(func(Line) {}); err == nil {
		t.Fatal("expected read error on the rotated-away file")
	}
}

func TestPollOpenErrors(t *testing.T) {
	skipIfRoot(t)
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	appendTo(t, p, "a\n")
	if err := os.Chmod(p, 0); err != nil {
		t.Fatal(err)
	}
	tl, _ := New(p, nil, Options{})
	defer tl.Close()
	if err := tl.Poll(func(Line) {}); err == nil {
		t.Fatal("expected open error on an unreadable first file")
	}

	// Rotation onto an unreadable replacement.
	os.Chmod(p, 0o644)
	tl2, _ := New(p, nil, Options{})
	defer tl2.Close()
	poll(t, tl2)
	os.Rename(p, p+".1")
	appendTo(t, p, "b\n")
	os.Chmod(p, 0)
	if err := tl2.Poll(func(Line) {}); err == nil {
		t.Fatal("expected open error on the replacement file")
	}
}

func TestReadSkipsOverlongLineAndStripsCR(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	tl, _ := New(p, nil, Options{})
	defer tl.Close()
	big := bytes.Repeat([]byte("x"), maxLine+chunkSize)
	appendTo(t, p, string(big))
	appendTo(t, p, "\nok\r\n")
	got := poll(t, tl)
	// The overlong prefix is skipped; what is left of that line and the next
	// are delivered.
	if len(got) < 1 || got[len(got)-1].Text != "ok" {
		t.Fatalf("got %d lines, last %q", len(got), texts(got))
	}
}

func TestReadError(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	appendTo(t, p, "a\n")
	f := mustOpen(t, p)
	f.Close()
	tl, _ := New(p, nil, Options{})
	s := &source{f: f}
	if err := tl.read(s, func(Line) {}); err == nil {
		t.Fatal("expected read error on a closed file")
	}
}

func TestRun(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	appendTo(t, p, "a\n")
	tl, _ := New(p, nil, Options{Poll: time.Millisecond})
	defer tl.Close()
	ctx, cancel := context.WithCancel(context.Background())
	got := make(chan string, 4)
	done := make(chan error, 1)
	go func() {
		done <- tl.Run(ctx, func(l Line) {
			got <- l.Text
			cancel()
		})
	}()
	select {
	case s := <-got:
		if s != "a" {
			t.Fatalf("got %q", s)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timeout")
	}
	if err := <-done; !errors.Is(err, context.Canceled) {
		t.Fatalf("Run returned %v", err)
	}
}

func TestRunToleratesPollError(t *testing.T) {
	dir := t.TempDir()
	file := filepath.Join(dir, "file")
	appendTo(t, file, "x\n")
	tl, _ := New(filepath.Join(file, "log"), nil, Options{Poll: time.Millisecond})
	tl.cur = &source{f: mustOpen(t, file), ino: 1}
	defer tl.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Millisecond)
	defer cancel()
	if err := tl.Run(ctx, func(Line) {}); !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("Run returned %v", err)
	}
}

type noSysInfo struct{ os.FileInfo }

func (noSysInfo) Sys() any { return nil }

func TestInodeOfNonSyscallInfo(t *testing.T) {
	if inodeOf(noSysInfo{}) != 0 {
		t.Fatal("expected zero inode without syscall data")
	}
}

func TestFollowStatErrorOnClosedFile(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	if err := os.WriteFile(p, []byte("a\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	f, err := os.Open(p)
	if err != nil {
		t.Fatal(err)
	}
	f.Close()
	if _, err := Follow(p, f, 0, Options{}); err == nil {
		t.Fatal("Follow on a closed file must report the stat error")
	}
}

func TestRunSurvivesENOTDIR(t *testing.T) {
	dir := t.TempDir()
	sub := filepath.Join(dir, "sub")
	if err := os.Mkdir(sub, 0o755); err != nil {
		t.Fatal(err)
	}
	p := filepath.Join(sub, "log")
	if err := os.WriteFile(p, []byte("a\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	tl, err := New(p, nil, Options{Poll: time.Millisecond})
	if err != nil {
		t.Fatal(err)
	}
	if err := tl.Poll(func(Line) {}); err != nil {
		t.Fatal(err)
	}
	// Turn the parent directory into a plain file so Stat fails with
	// ENOTDIR, which Poll reports rather than treating as a missing log.
	if err := os.RemoveAll(sub); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(sub, []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Millisecond)
	defer cancel()
	if err := tl.Run(ctx, func(Line) {}); !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("Run = %v, want deadline exceeded", err)
	}
}

func TestDrainingFileTruncatedRestartsFromStart(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	if err := os.WriteFile(p, []byte("one\ntwo\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	tl, err := New(p, nil, Options{Drain: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	var got []string
	collect := func(l Line) { got = append(got, string(l.Text)) }
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(p, p+".1"); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte("new\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	if !tl.Draining() {
		t.Fatal("rotated-away file should be draining")
	}
	if err := os.WriteFile(p+".1", []byte("x\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	want := []string{"one", "two", "new", "x"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("got %q, want %q", got, want)
	}
}

func TestCursorCarriesDrainPosition(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	if err := os.WriteFile(p, []byte("one\ntwo\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	tl, err := New(p, nil, Options{Drain: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	defer tl.Close()
	if err := tl.Poll(func(Line) {}); err != nil {
		t.Fatal(err)
	}
	if d := tl.Cursor().Drain; d != (DrainPos{}) {
		t.Fatalf("drain position without a rotation: %+v", d)
	}
	if err := os.Rename(p, p+".1"); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte("new\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := tl.Poll(func(Line) {}); err != nil {
		t.Fatal(err)
	}
	st, err := os.Stat(p + ".1")
	if err != nil {
		t.Fatal(err)
	}
	c := tl.Cursor()
	want := DrainPos{Inode: inodeOf(st), Offset: 8, HeadLen: 8}
	f, err := os.Open(p + ".1")
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	want.HeadSHA256 = headHash(f, 8)
	if c.Offset != 4 || c.Drain != want {
		t.Fatalf("cursor %+v want drain %+v", c, want)
	}
}

func TestAdoptDrainsAFileFromOffset(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	old := p + ".1"
	if err := os.WriteFile(old, []byte("seen\nlate\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte("live\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	st, err := os.Stat(p)
	if err != nil {
		t.Fatal(err)
	}
	f, err := os.Open(p)
	if err != nil {
		t.Fatal(err)
	}
	c := Cursor{Inode: inodeOf(st), Offset: 5, Size: 5, HeadLen: 5, HeadSHA256: headHash(f, 5)}
	f.Close()
	now := time.Unix(1000, 0)
	tl, err := New(p, &c, Options{Drain: time.Minute, Now: func() time.Time { return now }})
	if err != nil {
		t.Fatal(err)
	}
	defer tl.Close()

	short, err := os.Open(old)
	if err != nil {
		t.Fatal(err)
	}
	if err := tl.Adopt(short, 100); err != ErrCursorMismatch {
		t.Fatalf("adopt past the end: %v", err)
	}
	short.Close()
	closed, _ := os.Open(old)
	closed.Close()
	if err := tl.Adopt(closed, 0); err == nil {
		t.Fatal("adopt of a closed file must report the stat error")
	}

	of, err := os.Open(old)
	if err != nil {
		t.Fatal(err)
	}
	if err := tl.Adopt(of, 5); err != nil {
		t.Fatal(err)
	}
	if !tl.Draining() || tl.Cursor().Drain.Offset != 5 {
		t.Fatalf("cursor %+v", tl.Cursor())
	}
	var got []string
	collect := func(l Line) { got = append(got, l.Text) }
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	f2, err := os.OpenFile(old, os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	f2.WriteString("later\n")
	f2.Close()
	now = now.Add(2 * time.Minute)
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	if want := []string{"late", "later"}; !reflect.DeepEqual(got, want) || tl.Draining() {
		t.Fatalf("got %q draining %v", got, tl.Draining())
	}
}

func TestRotatedAgainWhileDrainingFinishesOldFile(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "log")
	if err := os.WriteFile(p, []byte("a\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	tl, err := New(p, nil, Options{Drain: time.Hour})
	if err != nil {
		t.Fatal(err)
	}
	defer tl.Close()
	var got []string
	collect := func(l Line) { got = append(got, l.Text) }
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(p, p+".1"); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte("b\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	// A late line lands on the first file, then a second rotation happens
	// before the next poll.
	f, err := os.OpenFile(p+".1", os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	f.WriteString("a2\n")
	f.Close()
	if err := os.Rename(p, p+".2"); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte("c\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := tl.Poll(collect); err != nil {
		t.Fatal(err)
	}
	if want := []string{"a", "b", "a2", "c"}; !reflect.DeepEqual(got, want) {
		t.Fatalf("got %q want %q", got, want)
	}
}
