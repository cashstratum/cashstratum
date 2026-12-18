// Package poolindex keeps a small on-disk cache of what cashtop has learned from
// a pool install, so a restart resumes from the saved log offset instead of
// re-reading the whole log. The pool's own files are only ever read; all
// writes go to the per-install cache directory.
package poolindex

import (
	"bufio"
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"

	"cashstratumapi/internal/logset"
	"cashstratumapi/internal/poolfmt"
	"cashstratumapi/internal/poolindex/tail"
)

// Options configures Open.
type Options struct {
	// Root is the pool install directory (the one holding logs/).
	Root string
	// LogPath overrides <Root>/logs/cashstratum.log.
	LogPath string
	// CacheDir overrides the cache location ($XDG_CACHE_HOME/cashtop/<hash>).
	CacheDir string
	// ForceRescan ignores any saved state.
	ForceRescan bool
	// Memory keeps the index in RAM only and never touches the cache dir.
	Memory bool
	// Tail tunes the log tailer.
	Tail tail.Options
	// WorkEvery throttles sharelog and solved-heights checks in Run.
	WorkEvery time.Duration
	// RoundStore, when set, is the directory where the round closed by each
	// solve is frozen (see FrozenRound). It must lie outside the cache
	// directory: a rescan wipes the cache but never the store.
	RoundStore string
	// Mode picks between owning the cache (writer) and following the
	// process that owns it (reader). The zero value is ModeAuto.
	Mode Mode
}

// Mode is how an Index relates to its cache directory.
type Mode int

const (
	// ModeAuto becomes a writer when the cache lock is free and a reader
	// when another process holds it.
	ModeAuto Mode = iota
	// ModeWriter takes the cache lock, reads the logs and saves the state.
	// Open fails with ErrLocked when another process holds the lock.
	ModeWriter
	// ModeReader never takes the lock and never reads the logs: it loads
	// the state another process saves and follows it with Refresh.
	ModeReader
)

func (m Mode) String() string {
	switch m {
	case ModeWriter:
		return "writer"
	case ModeReader:
		return "reader"
	}
	return "auto"
}

// ErrLocked is returned by Open in ModeWriter when another process already
// owns the cache directory.
var ErrLocked = errors.New("poolindex: cache is locked by another process")

// Info describes how Open obtained its state.
type Info struct {
	Mode       Mode          // ModeWriter or ModeReader, never ModeAuto
	Persistent bool          // state is saved to the cache directory
	Rescanned  bool          // the log was read from the start
	Reason     string        // why a rescan was needed, if it was
	Resumed    string        // rotated file the saved cursor was found in, after a rotation
	Lines      int64         // log lines examined by the Open scan
	Bytes      int64         // log bytes examined by the Open scan
	Duration   time.Duration // time spent in Open
	CacheDir   string
	// Last describes the most recent Sync, Run step or Refresh.
	Last SyncInfo
}

// SyncInfo describes one sync step: log lines and bytes a writer read, or
// journal bytes a reader applied.
type SyncInfo struct {
	At       time.Time
	Lines    int64
	Bytes    int64
	Duration time.Duration
}

// Index is the live index. All methods are safe for concurrent use.
type Index struct {
	opt  Options
	mu   sync.Mutex
	dir  string
	lock *os.File

	st      *State
	dirty   *dirty
	written tail.Cursor
	tl      *tail.Tailer
	journal *os.File
	jbytes  int64
	gen     int
	orphans map[int64]bool
	carry   map[int64]Block // enrichment from before a rescan, by height
	ctxRead map[int64]bool  // solves/<height>-<hash>.log already parsed

	// pendHeight is the solve still waiting for its own hash line.
	pendHeight int64
	pendTime   time.Time

	// frozen holds the round store's records by height; a nil value is a
	// record that exists on disk but could not be read. frozenBase is the
	// height at or below which nothing is frozen.
	frozen     map[int64]*FrozenRound
	frozenBase int64
	baseKnown  bool

	sigIdx, sigTSV fileSig
	lastWork       time.Time
	info           Info
	lines          int64
	bytes          int64
	feedIno        uint64 // inode of the last line fed to the joiner
	readErr        string // a rotated file that could not be read in full
	join           poolfmt.Joiner

	reader bool
	rd     readerState
}

