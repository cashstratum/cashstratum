package poolindex

import (
	"os"
	"reflect"
	"strings"
	"testing"
	"time"

	"cashstratumapi/internal/poolfmt"
	"cashstratumapi/internal/poolindex/tail"
)

// coldView rebuilds the index from scratch over the files on disk: the
// cache is removed first, so nothing saved can hide a gap.
func coldView(t *testing.T, e *env) View {
	t.Helper()
	if err := os.RemoveAll(e.cacheDir()); err != nil {
		t.Fatal(err)
	}
	ix := e.open()
	defer ix.Close()
	if !ix.Info().Rescanned {
		t.Fatalf("cold open did not rescan: %+v", ix.Info())
	}
	return ix.Snapshot()
}

// heightsOf returns the solved heights in v, newest first.
func heightsOf(v View) []int64 {
	var hs []int64
	for _, b := range v.Blocks {
		if b.Status == StatusAccepted {
			hs = append(hs, b.Height)
		}
	}
	return hs
}

// reopenWarm reopens the index as a writer after a stop, syncs it, checks
// that it resumed without a rescan and with every expected solve exactly
// once, and returns its view.
func reopenWarm(t *testing.T, e *env, wantHeights ...int64) View {
	t.Helper()
	ix := e.open(func(o *Options) { o.Mode = ModeWriter })
	if ix.Info().Rescanned || ix.Info().Reason != "" {
		ix.Close()
		t.Fatalf("restart info %+v", ix.Info())
	}
	if err := ix.Sync(); err != nil {
		ix.Close()
		t.Fatal(err)
	}
	warm := ix.Snapshot()
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	have := map[int64]int{}
	for _, h := range heightsOf(warm) {
		have[h]++
	}
	for _, h := range wantHeights {
		if have[h] != 1 {
			t.Fatalf("height %d solved %d times after restart; solved %v", h, have[h], heightsOf(warm))
		}
	}
	return warm
}

// reopenMatchesCold is reopenWarm followed by an exact comparison with a
// cold rebuild over the same files.
func reopenMatchesCold(t *testing.T, e *env, wantHeights ...int64) {
	t.Helper()
	warm := reopenWarm(t, e, wantHeights...)
	sameView(t, warm, coldView(t, e))
}

func renameLog(t *testing.T, e *env) string {
	t.Helper()
	rot := e.log + ".20261213"
	if err := os.Rename(e.log, rot); err != nil {
		t.Fatal(err)
	}
	return rot
}

// The indexer stops right after the rename. The pool keeps writing the old
// inode until it reopens its path, then starts a new live log.
func TestStopAfterRenameResumesRotatedMember(t *testing.T) {
	for _, gz := range []bool{false, true} {
		t.Run(map[bool]string{false: "plain", true: "gzip"}[gz], func(t *testing.T) {
			e := newEnv(t)
			ix := e.open()
			a, _, _ := extra(401, 3, 9101)
			appendFile(t, e.log, a)
			if err := ix.Sync(); err != nil {
				t.Fatal(err)
			}
			rot := renameLog(t, e)
			if err := ix.Close(); err != nil {
				t.Fatal(err)
			}
			late, _, _ := extra(402, 2, 9102)
			appendFile(t, rot, late)
			c, _, _ := extra(403, 4, 9103)
			appendFile(t, e.log, c)
			if gz {
				compress(t, rot)
			}
			reopenMatchesCold(t, e, 9101, 9102, 9103)
		})
	}
}

// The indexer stops mid-drain: the path is still missing, part of the
// renamed file's tail has been read, and more arrives after the stop.
func TestStopMidDrainBeforeNewLiveLog(t *testing.T) {
	for _, gz := range []bool{false, true} {
		t.Run(map[bool]string{false: "plain", true: "gzip"}[gz], func(t *testing.T) {
			e := newEnv(t)
			ix := e.open()
			rot := renameLog(t, e)
			part, _, _ := extra(411, 2, 9111)
			appendFile(t, rot, part)
			if err := ix.Sync(); err != nil {
				t.Fatal(err)
			}
			if err := ix.Close(); err != nil {
				t.Fatal(err)
			}
			rest, _, _ := extra(412, 3, 9112)
			appendFile(t, rot, rest)
			c, _, _ := extra(413, 2, 9113)
			appendFile(t, e.log, c)
			if gz {
				compress(t, rot)
			}
			reopenMatchesCold(t, e, 9111, 9112, 9113)
		})
	}
}

