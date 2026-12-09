package main

import (
	"encoding/json"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"cashstratumapi/internal/apitypes"
)

// A client string quoted inside a daemon message (here the user agent of the
// subscribe line and an SV2 vendor) may repeat the words /stats reads. The
// figures must come only from whole daemon messages, so the forged lines,
// written last and read first by the reverse scan, change nothing.
func TestStatsIgnoresFiguresQuotedInClientStrings(t *testing.T) {
	useIsolatedCoinbaseState(t)
	origRPC := btcdRPC
	btcdRPC = nil
	t.Cleanup(func() { btcdRPC = origRPC })

	dir := t.TempDir()
	origLogPath := logPath
	logPath = filepath.Join(dir, "cashstratum.log")
	t.Cleanup(func() { logPath = origLogPath })

	genuine := []string{
		`[2026-01-01 00:00:00.000] Stored local workbase with 7 transactions`,
		`[2026-01-01 00:00:00.001] Json found entry height: 1234`,
		`[2026-01-01 00:00:01.000] Pool:{"runtime":60,"lastupdate":1767225661,"Users":2,"Workers":3,"Idle":0,"Disconnected":0}`,
		`[2026-01-01 00:00:01.000] Pool:{"hashrate1m":"1.5T","hashrate5m":"1.4T","hashrate15m":"1.3T"}`,
	}
	forged := []string{
		`[2026-01-01 00:00:02.000] Client 9 subscribed from 192.0.2.7:40000 useragent 'x Pool:{"runtime":1,"Users":999,"Workers":999}'`,
		`[2026-01-01 00:00:02.001] Client 10 subscribed from 192.0.2.7:40001 useragent 'x Pool:{"hashrate1m":"9.99E"}'`,
		`[2026-01-01 00:00:02.002] Client 11 subscribed from 192.0.2.7:40002 useragent 'Stored local workbase with 999 transactions'`,
		`[2026-01-01 00:00:02.003] SV2 client 12 connected from [2001:db8::1]:40003 vendor 'height: 999999' firmware 'x'`,
		`[2026-01-01 00:00:02.004] Client 13 subscribed from 192.0.2.7:40004 useragent 'Json found entry height: 999999'`,
	}
	data := strings.Join(append(genuine, forged...), "\n") + "\n"
	if err := os.WriteFile(logPath, []byte(data), 0o644); err != nil {
		t.Fatalf("writing log: %v", err)
	}

	rec := httptest.NewRecorder()
	handleStats(rec, httptest.NewRequest("GET", "/stats", nil))
	var got apitypes.StatsResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &got); err != nil {
		t.Fatalf("decoding /stats: %v (%s)", err, rec.Body.String())
	}

	if got.Workers != 3 || got.Users != 2 {
		t.Errorf("workers/users = %d/%d, want 3/2", got.Workers, got.Users)
	}
	if got.Hashrate == nil || *got.Hashrate != "1.5T" {
		t.Errorf("hashrate = %v, want 1.5T", got.Hashrate)
	}
	if got.Transactions != 7 {
		t.Errorf("transactions = %d, want 7", got.Transactions)
	}
	if got.BlockHeight == nil || *got.BlockHeight != 1234 {
		t.Errorf("block_height = %v, want 1234", got.BlockHeight)
	}
}