type fileSig struct {
	ino  uint64
	size int64
	mod  int64
}

// CacheDirFor returns the cache directory used for an install directory.
// The root is made absolute, its symlinks resolved and cleaned first, so
// every spelling of one install shares one cache.
func CacheDirFor(root string) string {
	base := os.Getenv("XDG_CACHE_HOME")
	if base == "" {
		home, err := os.UserHomeDir()
		if err != nil {
			home = os.TempDir()
		}
		base = filepath.Join(home, ".cache")
	}
	sum := sha256.Sum256([]byte(canonicalRoot(root)))
	return filepath.Join(base, "cashtop", hex.EncodeToString(sum[:8]))
}

// canonicalRoot is root as an absolute, symlink-free, clean path. A root
// that cannot be resolved (it does not exist yet) keeps its cleaned
// absolute form.
func canonicalRoot(root string) string {
	abs, err := filepath.Abs(root)
	if err != nil {
		abs = root
	}
	abs = filepath.Clean(abs)
	if real, err := filepath.EvalSymlinks(abs); err == nil {
		return filepath.Clean(real)
	}
	return abs
}

// Open loads the saved state, validates it against the log, and brings it up
// to date: an incremental scan from the saved cursor when the log still
// matches, otherwise a full scan. It never fails because of a bad cache.
//
// A saved cursor whose file was rotated away is looked up among the log's
// rotated siblings (see package logset); the index finishes that file,
// reads any newer rotated ones, then continues with the live log. A full
// scan reads the whole rotated set, oldest first, before the live log.
//
// When another process owns the cache directory, Open returns a reader
// (ModeAuto, ModeReader) or ErrLocked (ModeWriter).
func Open(opt Options) (*Index, error) {
	start := time.Now()
	if opt.LogPath == "" {
		opt.LogPath = filepath.Join(opt.Root, "logs", "cashstratum.log")
	}
	if opt.WorkEvery <= 0 {
		opt.WorkEvery = 5 * time.Second
	}
	ix := &Index{opt: opt, orphans: map[int64]bool{}, carry: map[int64]Block{}, ctxRead: map[int64]bool{},
		frozen: map[int64]*FrozenRound{}}
	ix.st = newState()
	ix.dirty = newDirty(ix.st)
	ix.info.Mode = ModeWriter

	reason := ""
	if !opt.Memory {
		dir := opt.CacheDir
		if dir == "" {
			dir = CacheDirFor(opt.Root)
		}
		if opt.Mode == ModeReader {
			return openReader(ix, dir, start)
		}
		if err := os.MkdirAll(dir, 0o700); err != nil {
			reason = "cache unavailable: " + err.Error()
		} else if lk, err := tryLock(filepath.Join(dir, "lock")); err != nil {
			reason = "cache unavailable: " + err.Error()
		} else if lk == nil {
			if opt.Mode == ModeWriter {
				return nil, ErrLocked
			}
			return openReader(ix, dir, start)
		} else {
			ix.dir, ix.lock = dir, lk
			stale, _ := filepath.Glob(filepath.Join(dir, "*.tmp"))
			for _, p := range stale {
				os.Remove(p)
			}
		}
	}
	if opt.RoundStore != "" {
		if err := ix.openRoundStore(); err != nil {
			ix.Close()
			return nil, err
		}
	}
	if ix.dir != "" {
		gen, err := ix.load()
		switch {
		case err != nil:
			reason = "no usable cache: " + err.Error()
			ix.resetState()
		case opt.ForceRescan:
			reason = "forced"
			ix.resetState()
		default:
			ix.gen = gen
			ix.written = ix.st.Cursor
		}
	} else if opt.ForceRescan && reason == "" {
		reason = "forced"
	}

	ix.mu.Lock()
	reason, err := ix.openLog(reason)
	if err == nil {
		err = ix.syncLocked(true)
	}
	if ix.readErr != "" {
		if reason != "" {
			reason += "; "
		}
		reason += ix.readErr
	}
	ix.info.Reason = reason
	ix.info.Persistent = ix.dir != ""
	ix.info.CacheDir = ix.dir
	ix.info.Lines = ix.lines
	ix.info.Bytes = ix.bytes
	ix.info.Duration = time.Since(start)
	ix.mu.Unlock()
	if err != nil {
		ix.Close()
		return nil, err
	}
	return ix, nil
}

