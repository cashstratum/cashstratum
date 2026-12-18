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

func (p *propEnv) rawShare(height int64, file, text string) string {
	p.t.Helper()
	dir := filepath.Join(p.root, "logs", fmt.Sprintf("%08x", height))
	if err := os.MkdirAll(dir, 0o755); err != nil {
		p.t.Fatal(err)
	}
	path := filepath.Join(dir, file)
	appendFile(p.t, path, text)
	return path
}

func TestRootlessIndexSkipsDiskWork(t *testing.T) {
	e := newEnv(t)
	ix, err := Open(Options{LogPath: e.log, Memory: true})
	if err != nil {
		t.Fatal(err)
	}
	defer ix.Close()
	ix.syncWork()
	ix.syncSolved()
	ix.syncRound()
}

func TestNewestHeightDirSkipsOddNames(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	ix := p.open()
	defer ix.Close()
	logs := filepath.Join(p.root, "logs")
	os.MkdirAll(filepath.Join(logs, "000000AB"), 0o755)
	os.MkdirAll(filepath.Join(logs, "zzzzzzzz"), 0o755)
	os.MkdirAll(filepath.Join(logs, "short"), 0o755)
	os.WriteFile(filepath.Join(logs, "000000ff"), nil, 0o644)
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if _, _, ok := ix.newestHeightDir(); ok {
		t.Fatal("no valid height directory exists")
	}
	ix.syncWork()
	ix.syncRound()
	if ix.scanHeightDir(filepath.Join(logs, "missing")) != true {
		t.Fatal("a missing directory is not a shrink")
	}
}

