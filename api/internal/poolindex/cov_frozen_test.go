package poolindex

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

// frozenFixture opens an index whose log holds one solve, then appends a
// second one with shares so that its round is frozen. It returns the
// height of the frozen round.
func frozenFixture(t *testing.T) (*propEnv, *Index, int64) {
	t.Helper()
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	t0 := stampOf(t, soA)
	ix := p.open()
	soB := solveLine("2026-11-08 08:05:00.000", 976458, "bitcoincash:"+addrBare+".x")
	t1 := stampOf(t, soB)
	p.share(976457, addrBare, "x", 10, 7, t0.Add(time.Second), true)
	p.share(976458, addrBare, "x", 20, 9, t1.Add(-time.Second), true)
	p.share(976458, addrBare, "x", 20, 9, t1.Add(-time.Second), false)
	appendFile(t, p.log, soB)
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	if _, ok := ix.FrozenRound(976458); !ok {
		t.Fatal("fixture did not freeze")
	}
	return p, ix, 976458
}

func TestRoundStoreLoadVariants(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	os.MkdirAll(p.store, 0o755)
	os.WriteFile(filepath.Join(p.store, "afile"), nil, 0o644)
	for _, d := range []string{"abc", "007", "0", "100", "200", "300"} {
		os.MkdirAll(filepath.Join(p.store, d), 0o755)
	}
	os.WriteFile(filepath.Join(p.store, "200", roundFile), []byte("{bad"), 0o644)
	os.WriteFile(filepath.Join(p.store, "300", roundFile), []byte(`{"height":301}`), 0o644)
	os.WriteFile(filepath.Join(p.store, "400.x"), nil, 0o644)
	os.WriteFile(filepath.Join(p.store, baselineFile), []byte("junk"), 0o644)
	ix := p.open()
	defer ix.Close()
	if s := ix.Solves(0); len(s) != 1 || s[0].Height != 976456 {
		t.Fatalf("unreadable records are not solves: %+v", s)
	}
	if _, ok := ix.FrozenRound(200); ok {
		t.Fatal("damaged record")
	}
	if !ix.baseKnown || ix.frozenBase != 300 {
		t.Fatalf("baseline %d known=%v", ix.frozenBase, ix.baseKnown)
	}
}

func TestRoundStoreBaselineWriteFails(t *testing.T) {
	skipRoot(t)
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	os.MkdirAll(filepath.Join(p.store, "500"), 0o755)
	os.WriteFile(filepath.Join(p.store, "500", roundFile), []byte(`{"height":500}`), 0o644)
	os.Chmod(p.store, 0o500)
	defer os.Chmod(p.store, 0o700)
	if _, err := Open(Options{Root: p.root, CacheDir: p.cache, RoundStore: p.store}); err == nil {
		t.Fatal("expected the baseline write to fail")
	}
}

func TestReaderLoadsRoundStore(t *testing.T) {
	p, w, h := frozenFixture(t)
	defer w.Close()
	r := p.open(func(o *Options) { o.Mode = ModeReader })
	defer r.Close()
	if _, ok := r.FrozenRound(h); !ok {
		t.Fatal("reader should see frozen rounds")
	}
	if err := r.SetSolveStatus(h, StatusOrphaned); !errors.Is(err, ErrReadOnly) {
		t.Fatalf("got %v", err)
	}
	if _, err := r.SetFrozenNode(h, 1, BlockOutput{}, BlockOutput{}); !errors.Is(err, ErrReadOnly) {
		t.Fatalf("got %v", err)
	}
	if ok, err := r.VerifySolveHash(h, "ff"); !errors.Is(err, ErrReadOnly) || ok {
		t.Fatalf("got %v %v", ok, err)
	}
	r.SetBlockHash(h, "aa")

	// A new record in the store shows up on refresh; a vanished store keeps
	// what the reader had.
	os.MkdirAll(filepath.Join(p.store, "976999"), 0o755)
	os.WriteFile(filepath.Join(p.store, "976999", roundFile), []byte(`{"height":976999}`), 0o644)
	if ch, _ := r.Refresh(); !ch {
		t.Fatal("expected a change")
	}
	if _, ok := r.FrozenRound(976999); !ok {
		t.Fatal("new record missing")
	}
	hold := r.opt.RoundStore
	r.opt.RoundStore = filepath.Join(p.store, "gone")
	r.reloadRoundStore()
	r.opt.RoundStore = hold
	if _, ok := r.FrozenRound(h); !ok {
		t.Fatal("records lost")
	}
}

