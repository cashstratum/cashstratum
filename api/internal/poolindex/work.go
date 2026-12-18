package poolindex

import (
	"bufio"
	"bytes"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"

	"cashstratumapi/internal/poolfmt"
)

func (ix *Index) logsDir() string { return filepath.Join(ix.opt.Root, "logs") }

// syncWork adds the accepted diff of new sharelog lines in the newest height
// directory to the per-address sums. A new height starts the sums over.
func (ix *Index) syncWork() {
	if ix.opt.Root == "" {
		return
	}
	h, dir, ok := ix.newestHeightDir()
	if !ok {
		return
	}
	s, d := ix.st, ix.dirty
	for attempt := 0; attempt < 2; attempt++ {
		if s.Work.Height != h {
			s.Work = Work{Height: h, Sums: map[string]float64{}, Files: map[string]int64{}}
			d.work, d.files, d.workRst = map[string]bool{}, map[string]bool{}, true
		}
		if ix.scanHeightDir(dir) {
			return
		}
		// A file shrank or vanished: the sums are no longer trustworthy.
		s.Work = Work{Height: -1, Sums: map[string]float64{}, Files: map[string]int64{}}
	}
}

func (ix *Index) newestHeightDir() (int64, string, bool) {
	ents, err := os.ReadDir(ix.logsDir())
	if err != nil {
		return 0, "", false
	}
	var best int64 = -1
	var name string
	for _, e := range ents {
		n := e.Name()
		if len(n) != 8 || !e.IsDir() {
			continue
		}
		v, err := strconv.ParseInt(n, 16, 64)
		if err != nil || strings.ToLower(n) != n {
			continue
		}
		if v > best {
			best, name = v, n
		}
	}
	if best < 0 {
		return 0, "", false
	}
	return best, filepath.Join(ix.logsDir(), name), true
}

// noteShareWorker remembers the useragent and difficulty of the newest share
// of a worker the index already tracks (matched by name, or by payout address
// and rig when the log names carry a network prefix), so they outlive the height directory
// they came from.
func (ix *Index) noteShareWorker(sh poolfmt.Share, byKey map[string]*Worker) {
	w := ix.st.Workers[sh.WorkerName]
	if w == nil {
		w = byKey[RoundKey(sh)]
	}
	if w == nil {
		return
	}
	changed := false
	if sh.Agent != "" && w.Agent != sh.Agent {
		w.Agent, changed = sh.Agent, true
	}
	if sh.Diff > 0 && w.LastDiff != sh.Diff {
		w.LastDiff, changed = sh.Diff, true
	}
	if changed {
		ix.dirty.workers[w.Name] = true
	}
}

// scanHeightDir reads the unread part of each sharelog file. It returns
// false when a file is smaller than what was already counted.
func (ix *Index) scanHeightDir(dir string) bool {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return true
	}
	var names []string
	for _, e := range ents {
		if strings.HasSuffix(e.Name(), ".sharelog") {
			names = append(names, e.Name())
		}
	}
	sort.Strings(names)
	s, d := ix.st, ix.dirty
	byKey := make(map[string]*Worker, len(s.Workers))
	for _, w := range s.Workers {
		_, rig := poolfmt.SplitWorker(w.Name)
		k := poolfmt.NormalizeAddress(w.Address)
		if rig != "" {
			k += "." + rig
		}
		byKey[k] = w
	}
	for _, n := range names {
		f, err := os.Open(filepath.Join(dir, n))
		if err != nil {
			continue
		}
		st, err := f.Stat()
		if err != nil {
			f.Close()
			continue
		}
		off := s.Work.Files[n]
		if st.Size() < off {
			f.Close()
			return false
		}
		if st.Size() == off {
			f.Close()
			continue
		}
		end := eachLine(f, off, st.Size(), func(line string) {
			sh, err := poolfmt.ParseSharelogLine(line)
			if err != nil {
				return
			}
			ix.noteShareWorker(sh, byKey)
			if !sh.Result {
				return
			}
			addr := PayoutAddress(sh)
			if addr == "" {
				return
			}
			s.Work.Sums[addr] += sh.Diff
			d.work[addr] = true
		})
		f.Close()
		if end > off {
			s.Work.Files[n] = end
			d.files[n] = true
		}
	}
	return true
}

func signature(path string) (fileSig, bool) {
	st, err := os.Stat(path)
	if err != nil {
		return fileSig{}, false
	}
	return fileSig{size: st.Size(), mod: st.ModTime().UnixNano(), ino: inodeOf(st)}, true
}