// openLog positions the reader on the log and applies whatever lies between
// the saved cursor and the live file. It returns the rescan reason, which
// stays empty when the saved cursor was resumed.
func (ix *Index) openLog(reason string) (string, error) {
	c := ix.st.Cursor
	if c.Inode != 0 || c.Offset != 0 {
		tl, err := tail.New(ix.opt.LogPath, &c, ix.opt.Tail)
		if err == nil {
			ix.tl = tl
			ix.resumeDrain(c.Drain)
			return reason, nil
		}
		if err != tail.ErrCursorMismatch {
			return reason, err
		}
		ok, why, err := ix.resumeRotated(c)
		if ok && err == nil {
			ix.resumeDrain(c.Drain)
		}
		if ok || err != nil {
			return reason, err
		}
		reason = why
		ix.resetState()
	} else if reason == "" {
		reason = "no saved cursor"
	}
	ix.info.Rescanned = true
	ms, err := logset.Rotated(ix.opt.LogPath)
	if err != nil {
		ms = nil
	}
	_, err = ix.readSet(ms, 0, 0, false)
	return reason, err
}

// resumeRotated continues from a cursor whose file is no longer the live
// log: it was renamed to a rotated name, and possibly compressed since. ok
// is false, with why explaining it, when that file cannot be found; nothing
// has been applied then.
func (ix *Index) resumeRotated(c tail.Cursor) (ok bool, why string, err error) {
	const changed = "log changed since the cursor was saved"
	ms, lerr := logset.Rotated(ix.opt.LogPath)
	if lerr != nil {
		return false, changed + " (" + lerr.Error() + ")", nil
	}
	i := logset.Find(ms, c.Inode, c.HeadLen, c.HeadSHA256, c.Offset)
	if i < 0 {
		return false, changed + ", and the file it pointed at is not among the rotated logs", nil
	}
	ok, err = ix.readSet(ms, i, c.Offset, true)
	if !ok && err == nil {
		return false, changed + ", and " + ms[i].Name + " is shorter than the cursor", nil
	}
	if ok {
		ix.info.Resumed = ms[i].Name
	}
	return ok, "", err
}

// resumeDrain picks up the renamed-away file the previous run was still
// draining when it stopped, so lines the pool wrote to it after the cursor
// was saved are not lost. A plain file goes back to the tailer, which keeps
// draining it for the grace period; a compressed one is complete and is
// read to its end now. A file that cannot be found is noted and skipped:
// a rescan could not recover its lines either.
func (ix *Index) resumeDrain(d tail.DrainPos) {
	if d == (tail.DrainPos{}) || ix.tl == nil {
		return
	}
	ms, err := logset.Rotated(ix.opt.LogPath)
	i := -1
	if err == nil {
		i = logset.Find(ms, d.Inode, d.HeadLen, d.HeadSHA256, d.Offset)
	}
	if i < 0 {
		ix.noteDrainErr("is not among the rotated logs")
		return
	}
	m := ms[i]
	if !m.Gzip {
		f, err := os.Open(m.Path)
		if err == nil {
			if ix.tl.Adopt(f, d.Offset) == nil {
				return
			}
			f.Close()
			ix.noteDrainErr("(" + m.Name + ") is shorter than the cursor")
			return
		}
		// Compressed between the listing and now.
		m.Gzip, m.Path = true, m.Path+".gz"
	}
	rc, err := m.Open()
	if err == nil {
		var n int64
		n, err = io.CopyN(io.Discard, rc, d.Offset)
		if err == nil && n != d.Offset {
			err = io.ErrUnexpectedEOF
		}
		if err == nil {
			_, err = ix.feed(rc, d.Offset, d.Inode)
		}
		rc.Close()
	}
	ix.noteReadErr(m, err)
}

