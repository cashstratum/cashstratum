package poolindex

import (
	"bytes"
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"time"
)

// readerState is what a reader knows about the cache files it follows.
//
// The writer appends committed batches to the journal (each closed by a
// "cur" record) and, once the journal is large, writes a new snapshot and a
// new journal, both by atomic rename. So a reader keeps the identity of the
// snapshot and journal it loaded and the journal offset it applied up to:
// the same files mean only the journal's new bytes need reading, a changed
// file means a full reload.
type readerState struct {
	loaded bool    // a snapshot has been loaded
	snap   fileSig // snapshot the state came from
	jino   uint64  // inode of the journal being followed
	jpos   int64   // journal bytes applied, through the last committed batch
	synced bool    // the journal belongs to the loaded snapshot
	store  int64   // round store directory mtime last loaded

	// Values set on this reader (from the node, by the caller) that the
	// writer may not know; they are put back after every reload.
	local map[int64]localBlock
	tip   int64
}

type localBlock struct {
	hash   string
	reward int64
	status string
}

// openReader finishes Open for a process that does not own the cache. It
// never fails because the cache is missing or being rebuilt: the state
// stays empty, or as last loaded, until the writer saves a usable one.
func openReader(ix *Index, dir string, start time.Time) (*Index, error) {
	ix.reader, ix.dir = true, dir
	ix.info.Mode = ModeReader
	ix.info.CacheDir = dir
	ix.rd.local = map[int64]localBlock{}
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if ix.opt.RoundStore != "" {
		ix.reloadRoundStore()
	}
	_, _ = ix.refreshLocked()
	if !ix.rd.loaded && ix.info.Reason == "" {
		ix.info.Reason = "waiting for the cache owner's first snapshot"
	}
	ix.info.Duration = time.Since(start)
	return ix, nil
}

// Refresh brings the state up to date and reports whether it changed. A
// reader applies what the writer has saved since the last call, which is
// cheap enough to call every second; a writer runs a Sync.
func (ix *Index) Refresh() (bool, error) {
	ix.mu.Lock()
	defer ix.mu.Unlock()
	if !ix.reader {
		err := ix.syncLocked(true)
		return ix.info.Last.Lines > 0, err
	}
	return ix.refreshLocked()
}

func (ix *Index) refreshLocked() (bool, error) {
	t0 := time.Now()
	changed, n, blocks, err := ix.refreshCache()
	if ix.opt.RoundStore != "" {
		if st, serr := os.Stat(ix.opt.RoundStore); serr == nil && (blocks || st.ModTime().UnixNano() != ix.rd.store) {
			ix.reloadRoundStore()
			changed = true
		}
	}
	if changed {
		ix.applyLocal()
	}
	ix.info.Last = SyncInfo{At: time.Now(), Bytes: n, Duration: time.Since(t0)}
	return changed, err
}

// refreshCache reloads or follows the snapshot and journal. n is the number
// of cache bytes read; blocks reports that block records were applied.
func (ix *Index) refreshCache() (changed bool, n int64, blocks bool, err error) {
	sf, err := os.Open(filepath.Join(ix.dir, snapshotName))
	if err != nil {
		if os.IsNotExist(err) {
			// Not written yet, or the writer is rebuilding: keep what we have.
			return false, 0, false, nil
		}
		return false, 0, false, err
	}
	defer sf.Close()
	sst, err := sf.Stat()
	if err != nil {
		return false, 0, false, err
	}
	ssig := sigOf(sst)
	var jf *os.File
	var jsig fileSig
	if f, err := os.Open(filepath.Join(ix.dir, journalName)); err == nil {
		defer f.Close()
		if st, err := f.Stat(); err == nil {
			jf, jsig = f, sigOf(st)
		}
	}
	if !ix.rd.loaded || ssig != ix.rd.snap || jsig.ino != ix.rd.jino || (jf != nil && jsig.size < ix.rd.jpos) {
		return ix.reload(sf, ssig, jf, jsig)
	}
	if !ix.rd.synced || jf == nil || jsig.size == ix.rd.jpos {
		return false, 0, false, nil
	}
	data := make([]byte, jsig.size-ix.rd.jpos)
	m, err := jf.ReadAt(data, ix.rd.jpos)
	if err != nil && err != io.EOF {
		return false, 0, false, err
	}
	used, blocks := ix.applyJournal(data[:m])
	ix.rd.jpos += used
	return used > 0, int64(m), blocks, nil
}