// syncSolved merges the solved-heights index and solves/INDEX.tsv into the
// block table. Both files are re-read whenever their identity changes, since
// the pool replaces them by rename.
func (ix *Index) syncSolved() {
	if ix.opt.Root == "" {
		return
	}
	idx := filepath.Join(ix.opt.Root, "solved-heights.idx")
	if sg, ok := signature(idx); ok && sg != ix.sigIdx {
		if raw, err := os.ReadFile(idx); err == nil {
			if hs, err := poolfmt.ParseSolvedHeights(bytes.NewReader(raw)); err == nil {
				ix.sigIdx = sg
				for _, h := range hs {
					if _, ok := ix.st.Blocks[h]; !ok {
						ix.st.Blocks[h] = &Block{Height: h, Status: StatusAccepted}
						ix.dirty.blocks[h] = true
					}
				}
			}
		}
	}
	tsv := filepath.Join(ix.opt.Root, "solves", "INDEX.tsv")
	if sg, ok := signature(tsv); ok && sg != ix.sigTSV {
		if raw, err := os.ReadFile(tsv); err == nil {
			if es, err := poolfmt.ParseSolvesIndex(bytes.NewReader(raw)); err == nil {
				ix.sigTSV = sg
				for _, e := range es {
					ix.mergeSolve(e)
				}
			}
		}
	}
}

func (ix *Index) mergeSolve(e poolfmt.SolveIndexEntry) {
	b := ix.st.Blocks[e.Height]
	changed := false
	status := StatusAccepted
	switch u := strings.ToUpper(e.Outcome); {
	case strings.Contains(u, "REJECT"):
		status = StatusRejected
	case strings.Contains(u, "ORPHAN"):
		status = StatusOrphaned
	}
	if b == nil {
		b = &Block{Height: e.Height, Status: status}
		ix.st.Blocks[e.Height] = b
		changed = true
	} else if status != StatusAccepted && b.Status != status {
		b.Status, changed = status, true
	}
	if b.Hash == "" && e.Hash != "" {
		b.Hash, changed = e.Hash, true
	}
	if b.Finder == "" && e.Finder != "" {
		b.Finder, changed = e.Finder, true
	}
	if b.Time.IsZero() && e.HasTime {
		b.Time, changed = e.Time, true
	}
	// The context file is written once at solve time and never changes, so a
	// block that still lacks an effort line after one read will never gain one;
	// ctxRead stops the file being re-read on every sync.
	if (b.Luck == nil || b.FinderLuck == nil || b.Proto == "" || b.Finder == "") && ix.opt.Root != "" && !ix.ctxRead[e.Height] {
		ctxName := filepath.Base(e.ContextFile)
		if (ctxName == "" || ctxName == ".") && e.Hash != "" {
			ctxName = strconv.FormatInt(e.Height, 10) + "-" + e.Hash + ".log"
		}
		if ctxName != "" && ctxName != "." {
			if raw, err := os.ReadFile(filepath.Join(ix.opt.Root, "solves", ctxName)); err == nil {
				ix.ctxRead[e.Height] = true
				var j poolfmt.Joiner
				lucks := map[string]float64{}
				for _, line := range strings.Split(string(raw), "\n") {
					for _, joined := range j.Feed(strings.TrimRight(line, "\r"), 0) {
						ix.applySolveContextEvent(b, poolfmt.ParseLine(joined.Line), lucks, &changed)
					}
				}
				for _, joined := range j.Flush() {
					ix.applySolveContextEvent(b, poolfmt.ParseLine(joined.Line), lucks, &changed)
				}
			}
		}
	}
	if changed {
		ix.dirty.blocks[e.Height] = true
	}
}

// applySolveContextEvent folds one line of a solve context file into b.
// lucks tracks the per-user luck lines seen so far in the file, so the
// finder's own effort is the last one before the solve line.
func (ix *Index) applySolveContextEvent(b *Block, ev poolfmt.Event, lucks map[string]float64, changed *bool) {
	switch ev.Kind {
	case poolfmt.KindUser:
		if ev.Stats.Luck.OK {
			lucks[poolfmt.NormalizeAddress(ev.Name)] = ev.Stats.Luck.V
		}
	case poolfmt.KindSolveShares:
		if b.Luck == nil {
			l := ev.Percent
			b.Luck, *changed = &l, true
		}
	case poolfmt.KindSolved, poolfmt.KindSV2Accepted:
		addr := FinderAddress(ev.Worker)
		l, ok := lucks[addr]
		delete(lucks, addr)
		if ev.Height == b.Height {
			if b.FinderLuck == nil && ok && (b.Finder == "" || FinderAddress(b.Finder) == addr) {
				b.FinderLuck, *changed = &l, true
			}
			if b.Proto == "" && ev.Protocol != "" {
				b.Proto, *changed = ev.Protocol, true
			}
			if b.Finder == "" && ev.Worker != "" {
				b.Finder, *changed = ev.Worker, true
			}
			if b.Time.IsZero() && ev.HasTime {
				b.Time, *changed = ev.Time, true
			}
		}
	}
}