func TestSharelogShrinkRebuildsSumsAndRound(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	t0 := stampOf(t, soA)
	p.share(976457, addrBare, "x", 10, 5, t0.Add(time.Second), true)
	p.share(976457, addrBare, "x", 10, 6, t0.Add(2*time.Second), true)
	ix := p.open()
	defer ix.Close()
	if ix.Snapshot().Work.Sums[addrBare] != 20 {
		t.Fatalf("sums %v", ix.Snapshot().Work.Sums)
	}
	path := filepath.Join(p.root, "logs", fmt.Sprintf("%08x", 976457), "0000000000000001.sharelog")
	raw, _ := os.ReadFile(path)
	first := raw[:strings.Index(string(raw), "\n")+1]
	if err := os.WriteFile(path, first, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	v := ix.Snapshot()
	if v.Work.Sums[addrBare] != 10 || v.RoundSums[addrBare] != 10 {
		t.Fatalf("sums %v round %v", v.Work.Sums, v.RoundSums)
	}
	// Nothing new: the files are already counted.
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
}

func TestSharelogOddLinesAndWorkerNotes(t *testing.T) {
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	t0 := stampOf(t, soA)
	at := fmt.Sprintf("%d,0", t0.Add(time.Second).Unix())
	ix := p.open()
	defer ix.Close()

	// A worker the index knows, by name and by address plus rig.
	ix.mu.Lock()
	ix.st.Workers["w.rig"] = &Worker{Name: "w.rig", Address: "w"}
	ix.st.Workers["bitcoincash:q.r2"] = &Worker{Name: "bitcoincash:q.r2", Address: "q"}
	ix.st.NetDiff = 1000
	ix.mu.Unlock()

	p.rawShare(976457, "1.sharelog", strings.Join([]string{
		`{"diff":4,"sdiff":5,"result":true,"createdate":"` + at + `","workername":"w.rig","username":"w","agent":"Bitaxe/1"}`,
		`{"diff":4,"sdiff":5,"result":true,"createdate":"` + at + `","workername":"q.r2","username":"q","agent":"Other"}`,
		`{"diff":4,"sdiff":5,"result":true,"createdate":"` + at + `","workername":"nobody.rig","username":"nobody"}`,
		`{"diff":4,"sdiff":5,"result":true,"createdate":"` + at + `","workername":"","username":""}`,
		`{"diff":4,"sdiff":5000,"result":true,"createdate":"` + at + `","workername":"w.rig","username":"w"}`,
		`{"diff":4,"sdiff":0,"result":true,"createdate":"` + at + `","workername":"w.rig","username":"w"}`,
		`{"diff":4,"sdiff":5,"result":false,"createdate":"` + at + `","workername":"w.rig","username":"w"}`,
		`{"diff":4,"sdiff":5,"result":true,"createdate":"` + at + `","workername":"nouser.rig","username":""}`,
		`junk`,
	}, "\n")+"\n")
	// A file that cannot be opened is skipped.
	if os.Geteuid() != 0 {
		bad := p.rawShare(976457, "2.sharelog", "x\n")
		os.Chmod(bad, 0)
	}
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	v := ix.Snapshot()
	if w := workerNamed(v, "w.rig"); w == nil || w.Agent != "Bitaxe/1" || w.LastDiff != 4 {
		t.Fatalf("worker %+v", w)
	}
	if w := workerNamed(v, "bitcoincash:q.r2"); w == nil || w.Agent != "Other" {
		t.Fatalf("worker %+v", w)
	}
	if v.Work.Sums["w"] == 0 || v.Work.Sums["nouser"] == 0 {
		t.Fatalf("sums %v", v.Work.Sums)
	}
	if len(v.RoundBest) == 0 {
		t.Fatal("round best missing")
	}
}

func TestSolvedFilesUnreadableOrInvalid(t *testing.T) {
	skipRoot(t)
	e := newEnv(t)
	idx := filepath.Join(e.root, "solved-heights.idx")
	tsv := filepath.Join(e.root, "solves", "INDEX.tsv")
	os.MkdirAll(filepath.Dir(tsv), 0o755)
	os.WriteFile(idx, []byte("marker\n0000007b\n"), 0)
	os.WriteFile(tsv, []byte("1\t\t2026-04-19 10:00:00.100\tACCEPTED\tf\t1\n"), 0)
	os.Chmod(idx, 0)
	os.Chmod(tsv, 0)
	ix := e.open()
	defer ix.Close()
	if blockAt(ix.Snapshot(), 123) != nil {
		t.Fatal("unreadable index must not be applied")
	}
	os.Chmod(idx, 0o644)
	os.Chmod(tsv, 0o644)
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	if blockAt(ix.Snapshot(), 123) == nil || blockAt(ix.Snapshot(), 1) == nil {
		t.Fatalf("readable files should now be applied: 123=%v 1=%v", blockAt(ix.Snapshot(), 123) != nil, blockAt(ix.Snapshot(), 1) != nil)
	}
}

func TestMergeSolveOutcomesAndContext(t *testing.T) {
	e := newEnv(t)
	solves := filepath.Join(e.root, "solves")
	os.MkdirAll(solves, 0o755)
	hash := "00000000000000000001aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	// Row with no context column: the file name is derived from height and hash.
	ctx := userLuck("2026-04-19 09:59:00.000", "bitcoincash:"+addrBare, 50) +
		userLuck("2026-04-19 09:59:30.000", "bitcoincash:"+addrNice, 70) +
		fmt.Sprintf("[2026-04-19 10:00:00.100] Solved and confirmed block 777001 by bitcoincash:%s.rig on SV1\n", addrBare) +
		fmt.Sprintf("[2026-04-19 10:00:00.100] Solved and confirmed block 999 by bitcoincash:%s.other on SV1\n", addrBare) +
		"[2026-04-19 10:00:00.101] Block solved after 12 shares at 99.5% diff\n" +
		"[2026-04-19 10:00:00.102] Block solved after 12 shares at 11.5% diff\n"
	os.WriteFile(filepath.Join(solves, "777001-"+hash+".log"), []byte(ctx), 0o644)
	rows := []string{
		fmt.Sprintf("777001\t%s\t2026-04-19 10:00:00.100\tORPHANED\t\t3", hash),
		"777002\t\t2026-04-19 10:05:00.100\tREJECTED\tf.x\t3\tnone.log",
		"777003\t\t2026-04-19 10:06:00.100\tACCEPTED\tf.x\t3\tsolves/",
	}
	os.WriteFile(filepath.Join(solves, "INDEX.tsv"), []byte(strings.Join(rows, "\n")+"\n"), 0o644)
	os.WriteFile(filepath.Join(e.root, "solved-heights.idx"), []byte("777003\n"), 0o644)
	ix := e.open()
	defer ix.Close()
	v := ix.Snapshot()
	if b := blockAt(v, 777001); b == nil || b.Status != StatusOrphaned || b.Luck == nil || b.Proto != "SV1" || b.Finder == "" {
		t.Fatalf("777001 %+v", b)
	}
	if b := blockAt(v, 777002); b == nil || b.Status != StatusRejected {
		t.Fatalf("777002 %+v", b)
	}

	// A later row upgrades an accepted block to rejected and fills blanks.
	ix.mu.Lock()
	ix.mergeSolve(poolfmt.SolveIndexEntry{Height: 777003, Outcome: "REJECTED", Hash: "ab", Finder: "f.y", Time: time.Unix(5, 0), HasTime: true})
	ix.mu.Unlock()
	if b := blockAt(ix.Snapshot(), 777003); b.Status != StatusRejected || b.Hash != "ab" || b.Time.IsZero() {
		t.Fatalf("777003 %+v", b)
	}
}

func TestRoundKeyAndAddRoundShareWithoutAddress(t *testing.T) {
	if RoundKey(poolfmt.Share{}) != "" {
		t.Fatal("no address, no key")
	}
	if got := RoundKey(poolfmt.Share{UserName: "abc"}); got != "abc" {
		t.Fatalf("got %q", got)
	}
	sums, addrs := map[string]float64{}, map[string]AddrStat{}
	addRoundShare(sums, addrs, poolfmt.Share{}, time.Now())
	if len(sums) != 0 || len(addrs) != 0 {
		t.Fatal("share without an address is not credited")
	}
	if shareUsername(poolfmt.Share{WorkerName: "wallet.rig"}) != "wallet" {
		t.Fatal("username falls back to the worker address")
	}
}

func TestSyncRoundUnreadableDirAndMissingLogs(t *testing.T) {
	skipRoot(t)
	soA := solveLine("2026-11-08 08:00:00.000", 976456, "bitcoincash:"+addrNice+".nice")
	p := newPropEnv(t, soA)
	t0 := stampOf(t, soA)
	p.share(976457, addrBare, "x", 10, 5, t0.Add(time.Second), true)
	dir := filepath.Join(p.root, "logs", fmt.Sprintf("%08x", 976457))
	ix := p.open()
	defer ix.Close()
	os.Chmod(dir, 0)
	ix.mu.Lock()
	ix.syncRound()
	ix.mu.Unlock()
	os.Chmod(dir, 0o755)

	// A sharelog that vanishes or turns unreadable between listing and
	// reading is skipped.
	file := filepath.Join(dir, "0000000000000001.sharelog")
	ix.mu.Lock()
	if !ix.scanRoundFile(filepath.Join(dir, "none.sharelog"), "k") {
		t.Fatal("missing file")
	}
	os.Chmod(file, 0)
	ix.st.Round.Files["k2"] = 0
	if !ix.scanRoundFile(file, "k2") {
		t.Fatal("unreadable file")
	}
	os.Chmod(file, 0o644)
	ix.mu.Unlock()

	os.RemoveAll(filepath.Join(p.root, "logs"))
	ix.mu.Lock()
	ix.syncRound()
	ix.mu.Unlock()
}

func TestEachLineLongLinesAndTornTail(t *testing.T) {
	f := filepath.Join(t.TempDir(), "f")
	long := strings.Repeat("y", 600<<10)
	os.WriteFile(f, []byte("a\n\n"+long+"\nb\ntorn"), 0o644)
	fh, _ := os.Open(f)
	defer fh.Close()
	st, _ := fh.Stat()
	var got []int
	end := eachLine(fh, 0, st.Size(), func(l string) { got = append(got, len(l)) })
	if len(got) != 3 || got[1] != len(long) || end != st.Size()-int64(len("torn")) {
		t.Fatalf("got %v end %d", got, end)
	}
}

func TestSolvedFilesEmptyOrMalformedAreIgnored(t *testing.T) {
	e := newEnv(t)
	os.MkdirAll(filepath.Join(e.root, "solves"), 0o755)
	os.WriteFile(filepath.Join(e.root, "solved-heights.idx"), nil, 0o644)
	ix := e.open()
	defer ix.Close()
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
}