func (ix *Index) noteDrainErr(why string) {
	msg := "log being drained when the cursor was saved " + why
	if ix.readErr != "" {
		msg = ix.readErr + "; " + msg
	}
	ix.readErr = msg
}

// readSet applies the rotated members ms[i:] in order, the first from
// offset off and the rest from the start, then leaves the tailer on the live
// log. The newest member, when it is still a plain file, is handed to the
// tailer instead, because the pool may still be appending to it. When
// resuming, ok is false if ms[i] cannot be read from off, and nothing has
// been applied then; otherwise an unreadable member is noted and skipped.
func (ix *Index) readSet(ms []logset.Member, i int, off int64, resume bool) (ok bool, err error) {
	for j := i; j < len(ms); j++ {
		m := ms[j]
		from := int64(0)
		if j == i && resume {
			from = off
		}
		if !m.Gzip {
			f, err := os.Open(m.Path)
			if err != nil {
				// Compressed between the listing and now.
				m.Gzip, m.Path = true, m.Path+".gz"
			} else {
				st, serr := f.Stat()
				if serr != nil || st.Size() < from {
					f.Close()
					if j == i && resume {
						return false, nil
					}
					ix.noteReadErr(m, serr)
					continue
				}
				if j == len(ms)-1 {
					tl, err := tail.Follow(ix.opt.LogPath, f, from, ix.opt.Tail)
					if err != nil {
						f.Close()
						return j > i, err
					}
					ix.tl = tl
					return true, nil
				}
				_, err = f.Seek(from, io.SeekStart)
				var end int64
				if err == nil {
					end, err = ix.feed(f, from, inodeOf(st))
				}
				f.Close()
				ix.noteReadErr(m, err)
				ix.st.Cursor = memberCursor(m, inodeOf(st), end)
				continue
			}
		}
		rc, err := m.Open()
		if err == nil && from > 0 {
			var n int64
			n, err = io.CopyN(io.Discard, rc, from)
			if err == nil && n != from {
				err = io.ErrUnexpectedEOF
			}
		}
		if err != nil {
			if rc != nil {
				rc.Close()
			}
			if j == i && resume {
				return false, nil
			}
			ix.noteReadErr(m, err)
			continue
		}
		end, err := ix.feed(rc, from, m.Inode)
		rc.Close()
		ix.noteReadErr(m, err)
		ix.st.Cursor = memberCursor(m, m.Inode, end)
	}
	tl, err := tail.New(ix.opt.LogPath, nil, ix.opt.Tail)
	if err != nil {
		return len(ms) > i, err
	}
	ix.tl = tl
	return true, nil
}

func (ix *Index) noteReadErr(m logset.Member, err error) {
	if err == nil {
		return
	}
	msg := "rotated log " + m.Name + " not read in full: " + err.Error()
	if ix.readErr != "" {
		msg = ix.readErr + "; " + msg
	}
	ix.readErr = msg
}