// The indexer has already moved to the new live log and is draining the
// renamed file when it stops; a late write lands on the old inode after
// the stop. The restarted index must read it. A cold rebuild reads the
// renamed file before the live log while a following index sees the two
// interleaved, so per-worker connection state may legitimately differ:
// totals and solves are compared with the cold rebuild, and the whole view
// with a run that never stopped.
func TestStopWhileDrainingAfterSwitch(t *testing.T) {
	for _, gz := range []bool{false, true} {
		t.Run(map[bool]string{false: "plain", true: "gzip"}[gz], func(t *testing.T) {
			run := func(stop bool) (View, *env) {
				e := newEnv(t)
				ix := e.open()
				rot := renameLog(t, e)
				late, _, _ := extra(421, 2, 9121)
				appendFile(t, rot, late)
				c, _, _ := extra(422, 3, 9122)
				appendFile(t, e.log, c)
				if err := ix.Sync(); err != nil {
					t.Fatal(err)
				}
				if !ix.tl.Draining() {
					t.Fatal("tailer is not draining the renamed file")
				}
				if stop {
					if err := ix.Close(); err != nil {
						t.Fatal(err)
					}
				}
				late2, _, _ := extra(423, 2, 9123)
				appendFile(t, rot, late2)
				if !stop {
					if err := ix.Sync(); err != nil {
						t.Fatal(err)
					}
				}
				d, _, _ := extra(424, 2, 9124)
				appendFile(t, e.log, d)
				if gz {
					compress(t, rot)
				}
				if !stop {
					if err := ix.Sync(); err != nil {
						t.Fatal(err)
					}
					defer ix.Close()
					return ix.Snapshot(), e
				}
				return reopenWarm(t, e, 9121, 9122, 9123, 9124), e
			}
			warm, e := run(true)
			sameTotals(t, warm, coldView(t, e))
			nonstop, _ := run(false)
			sameView(t, warm, nonstop)
		})
	}
}

// index --once style: open, sync, close, repeated across the whole rotation.
// One pass sees the new live log while the renamed file is still being
// drained, and the pool writes the old inode once more after that pass.
func TestOncePassesAcrossRotation(t *testing.T) {
	e := newEnv(t)
	pass := func() {
		t.Helper()
		ix := e.open(func(o *Options) { o.Mode = ModeWriter })
		if ix.Info().Rescanned || ix.Info().Reason != "" {
			t.Fatalf("pass info %+v", ix.Info())
		}
		if err := ix.Sync(); err != nil {
			t.Fatal(err)
		}
		if err := ix.Close(); err != nil {
			t.Fatal(err)
		}
		e.now = e.now.Add(30 * time.Second)
	}
	e.open().Close()
	a, _, _ := extra(431, 2, 9131)
	appendFile(t, e.log, a)
	pass()
	rot := renameLog(t, e)
	pass()
	late, _, _ := extra(432, 2, 9132)
	appendFile(t, rot, late)
	pass()
	c, _, _ := extra(433, 2, 9133)
	appendFile(t, e.log, c)
	pass()
	late2, _, _ := extra(435, 2, 9135)
	appendFile(t, rot, late2)
	pass()
	compress(t, rot)
	d, _, _ := extra(434, 2, 9134)
	appendFile(t, e.log, d)
	pass()
	warm := reopenWarm(t, e, 9131, 9132, 9133, 9134, 9135)
	sameTotals(t, warm, coldView(t, e))
}