func TestSyncFrozenGuardsAndFreezeFailure(t *testing.T) {
	skipRoot(t)
	p, ix, h := frozenFixture(t)
	defer ix.Close()
	ix.mu.Lock()
	defer ix.mu.Unlock()

	root := ix.opt.Root
	ix.opt.Root = ""
	ix.syncFrozen()
	ix.opt.Root = root

	// A solve with no record yet is frozen on the next pass; a store that
	// cannot be written stops the pass quietly.
	delete(ix.frozen, h)
	os.RemoveAll(filepath.Join(p.store, strconv.FormatInt(h, 10)))
	os.Chmod(p.store, 0o500)
	ix.syncFrozen()
	os.Chmod(p.store, 0o700)
	if _, ok := ix.frozen[h]; ok {
		t.Fatal("freeze should have failed")
	}
	ix.syncFrozen()
	if ix.frozen[h] == nil {
		t.Fatal("freeze should have been redone")
	}

	// An existing record is loaded, a damaged one is marked unreadable.
	b := ix.st.Blocks[h]
	delete(ix.frozen, h)
	if err := ix.freeze(b); err != nil || ix.frozen[h] == nil {
		t.Fatalf("%v", err)
	}
	rp := filepath.Join(p.store, strconv.FormatInt(h, 10), roundFile)
	os.WriteFile(rp, []byte("{bad"), 0o644)
	delete(ix.frozen, h)
	if err := ix.freeze(b); err != nil || ix.frozen[h] != nil {
		t.Fatalf("%v", err)
	}
}

func TestSyncFrozenBaselineFromRejectedAndEmptyStore(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	ix := p.open()
	defer ix.Close()
	ix.mu.Lock()
	defer ix.mu.Unlock()
	ix.baseKnown = false
	ix.st.Blocks[5] = &Block{Height: 5, Status: StatusRejected}
	ix.syncFrozen()
	if !ix.baseKnown || ix.frozenBase != 976456 {
		t.Fatalf("baseline %d", ix.frozenBase)
	}
	ix.reader = true
	ix.syncFrozen()
	ix.reader = false
}

func TestRoundDirsAndSharelogsIn(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	ix := p.open()
	defer ix.Close()
	logs := filepath.Join(p.root, "logs")
	os.MkdirAll(filepath.Join(logs, "000000ab"), 0o755)
	os.MkdirAll(filepath.Join(logs, "000000AB"), 0o755)
	os.MkdirAll(filepath.Join(logs, "zzzzzzzz"), 0o755)
	os.MkdirAll(filepath.Join(logs, "000000ac"), 0o755)
	os.WriteFile(filepath.Join(logs, "000000ad"), nil, 0o644)
	os.MkdirAll(filepath.Join(logs, "000000ae"), 0o755)
	got := ix.roundDirs(0xab, true, 0xad)
	if strings.Join(got, ",") != "000000ac" {
		t.Fatalf("got %v", got)
	}
	if got := ix.roundDirs(0, false, -1); len(got) < 3 {
		t.Fatalf("open-ended: %v", got)
	}
	ix.opt.Root = filepath.Join(p.root, "nowhere")
	if ix.roundDirs(0, false, -1) != nil {
		t.Fatal("missing logs dir")
	}
	if sharelogsIn(filepath.Join(logs, "missing")) != nil {
		t.Fatal("missing dir")
	}
	os.MkdirAll(filepath.Join(logs, "000000ae", "sub.sharelog"), 0o755)
	os.WriteFile(filepath.Join(logs, "000000ae", "note.txt"), nil, 0o644)
	os.WriteFile(filepath.Join(logs, "000000ae", "1.sharelog"), nil, 0o644)
	if got := sharelogsIn(filepath.Join(logs, "000000ae")); len(got) != 1 {
		t.Fatalf("got %v", got)
	}
}