// memberCursor is the cursor just past the end of a rotated member. It only
// matters while no live log exists: the next open then finds the member
// again and has nothing left to read from it.
func memberCursor(m logset.Member, ino uint64, end int64) tail.Cursor {
	c := tail.Cursor{Inode: ino, Offset: end, Size: end, HeadLen: min(int64(logset.HeadBytes), end)}
	if sum, ok, err := m.HeadSHA256(c.HeadLen); err == nil && ok {
		c.HeadSHA256 = sum
	}
	return c
}

// feed applies every line of r, whose first byte sits at offset from in the
// file with inode ino, and returns the offset just past the last byte read.
// A final line without a newline is applied too: a rotated file is complete.
func (ix *Index) feed(r io.Reader, from int64, ino uint64) (int64, error) {
	br := bufio.NewReaderSize(r, 1<<20)
	pos, lineStart := from, from
	var long []byte
	over := false
	for {
		chunk, err := br.ReadSlice('\n')
		pos += int64(len(chunk))
		if err == bufio.ErrBufferFull {
			if !over {
				if len(long)+len(chunk) > maxLine {
					over, long = true, nil
				} else {
					long = append(long, chunk...)
				}
			}
			continue
		}
		if pos > lineStart {
			text := chunk
			if long != nil {
				text = append(long, chunk...)
			}
			if !over {
				text = bytes.TrimSuffix(text, []byte{'\n'})
				text = bytes.TrimSuffix(text, []byte{'\r'})
				ix.applyLineLocked(tail.Line{Text: string(text), Offset: lineStart, End: pos, Inode: ino})
			}
			long, over, lineStart = nil, false, pos
		}
		if err == io.EOF {
			return pos, nil
		}
		if err != nil {
			return pos, err
		}
	}
}

// maxLine is the longest line the index will apply; anything longer is not
// a log line and is skipped, as the tailer does.
const maxLine = 16 << 20

// resetState drops everything but remembers what the log cannot give back:
// which blocks were marked orphaned, the node's hash and reward per height,
// and the chain tip.
func (ix *Index) resetState() {
	for h, b := range ix.st.Blocks {
		if b.Status == StatusOrphaned {
			ix.orphans[h] = true
		}
		if b.Reward > 0 || b.Hash != "" || b.Luck != nil || b.FinderLuck != nil || b.Proto != "" {
			ix.carry[h] = *b
		}
	}
	tip, bs := ix.st.Tip, ix.st.BestSeries
	ix.st = newState()
	ix.st.Tip = tip
	// The best-share series reaches further back than a rebuilt round, so
	// a rescan keeps what was already collected.
	if len(bs) > 0 {
		ix.st.BestSeries = bs
	}
	ix.dirty = newDirty(ix.st)
	ix.dirty.trans = tip > 0
	ix.written = tail.Cursor{}
	ix.join = poolfmt.Joiner{}
	ix.gen = 0
	if ix.journal != nil {
		ix.journal.Close()
		ix.journal = nil
	}
	if ix.dir != "" {
		os.Remove(filepath.Join(ix.dir, snapshotName))
		os.Remove(filepath.Join(ix.dir, journalName))
	}
}

// Info returns how Open obtained the state.
func (ix *Index) Info() Info {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	return ix.info
}

// Close flushes and releases the cache lock.
func (ix *Index) Close() error {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	var err error
	if ix.dir != "" && ix.st != nil {
		err = ix.flush()
	}
	if ix.tl != nil {
		ix.tl.Close()
		ix.tl = nil
	}
	if ix.journal != nil {
		ix.journal.Close()
		ix.journal = nil
	}
	if ix.lock != nil {
		ix.lock.Close()
		ix.lock = nil
	}
	return err
}

// Sync reads new log lines, sharelog work and solved heights, then saves.
// A reader picks up what the writer saved instead (see Refresh).
func (ix *Index) Sync() error {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.reader {
		_, err := ix.refreshLocked()
		return err
	}
	return ix.syncLocked(true)
}