// reload replaces the state with the snapshot in sf and the committed part
// of the journal in jf, when the journal belongs to that snapshot. A
// snapshot that cannot be used leaves the state as it was.
func (ix *Index) reload(sf *os.File, ssig fileSig, jf *os.File, jsig fileSig) (bool, int64, bool, error) {
	raw, err := io.ReadAll(sf)
	if err != nil {
		return false, 0, false, err
	}
	var sn snapshot
	if err := json.Unmarshal(raw, &sn); err != nil || sn.State == nil {
		// The writer replaces the snapshot by rename, so this is damage
		// rather than a torn write; the writer will rebuild it.
		return false, int64(len(raw)), false, errCorrupt
	}
	n := int64(len(raw))
	var jr []byte
	var hdr rec
	nl := -1
	if jf != nil {
		if b, err := io.ReadAll(jf); err == nil {
			jr, n = b, n+int64(len(b))
			if nl = bytes.IndexByte(jr, '\n'); nl >= 0 && json.Unmarshal(jr[:nl], &hdr) != nil {
				nl = -1
			}
		}
	}
	if nl >= 0 && hdr.K == "hdr" && hdr.Gen > sn.Gen {
		// The writer compacted between the two opens: this snapshot is
		// already older than the journal. Keep the current state and try
		// again on the next call.
		return false, n, false, nil
	}
	ix.rd.snap, ix.rd.jino, ix.rd.jpos, ix.rd.synced = ssig, jsig.ino, 0, false
	if sn.Schema != SchemaVersion || sn.Parser != ParserVersion {
		ix.info.Reason = "cache written by a different cashtop version"
		return false, n, false, nil
	}
	fillState(sn.State)
	ix.st, ix.gen, ix.rd.loaded = sn.State, sn.Gen, true
	ix.dirty = newDirty(ix.st)
	ix.info.Reason = ""
	if nl < 0 || hdr.K != "hdr" || hdr.Schema != SchemaVersion || hdr.Parser != ParserVersion || hdr.Gen != sn.Gen {
		// Mid-compaction or after a crash: the snapshot alone is the
		// newest consistent state until the journal is replaced.
		return true, n, true, nil
	}
	used, _ := ix.applyJournal(jr[nl+1:])
	ix.rd.jpos, ix.rd.synced = int64(nl+1)+used, true
	return true, n, true, nil
}

// applyJournal applies the committed batches in data, a run of journal
// lines after the header, and returns how many bytes they span. A torn or
// unreadable line ends the run; it is read again on the next call.
func (ix *Index) applyJournal(data []byte) (used int64, blocks bool) {
	var batch []rec
	pos := 0
	for pos < len(data) {
		nl := bytes.IndexByte(data[pos:], '\n')
		if nl < 0 {
			break
		}
		var r rec
		if json.Unmarshal(data[pos:pos+nl], &r) != nil {
			break
		}
		pos += nl + 1
		batch = append(batch, r)
		if r.K != "cur" {
			continue
		}
		for _, b := range batch {
			if b.K == "block" {
				blocks = true
			}
			ix.applyRec(b)
		}
		batch = batch[:0]
		used = int64(pos)
	}
	return used, blocks
}

// noteLocal remembers a block value set on a reader (a hash, a reward or a
// status; empty values are left alone), so a reload from the writer's files
// does not drop it.
func (ix *Index) noteLocal(height int64, hash string, reward int64, status string) {
	if !ix.reader {
		return
	}
	l := ix.rd.local[height]
	if hash != "" {
		l.hash = hash
	}
	if reward > 0 {
		l.reward = reward
	}
	if status != "" {
		l.status = status
	}
	ix.rd.local[height] = l
}

// applyLocal puts back the values set on this reader: the node's hash,
// reward and verdict win over the writer's, and the newer chain tip stays.
func (ix *Index) applyLocal() {
	for h, l := range ix.rd.local {
		b := ix.st.Blocks[h]
		if b == nil {
			continue
		}
		if l.hash != "" {
			b.Hash = l.hash
		}
		if l.reward > 0 {
			b.Reward = l.reward
		}
		if l.status != "" {
			b.Status = l.status
		}
	}
	if ix.rd.tip > ix.st.Tip {
		ix.st.Tip = ix.rd.tip
	}
}

// reloadRoundStore re-reads the frozen rounds the writer keeps.
func (ix *Index) reloadRoundStore() {
	if st, err := os.Stat(ix.opt.RoundStore); err == nil {
		ix.rd.store = st.ModTime().UnixNano()
	}
	frozen := ix.frozen
	if _, err := ix.readRoundStore(); err != nil {
		ix.frozen = frozen
	}
}

func sigOf(st os.FileInfo) fileSig {
	return fileSig{size: st.Size(), mod: st.ModTime().UnixNano(), ino: inodeOf(st)}
}
