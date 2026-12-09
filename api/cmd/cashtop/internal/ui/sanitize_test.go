package ui

import (
	"strings"
	"testing"
)

func TestSnapshotCleanStripsEscapesWithoutTouchingSource(t *testing.T) {
	workers := []WorkerRow{
		{Name: "qq.rig", UserAgent: "ok/1.0"},
		{Name: "qq.\x1b[2Jrig", UserAgent: "cgminer\x1b]0;pwn\x07/4\u009b31m"},
	}
	s := Snapshot{
		Workers: workers,
		Blocks:  []BlockRow{{Finder: "qq.\rrig"}},
		Feed:    []FeedRow{{Text: "agent '\x1b[31mx'"}},
	}
	c := s.Clean()
	if c.Workers[1].Name != "qq.rig" || c.Workers[1].UserAgent != "cgminer/4" {
		t.Fatalf("worker not cleaned: %+v", c.Workers[1])
	}
	if c.Blocks[0].Finder != "qq.rig" || c.Feed[0].Text != "agent 'x'" {
		t.Fatalf("block %q feed %q", c.Blocks[0].Finder, c.Feed[0].Text)
	}
	if !strings.Contains(workers[1].Name, "\x1b") {
		t.Fatal("Clean modified the provider's slice")
	}
}

func TestSnapshotCleanAllFieldsDirty(t *testing.T) {
	d := "\x1b[2J"
	s := Snapshot{
		Workers: []WorkerRow{{Name: d, Address: d, UserAgent: d, DropReason: d}},
		Blocks:  []BlockRow{{Hash: d, Finder: d, Proto: d}},
		Network: NetworkInfo{Recent: []NetBlockRow{{Hash: d, Pool: d, Tag: d}}},
	}
	c := s.Clean()
	w, b, n := c.Workers[0], c.Blocks[0], c.Network.Recent[0]
	for _, v := range []string{w.Name, w.Address, w.UserAgent, w.DropReason, b.Hash, b.Finder, b.Proto, n.Hash, n.Pool, n.Tag} {
		if v != "" {
			t.Errorf("field left dirty: %q", v)
		}
	}
	dd := DrillDown{Jobs: []DrillJob{{ID: d, Shares: []DrillShare{{Worker: d, Agent: d, Error: d}}}}}.Clean()
	if j := dd.Jobs[0]; j.ID != "" || j.Shares[0].Worker != "" || j.Shares[0].Agent != "" || j.Shares[0].Error != "" {
		t.Errorf("drill job left dirty: %+v", j)
	}
}

func TestModelCleansIncomingMessages(t *testing.T) {
	m := New(nil, Options{})
	m.Update(SnapshotMsg{Snapshot: Snapshot{Workers: []WorkerRow{{Name: "a\x1b[Hb"}}}})
	m.Update(FeedRowsMsg{Rows: []FeedRow{{Text: "x\x9by"}}})
	m.Update(BlockFoundMsg{Block: BlockRow{Height: 1, Finder: "f\x1bcz"}})
	if m.snap.Workers[0].Name != "ab" {
		t.Errorf("worker %q", m.snap.Workers[0].Name)
	}
	if got := m.snap.Feed[len(m.snap.Feed)-1].Text; got != "x" {
		t.Errorf("feed %q", got)
	}
	if m.snap.Blocks[0].Finder != "fz" {
		t.Errorf("finder %q", m.snap.Blocks[0].Finder)
	}
}