func TestCollectRoundSkipsBadInput(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	ix := p.open()
	defer ix.Close()
	t0 := stampOf(t, soA)
	p.share(976457, addrBare, "x", 10, 5, t0.Add(time.Second), true)
	p.share(976457, addrBare, "x", 10, 5, t0.Add(-time.Hour), true) // before the window
	p.share(976457, addrBare, "x", 10, 5, t0.Add(time.Hour), true)  // after it
	p.share(976457, addrBare, "x", 10, 0, t0.Add(2*time.Second), true)
	appendFile(t, filepath.Join(p.root, "logs", fmt.Sprintf("%08x", 976457), "0000000000000001.sharelog"), "not json\n\npartial")
	// An unreadable sharelog is skipped.
	if os.Geteuid() != 0 {
		bad := filepath.Join(p.root, "logs", fmt.Sprintf("%08x", 976457), "0000000000000002.sharelog")
		os.WriteFile(bad, []byte("x\n"), 0)
	}
	ix.mu.Lock()
	defer ix.mu.Unlock()
	sums, _, files := ix.collectRound(976456, true, t0, t0.Add(time.Minute), 976457)
	if sums[addrBare] != 20 || len(files) == 0 {
		t.Fatalf("sums %v files %v", sums, files)
	}
}

func TestArchiveAndCopyFileErrors(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "src")
	os.MkdirAll(filepath.Join(src, "d"), 0o755)
	os.WriteFile(filepath.Join(src, "d", "f"), []byte("x"), 0o644)
	file := filepath.Join(dir, "file")
	os.WriteFile(file, nil, 0o644)

	if err := archiveSharelogs(src, filepath.Join(file, "dst"), nil); err == nil {
		t.Fatal("dst below a file")
	}
	if err := archiveSharelogs(src, filepath.Join(dir, "dst1"), []string{"d/f"}); err != nil {
		t.Fatal(err)
	}
	// A file where the archive wants a directory.
	os.MkdirAll(filepath.Join(dir, "dst2"), 0o755)
	os.WriteFile(filepath.Join(dir, "dst2", "d"), nil, 0o644)
	if err := archiveSharelogs(src, filepath.Join(dir, "dst2"), []string{"d/f"}); err == nil {
		t.Fatal("expected mkdir error")
	}
	if err := archiveSharelogs(src, filepath.Join(dir, "dst3"), []string{"d/missing"}); err == nil {
		t.Fatal("expected copy error")
	}

	if err := copyFile(filepath.Join(dir, "none"), filepath.Join(dir, "o")); err == nil {
		t.Fatal("missing src")
	}
	if err := copyFile(filepath.Join(src, "d", "f"), filepath.Join(dir, "nodir", "o")); err == nil {
		t.Fatal("tmp create")
	}
	// Reading a directory fails inside io.Copy.
	if err := copyFile(filepath.Join(src, "d"), filepath.Join(dir, "o2")); err == nil {
		t.Fatal("copy from a directory")
	}
	// Rename onto a non-empty directory.
	os.MkdirAll(filepath.Join(dir, "occupied", "x"), 0o755)
	if err := copyFile(filepath.Join(src, "d", "f"), filepath.Join(dir, "occupied")); err == nil {
		t.Fatal("rename should fail")
	}
}

func TestWriteNewErrors(t *testing.T) {
	dir := t.TempDir()
	if err := writeNew(filepath.Join(dir, "no", "f"), []byte("x")); err == nil {
		t.Fatal("tmp create")
	}
	p := filepath.Join(dir, "f")
	if err := writeNew(p, []byte("x")); err != nil {
		t.Fatal(err)
	}
	if err := writeNew(p, []byte("y")); !errors.Is(err, os.ErrExist) {
		t.Fatalf("got %v", err)
	}
}