func inodeOf(st os.FileInfo) uint64 { return inodeSys(st) }

// PayoutAddress is the address a share is credited to, without its network
// prefix: the sharelog's username, or the address part of the worker name
// when the username is empty. The sharelog's "address" field is the miner's
// connection address (an IP) and never identifies the payout.
func PayoutAddress(sh poolfmt.Share) string {
	a := sh.UserName
	if a == "" {
		a, _ = poolfmt.SplitWorker(sh.WorkerName)
	}
	return poolfmt.NormalizeAddress(a)
}

// CanonicalPayout is PayoutAddress in canonical form (poolfmt.CanonicalAddress):
// the key of every per-address round figure.
func CanonicalPayout(sh poolfmt.Share) string {
	return poolfmt.CanonicalAddress(PayoutAddress(sh))
}

// shareUsername is the payout identity exactly as the miner submitted it.
func shareUsername(sh poolfmt.Share) string {
	if sh.UserName != "" {
		return sh.UserName
	}
	a, _ := poolfmt.SplitWorker(sh.WorkerName)
	return a
}

// addRoundShare credits one accepted share, created at t, to a round: its
// assigned difficulty to the work sum (block-sized shares included), one to
// the share count, and t as the newest share when it is. The username of the
// newest share is the one kept.
func addRoundShare(sums map[string]float64, addrs map[string]AddrStat, sh poolfmt.Share, t time.Time) {
	addr := CanonicalPayout(sh)
	if addr == "" {
		return
	}
	if sh.Diff > 0 {
		sums[addr] += sh.Diff
	}
	st := addrs[addr]
	st.Shares++
	if !t.Before(st.Last) {
		st.Last, st.Username = t, shareUsername(sh)
	}
	addrs[addr] = st
}

// noteBestMinute raises the pool's best share of t's minute to sdiff.
func (ix *Index) noteBestMinute(t time.Time, sdiff float64) {
	m := t.Unix() / seriesBucket * seriesBucket
	if cur, ok := ix.st.BestSeries[m]; ok && cur >= sdiff {
		return
	}
	ix.st.BestSeries[m] = sdiff
	ix.dirty.bseries[m] = true
}

// pruneBestSeries drops minutes older than bestSeriesKeep before the newest.
func pruneBestSeries(bs map[int64]float64) {
	var newest int64
	for m := range bs {
		if m > newest {
			newest = m
		}
	}
	cut := newest - int64(bestSeriesKeep/time.Second)
	for m := range bs {
		if m < cut {
			delete(bs, m)
		}
	}
}

// lastAccepted is the pool's newest accepted block.
func (ix *Index) lastAccepted() (height int64, at time.Time, ok bool) {
	for h, b := range ix.st.Blocks {
		if b.Status != StatusAccepted {
			continue
		}
		if !ok || h > height {
			height, at, ok = h, b.Time, true
		}
	}
	return
}

// shareTime reads a sharelog createdate ("sec,nsec").
func shareTime(sh poolfmt.Share) (time.Time, bool) {
	sec, nsec, _ := strings.Cut(sh.CreateDate, ",")
	n, err := strconv.ParseInt(sec, 10, 64)
	if err != nil || n <= 0 {
		return time.Time{}, false
	}
	ns, _ := strconv.ParseInt(nsec, 10, 64)
	return time.Unix(n, ns).UTC(), true
}

// RoundKey names a worker by payout address and worker name, never by the
// connection address.
func RoundKey(sh poolfmt.Share) string {
	_, rig := poolfmt.SplitWorker(sh.WorkerName)
	addr := PayoutAddress(sh)
	if addr == "" {
		return ""
	}
	if rig == "" {
		return addr
	}
	return addr + "." + rig
}