// sameTotals compares what does not depend on the order two files were
// read in: session and solve counts and the blocks themselves.
func sameTotals(t *testing.T, got, want View) {
	t.Helper()
	if sessions(got) != sessions(want) || solvedBlocks(got) != solvedBlocks(want) ||
		!reflect.DeepEqual(comparable(got).Blocks, comparable(want).Blocks) {
		t.Fatalf("sessions %d/%d solved %d/%d blocks %v/%v", sessions(got), sessions(want),
			solvedBlocks(got), solvedBlocks(want), heightsOf(got), heightsOf(want))
	}
}

// stopDraining leaves a saved cursor on the new live log with the renamed
// file still being drained, and returns the renamed file's path.
func stopDraining(t *testing.T, e *env) string {
	t.Helper()
	ix := e.open()
	rot := renameLog(t, e)
	late, _, _ := extra(441, 2, 9141)
	appendFile(t, rot, late)
	c, _, _ := extra(442, 2, 9142)
	appendFile(t, e.log, c)
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	ix = e.open(func(o *Options) { o.Mode = ModeReader })
	d := ix.Snapshot().Cursor.Drain
	ix.Close()
	if d.Inode == 0 || d.Offset == 0 || d.HeadSHA256 == "" {
		t.Fatalf("no drain position saved: %+v", d)
	}
	return rot
}

func TestDrainFileGoneIsNotedWithoutRescan(t *testing.T) {
	for name, spoil := range map[string]func(t *testing.T, rot string){
		"removed": func(t *testing.T, rot string) {
			if err := os.Remove(rot); err != nil {
				t.Fatal(err)
			}
		},
		"shorter": func(t *testing.T, rot string) {
			// Same inode and head, but cut below the saved position.
			st, err := os.Stat(rot)
			if err != nil {
				t.Fatal(err)
			}
			if err := os.Truncate(rot, st.Size()-10); err != nil {
				t.Fatal(err)
			}
		},
		"corrupt gzip": func(t *testing.T, rot string) {
			truncatedGz(t, rot+".gz", readAll(t, rot))
			if err := os.Remove(rot); err != nil {
				t.Fatal(err)
			}
		},
	} {
		t.Run(name, func(t *testing.T) {
			e := newEnv(t)
			rot := stopDraining(t, e)
			spoil(t, rot)
			ix := e.open()
			defer ix.Close()
			info := ix.Info()
			if info.Rescanned || info.Reason == "" {
				t.Fatalf("info %+v", info)
			}
			if name != "corrupt gzip" && !strings.Contains(info.Reason, "log being drained") {
				t.Fatalf("reason %q", info.Reason)
			}
			if ix.Snapshot().Cursor.Drain != (tail.DrainPos{}) {
				t.Fatalf("drain position kept: %+v", ix.Snapshot().Cursor)
			}
		})
	}
}

// A chunk held for joining as the last line of the drained file is not
// applied yet, so the saved drain position stays before it and a restart
// reads it again.
func TestDrainPositionStaysBeforeHeldChunk(t *testing.T) {
	e := newEnv(t)
	ix := e.open()
	rot := renameLog(t, e)
	start := int64(len(readAll(t, rot)))
	held := "[2026-12-02 00:00:00.000] " + strings.Repeat("z", poolfmt.ChunkBody) + "\n"
	appendFile(t, rot, held)
	appendFile(t, e.log, "")
	if err := ix.Sync(); err != nil {
		t.Fatal(err)
	}
	if off, ok := ix.join.Pending(); !ok || off != start || !ix.tl.Draining() {
		t.Fatalf("pending %d %v draining %v", off, ok, ix.tl.Draining())
	}
	if d := ix.Snapshot().Cursor.Drain; d.Offset != start {
		t.Fatalf("drain %+v want offset %d", d, start)
	}
	if err := ix.Close(); err != nil {
		t.Fatal(err)
	}
	ix = e.open()
	defer ix.Close()
	if info := ix.Info(); info.Rescanned || info.Reason != "" || info.Bytes != int64(len(held)) {
		t.Fatalf("info %+v", info)
	}
}