func TestSolveStatusAndVerifyAndNodeErrors(t *testing.T) {
	p, ix, h := frozenFixture(t)
	defer ix.Close()

	if err := ix.SetSolveStatus(h, "weird"); err == nil {
		t.Fatal("bad status")
	}
	if err := ix.SetSolveStatus(1, StatusOrphaned); !errors.Is(err, ErrUnknownSolve) {
		t.Fatalf("got %v", err)
	}
	if ok, err := ix.VerifySolveHash(h, ""); ok || err != nil {
		t.Fatal("empty hash is a no-op")
	}
	if _, err := ix.VerifySolveHash(1, "aa"); !errors.Is(err, ErrUnknownSolve) {
		t.Fatalf("got %v", err)
	}
	if _, err := ix.SetFrozenNode(1, 1, BlockOutput{}, BlockOutput{}); !errors.Is(err, ErrUnknownSolve) {
		t.Fatalf("got %v", err)
	}
	// Same status again changes nothing; a new one rewrites the record.
	if err := ix.SetSolveStatus(h, StatusAccepted); err != nil {
		t.Fatal(err)
	}
	if err := ix.SetSolveStatus(h, StatusOrphaned); err != nil {
		t.Fatal(err)
	}
	if err := ix.SetSolveStatus(h, StatusAccepted); err != nil {
		t.Fatal(err)
	}
	if ok, err := ix.SetFrozenNode(h, 5, BlockOutput{}, BlockOutput{}); !ok || err != nil {
		t.Fatalf("%v %v", ok, err)
	}
	if ok, _ := ix.SetFrozenNode(h, 6, BlockOutput{}, BlockOutput{}); ok {
		t.Fatal("node fields are written once")
	}
	if ok, err := ix.VerifySolveHash(h, "abcd"); !ok || err != nil {
		t.Fatalf("%v %v", ok, err)
	}
	if ok, _ := ix.VerifySolveHash(h, "abcd"); ok {
		t.Fatal("verified once")
	}

	// A frozen round whose block is not in the table.
	ix.mu.Lock()
	delete(ix.st.Blocks, h)
	ix.mu.Unlock()
	if ok, err := ix.VerifySolveHash(h, "ef01"); !ok && err != nil {
		t.Fatal(err)
	}
	if err := ix.SetSolveStatus(h, StatusOrphaned); err != nil {
		t.Fatal(err)
	}

	// The record's directory disappears: every rewrite fails.
	os.RemoveAll(filepath.Join(p.store, strconv.FormatInt(h, 10)))
	if err := ix.SetSolveStatus(h, StatusAccepted); err == nil {
		t.Fatal("rewrite should fail")
	}
	ix.mu.Lock()
	ix.frozen[h].HashVerified = false
	ix.mu.Unlock()
	if _, err := ix.VerifySolveHash(h, "ef02"); err == nil {
		t.Fatal("rewrite should fail")
	}
	ix.mu.Lock()
	ix.frozen[h].CoinbaseSats = nil
	ix.mu.Unlock()
	if _, err := ix.SetFrozenNode(h, 5, BlockOutput{}, BlockOutput{}); err == nil {
		t.Fatal("rewrite should fail")
	}
	ix.mu.Lock()
	ix.frozen[h].Hash = ""
	ix.mu.Unlock()
	ix.SetBlockHash(h, "beef")
}

func TestSetSolveStatusFlushError(t *testing.T) {
	skipRoot(t)
	_, ix, h := frozenFixture(t)
	defer ix.Close()
	ix.mu.Lock()
	ix.journal.Close()
	ix.mu.Unlock()
	if err := ix.SetSolveStatus(h, StatusOrphaned); err == nil {
		t.Fatal("expected the flush error")
	}
}
