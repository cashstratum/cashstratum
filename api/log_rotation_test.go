package main

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func writeLogFile(t *testing.T, path, body string) {
	t.Helper()
	if err := os.WriteFile(path, []byte(body), 0o644); err != nil {
		t.Fatal(err)
	}
}

func gzBytes(t *testing.T, body string) []byte {
	t.Helper()
	var buf bytes.Buffer
	zw := gzip.NewWriter(&buf)
	if _, err := zw.Write([]byte(body)); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func numberedLines(prefix string, from, to int) string {
	var b strings.Builder
	for i := from; i <= to; i++ {
		fmt.Fprintf(&b, "%s %d\n", prefix, i)
	}
	return b.String()
}

// isolatedLogDir points logPath at <tmp>/cashstratum.log with a fresh cache.
func isolatedLogDir(t *testing.T) string {
	t.Helper()
	useIsolatedCoinbaseState(t)
	dir := t.TempDir()
	orig := logPath
	logPath = filepath.Join(dir, "cashstratum.log")
	t.Cleanup(func() { logPath = orig })
	return dir
}

func getJSON(t *testing.T, h http.HandlerFunc, url string, out any) *httptest.ResponseRecorder {
	t.Helper()
	rec := httptest.NewRecorder()
	h(rec, httptest.NewRequest(http.MethodGet, url, nil))
	if out != nil && rec.Code == http.StatusOK {
		if err := json.Unmarshal(rec.Body.Bytes(), out); err != nil {
			t.Fatalf("decode %q: %v", rec.Body.String(), err)
		}
	}
	return rec
}

func TestTailFileLinesEdgeCases(t *testing.T) {
	dir := t.TempDir()

	if got, err := tailFileLines(filepath.Join(dir, "x"), 0); err != nil || len(got) != 0 {
		t.Fatalf("n=0: %v %v", got, err)
	}
	if _, err := tailFileLines(filepath.Join(dir, "missing"), 3); err == nil {
		t.Fatal("missing file must error")
	}

	// A directory opens and has a non-zero size but cannot be read.
	if _, err := tailFileLines(dir, 3); err == nil {
		t.Fatal("reading a directory must surface the scanner error")
	}

	// Fewer lines than requested in a file larger than one chunk: the
	// backward scan never finds enough newlines and starts at offset 0.
	big := filepath.Join(dir, "big.log")
	writeLogFile(t, big, strings.Repeat("x", 300*1024)+"\nlast\n")
	got, err := tailFileLines(big, 10)
	if err != nil || len(got) != 2 || got[1] != "last" {
		t.Fatalf("big file tail = %d lines, %v", len(got), err)
	}

	// More than 2n lines trims the working buffer as it goes.
	many := filepath.Join(dir, "many.log")
	writeLogFile(t, many, numberedLines("l", 1, 40))
	got, err = tailFileLines(many, 5)
	if err != nil || len(got) != 5 || got[0] != "l 36" || got[4] != "l 40" {
		t.Fatalf("many tail = %v, %v", got, err)
	}

	// A .gz suffix routes through the streaming reader.
	gz := filepath.Join(dir, "a.log.20260101.gz")
	if err := os.WriteFile(gz, gzBytes(t, numberedLines("g", 1, 4)), 0o644); err != nil {
		t.Fatal(err)
	}
	got, err = tailFileLines(gz, 2)
	if err != nil || len(got) != 2 || got[0] != "g 3" {
		t.Fatalf("gz tail = %v, %v", got, err)
	}
}

func TestTailGzipLines(t *testing.T) {
	dir := t.TempDir()
	if _, err := tailGzipLines(filepath.Join(dir, "none.gz"), 3); err == nil {
		t.Fatal("missing gz must error")
	}
	notGz := filepath.Join(dir, "plain.gz")
	writeLogFile(t, notGz, "not gzip data\n")
	if _, err := tailGzipLines(notGz, 3); err == nil {
		t.Fatal("non-gzip content must error")
	}

	long := filepath.Join(dir, "long.gz")
	if err := os.WriteFile(long, gzBytes(t, numberedLines("g", 1, 50)), 0o644); err != nil {
		t.Fatal(err)
	}
	got, err := tailGzipLines(long, 4)
	if err != nil || len(got) != 4 || got[0] != "g 47" || got[3] != "g 50" {
		t.Fatalf("got %v, %v", got, err)
	}
	// Fewer lines than n (and in the 2n-1 .. n window) keeps them all.
	got, err = tailGzipLines(long, 100)
	if err != nil || len(got) != 50 {
		t.Fatalf("got %d lines, %v", len(got), err)
	}
	got, err = tailGzipLines(long, 30)
	if err != nil || len(got) != 30 || got[0] != "g 21" {
		t.Fatalf("got %d lines, %v", len(got), err)
	}

	// A stream cut off mid-way yields the lines read plus the read error.
	full := gzBytes(t, numberedLines("g", 1, 5000))
	cut := filepath.Join(dir, "cut.gz")
	if err := os.WriteFile(cut, full[:len(full)/2], 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := tailGzipLines(cut, 3); err == nil {
		t.Fatal("truncated gzip must report an error")
	}
}

func TestOpenLogReader(t *testing.T) {
	dir := t.TempDir()
	if _, err := openLogReader(filepath.Join(dir, "none")); err == nil {
		t.Fatal("missing file must error")
	}
	plain := filepath.Join(dir, "p.log")
	writeLogFile(t, plain, "hi\n")
	r, err := openLogReader(plain)
	if err != nil {
		t.Fatal(err)
	}
	r.Close()

	gz := filepath.Join(dir, "p.log.20260101.gz")
	if err := os.WriteFile(gz, gzBytes(t, "hi\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	r, err = openLogReader(gz)
	if err != nil {
		t.Fatal(err)
	}
	buf := make([]byte, 8)
	n, _ := r.Read(buf)
	if string(buf[:n]) != "hi\n" {
		t.Fatalf("read %q", buf[:n])
	}
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}

	bad := filepath.Join(dir, "bad.gz")
	writeLogFile(t, bad, "nope")
	if _, err := openLogReader(bad); err == nil {
		t.Fatal("bad gzip header must error")
	}
}

func TestRotatedLogFilesEdgeCases(t *testing.T) {
	if got := rotatedLogFiles(""); got != nil {
		t.Fatalf("empty path: %v", got)
	}
	if got := rotatedLogFiles(filepath.Join(t.TempDir(), "no", "such", "x.log")); got != nil {
		t.Fatalf("unreadable dir: %v", got)
	}

	dir := t.TempDir()
	live := filepath.Join(dir, "x.log")
	for _, n := range []string{
		"x.log.20260102", "x.log.20260102.gz", // same date: path order breaks the tie
		"x.log.20260101", "x.log.old", "x.log.2026", "other.log.20260101",
	} {
		writeLogFile(t, filepath.Join(dir, n), "")
	}
	if err := os.Mkdir(filepath.Join(dir, "x.log.20260105"), 0o755); err != nil {
		t.Fatal(err)
	}
	var got []string
	for _, p := range rotatedLogFiles(live) {
		got = append(got, filepath.Base(p))
	}
	want := "x.log.20260102,x.log.20260102.gz,x.log.20260101"
	if strings.Join(got, ",") != want {
		t.Fatalf("got %v, want %s", got, want)
	}

	// A bare file name is resolved against the current directory.
	wd, _ := os.Getwd()
	if err := os.Chdir(dir); err != nil {
		t.Fatal(err)
	}
	defer os.Chdir(wd)
	if got := rotatedLogFiles("x.log"); len(got) != 3 {
		t.Fatalf("relative live path: %v", got)
	}
}

func TestRotatedLogFilesCapped(t *testing.T) {
	dir := t.TempDir()
	for i := 0; i < maxRotatedLogFiles+10; i++ {
		writeLogFile(t, filepath.Join(dir, fmt.Sprintf("x.log.2026%04d", i+101)), "")
	}
	got := rotatedLogFiles(filepath.Join(dir, "x.log"))
	if len(got) != maxRotatedLogFiles {
		t.Fatalf("got %d files, want %d", len(got), maxRotatedLogFiles)
	}
	// Newest first, so the oldest ten are the ones dropped.
	if !strings.HasSuffix(got[0], fmt.Sprintf("2026%04d", maxRotatedLogFiles+10+100)) {
		t.Fatalf("first = %s", got[0])
	}
}

func TestTailLogLinesTopUp(t *testing.T) {
	dir := isolatedLogDir(t)
	writeLogFile(t, logPath, numberedLines("live", 1, 2))
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260103"), numberedLines("d3", 1, 2))
	// An unreadable rotated file is skipped, not fatal.
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260102.gz"), "corrupt")
	if err := os.WriteFile(filepath.Join(dir, "cashstratum.log.20260101.gz"), gzBytes(t, numberedLines("d1", 1, 5)), 0o644); err != nil {
		t.Fatal(err)
	}

	got, err := tailLogLines(logPath, 5)
	if err != nil {
		t.Fatal(err)
	}
	want := "d1 5,d3 1,d3 2,live 1,live 2"
	if strings.Join(got, ",") != want {
		t.Fatalf("got %v, want %s", got, want)
	}

	// Live file already holds enough: rotated files are not touched.
	got, _ = tailLogLines(logPath, 2)
	if strings.Join(got, ",") != "live 1,live 2" {
		t.Fatalf("got %v", got)
	}

	// Fewer lines exist overall than requested.
	got, _ = tailLogLines(logPath, 100)
	if len(got) != 2+2+5 {
		t.Fatalf("got %d lines", len(got))
	}

	if _, err := tailLogLines(filepath.Join(dir, "missing.log"), 3); err == nil {
		t.Fatal("missing live log must error")
	}
}

func TestGrepFileLinesEdgeCases(t *testing.T) {
	dir := t.TempDir()
	p := filepath.Join(dir, "g.log")
	writeLogFile(t, p, numberedLines("noise", 1, 6)+"HIT here\n"+numberedLines("after", 1, 4))

	if got, err := grepFileLines(p, "HIT", false, 0, 0); err != nil || len(got) != 0 {
		t.Fatalf("maxMatches=0: %v %v", got, err)
	}
	if _, err := grepFileLines(filepath.Join(dir, "none"), "HIT", false, 0, 5); err == nil {
		t.Fatal("missing file must error")
	}
	if _, err := grepFileLines(dir, "HIT", false, 0, 5); err == nil {
		t.Fatal("directory must surface a read error")
	}

	// Context: a before-window that slides over several non-matching lines,
	// then trailing lines.
	got, err := grepFileLines(p, "HIT", false, 2, 50)
	if err != nil {
		t.Fatal(err)
	}
	want := "noise 5,noise 6,HIT here,after 1,after 2"
	if strings.Join(got, ",") != want {
		t.Fatalf("got %v, want %s", got, want)
	}

	// An invalid regex falls back to a literal match, case-insensitively too.
	writeLogFile(t, p, "a [x line\nother\n")
	got, err = grepFileLines(p, "[X", true, 0, 5)
	if err != nil || len(got) != 1 {
		t.Fatalf("got %v, %v", got, err)
	}

	// Many matches keep only the last maxMatches, trimming as they stream.
	writeLogFile(t, p, numberedLines("hit", 1, 30))
	got, _ = grepFileLines(p, "hit", false, 0, 3)
	if len(got) != 3 || got[0] != "hit 28" {
		t.Fatalf("got %v", got)
	}

	gz := filepath.Join(dir, "g.log.20260101.gz")
	if err := os.WriteFile(gz, gzBytes(t, "x\nHIT in gz\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	got, err = grepFileLines(gz, "HIT", false, 0, 5)
	if err != nil || len(got) != 1 || got[0] != "HIT in gz" {
		t.Fatalf("got %v, %v", got, err)
	}
}

func TestGrepLogLines(t *testing.T) {
	dir := isolatedLogDir(t)
	// The live log is gone (just rotated away); older files still answer.
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260103"), "d3 hit a\nd3 hit b\n")
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260102.gz"), "corrupt")
	if err := os.WriteFile(filepath.Join(dir, "cashstratum.log.20260101.gz"), gzBytes(t, "d1 hit a\nd1 hit b\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	got, err := grepLogLines(logPath, "hit", false, 10)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Join(got, ",") != "d1 hit a,d1 hit b,d3 hit a,d3 hit b" {
		t.Fatalf("got %v", got)
	}

	// Enough matches in the newest file: older files are never opened.
	got, _ = grepLogLines(logPath, "hit", false, 2)
	if strings.Join(got, ",") != "d3 hit a,d3 hit b" {
		t.Fatalf("got %v", got)
	}

	// A live path that exists but cannot be read is a real error.
	if _, err := grepLogLines(dir, "hit", false, 5); err == nil {
		t.Fatal("unreadable live log must error")
	}
}

func TestHandleTailParamsAndErrors(t *testing.T) {
	dir := isolatedLogDir(t)

	var tr TailResponse
	getJSON(t, handleTail, "/tail", &tr)
	if tr.Error != "Log file not found" || len(tr.Lines) != 0 {
		t.Fatalf("missing log: %+v", tr)
	}

	writeLogFile(t, logPath, numberedLines("live", 1, 1200))
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260101"), numberedLines("old", 1, 500))

	cases := []struct {
		url  string
		want int
	}{
		{"/tail", 100},
		{"/tail?lines=7", 7},
		{"/tail?lines=0", 100},
		{"/tail?lines=-4", 100},
		{"/tail?lines=abc", 100},
		{"/tail?lines=5000", MaxLines},
	}
	for _, c := range cases {
		tr = TailResponse{}
		getJSON(t, handleTail, c.url, &tr)
		if len(tr.Lines) != c.want || tr.Timestamp == 0 {
			t.Errorf("%s: got %d lines, want %d", c.url, len(tr.Lines), c.want)
		}
	}

	// The live file is a directory: the read fails and an empty list is returned.
	logPath = dir
	tr = TailResponse{}
	getJSON(t, handleTail, "/tail", &tr)
	if len(tr.Lines) != 0 || tr.Error != "" {
		t.Fatalf("unreadable log: %+v", tr)
	}
}

func TestHandleTailSpansRotatedOrdering(t *testing.T) {
	dir := isolatedLogDir(t)
	writeLogFile(t, logPath, "live 1\nlive 2\n")
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260102"), "new 1\nnew 2\n")
	if err := os.WriteFile(filepath.Join(dir, "cashstratum.log.20260101.gz"), gzBytes(t, "old 1\nold 2\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	var tr TailResponse
	getJSON(t, handleTail, "/tail?lines=5", &tr)
	if strings.Join(tr.Lines, ",") != "old 2,new 1,new 2,live 1,live 2" {
		t.Fatalf("got %v", tr.Lines)
	}
}

func TestHandleGrepParamsCacheAndErrors(t *testing.T) {
	dir := isolatedLogDir(t)

	if rec := getJSON(t, handleGrep, "/grep", nil); rec.Code != http.StatusBadRequest {
		t.Fatalf("no pattern: %d", rec.Code)
	}

	var gr GrepResponse
	getJSON(t, handleGrep, "/grep?pattern=a.b", &gr)
	if len(gr.Lines) != 0 || gr.Pattern != "a.b" {
		t.Fatalf("missing log: %+v", gr)
	}

	writeLogFile(t, logPath, "axb not literal\na.b literal\nA.B upper\n"+numberedLines("n", 1, 5))
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260101"), "a.b rotated\n")
	if err := os.WriteFile(filepath.Join(dir, "cashstratum.log.20251231.gz"), gzBytes(t, "a.b in gz\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	// The pattern is literal, and rotated files come first chronologically.
	gr = GrepResponse{}
	getJSON(t, handleGrep, "/grep?pattern=a.b", &gr)
	if strings.Join(gr.Lines, "|") != "a.b in gz|a.b rotated|a.b literal" {
		t.Fatalf("literal grep: %v", gr.Lines)
	}

	// Cached: deleting the logs does not change the second answer.
	cachedBefore := gr
	os.Remove(logPath)
	gr = GrepResponse{}
	getJSON(t, handleGrep, "/grep?pattern=a.b", &gr)
	if strings.Join(gr.Lines, "|") != strings.Join(cachedBefore.Lines, "|") {
		t.Fatalf("expected cached answer, got %v", gr.Lines)
	}
	writeLogFile(t, logPath, "axb not literal\na.b literal\nA.B upper\n"+numberedLines("n", 1, 5))

	// ignore_case (true and 1) and an explicit line limit use their own keys.
	for _, q := range []string{"ignore_case=true", "ignore_case=1"} {
		gr = GrepResponse{}
		getJSON(t, handleGrep, "/grep?pattern=a.b&"+q, &gr)
		if len(gr.Lines) != 4 {
			t.Fatalf("%s: %v", q, gr.Lines)
		}
	}
	gr = GrepResponse{}
	getJSON(t, handleGrep, "/grep?pattern=a.b&lines=1", &gr)
	if len(gr.Lines) != 1 || gr.Lines[0] != "a.b literal" {
		t.Fatalf("lines=1: %v", gr.Lines)
	}
	for _, q := range []string{"lines=0", "lines=zzz", "lines=99999"} {
		gr = GrepResponse{}
		getJSON(t, handleGrep, "/grep?pattern=n+&"+q, &gr)
	}

	// An unreadable live path yields an empty result rather than an error.
	logPath = dir
	gr = GrepResponse{}
	getJSON(t, handleGrep, "/grep?pattern=zzz-unique", &gr)
	if len(gr.Lines) != 0 {
		t.Fatalf("unreadable log: %v", gr.Lines)
	}
}

func TestHandleFindBlockParamsAndSources(t *testing.T) {
	dir := isolatedLogDir(t)

	for _, u := range []string{"/find-block", "/find-block?height=abc"} {
		if rec := getJSON(t, handleFindBlock, u, nil); rec.Code != http.StatusBadRequest {
			t.Fatalf("%s: %d", u, rec.Code)
		}
	}

	// No logs anywhere: the response says so.
	var fb FindBlockResponse
	getJSON(t, handleFindBlock, "/find-block?height=800001", &fb)
	if fb.Found || fb.Error != "Log file not found" {
		t.Fatalf("missing log: %+v", fb)
	}

	// Live log gone, block only in a gz rotation: found without an error.
	if err := os.WriteFile(filepath.Join(dir, "cashstratum.log.20260101.gz"),
		gzBytes(t, "[2026-01-01 00:00:00.000] Solved and confirmed block 800002 by x\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	fb = FindBlockResponse{}
	getJSON(t, handleFindBlock, "/find-block?height=800002", &fb)
	if !fb.Found || fb.Error != "" || len(fb.Lines) == 0 {
		t.Fatalf("gz rotation: %+v", fb)
	}

	// A found block is cached for good: the source can vanish.
	os.Remove(filepath.Join(dir, "cashstratum.log.20260101.gz"))
	fb = FindBlockResponse{}
	getJSON(t, handleFindBlock, "/find-block?height=800002", &fb)
	if !fb.Found {
		t.Fatalf("expected the cached hit: %+v", fb)
	}

	// Live log present but the height is nowhere: not found, no error.
	writeLogFile(t, logPath, "[2026-01-02 00:00:00.000] nothing here\n")
	fb = FindBlockResponse{}
	getJSON(t, handleFindBlock, "/find-block?height=800003", &fb)
	if fb.Found || fb.Error != "" || len(fb.Lines) != 0 {
		t.Fatalf("absent block: %+v", fb)
	}

	// Rotated files are scanned newest first and the scan stops at the first
	// file that holds the block.
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260103"), "[2026-01-03 00:00:00.000] Solved and confirmed block 800004 by new\n")
	writeLogFile(t, filepath.Join(dir, "cashstratum.log.20260102"), "[2026-01-02 00:00:00.000] Solved and confirmed block 800004 by older\n")
	fb = FindBlockResponse{}
	getJSON(t, handleFindBlock, "/find-block?height=800004", &fb)
	if !fb.Found || len(fb.Lines) != 1 || !strings.Contains(fb.Lines[0], "by new") {
		t.Fatalf("newest rotated first: %+v", fb)
	}
}

func TestHandleFindBlockSolvesFallback(t *testing.T) {
	root := t.TempDir()
	logsDir := filepath.Join(root, "logs")
	solvesDir := filepath.Join(root, "solves")
	for _, d := range []string{logsDir, solvesDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	useIsolatedCoinbaseState(t)
	orig := logPath
	logPath = filepath.Join(logsDir, "cashstratum.log")
	t.Cleanup(func() { logPath = orig })
	writeLogFile(t, logPath, "[2026-01-02 00:00:00.000] unrelated\n")

	// One solve file matches a pattern; another for the same height does not
	// and is tailed instead; the files are visited in name order.
	writeLogFile(t, filepath.Join(solvesDir, "800010-aaa.log"),
		"[2026-01-01 00:00:00.000] Solved and confirmed block 800010 by a\n")
	writeLogFile(t, filepath.Join(solvesDir, "800010-bbb.log"), "context only\nsecond context\n")

	var fb FindBlockResponse
	getJSON(t, handleFindBlock, "/find-block?height=800010", &fb)
	if !fb.Found || len(fb.Lines) < 3 {
		t.Fatalf("solves fallback: %+v", fb)
	}
	if !strings.Contains(fb.Lines[0], "by a") || fb.Lines[len(fb.Lines)-1] != "second context" {
		t.Fatalf("order: %v", fb.Lines)
	}
}
