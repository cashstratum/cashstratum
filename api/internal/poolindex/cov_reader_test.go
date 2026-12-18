package poolindex

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// readerOn opens a reader over a cache directory by hand.
func readerOn(t *testing.T, e *env, dir string, mut ...func(*Options)) *Index {
	t.Helper()
	return e.open(append([]func(*Options){func(o *Options) { o.Mode = ModeReader; o.CacheDir = dir }}, mut...)...)
}

func TestReaderCacheDirIsAFile(t *testing.T) {
	e := newEnv(t)
	f := filepath.Join(t.TempDir(), "file")
	os.WriteFile(f, nil, 0o644)
	r := readerOn(t, e, f)
	defer r.Close()
	if _, err := r.Refresh(); err == nil {
		t.Fatal("expected an error opening the snapshot below a file")
	}
	if err := r.Sync(); err == nil {
		t.Fatal("expected Sync to surface it")
	}
}

func TestReaderSnapshotProblems(t *testing.T) {
	e := newEnv(t)
	dir := t.TempDir()
	snapP, jrnP := filepath.Join(dir, snapshotName), filepath.Join(dir, journalName)

	// Waiting for the first snapshot.
	r := readerOn(t, e, dir)
	defer r.Close()
	if !strings.Contains(r.Info().Reason, "waiting") {
		t.Fatalf("info %+v", r.Info())
	}

	// A snapshot that is a directory cannot be read.
	os.Mkdir(snapP, 0o755)
	if _, err := r.Refresh(); err == nil {
		t.Fatal("expected a read error")
	}
	os.Remove(snapP)

	// Damage.
	os.WriteFile(snapP, []byte("{nope"), 0o600)
	if _, err := r.Refresh(); err != errCorrupt {
		t.Fatalf("got %v", err)
	}

	// Another cashtop version.
	os.WriteFile(snapP, []byte(`{"schema":99,"parser":1,"gen":1,"state":{}}`), 0o600)
	if ch, err := r.Refresh(); ch || err != nil || !strings.Contains(r.Info().Reason, "different cashtop version") {
		t.Fatalf("%v %v %q", ch, err, r.Info().Reason)
	}

	cur, _ := json.Marshal(r.st.Cursor)
	snap := func(gen int) string {
		return `{"schema":` + itoa(SchemaVersion) + `,"parser":` + itoa(ParserVersion) + `,"gen":` + itoa(gen) + `,"state":{}}`
	}
	hdr := func(gen int) string {
		return `{"k":"hdr","schema":` + itoa(SchemaVersion) + `,"parser":` + itoa(ParserVersion) + `,"gen":` + itoa(gen) + "}\n"
	}

	// The journal is already one generation ahead of this snapshot.
	os.WriteFile(snapP, []byte(snap(1)), 0o600)
	os.WriteFile(jrnP, []byte(hdr(2)), 0o600)
	if ch, err := r.Refresh(); ch || err != nil {
		t.Fatalf("%v %v", ch, err)
	}

	// A journal without a usable header: the snapshot alone is the state.
	os.WriteFile(jrnP, []byte("garbage\n"), 0o600)
	if ch, err := r.Refresh(); !ch || err != nil {
		t.Fatalf("%v %v", ch, err)
	}
	// Same files again: nothing to do while the journal is not synced.
	if ch, _ := r.Refresh(); ch {
		t.Fatal("unexpected change")
	}

	// A proper journal, then a torn append, then the rest of it.
	os.WriteFile(snapP, []byte(snap(3)), 0o600)
	os.WriteFile(jrnP, []byte(hdr(3)+`{"k":"worker","worker":{"name":"a.b"}}`+"\n"+`{"k":"cur","cur":`+string(cur)+"}\n"+`{"k":"worker"`), 0o600)
	if ch, err := r.Refresh(); !ch || err != nil || r.st.Workers["a.b"] == nil {
		t.Fatalf("%v %v", ch, err)
	}
	if ch, _ := r.Refresh(); ch {
		t.Fatal("a torn tail is not a change")
	}
	// A truncated journal means a reload.
	os.WriteFile(jrnP, []byte(hdr(3)), 0o600)
	if ch, err := r.Refresh(); !ch || err != nil {
		t.Fatalf("%v %v", ch, err)
	}
	// An unparsable line ends the run.
	os.WriteFile(jrnP, []byte(hdr(3)+"junk\n"), 0o600)
	r.Refresh()
	// Journal removed: the identity changed, reload from the snapshot.
	os.Remove(jrnP)
	r.Refresh()
}

func TestReaderLocalValues(t *testing.T) {
	e := newEnv(t)
	w := e.open()
	defer w.Close()
	r := e.open(func(o *Options) { o.Mode = ModeReader })
	defer r.Close()
	h := r.Snapshot().Blocks[0].Height
	r.SetBlockHash(h, "deadbeef")
	r.SetBlockStatus(h, "pending")
	r.SetBlockReward(h, 77)
	// Unknown heights and an older tip leave the state alone.
	r.noteLocal(h+1000000, "", 0, "")
	r.SetTip(10)
	r.SetTip(5)
	w.mu.Lock()
	w.dirty.trans = true
	w.dirty.blocks[h] = true
	w.flush()
	w.mu.Unlock()
	r.Refresh()
	b := blockAt(r.Snapshot(), h)
	if b.Hash != "deadbeef" || b.Reward != 77 || b.Status != "pending" {
		t.Fatalf("local values lost: %+v", b)
	}
}

func TestRefreshOnWriterReportsLines(t *testing.T) {
	e := newEnv(t)
	w := e.open()
	defer w.Close()
	s, _, _ := extra(401, 2)
	appendFile(t, e.log, s)
	if ch, err := w.Refresh(); err != nil || !ch {
		t.Fatalf("%v %v", ch, err)
	}
}
