// Package logset enumerates a pool log together with its rotated siblings
// and reads any of them, compressed or not, as one stream.
//
// A rotated sibling of <dir>/<base> is named <base>.YYYYMMDD, optionally
// followed by a collision sequence (.N) and a gzip suffix (.gz). The pool
// daemon reopens its log by path about once a minute, so a rename leaves the
// newest rotated file still growing for up to that long; it is compressed
// only afterwards, and the plain file is removed once the .gz is complete.
package logset

import (
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"syscall"
)

// HeadBytes is how much of a file's decompressed content identifies it.
const HeadBytes = 4096

// Member is one file of a log set.
type Member struct {
	// Path is the file that exists on disk (the .gz form for a compressed
	// member).
	Path string
	// Name is the member's base name without any .gz suffix.
	Name string
	// Date is the YYYYMMDD stamp of a rotated member; empty for the live log.
	Date string
	// Seq is the collision sequence (0 when the name carries none).
	Seq int
	// Gzip reports a compressed member.
	Gzip bool
	// Live reports the live log itself.
	Live bool
	// Inode and Size describe the file on disk (compressed size for .gz).
	Inode uint64
	Size  int64
}

// Pattern returns the regexp a rotated sibling of base must match exactly.
// Submatch 1 is the date, 3 the sequence and 4 the gzip suffix.
func Pattern(base string) *regexp.Regexp {
	return regexp.MustCompile(`^` + regexp.QuoteMeta(base) + `\.(\d{8})(\.(\d+))?(\.gz)?$`)
}

// Rotated lists the rotated siblings of livePath, oldest first: by date,
// then by sequence. When both the plain and the .gz form of one name exist
// (compression has not removed the plain file yet) the plain one is used.
func Rotated(livePath string) ([]Member, error) {
	dir, base := filepath.Split(livePath)
	if dir == "" {
		dir = "."
	}
	ents, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	re := Pattern(base)
	byName := map[string]Member{}
	for _, e := range ents {
		sm := re.FindStringSubmatch(e.Name())
		if sm == nil || e.IsDir() {
			continue
		}
		p := filepath.Join(dir, e.Name())
		st, err := os.Stat(p)
		if err != nil || !st.Mode().IsRegular() {
			continue
		}
		seq := 0
		if sm[3] != "" {
			n, err := strconv.Atoi(sm[3])
			if err != nil {
				continue
			}
			seq = n
		}
		gz := sm[4] != ""
		name := e.Name()
		if gz {
			name = name[:len(name)-len(".gz")]
		}
		m := Member{Path: p, Name: name, Date: sm[1], Seq: seq, Gzip: gz, Inode: inodeOf(st), Size: st.Size()}
		if prev, ok := byName[name]; ok && !prev.Gzip {
			continue
		}
		byName[name] = m
	}
	out := make([]Member, 0, len(byName))
	for _, m := range byName {
		out = append(out, m)
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].Date != out[j].Date {
			return out[i].Date < out[j].Date
		}
		return out[i].Seq < out[j].Seq
	})
	return out, nil
}

// List returns the rotated siblings oldest first, followed by the live log
// when it exists.
func List(livePath string) ([]Member, error) {
	out, err := Rotated(livePath)
	if err != nil {
		return nil, err
	}
	if st, err := os.Stat(livePath); err == nil && st.Mode().IsRegular() {
		out = append(out, Member{Path: livePath, Name: filepath.Base(livePath), Live: true,
			Inode: inodeOf(st), Size: st.Size()})
	}
	return out, nil
}

type gzReadCloser struct {
	*gzip.Reader
	f *os.File
}

func (g gzReadCloser) Close() error {
	err := g.Reader.Close()
	if cerr := g.f.Close(); err == nil {
		err = cerr
	}
	return err
}

// Open returns the member's decompressed content.
func (m Member) Open() (io.ReadCloser, error) {
	f, err := os.Open(m.Path)
	if err != nil {
		return nil, err
	}
	if !m.Gzip {
		return f, nil
	}
	zr, err := gzip.NewReader(f)
	if err != nil {
		f.Close()
		return nil, err
	}
	return gzReadCloser{Reader: zr, f: f}, nil
}

// HeadSHA256 hashes the first n bytes of the member's decompressed content.
// A member shorter than n returns ok false.
func (m Member) HeadSHA256(n int64) (sum string, ok bool, err error) {
	r, err := m.Open()
	if err != nil {
		return "", false, err
	}
	defer r.Close()
	h := sha256.New()
	got, err := io.CopyN(h, r, n)
	if err != nil && !errors.Is(err, io.EOF) {
		return "", false, err
	}
	return hex.EncodeToString(h.Sum(nil)), got == n, nil
}

// Matches reports whether m is the file a position was taken from: inode is
// the file's inode when the position was saved, headLen and headSHA the hash
// of its first headLen bytes, and offset the position itself. A plain member
// must still be at least offset bytes long. A compressed member has lost its
// inode, so it is recognised by content alone, and a zero headLen (nothing
// read yet) identifies nothing.
func (m Member) Matches(inode uint64, headLen int64, headSHA string, offset int64) bool {
	if headLen < 0 || headLen > offset {
		return false
	}
	if m.Gzip {
		if headLen == 0 {
			return false
		}
	} else if m.Size < offset || (inode != 0 && m.Inode != inode) {
		return false
	}
	sum, ok, err := m.HeadSHA256(headLen)
	return err == nil && ok && sum == headSHA
}

// Find returns the index of the member a saved position belongs to, or -1.
// Plain members are tried by inode before compressed ones by content, newest
// first, since a position is almost always in a recent file.
func Find(members []Member, inode uint64, headLen int64, headSHA string, offset int64) int {
	for i := len(members) - 1; i >= 0; i-- {
		if !members[i].Gzip && members[i].Matches(inode, headLen, headSHA, offset) {
			return i
		}
	}
	for i := len(members) - 1; i >= 0; i-- {
		if members[i].Gzip && members[i].Matches(inode, headLen, headSHA, offset) {
			return i
		}
	}
	return -1
}

func inodeOf(st os.FileInfo) uint64 {
	if s, ok := st.Sys().(*syscall.Stat_t); ok {
		return uint64(s.Ino)
	}
	return 0
}
