package poolindex

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"cashstratumapi/internal/poolfmt"
)

func TestFeedLongLinesInRotatedMember(t *testing.T) {
	e := newEnv(t)
	e.open().Close()
	more, auth, _ := extra(501, 4)
	// One line wider than the reader's buffer, one past the index's limit,
	// and a last line without a newline.
	member := "a plain line\r\n" + strings.Repeat("x", 2<<20) + "\n" +
		strings.Repeat("y", maxLine+(1<<20)) + "\n" + more + "tail without newline"
	if err := os.Rename(e.log, e.log+".20261201"); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(e.log+".20261201", []byte(member), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(e.log+".20261202", []byte("[2026-12-02 00:00:00.000] newest rotated\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	appendFile(t, e.log, "[2026-12-02 00:00:00.000] live\n")
	ix := e.open(func(o *Options) { o.ForceRescan = true })
	defer ix.Close()
	if sessions(ix.Snapshot()) < auth {
		t.Fatalf("sessions %d", sessions(ix.Snapshot()))
	}
}

func TestHeldChunkIsFlushedOnQuietPoll(t *testing.T) {
	e := newEnv(t)
	ix := e.open()
	defer ix.Close()
	held := "[2026-12-02 00:00:00.000] " + strings.Repeat("z", poolfmt.ChunkBody) + "\n"
	appendFile(t, e.log, held)
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	if _, ok := ix.join.Pending(); !ok {
		t.Fatal("a body of exactly the chunk size should be held")
	}
	if c := ix.Snapshot().Cursor; c.Offset >= c.Size {
		t.Fatalf("cursor %+v must stay before the held chunk", c)
	}
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	if _, ok := ix.join.Pending(); ok {
		t.Fatal("a quiet poll completes the held line")
	}
}

func TestSyncReportsFlushFailure(t *testing.T) {
	e := newEnv(t)
	ix := e.open()
	defer ix.Close()
	ix.mu.Lock()
	ix.journal.Close()
	ix.mu.Unlock()
	s, _, _ := extra(511, 2)
	appendFile(t, e.log, s)
	if err := ix.Sync(); err == nil {
		t.Fatal("expected the journal error")
	}
}

func TestSnapshotCapsRoundBest(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory = true })
	defer ix.Close()
	ix.mu.Lock()
	for i := 0; i < bestShareN+10; i++ {
		k := fmt.Sprintf("w%03d.rig", i)
		ix.st.Round.Best[k] = BestShare{Address: k, Diff: float64(i + 1)}
	}
	ix.mu.Unlock()
	v := ix.Snapshot()
	if len(v.RoundBest) != bestShareN {
		t.Fatalf("got %d", len(v.RoundBest))
	}
}

func TestSolveSharesClosesOpenSolve(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory = true })
	defer ix.Close()
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindSolved, Height: 600}, 0)
	ix.mu.Lock()
	ix.st.OpenSolve = 600
	ix.mu.Unlock()
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindSolveShares, Percent: 42}, 0)
	if b := blockAt(ix.Snapshot(), 600); b == nil || b.Luck == nil || *b.Luck != 42 {
		t.Fatalf("block %+v", b)
	}
}

func TestSolveContextFillsFinderAndTime(t *testing.T) {
	e := newEnv(t)
	solves := filepath.Join(e.root, "solves")
	os.MkdirAll(solves, 0o755)
	hash := "00000000000000000002bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
	// The index row has no finder and no time; the context file supplies
	// both, and ends in a held chunk that only a flush completes.
	ctx := fmt.Sprintf("[2026-04-19 10:00:00.100] Solved and confirmed block 888001 by bitcoincash:%s.rig on SV1\n", addrBare) +
		"[2026-04-19 10:00:00.200] " + strings.Repeat("q", poolfmt.ChunkBody)
	os.WriteFile(filepath.Join(solves, "888001-"+hash+".log"), []byte(ctx), 0o644)
	os.WriteFile(filepath.Join(solves, "INDEX.tsv"),
		[]byte(fmt.Sprintf("888001\t%s\t-\tACCEPTED\t\t3\n", hash)), 0o644)
	ix := e.open()
	defer ix.Close()
	b := blockAt(ix.Snapshot(), 888001)
	if b == nil || b.Finder == "" || b.Time.IsZero() || b.Proto != "SV1" {
		t.Fatalf("block %+v", b)
	}
	_ = time.Second
}

func TestSolveSharesWithoutOpenSolveIsHeld(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory = true })
	defer ix.Close()
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindSolveShares, Percent: 7}, 0)
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.st.OpenLuck == nil || *ix.st.OpenLuck != 7 {
		t.Fatalf("open luck %v", ix.st.OpenLuck)
	}
}

func TestSyncRoundDropsOldBestShares(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	ix := p.open()
	defer ix.Close()
	ix.mu.Lock()
	defer ix.mu.Unlock()
	ix.st.Round.Best["old.rig"] = BestShare{Address: "old.rig", Diff: 1}
	ix.syncRound()
	if _, ok := ix.st.Round.Best["old.rig"]; ok {
		t.Fatal("a share not newer than the round start must go")
	}
}

type noSysInfo struct{ os.FileInfo }

func (noSysInfo) Sys() any { return nil }

func TestInodeSysWithoutSyscallData(t *testing.T) {
	if inodeSys(noSysInfo{}) != 0 {
		t.Fatal("expected zero inode without syscall data")
	}
}

func TestWriteBaselineIsNoopOnReader(t *testing.T) {
	ix := &Index{reader: true}
	if err := ix.writeBaseline(5); err != nil || ix.baseKnown {
		t.Fatalf("reader must not write a baseline: %v", err)
	}
}
