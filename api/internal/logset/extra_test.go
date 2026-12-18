package logset

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"
)

func TestRotatedMissingDirectory(t *testing.T) {
	if _, err := Rotated(filepath.Join(t.TempDir(), "nope", "log")); err == nil {
		t.Fatal("expected a ReadDir error")
	}
	if _, err := List(filepath.Join(t.TempDir(), "nope", "log")); err == nil {
		t.Fatal("expected List to surface the error")
	}
}

func TestRotatedRelativeLivePath(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	write(t, "pool.log.20240101", "a\n")
	ms, err := Rotated("pool.log")
	if err != nil || len(ms) != 1 || ms[0].Date != "20240101" {
		t.Fatalf("got %+v, %v", ms, err)
	}
}

func TestRotatedSkipsOddEntries(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "pool.log")
	// A directory, a dangling symlink, a symlink to a directory and an
	// overflowing sequence number all match the name pattern but are skipped.
	if err := os.Mkdir(filepath.Join(dir, "pool.log.20240101"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(filepath.Join(dir, "missing"), filepath.Join(dir, "pool.log.20240102")); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(dir, filepath.Join(dir, "pool.log.20240103")); err != nil {
		t.Fatal(err)
	}
	write(t, filepath.Join(dir, "pool.log.20240104.99999999999999999999999"), "x\n")
	write(t, filepath.Join(dir, "pool.log.20240105.2"), "ok\n")
	write(t, filepath.Join(dir, "pool.log.20240105"), "ok\n")
	write(t, filepath.Join(dir, "pool.log.20240101x"), "no\n")

	ms, err := Rotated(live)
	if err != nil {
		t.Fatal(err)
	}
	if got := names(ms); !reflect.DeepEqual(got, []string{"pool.log.20240105", "pool.log.20240105.2"}) {
		t.Fatalf("got %v", got)
	}
}

func TestListSkipsNonRegularLive(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "pool.log")
	if err := os.Mkdir(live, 0o755); err != nil {
		t.Fatal(err)
	}
	ms, err := List(live)
	if err != nil || len(ms) != 0 {
		t.Fatalf("got %+v, %v", ms, err)
	}
}

func TestOpenErrors(t *testing.T) {
	dir := t.TempDir()
	if _, err := (Member{Path: filepath.Join(dir, "missing")}).Open(); err == nil {
		t.Fatal("expected open error")
	}
	bad := filepath.Join(dir, "bad.gz")
	write(t, bad, "this is not gzip")
	if _, err := (Member{Path: bad, Gzip: true}).Open(); err == nil {
		t.Fatal("expected gzip header error")
	}
}

func TestHeadSHA256Errors(t *testing.T) {
	dir := t.TempDir()
	if _, _, err := (Member{Path: filepath.Join(dir, "missing")}).HeadSHA256(4); err == nil {
		t.Fatal("expected open error")
	}
	// A directory opens but cannot be read.
	if _, _, err := (Member{Path: dir}).HeadSHA256(4); err == nil {
		t.Fatal("expected read error")
	}
	short := filepath.Join(dir, "short")
	write(t, short, "abc")
	if _, ok, err := (Member{Path: short}).HeadSHA256(10); err != nil || ok {
		t.Fatalf("short member: ok=%v err=%v", ok, err)
	}
}

func TestMatchesRejections(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "f")
	write(t, p, "hello world\n")
	m := Member{Path: p, Inode: 7, Size: 12}
	h := sha("hello")

	if !m.Matches(7, 5, h, 5) {
		t.Fatal("expected a match")
	}
	if !m.Matches(0, 5, h, 5) {
		t.Fatal("an unknown inode matches on content")
	}
	if m.Matches(7, -1, h, 5) {
		t.Fatal("negative head length")
	}
	if m.Matches(7, 6, h, 5) {
		t.Fatal("head longer than the offset")
	}
	if m.Matches(7, 5, h, 99) {
		t.Fatal("offset beyond the file size")
	}
	if m.Matches(8, 5, h, 5) {
		t.Fatal("different inode")
	}
	if m.Matches(7, 5, sha("other"), 5) {
		t.Fatal("different content")
	}
	gone := Member{Path: filepath.Join(dir, "gone"), Inode: 7, Size: 12}
	if gone.Matches(7, 5, h, 5) {
		t.Fatal("unreadable member cannot match")
	}

	gz := filepath.Join(dir, "f.gz")
	writeGz(t, gz, "hello world\n")
	g := Member{Path: gz, Gzip: true}
	if g.Matches(0, 0, sha(""), 0) {
		t.Fatal("a compressed member with nothing read identifies nothing")
	}
	if !g.Matches(0, 5, h, 5) {
		t.Fatal("compressed member should match by content")
	}
}

func TestInodeOfNonSyscallInfo(t *testing.T) {
	if inodeOf(fakeInfo{}) != 0 {
		t.Fatal("expected zero inode without syscall data")
	}
}

type fakeInfo struct{ os.FileInfo }

func (fakeInfo) Sys() any { return nil }
