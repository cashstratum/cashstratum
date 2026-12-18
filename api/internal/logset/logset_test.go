package logset

import (
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func write(t *testing.T, p, s string) {
	t.Helper()
	if err := os.WriteFile(p, []byte(s), 0o644); err != nil {
		t.Fatal(err)
	}
}

func writeGz(t *testing.T, p, s string) {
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

func names(ms []Member) []string {
	var out []string
	for _, m := range ms {
		out = append(out, filepath.Base(m.Path))
	}
	return out
}

func TestListOrderAndPattern(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "cashstratum.log")
	write(t, live, "live\n")
	write(t, live+".20261213", "d13\n")
	write(t, live+".20261213.1", "d13-1\n")
	writeGz(t, live+".20261212.gz", "d12\n")
	writeGz(t, live+".20261213.2.gz", "d13-2\n")
	writeGz(t, live+".20261210.10.gz", "d10-10\n")
	writeGz(t, live+".20261210.9.gz", "d10-9\n")
	// Not members: wrong shapes, other logs, temporaries.
	for _, n := range []string{"cashstratum.log.1", "cashstratum.log-20261213", "cashstratum.log.2026121",
		"cashstratum.log.20261213.gz.tmp", "cashstratum.log.20261213.bz2", "ckpool.log.20261213",
		"xcashstratum.log.20261213", "cashstratum.log.20261213.x"} {
		write(t, filepath.Join(dir, n), "no\n")
	}
	if err := os.Mkdir(filepath.Join(dir, "cashstratum.log.20261201"), 0o755); err != nil {
		t.Fatal(err)
	}
	ms, err := List(live)
	if err != nil {
		t.Fatal(err)
	}
	want := []string{"cashstratum.log.20261210.9.gz", "cashstratum.log.20261210.10.gz", "cashstratum.log.20261212.gz",
		"cashstratum.log.20261213", "cashstratum.log.20261213.1", "cashstratum.log.20261213.2.gz", "cashstratum.log"}
	if got := names(ms); strings.Join(got, " ") != strings.Join(want, " ") {
		t.Fatalf("got %v\nwant %v", got, want)
	}
	if !ms[len(ms)-1].Live || ms[0].Live || !ms[0].Gzip || ms[3].Gzip || ms[1].Seq != 10 || ms[2].Date != "20261212" {
		t.Fatalf("fields: %+v", ms)
	}
	if ms[2].Name != "cashstratum.log.20261212" {
		t.Fatalf("name %q", ms[2].Name)
	}
}

func TestPlainPreferredOverGzOfSameName(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "a.log")
	write(t, live+".20261213", "plain\n")
	writeGz(t, live+".20261213.gz", "plain\n")
	ms, err := List(live)
	if err != nil {
		t.Fatal(err)
	}
	if len(ms) != 1 || ms[0].Gzip {
		t.Fatalf("members %+v", ms)
	}
	// Once the plain file is gone the .gz takes its place.
	os.Remove(live + ".20261213")
	ms, _ = List(live)
	if len(ms) != 1 || !ms[0].Gzip || ms[0].Name != "a.log.20261213" {
		t.Fatalf("members %+v", ms)
	}
}

func TestMissingLiveIsOmitted(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "a.log")
	write(t, live+".20261213", "x\n")
	ms, err := List(live)
	if err != nil || len(ms) != 1 || ms[0].Live {
		t.Fatalf("%v %+v", err, ms)
	}
	if _, err := List(filepath.Join(dir, "nope", "a.log")); err == nil {
		t.Fatal("missing dir should fail")
	}
}

func TestOpenIsTransparent(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "a.log")
	body := strings.Repeat("line of log text\n", 1000)
	write(t, live+".20261212", body)
	writeGz(t, live+".20261213.gz", body)
	ms, _ := List(live)
	for _, m := range ms {
		r, err := m.Open()
		if err != nil {
			t.Fatal(err)
		}
		b, err := io.ReadAll(r)
		r.Close()
		if err != nil || string(b) != body {
			t.Fatalf("%s: %v len %d", m.Path, err, len(b))
		}
	}
}

func sha(s string) string {
	h := sha256.Sum256([]byte(s))
	return hex.EncodeToString(h[:])
}

func TestFindByInodeAndByContent(t *testing.T) {
	dir := t.TempDir()
	live := filepath.Join(dir, "a.log")
	body := strings.Repeat("0123456789abcdef\n", 600) // > HeadBytes
	other := strings.Repeat("fedcba9876543210\n", 600)
	write(t, live, body)
	st, _ := os.Stat(live)
	ino := inodeOf(st)
	off := int64(5000)
	head := sha(body[:HeadBytes])

	// Renamed: found by inode.
	if err := os.Rename(live, live+".20261213"); err != nil {
		t.Fatal(err)
	}
	write(t, live, other)
	writeGz(t, live+".20261212.gz", other)
	ms, _ := List(live)
	if i := Find(ms, ino, HeadBytes, head, off); i < 0 || ms[i].Name != "a.log.20261213" {
		t.Fatalf("plain: %d", i)
	}
	// A different file under another inode never matches by content alone.
	write(t, live+".20261211", body)
	ms, _ = List(live)
	if i := Find(ms, ino, HeadBytes, head, off); ms[i].Name != "a.log.20261213" {
		t.Fatalf("copy matched: %s", ms[i].Name)
	}
	os.Remove(live + ".20261211")

	// Compressed: found by content.
	writeGz(t, live+".20261213.gz", body)
	os.Remove(live + ".20261213")
	ms, _ = List(live)
	i := Find(ms, ino, HeadBytes, head, off)
	if i < 0 || !ms[i].Gzip || ms[i].Name != "a.log.20261213" {
		t.Fatalf("gz: %d %+v", i, ms)
	}
	// Short heads hash exactly headLen bytes.
	if j := Find(ms, ino, 100, sha(body[:100]), 100); j != i {
		t.Fatalf("short head: %d", j)
	}
	// Nothing read yet identifies nothing among compressed files.
	if j := Find(ms[:len(ms)-1], ino, 0, sha(""), 0); j >= 0 && ms[j].Gzip {
		t.Fatalf("empty head matched %s", ms[j].Name)
	}
	// A wrong hash finds nothing.
	if j := Find(ms, ino, HeadBytes, sha("nope"), off); j != -1 {
		t.Fatalf("bad head matched %d", j)
	}
	// A plain member shorter than the offset is not the file.
	if ms[len(ms)-1].Matches(ms[len(ms)-1].Inode, 10, sha(other[:10]), int64(len(other)+1)) {
		t.Fatal("short plain matched")
	}
}