// syncRound keeps the best accepted share per worker since the pool's last
// accepted block. It reads the height directories from that block's height
// on, taking only shares newer than the block, and starts over when a
// different block becomes the latest.
func (ix *Index) syncRound() {
	if ix.opt.Root == "" {
		return
	}
	ents, err := os.ReadDir(ix.logsDir())
	if err != nil {
		return
	}
	ix.syncFrozen()
	s, d := ix.st, ix.dirty
	h, at, have := ix.lastAccepted()
	if !have {
		h = 0
	}
	if s.Round.Height != h || !s.Round.Since.Equal(at) {
		s.Round = newRound()
		s.Round.Height, s.Round.Since = h, at
		d.round = true
	}
	for k, b := range s.Round.Best {
		if !b.Time.After(s.Round.Since) {
			delete(s.Round.Best, k)
			d.round = true
		}
	}
	type hd struct {
		h    int64
		name string
	}
	var dirs []hd
	for _, e := range ents {
		n := e.Name()
		if len(n) != 8 || !e.IsDir() || strings.ToLower(n) != n {
			continue
		}
		v, err := strconv.ParseInt(n, 16, 64)
		if err != nil || v < h || (have && v == h) {
			continue
		}
		dirs = append(dirs, hd{v, n})
	}
	sort.Slice(dirs, func(i, j int) bool { return dirs[i].h < dirs[j].h })
	if len(dirs) > 0 && !s.Round.Seen {
		s.Round.Seen, d.round = true, true
	}
	var paths, keys []string
	for _, dr := range dirs {
		dir := filepath.Join(ix.logsDir(), dr.name)
		files, err := os.ReadDir(dir)
		if err != nil {
			continue
		}
		var names []string
		for _, f := range files {
			if strings.HasSuffix(f.Name(), ".sharelog") {
				names = append(names, f.Name())
			}
		}
		sort.Strings(names)
		for _, n := range names {
			paths, keys = append(paths, filepath.Join(dir, n)), append(keys, dr.name+"/"+n)
		}
	}
	for attempt := 0; attempt < 2; attempt++ {
		shrunk := false
		for i := range paths {
			if !ix.scanRoundFile(paths[i], keys[i]) {
				shrunk = true
				break
			}
		}
		if !shrunk {
			return
		}
		// A sharelog shrank: its share of the sums can no longer be told
		// apart, so the round is rebuilt from every file.
		seen := s.Round.Seen
		s.Round = newRound()
		s.Round.Height, s.Round.Since, s.Round.Seen = h, at, seen
		d.round = true
	}
}

// scanRoundFile folds the unread part of one sharelog into the round. It
// returns false, reading nothing, when the file is smaller than what was
// already counted.
func (ix *Index) scanRoundFile(path, key string) bool {
	s, d := ix.st, ix.dirty
	f, err := os.Open(path)
	if err != nil {
		return true
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return true
	}
	off := s.Round.Files[key]
	if st.Size() < off {
		return false
	}
	if st.Size() == off {
		return true
	}
	end := eachLine(f, off, st.Size(), func(line string) {
		sh, err := poolfmt.ParseSharelogLine(line)
		if err != nil || !sh.Result {
			return
		}
		t, ok := shareTime(sh)
		if !ok || !t.After(s.Round.Since) {
			return
		}
		k := RoundKey(sh)
		if k == "" {
			return
		}
		addRoundShare(s.Round.Sums, s.Round.Addrs, sh, t)
		d.round = true
		if sh.SDiff <= 0 {
			return
		}
		ix.noteBestMinute(t, sh.SDiff)
		// A block-sized share belongs to a solve (confirmed, rejected or on a
		// stale job), never to the round; keeping it as the worker's single
		// maximum would hide every real share behind it.
		if sh.IsBlock(s.NetDiff) {
			return
		}
		if cur, ok := s.Round.Best[k]; !ok || sh.SDiff > cur.Diff {
			s.Round.Best[k] = BestShare{Address: k, Diff: sh.SDiff, Time: t}
			d.round = true
		}
	})
	if end > off {
		s.Round.Files[key] = end
		d.round = true
	}
	return true
}

// eachLine streams the complete lines of f between off and size, calling fn
// with each non-empty one (without its newline), and returns the offset just
// past the last complete line. A trailing line still being written is left
// for the next call.
func eachLine(f *os.File, off, size int64, fn func(string)) int64 {
	br := bufio.NewReaderSize(io.NewSectionReader(f, off, size-off), 256<<10)
	pos, end := off, off
	var long []byte
	for {
		chunk, err := br.ReadSlice('\n')
		pos += int64(len(chunk))
		if err == bufio.ErrBufferFull {
			long = append(long, chunk...)
			continue
		}
		if err != nil {
			// EOF: whatever is left has no newline yet.
			return end
		}
		line := chunk[:len(chunk)-1]
		if long != nil {
			line = append(long, line...)
			long = nil
		}
		if len(line) > 0 {
			fn(string(line))
		}
		end = pos
	}
}
