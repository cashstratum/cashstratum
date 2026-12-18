package poolindex

import (
	"math"
	"testing"
	"time"

	"cashstratumapi/internal/poolfmt"
)

func TestWorkerStreak(t *testing.T) {
	now := time.Unix(1000, 0)
	if (Worker{}).Streak(now) != 0 || (Worker{Online: true}).Streak(now) != 0 {
		t.Fatal("offline or never-started workers have no streak")
	}
	if got := (Worker{Online: true, Since: now.Add(-time.Minute)}).Streak(now); got != time.Minute {
		t.Fatalf("got %v", got)
	}
}

func TestApplyEventEdges(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory = true })
	defer ix.Close()
	at := time.Unix(1_800_000_000, 0)

	// A pool restart skips workers that are already idle.
	ix.mu.Lock()
	ix.st.Workers["idle.rig"] = &Worker{Name: "idle.rig"}
	ix.mu.Unlock()
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindPoolStart, HasTime: true, Time: at}, 0)

	// A pool line without a timestamp is ignored.
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindPool}, 0)
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindPool, HasTime: true, Time: at,
		Pool: poolfmt.PoolStatus{HasHashrate: true, Hashrate1m: 5, HasShares: true, Luck: 1}}, 0)
	// The same bucket again, and an older one.
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindPool, HasTime: true, Time: at.Add(time.Second),
		Pool: poolfmt.PoolStatus{HasHashrate: true, Hashrate1m: 6}}, 0)
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindPool, HasTime: true, Time: at.Add(-time.Hour),
		Pool: poolfmt.PoolStatus{HasHashrate: true, Hashrate1m: 7}}, 0)
	ix.mu.Lock()
	ix.dirty.hrFrom = 99
	ix.mu.Unlock()
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindPool, HasTime: true, Time: at.Add(2 * time.Second),
		Pool: poolfmt.PoolStatus{HasHashrate: true, Hashrate1m: 8}}, 0)
	if v := ix.Snapshot(); len(v.Hashrate) == 0 || v.Hashrate[len(v.Hashrate)-1].V != 8 {
		t.Fatalf("hashrate %+v", v.Hashrate)
	}

	ix.Apply(poolfmt.Event{Kind: poolfmt.KindNetworkDiff, Diff: 1234}, 0)
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindNetworkDiff, Diff: 1234}, 0)

	// A User line whose best share reaches the network difficulty is a solve.
	user := poolfmt.Event{Kind: poolfmt.KindUser, HasTime: true, Time: at, Name: "bitcoincash:" + addrBare}
	user.Stats.NetworkDiff = poolfmt.Opt[float64]{OK: true, V: 2000}
	user.Stats.BestShare = poolfmt.Opt[float64]{OK: true, V: 3000}
	ix.Apply(user, 0)
	user.Stats.BestShare.V = 10
	ix.Apply(user, 0)
	ix.mu.Lock()
	if ix.st.NetDiff != 2000 {
		t.Fatalf("net diff %v", ix.st.NetDiff)
	}
	ix.mu.Unlock()
}

func TestSolvedCarryAndOpenLuck(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory = true })
	defer ix.Close()
	l1, l2, l3 := 1.5, 2.5, 3.5
	ix.mu.Lock()
	ix.carry[555] = Block{Height: 555, Luck: &l1, Proto: "SV2", FinderLuck: &l2}
	ix.st.OpenLuck = &l3
	ix.mu.Unlock()
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindSolved, Height: 555, Worker: "bitcoincash:" + addrBare + ".rig"}, 10)
	b := blockAt(ix.Snapshot(), 555)
	if b == nil || b.Luck == nil || b.Proto != "SV2" || b.FinderLuck == nil || *b.FinderLuck != 2.5 {
		t.Fatalf("block %+v", b)
	}

	// A solve percentage with no open solve is held for the next one; a
	// rejected block never replaces an accepted one.
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindSolveShares, Percent: 12}, 0)
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindBlockRejected, Height: 555}, 0)
	ix.Apply(poolfmt.Event{Kind: poolfmt.KindBlockRejected, Height: 556}, 0)
	if b := blockAt(ix.Snapshot(), 556); b == nil || b.Status != StatusRejected {
		t.Fatalf("block %+v", b)
	}
	if b := blockAt(ix.Snapshot(), 555); b.Status != StatusAccepted {
		t.Fatalf("block %+v", b)
	}
}

func TestLiveRoundSkipsEmptySumsAndOrdersTies(t *testing.T) {
	e := newEnv(t)
	ix := e.open(func(o *Options) { o.Memory = true })
	defer ix.Close()
	ix.mu.Lock()
	r := &ix.st.Round
	r.Sums = map[string]float64{"zero": 0, "b": 5, "a": 5, "c": 9}
	ix.mu.Unlock()
	lr := ix.LiveRound(time.Unix(1, 0))
	if len(lr.Addresses) != 3 || lr.Addresses[0].Address != "c" || lr.Addresses[1].Address != "a" || lr.Addresses[2].Address != "b" {
		t.Fatalf("rows %+v", lr.Addresses)
	}
}

func TestRatOfNonFinite(t *testing.T) {
	if ratOf(math.NaN()).Sign() != 0 || ratOf(math.Inf(1)).Sign() != 0 {
		t.Fatal("non-finite values count as zero")
	}
}
