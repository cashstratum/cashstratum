package poolindex

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func skipRoot(t *testing.T) {
	t.Helper()
	if os.Geteuid() == 0 {
		t.Skip("file modes are not enforced for root")
	}
}

func TestAtomicWriteAndSyncDirErrors(t *testing.T) {
	dir := t.TempDir()
	if err := atomicWrite(filepath.Join(dir, "missing", "f"), []byte("x")); err == nil {
		t.Fatal("expected tmp open error")
	}
	// Renaming a file over a non-empty directory fails.
	target := filepath.Join(dir, "target")
	if err := os.MkdirAll(filepath.Join(target, "child"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := atomicWrite(target, []byte("x")); err == nil {
		t.Fatal("expected rename error")
	}
	if err := syncDir(filepath.Join(dir, "missing")); err == nil {
		t.Fatal("expected syncDir open error")
	}
	if err := atomicWrite(filepath.Join(dir, "ok"), []byte("x")); err != nil {
		t.Fatal(err)
	}
}

// savedCache opens and closes an index so the cache holds a snapshot and
// a journal, and returns their paths.
func savedCache(t *testing.T, e *env) (snap, jrn string) {
	t.Helper()
	ix := e.open()
	ix.Close()
	return filepath.Join(e.cacheDir(), snapshotName), filepath.Join(e.cacheDir(), journalName)
}

func TestLoadJournalUnreadableRescans(t *testing.T) {
	e := newEnv(t)
	_, jrn := savedCache(t, e)
	os.Remove(jrn)
	if err := os.Mkdir(jrn, 0o755); err != nil {
		t.Fatal(err)
	}
	ix := e.open()
	defer ix.Close()
	if !ix.Info().Rescanned || !strings.Contains(ix.Info().Reason, "no usable cache") {
		t.Fatalf("info %+v", ix.Info())
	}
}

func TestLoadSnapshotWithoutMapsAndWithoutJournal(t *testing.T) {
	e := newEnv(t)
	snap, jrn := savedCache(t, e)
	os.Remove(jrn)
	raw := fmtSnapshot("{}")
	if err := os.WriteFile(snap, []byte(raw), 0o600); err != nil {
		t.Fatal(err)
	}
	ix := e.open()
	defer ix.Close()
	st := ix.st
	if st.Blocks == nil || st.Workers == nil || st.Work.Sums == nil || st.BestSeries == nil || st.LastLuck == nil || st.Work.Files == nil {
		t.Fatal("nil maps were not filled")
	}
}

func fmtSnapshot(state string) string {
	return `{"schema":` + itoa(SchemaVersion) + `,"parser":` + itoa(ParserVersion) + `,"gen":1,"state":` + state + `}`
}

func itoa(n int) string { b, _ := json.Marshal(n); return string(b) }

func TestReplayEveryRecordKind(t *testing.T) {
	e := newEnv(t)
	snap, jrn := savedCache(t, e)
	var sn snapshot
	raw, _ := os.ReadFile(snap)
	if err := json.Unmarshal(raw, &sn); err != nil {
		t.Fatal(err)
	}
	hdr := `{"k":"hdr","schema":` + itoa(SchemaVersion) + `,"parser":` + itoa(ParserVersion) + `,"gen":` + itoa(sn.Gen) + "}\n"
	curJSON, _ := json.Marshal(sn.State.Cursor)
	lines := []string{
		`{"k":"block","block":{"height":424242,"status":"accepted"}}`,
		`{"k":"worker","worker":{"name":"w1.rig"}}`,
		`{"k":"best","best":[{"address":"a","diff":5}]}`,
		`{"k":"hr","hr":{"from":99999,"points":[{"t":1,"v":1}]}}`,
		`{"k":"luck","luck":{"from":0,"points":[{"t":1,"v":1}]}}`,
		`{"k":"work","work":{"height":1,"reset":true,"sums":{"a":1},"files":{"f":2}}}`,
		`{"k":"work","work":{"height":2,"sums":{"b":1}}}`,
		`{"k":"tr","tr":{"last_zmq":"z","last_reject":"r","open_solve":3,"tip":55}}`,
		`{"k":"round","round":{"seen":true}}`,
		`{"k":"bs","bs":{"5":1.5}}`,
		`{"k":"lucks","lucks":{"set":{"x":2},"gone":["x"]}}`,
		`{"k":"cur","cur":` + string(curJSON) + `}`,
	}
	if err := os.WriteFile(jrn, []byte(hdr+strings.Join(lines, "\n")+"\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	ix := e.open()
	defer ix.Close()
	st := ix.st
	if st.Blocks[424242] == nil || st.Workers["w1.rig"] == nil || st.Tip != 55 || !st.Round.Seen {
		t.Fatalf("journal not applied: tip=%d work=%d blk=%v w=%v round=%v info=%+v", st.Tip, st.Work.Height, st.Blocks[424242] != nil, st.Workers["w1.rig"] != nil, st.Round.Seen, ix.Info())
	}
	if st.BestSeries[5] != 1.5 || len(st.PoolLuck) != 1 {
		t.Fatalf("series not applied")
	}
}

func TestReplayRejections(t *testing.T) {
	e := newEnv(t)
	snap, jrn := savedCache(t, e)
	var sn snapshot
	raw, _ := os.ReadFile(snap)
	json.Unmarshal(raw, &sn)
	good := `{"k":"hdr","schema":` + itoa(SchemaVersion) + `,"parser":` + itoa(ParserVersion) + `,"gen":` + itoa(sn.Gen) + "}\n"
	cases := map[string]string{
		"bad header kind":   `{"k":"block"}` + "\n",
		"header version":    `{"k":"hdr","schema":99,"parser":1,"gen":1}` + "\n",
		"damaged mid-file":  good + "not json\n" + `{"k":"cur","cur":{}}` + "\n",
		"uncommitted batch": good + `{"k":"worker","worker":{"name":"x"}}` + "\n",
		"empty":             "",
		"older generation":  `{"k":"hdr","schema":` + itoa(SchemaVersion) + `,"parser":` + itoa(ParserVersion) + `,"gen":0}` + "\n",
	}
	for name, body := range cases {
		if err := os.WriteFile(jrn, []byte(body), 0o600); err != nil {
			t.Fatal(err)
		}
		ix := e.open()
		_ = name
		ix.Close()
	}
	// A line longer than the scanner allows is damage.
	ix := &Index{}
	ix.st = newState()
	big := append([]byte(good), []byte(strings.Repeat("x", 65<<20))...)
	if _, err := ix.replay(big, sn.Gen); err == nil {
		t.Fatal("expected corruption for an overlong line")
	}
}

func TestApplySeriesClampsFrom(t *testing.T) {
	got := applySeries([]Point{{}}, &seriesDelta{From: 50, Points: []Point{{}, {}}})
	if len(got) != 3 {
		t.Fatalf("len %d", len(got))
	}
}

func TestFlushFailuresAndCompactionTrims(t *testing.T) {
	skipRoot(t)
	e := newEnv(t)
	ix := e.open()
	defer ix.Close()
	dir := e.cacheDir()

	// Journal gone bad: both the write and the sync fail on a closed file.
	ix.mu.Lock()
	ix.journal.Close()
	ix.dirty.trans = true
	if err := ix.flush(); err == nil {
		t.Fatal("expected a journal write error")
	}
	ix.mu.Unlock()

	// With no journal the flush compacts; a read-only directory refuses the
	// temp file, and the same happens when the journal is large.
	ix.mu.Lock()
	ix.journal = nil
	if err := os.Chmod(dir, 0o500); err != nil {
		t.Fatal(err)
	}
	ix.dirty.trans = true
	if err := ix.flush(); err == nil {
		t.Fatal("expected a compact error")
	}
	os.Chmod(dir, 0o700)

	if err := ix.compact(); err != nil {
		t.Fatal(err)
	}
	ix.jbytes = compactBytes + 1
	ix.dirty.trans = true
	os.Chmod(dir, 0o500)
	if err := ix.flush(); err == nil {
		t.Fatal("expected the follow-up compaction to fail")
	}
	os.Chmod(dir, 0o700)

	// Journal replacement fails after the snapshot was written.
	if err := os.Chmod(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	jp := filepath.Join(dir, journalName)
	os.Remove(jp)
	os.Mkdir(jp, 0o755)
	os.WriteFile(filepath.Join(jp, "x"), nil, 0o600)
	if err := ix.compact(); err == nil {
		t.Fatal("expected the journal rename to fail")
	}
	os.RemoveAll(jp)

	// Oversized series are trimmed to seriesMax when compacting.
	ix.st.Hashrate = make([]Point, seriesMax+10)
	ix.st.PoolLuck = make([]Point, seriesMax+10)
	if err := ix.compact(); err != nil {
		t.Fatal(err)
	}
	if len(ix.st.Hashrate) != seriesMax || len(ix.st.PoolLuck) != seriesMax {
		t.Fatal("series not trimmed")
	}
	ix.mu.Unlock()
	_ = time.Second
}