// Run keeps the index current until ctx is done.
func (ix *Index) Run(ctx context.Context) {
	poll := ix.opt.Tail.Poll
	if poll <= 0 {
		poll = tail.DefaultPoll
	}
	tick := time.NewTicker(poll)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
			ix.mu.Lock()
			if ix.reader {
				_, _ = ix.refreshLocked()
			} else {
				full := time.Since(ix.lastWork) >= ix.opt.WorkEvery
				_ = ix.syncLocked(full)
			}
			ix.mu.Unlock()
		}
	}
}

func (ix *Index) syncLocked(full bool) error {
	if ix.tl == nil {
		return nil
	}
	t0, l0, b0 := time.Now(), ix.lines, ix.bytes
	defer func() {
		ix.info.Last = SyncInfo{At: time.Now(), Lines: ix.lines - l0, Bytes: ix.bytes - b0, Duration: time.Since(t0)}
	}()
	fed := 0
	pollErr := ix.tl.Poll(func(l tail.Line) { fed++; ix.applyLineLocked(l) })
	if fed == 0 {
		// Nothing new arrived since the last poll, so a held line is complete.
		for _, j := range ix.join.Flush() {
			ix.applyJoined(j)
		}
	}
	if c := ix.tl.Cursor(); c.Inode != 0 {
		// A held first chunk has not been applied yet; a restart must
		// read it again. Its offset only means something in its own file.
		if off, ok := ix.join.Pending(); ok {
			switch {
			case ix.feedIno == c.Inode && off < c.Offset:
				c.Offset = off
			case c.Drain.Inode != 0 && ix.feedIno == c.Drain.Inode && off < c.Drain.Offset && off >= c.Drain.HeadLen:
				c.Drain.Offset = off
			}
		}
		ix.st.Cursor = c
	}
	if full {
		ix.lastWork = time.Now()
		ix.syncSolved()
		ix.syncWork()
		ix.syncRound()
	}
	if err := ix.flush(); err != nil {
		return err
	}
	return pollErr
}

func (ix *Index) applyLineLocked(l tail.Line) {
	ix.lines++
	ix.bytes += l.End - l.Offset
	ix.feedIno = l.Inode
	for _, j := range ix.join.Feed(l.Text, l.Offset) {
		ix.applyJoined(j)
	}
}

func (ix *Index) applyJoined(j poolfmt.Joined) {
	if !isLineOfInterest(j.Line) {
		return
	}
	ev := poolfmt.ParseLine(j.Line)
	if ev.Kind == poolfmt.KindUnknown {
		return
	}
	ix.applyEvent(ev, j.Offset)
}

// Apply folds one event into the state. Callers that tail the log
// themselves pass the line's byte offset so blocks keep their log order.
func (ix *Index) Apply(ev poolfmt.Event, offset int64) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	ix.applyEvent(ev, offset)
}

// SetBlockReward stores the coinbase reward, in satoshis, of a known height.
func (ix *Index) SetBlockReward(height, sats int64) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if b := ix.st.Blocks[height]; b != nil && sats > 0 && b.Reward != sats {
		b.Reward = sats
		ix.dirty.blocks[height] = true
		ix.noteLocal(height, "", sats, "")
		_ = ix.flush()
	}
}

// SetBlockHash stores the node's hash for a known height.
func (ix *Index) SetBlockHash(height int64, hash string) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if b := ix.st.Blocks[height]; b != nil && hash != "" && b.Hash != hash {
		b.Hash = hash
		ix.dirty.blocks[height] = true
		ix.noteLocal(height, hash, 0, "")
		_ = ix.flush()
	}
	ix.fillFrozenHash(height, hash)
}

// SetTip remembers the chain height last read from the node, so block
// confirmations show before the node answers again.
func (ix *Index) SetTip(tip int64) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if tip > 0 && ix.st.Tip != tip {
		ix.st.Tip, ix.dirty.trans = tip, true
		if ix.reader {
			ix.rd.tip = tip
		}
		_ = ix.flush()
	}
}

// SetBlockStatus records a verdict such as orphaned for a known height. A
// frozen round of that height takes an accepted or orphaned verdict too;
// SetSolveStatus does the same and reports errors.
func (ix *Index) SetBlockStatus(height int64, status string) {
	if status == StatusAccepted || status == StatusOrphaned {
		_ = ix.SetSolveStatus(height, status)
		return
	}
	ix.mu.Lock()
	defer ix.mu.Unlock()
	ix.setStatusLocked(height, status)
}

// View is a copy of the index state that is safe to read without locks.
type View struct {
	Cursor   tail.Cursor
	Blocks   []Block // newest height first
	Workers  []Worker
	Best     []BestShare
	Hashrate []Point
	PoolLuck []Point
	Work     Work

	// RoundBest is the best accepted share per worker since the last
	// accepted block, highest first; RoundSeen reports that sharelogs exist.
	RoundBest []BestShare
	RoundSeen bool
	Tip       int64

	// RoundSince and RoundHeight identify the block the round started
	// after (zero before the first). RoundSums is the accepted share
	// difficulty per canonical payout address since then; RoundAddrBest the
	// best accepted share per canonical payout address, over all of its
	// workers.
	RoundSince    time.Time
	RoundHeight   int64
	RoundSums     map[string]float64
	RoundAddrBest map[string]float64

	// LastLuck is the newest per-user luck logged for each payout address
	// since that address's last solve.
	LastLuck map[string]float64
}

// Snapshot copies the current state.
func (ix *Index) Snapshot() View {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	s := ix.st
	v := View{Cursor: s.Cursor, Best: append([]BestShare(nil), s.Best...),
		Hashrate: append([]Point(nil), s.Hashrate...), PoolLuck: append([]Point(nil), s.PoolLuck...),
		Work: Work{Height: s.Work.Height, Sums: map[string]float64{}, Files: map[string]int64{}}}
	v.RoundSeen, v.Tip = s.Round.Seen, s.Tip
	v.RoundSince, v.RoundHeight = s.Round.Since, s.Round.Height
	v.RoundSums = make(map[string]float64, len(s.Round.Sums))
	for k, x := range s.Round.Sums {
		v.RoundSums[k] = x
	}
	v.LastLuck = make(map[string]float64, len(s.LastLuck))
	for k, x := range s.LastLuck {
		v.LastLuck[k] = x
	}
	v.RoundAddrBest = map[string]float64{}
	for k, b := range s.Round.Best {
		v.RoundBest = append(v.RoundBest, b)
		addr, _ := poolfmt.SplitWorker(k)
		addr = poolfmt.CanonicalAddress(addr)
		if b.Diff > v.RoundAddrBest[addr] {
			v.RoundAddrBest[addr] = b.Diff
		}
	}
	sort.Slice(v.RoundBest, func(i, j int) bool {
		if v.RoundBest[i].Diff != v.RoundBest[j].Diff {
			return v.RoundBest[i].Diff > v.RoundBest[j].Diff
		}
		return v.RoundBest[i].Address < v.RoundBest[j].Address
	})
	if len(v.RoundBest) > bestShareN {
		v.RoundBest = v.RoundBest[:bestShareN]
	}
	for k, x := range s.Work.Sums {
		v.Work.Sums[k] = x
	}
	for k, x := range s.Work.Files {
		v.Work.Files[k] = x
	}
	for _, b := range s.Blocks {
		v.Blocks = append(v.Blocks, *b)
	}
	sort.Slice(v.Blocks, func(i, j int) bool { return v.Blocks[i].Height > v.Blocks[j].Height })
	for _, w := range s.Workers {
		v.Workers = append(v.Workers, *w)
	}
	sort.Slice(v.Workers, func(i, j int) bool { return v.Workers[i].Name < v.Workers[j].Name })
	return v
}
