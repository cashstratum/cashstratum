package main

import (
	"bytes"
	"compress/gzip"
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"cashstratumapi/internal/ckconf"
)

func useIsolatedCoinbaseState(t *testing.T) {
	t.Helper()
	originalCache := responseCache
	originalFlights := coinbaseFlights
	responseCache = NewLRUCache(CacheSize)
	coinbaseFlights = NewCoinbaseFlightGroup()
	t.Cleanup(func() {
		responseCache = originalCache
		coinbaseFlights = originalFlights
	})
}

func candidateHeight(height int) *int {
	return &height
}

func successfulCoinbaseResult(username string, height int, marker string) coinbaseFetchResult {
	return coinbaseFetchResult{
		status: http.StatusOK,
		response: CoinbaseResponse{
			Username:        username,
			BlockHeight:     candidateHeight(height),
			CoinbaseMessage: marker,
			Timestamp:       time.Now().Unix(),
		},
	}
}

func TestLRUCacheUpdatesOrderWithoutGrowingPastCapacity(t *testing.T) {
	cache := NewLRUCache(2)
	cache.Set("a", 1)
	cache.Set("b", 2)

	// Repeated updates must not duplicate the key in the order slice.
	cache.Set("a", 10)
	cache.Set("a", 11)
	cache.Set("c", 3)

	if _, found := cache.Get("b"); found {
		t.Error("b should be evicted after a was refreshed")
	}
	if got, found := cache.Get("a"); !found || got != 11 {
		t.Fatalf("a = %v, found=%v; want updated value 11", got, found)
	}
	if len(cache.cache) != 2 || len(cache.order) != 2 {
		t.Fatalf("cache/order sizes = %d/%d, want 2/2", len(cache.cache), len(cache.order))
	}

	// Get is an LRU access: touching a makes c the next eviction victim.
	cache.Set("d", 4)
	if _, found := cache.Get("c"); found {
		t.Error("c should be evicted after a was read most recently")
	}
	if _, found := cache.Get("a"); !found {
		t.Error("a should remain after its recent access")
	}
}

// useTempUserLogDir points userLogPath at a fresh temp dir for one test and
// restores it afterwards.
func useTempUserLogDir(t *testing.T) string {
	t.Helper()
	dir := t.TempDir()
	orig := userLogPath
	userLogPath = dir
	t.Cleanup(func() { userLogPath = orig })
	return dir
}

func writeUserFile(t *testing.T, dir, name string) {
	t.Helper()
	if err := os.WriteFile(filepath.Join(dir, name), []byte(`{"shares":1}`), 0o644); err != nil {
		t.Fatalf("writing fixture %q: %v", name, err)
	}
}

func TestResolveUserFile(t *testing.T) {
	const bare = "qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"

	tests := []struct {
		name         string
		files        []string
		query        string
		wantFound    bool
		wantResolved string
	}{
		{
			name:         "exact prefixed hit",
			files:        []string{"bitcoincash:" + bare},
			query:        "bitcoincash:" + bare,
			wantFound:    true,
			wantResolved: "bitcoincash:" + bare,
		},
		{
			name:         "exact bare hit",
			files:        []string{bare},
			query:        bare,
			wantFound:    true,
			wantResolved: bare,
		},
		{
			name:         "prefixed query falls back to bare file",
			files:        []string{bare},
			query:        "bitcoincash:" + bare,
			wantFound:    true,
			wantResolved: bare,
		},
		{
			name:         "bare query falls back to prefixed file",
			files:        []string{"bitcoincash:" + bare},
			query:        bare,
			wantFound:    true,
			wantResolved: "bitcoincash:" + bare,
		},
		{
			name:         "bare query reaches testnet prefix",
			files:        []string{"bchtest:" + bare},
			query:        bare,
			wantFound:    true,
			wantResolved: "bchtest:" + bare,
		},
		{
			name:         "exact beats fallback when both exist (prefixed query)",
			files:        []string{"bitcoincash:" + bare, bare},
			query:        "bitcoincash:" + bare,
			wantFound:    true,
			wantResolved: "bitcoincash:" + bare,
		},
		{
			name:         "exact beats fallback when both exist (bare query)",
			files:        []string{"bitcoincash:" + bare, bare},
			query:        bare,
			wantFound:    true,
			wantResolved: bare,
		},
		{
			name:      "miss",
			files:     nil,
			query:     "bitcoincash:" + bare,
			wantFound: false,
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			dir := useTempUserLogDir(t)
			for _, f := range tt.files {
				writeUserFile(t, dir, f)
			}
			path, resolved, found := resolveUserFile(tt.query)
			if found != tt.wantFound {
				t.Fatalf("found = %v, want %v", found, tt.wantFound)
			}
			if !found {
				return
			}
			if resolved != tt.wantResolved {
				t.Errorf("resolved = %q, want %q", resolved, tt.wantResolved)
			}
			if want := filepath.Join(dir, tt.wantResolved); path != want {
				t.Errorf("path = %q, want %q", path, want)
			}
		})
	}
}

func TestResolveUserFileCannotEscapeUsersDir(t *testing.T) {
	dir := useTempUserLogDir(t)

	// A real file OUTSIDE the users dir that traversal would reach if
	// sanitization ever regressed.
	outside := filepath.Join(filepath.Dir(dir), "passwd")
	if err := os.WriteFile(outside, []byte("secret"), 0o644); err != nil {
		t.Fatalf("writing outside fixture: %v", err)
	}

	for _, query := range []string{
		"../passwd",
		"../../etc/passwd",
		"bitcoincash:../passwd",
		"bchreg:../../passwd",
		"sub/../../passwd",
	} {
		if path, _, found := resolveUserFile(query); found {
			t.Errorf("query %q escaped the users dir: resolved to %q", query, path)
		}
	}

	// filepath.Base collapses a traversal to its last element, so the SAME
	// basename inside the dir must still resolve — proving containment, not
	// blanket rejection.
	writeUserFile(t, dir, "passwd")
	if _, resolved, found := resolveUserFile("../passwd"); !found || resolved != "passwd" {
		t.Errorf("in-dir basename should resolve after sanitization; found=%v resolved=%q", found, resolved)
	}
}

func TestCanonicalAuthUser(t *testing.T) {
	const bare = "qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	upperBare := strings.ToUpper(bare)

	tests := []struct {
		name  string
		input string
		want  string
	}{
		{
			name:  "prefixed lowercase is unchanged",
			input: "bitcoincash:" + bare,
			want:  "bitcoincash:" + bare,
		},
		{
			name:  "bare lowercase is prefixed",
			input: bare,
			want:  "bitcoincash:" + bare,
		},
		{
			name:  "uppercase prefix and payload are lowercased, prefix kept as-is",
			input: "BITCOINCASH:" + upperBare,
			want:  "bitcoincash:" + bare,
		},
		{
			name:  "bare uppercase is lowercased and prefixed",
			input: upperBare,
			want:  "bitcoincash:" + bare,
		},
		{
			name:  "legacy base58 address is unchanged, case preserved",
			input: "1AGQcP3KNqTAQkZQA2LBCKqvYn1C4V7cS",
			want:  "1AGQcP3KNqTAQkZQA2LBCKqvYn1C4V7cS",
		},
		{
			name:  "plain non-address name is unchanged",
			input: "someminer",
			want:  "someminer",
		},
		{
			name:  "dot worker suffix is dropped from a bare CashAddr",
			input: bare + ".rig1",
			want:  "bitcoincash:" + bare,
		},
		{
			name:  "underscore worker suffix is dropped from a prefixed CashAddr",
			input: "bitcoincash:" + bare + "_worker2",
			want:  "bitcoincash:" + bare,
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := canonicalAuthUser(tt.input); got != tt.want {
				t.Errorf("canonicalAuthUser(%q) = %q, want %q", tt.input, got, tt.want)
			}
			// This is exactly how fetchCoinbaseFromStratum builds the probe's
			// auth string -- pin the full construction, not just the helper.
			wantAuthUser := tt.want + "." + ProbeWorkerSuffix
			if got := canonicalAuthUser(tt.input) + "." + ProbeWorkerSuffix; got != wantAuthUser {
				t.Errorf("authUser = %q, want %q", got, wantAuthUser)
			}
		})
	}
}

func TestCanonicalAuthUserRespectsConfiguredPrefix(t *testing.T) {
	const bare = "qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"

	original := cashaddrPrefix
	cashaddrPrefix = "bchreg"
	defer func() { cashaddrPrefix = original }()

	if got, want := canonicalAuthUser(bare), "bchreg:"+bare; got != want {
		t.Errorf("canonicalAuthUser(%q) = %q, want %q", bare, got, want)
	}
	// An already-prefixed address keeps its own prefix -- cashaddrPrefix only
	// applies to a bare address, never rewrites an explicit one.
	if got, want := canonicalAuthUser("bitcoincash:"+bare), "bitcoincash:"+bare; got != want {
		t.Errorf("canonicalAuthUser(%q) = %q, want %q", "bitcoincash:"+bare, got, want)
	}
}

func TestHandleUserFileFallback(t *testing.T) {
	dir := useTempUserLogDir(t)
	const bare = "qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	writeUserFile(t, dir, "bitcoincash:"+bare)

	get := func(user string) UserFileResponse {
		t.Helper()
		req := httptest.NewRequest(http.MethodGet, "/user-file?user="+user, nil)
		rec := httptest.NewRecorder()
		handleUserFile(rec, req)
		var resp UserFileResponse
		if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
			t.Fatalf("decoding response: %v", err)
		}
		return resp
	}

	// Bare query resolves the prefixed file and reports the canonical name.
	resp := get(bare)
	if resp.Error != "" {
		t.Fatalf("unexpected error: %q", resp.Error)
	}
	if resp.Username != "bitcoincash:"+bare {
		t.Errorf("username = %q, want canonical %q", resp.Username, "bitcoincash:"+bare)
	}
	if resp.Content == nil {
		t.Error("content should be populated")
	}

	// Unknown user still reports not found.
	if resp := get("qqnope"); resp.Error != "User not found" {
		t.Errorf("miss: error = %q, want %q", resp.Error, "User not found")
	}
}

// filterProbeWorkers must drop exactly the /coinbase probe entry, adjust
// "workers" by exactly the number dropped (never recomputed from the array's
// new length), and leave every other field untouched.
func TestFilterProbeWorkersDropsProbeAndAdjustsCount(t *testing.T) {
	const addr = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	raw := `{
		"shares": 100,
		"workers": 2,
		"worker": [
			{"workername": "` + addr + `.nh", "shares": 90},
			{"workername": "` + addr + `.` + ProbeWorkerSuffix + `", "shares": 10}
		]
	}`
	var content interface{}
	if err := json.Unmarshal([]byte(raw), &content); err != nil {
		t.Fatalf("unmarshal fixture: %v", err)
	}
	filterProbeWorkers(content)

	obj := content.(map[string]interface{})
	arr, ok := obj["worker"].([]interface{})
	if !ok || len(arr) != 1 {
		t.Fatalf("worker array = %v, want exactly 1 entry", obj["worker"])
	}
	entry := arr[0].(map[string]interface{})
	if entry["workername"] != addr+".nh" {
		t.Errorf("remaining entry = %v, want the non-probe worker", entry)
	}
	if got := obj["workers"]; got != float64(1) {
		t.Errorf("workers = %v, want 1 (2 - 1 dropped)", got)
	}
	if obj["shares"] != float64(100) {
		t.Errorf("shares = %v, want untouched 100", obj["shares"])
	}
}

// ckpool's "workers" is its own independent decay bookkeeping and is
// routinely 0 while a probe worker is still listed -- the subtraction must
// floor at 0, never go negative.
func TestFilterProbeWorkersNeverGoesNegative(t *testing.T) {
	const addr = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	raw := `{
		"workers": 0,
		"worker": [
			{"workername": "` + addr + `.` + ProbeWorkerSuffix + `"}
		]
	}`
	var content interface{}
	if err := json.Unmarshal([]byte(raw), &content); err != nil {
		t.Fatalf("unmarshal fixture: %v", err)
	}
	filterProbeWorkers(content)
	obj := content.(map[string]interface{})
	if got := obj["workers"]; got != float64(0) {
		t.Errorf("workers = %v, want floored at 0, not negative", got)
	}
}

// Dual-filter: both .cashstratum-api (ProbeWorkerSuffix) and legacy .ckpool-api
// probe workers must be filtered out.
func TestFilterProbeWorkersDualFilter(t *testing.T) {
	const addr = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	raw := `{
		"shares": 100,
		"workers": 3,
		"worker": [
			{"workername": "` + addr + `.nh", "shares": 70},
			{"workername": "` + addr + `.cashstratum-api", "shares": 10},
			{"workername": "` + addr + `.ckpool-api", "shares": 20}
		]
	}`
	var content interface{}
	if err := json.Unmarshal([]byte(raw), &content); err != nil {
		t.Fatalf("unmarshal fixture: %v", err)
	}
	filterProbeWorkers(content)

	obj := content.(map[string]interface{})
	arr, ok := obj["worker"].([]interface{})
	if !ok || len(arr) != 1 {
		t.Fatalf("worker array = %v, want exactly 1 entry", obj["worker"])
	}
	entry := arr[0].(map[string]interface{})
	if entry["workername"] != addr+".nh" {
		t.Errorf("remaining entry = %v, want the non-probe worker", entry)
	}
	if got := obj["workers"]; got != float64(1) {
		t.Errorf("workers = %v, want 1 (3 - 2 dropped)", got)
	}
}

// A file with no probe worker passes through byte-for-byte.
func TestFilterProbeWorkersPassesThroughWhenNoProbe(t *testing.T) {
	const addr = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	raw := `{"workers":1,"worker":[{"workername":"` + addr + `.nh"}]}`
	var content interface{}
	if err := json.Unmarshal([]byte(raw), &content); err != nil {
		t.Fatalf("unmarshal fixture: %v", err)
	}
	filterProbeWorkers(content)

	var want interface{}
	if err := json.Unmarshal([]byte(raw), &want); err != nil {
		t.Fatalf("unmarshal want: %v", err)
	}
	gotJSON, _ := json.Marshal(content)
	wantJSON, _ := json.Marshal(want)
	if string(gotJSON) != string(wantJSON) {
		t.Errorf("content = %s, want unchanged %s", gotJSON, wantJSON)
	}
}

// End-to-end through the handler: a user file containing a probe worker
// comes back filtered, "workers" reduced by exactly one, every other field
// untouched.
func TestHandleUserFileFiltersProbeWorker(t *testing.T) {
	dir := useTempUserLogDir(t)
	const addr = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"

	body := `{
		"shares": 145146117994,
		"luck": 32.29,
		"worker": [
			{"workername": "` + addr + `.nh", "shares": 145146117994},
			{"workername": "` + addr + `.` + ProbeWorkerSuffix + `", "shares": 1}
		],
		"workers": 2
	}`
	if err := os.WriteFile(filepath.Join(dir, addr), []byte(body), 0o644); err != nil {
		t.Fatalf("writing fixture: %v", err)
	}

	req := httptest.NewRequest(http.MethodGet, "/user-file?user="+addr, nil)
	rec := httptest.NewRecorder()
	handleUserFile(rec, req)

	var resp struct {
		Content struct {
			Shares  float64 `json:"shares"`
			Luck    float64 `json:"luck"`
			Workers float64 `json:"workers"`
			Worker  []struct {
				Workername string `json:"workername"`
			} `json:"worker"`
		} `json:"content"`
	}
	if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
		t.Fatalf("decoding response: %v", err)
	}

	if len(resp.Content.Worker) != 1 {
		t.Fatalf("worker entries = %d, want 1 (probe filtered out)", len(resp.Content.Worker))
	}
	if resp.Content.Worker[0].Workername != addr+".nh" {
		t.Errorf("remaining worker = %q, want the non-probe one", resp.Content.Worker[0].Workername)
	}
	if resp.Content.Workers != 1 {
		t.Errorf("workers = %v, want 2 - 1 dropped = 1", resp.Content.Workers)
	}
	if resp.Content.Shares != 145146117994 {
		t.Errorf("shares = %v, want untouched 145146117994", resp.Content.Shares)
	}
	if resp.Content.Luck != 32.29 {
		t.Errorf("luck = %v, want untouched 32.29", resp.Content.Luck)
	}
}

// A user file with no probe worker passes through the handler byte-for-byte
// (module the pre-existing additive "worker" short-name annotation).
func TestHandleUserFileNoProbePassesThroughUntouched(t *testing.T) {
	dir := useTempUserLogDir(t)
	const addr = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"

	body := `{"shares":42,"workers":1,"worker":[{"workername":"` + addr + `.nh","shares":42}]}`
	if err := os.WriteFile(filepath.Join(dir, addr), []byte(body), 0o644); err != nil {
		t.Fatalf("writing fixture: %v", err)
	}

	req := httptest.NewRequest(http.MethodGet, "/user-file?user="+addr, nil)
	rec := httptest.NewRecorder()
	handleUserFile(rec, req)

	var resp UserFileResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
		t.Fatalf("decoding response: %v", err)
	}

	content, ok := resp.Content.(map[string]interface{})
	if !ok {
		t.Fatalf("content = %#v, want a JSON object", resp.Content)
	}
	if content["workers"] != float64(1) {
		t.Errorf("workers = %v, want untouched 1", content["workers"])
	}
	arr, ok := content["worker"].([]interface{})
	if !ok || len(arr) != 1 {
		t.Fatalf("worker array = %v, want exactly 1 entry (nothing filtered)", content["worker"])
	}
}

func TestCoinbaseConcurrentMissesShareOneProbe(t *testing.T) {
	useIsolatedCoinbaseState(t)

	const (
		username    = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
		height      = 966500
		callerCount = 32
	)

	start := make(chan struct{})
	releaseProbe := make(chan struct{})
	probeStarted := make(chan struct{})
	var startOnce sync.Once
	var probeCount atomic.Int32

	fetch := func(gotUsername string) coinbaseFetchResult {
		count := probeCount.Add(1)
		startOnce.Do(func() { close(probeStarted) })
		<-releaseProbe
		return successfulCoinbaseResult(gotUsername, height, fmt.Sprintf("probe-%d", count))
	}

	results := make(chan coinbaseFetchResult, callerCount)
	errors := make(chan error, callerCount)
	var callers sync.WaitGroup
	callers.Add(callerCount)
	for range callerCount {
		go func() {
			defer callers.Done()
			<-start
			result, err := getCoinbaseProof(context.Background(), username, candidateHeight(height), fetch)
			if err != nil {
				errors <- err
				return
			}
			results <- result
		}()
	}

	close(start)
	<-probeStarted
	// Keep the owner blocked long enough for the other ready goroutines to
	// encounter the in-flight call. The release channel is closed even on a
	// failure so a regression cannot strand the test goroutines.
	time.Sleep(25 * time.Millisecond)
	countWhileBlocked := probeCount.Load()
	close(releaseProbe)
	callers.Wait()
	close(results)
	close(errors)

	if countWhileBlocked != 1 {
		t.Fatalf("concurrent cache misses opened %d probes while blocked, want 1", countWhileBlocked)
	}
	if len(errors) != 0 {
		t.Fatalf("concurrent callers returned %d errors", len(errors))
	}
	if got := probeCount.Load(); got != 1 {
		t.Fatalf("probe count = %d, want 1", got)
	}
	if got := len(results); got != callerCount {
		t.Fatalf("results = %d, want %d", got, callerCount)
	}
	for result := range results {
		if result.response.CoinbaseMessage != "probe-1" {
			t.Errorf("shared result marker = %q, want probe-1", result.response.CoinbaseMessage)
		}
	}
}

func TestCoinbaseDifferentCandidateHeightsQueueWithoutSharingProof(t *testing.T) {
	useIsolatedCoinbaseState(t)

	const username = "miner"
	firstProbeStarted := make(chan struct{})
	releaseFirstProbe := make(chan struct{})
	var probeCount atomic.Int32
	var activeProbes atomic.Int32
	var maxActiveProbes atomic.Int32

	fetch := func(gotUsername string) coinbaseFetchResult {
		probe := probeCount.Add(1)
		active := activeProbes.Add(1)
		for {
			maximum := maxActiveProbes.Load()
			if active <= maximum || maxActiveProbes.CompareAndSwap(maximum, active) {
				break
			}
		}
		defer activeProbes.Add(-1)

		if probe == 1 {
			close(firstProbeStarted)
			<-releaseFirstProbe
		}

		return successfulCoinbaseResult(gotUsername, 966499+int(probe), fmt.Sprintf("probe-%d", probe))
	}

	firstResult := make(chan coinbaseFetchResult, 1)
	secondResult := make(chan coinbaseFetchResult, 1)
	go func() {
		result, _ := getCoinbaseProof(context.Background(), username, candidateHeight(966500), fetch)
		firstResult <- result
	}()
	<-firstProbeStarted

	go func() {
		result, _ := getCoinbaseProof(context.Background(), username, candidateHeight(966501), fetch)
		secondResult <- result
	}()

	time.Sleep(25 * time.Millisecond)
	if got := probeCount.Load(); got != 1 {
		t.Fatalf("different height opened a simultaneous probe; count = %d", got)
	}
	close(releaseFirstProbe)

	first := <-firstResult
	second := <-secondResult
	if got := *first.response.BlockHeight; got != 966500 {
		t.Errorf("first height = %d, want 966500", got)
	}
	if got := *second.response.BlockHeight; got != 966501 {
		t.Errorf("second height = %d, want 966501", got)
	}
	if first.response.CoinbaseMessage == second.response.CoinbaseMessage {
		t.Errorf("different candidate heights shared %q", first.response.CoinbaseMessage)
	}
	if got := probeCount.Load(); got != 2 {
		t.Errorf("probe count = %d, want one serialized probe per height", got)
	}
	if got := maxActiveProbes.Load(); got != 1 {
		t.Errorf("maximum simultaneous probes = %d, want 1", got)
	}
}

func TestCoinbaseFlightCleansUpAfterPanic(t *testing.T) {
	group := NewCoinbaseFlightGroup()

	func() {
		defer func() {
			if recovered := recover(); recovered != "probe panic" {
				t.Fatalf("recovered = %v, want probe panic", recovered)
			}
		}()

		_, _ = group.Do(context.Background(), "miner", "height:966500", func() coinbaseFetchResult {
			panic("probe panic")
		})
	}()

	group.mu.Lock()
	remaining := len(group.calls)
	group.mu.Unlock()
	if remaining != 0 {
		t.Fatalf("in-flight calls after panic = %d, want 0", remaining)
	}

	result, err := group.Do(context.Background(), "miner", "height:966501", func() coinbaseFetchResult {
		return successfulCoinbaseResult("miner", 966501, "recovered")
	})
	if err != nil {
		t.Fatalf("call after panic: %v", err)
	}
	if result.response.CoinbaseMessage != "recovered" {
		t.Errorf("call after panic = %q", result.response.CoinbaseMessage)
	}
}

func TestCoinbaseCandidateCachePersistsUntilHeightChanges(t *testing.T) {
	useIsolatedCoinbaseState(t)

	const username = "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	var probeCount atomic.Int32
	currentHeight := 966500
	fetch := func(gotUsername string) coinbaseFetchResult {
		count := probeCount.Add(1)
		return successfulCoinbaseResult(gotUsername, currentHeight, fmt.Sprintf("probe-%d", count))
	}

	first, err := getCoinbaseProof(context.Background(), username, candidateHeight(currentHeight), fetch)
	if err != nil {
		t.Fatalf("first proof: %v", err)
	}

	// Candidate-scoped reuse is not a disguised TTL. Age both the response
	// and underlying LRU entry far beyond CacheTTL and verify the explicit
	// height still owns invalidation.
	first.response.Timestamp = time.Now().Add(-24 * time.Hour).Unix()
	key := coinbaseCandidateCacheKey(username)
	responseCache.mu.Lock()
	responseCache.cache[key].data = first.response
	responseCache.cache[key].timestamp = time.Now().Add(-24 * time.Hour)
	responseCache.mu.Unlock()

	reused, err := getCoinbaseProof(context.Background(), username, candidateHeight(currentHeight), fetch)
	if err != nil {
		t.Fatalf("reused proof: %v", err)
	}
	if reused.response.CoinbaseMessage != "probe-1" {
		t.Errorf("same-height proof = %q, want cached probe-1", reused.response.CoinbaseMessage)
	}
	if got := probeCount.Load(); got != 1 {
		t.Fatalf("same candidate opened %d probes, want 1", got)
	}

	currentHeight++
	refreshed, err := getCoinbaseProof(context.Background(), username, candidateHeight(currentHeight), fetch)
	if err != nil {
		t.Fatalf("new-height proof: %v", err)
	}
	if refreshed.response.CoinbaseMessage != "probe-2" {
		t.Errorf("new-height proof = %q, want probe-2", refreshed.response.CoinbaseMessage)
	}
	if got := probeCount.Load(); got != 2 {
		t.Fatalf("new candidate probe count = %d, want 2", got)
	}
}

func TestCoinbaseCandidateMismatchIsNotCachedUnderRequestedHeight(t *testing.T) {
	useIsolatedCoinbaseState(t)

	const username = "miner"
	var probeCount atomic.Int32
	fetch := func(gotUsername string) coinbaseFetchResult {
		count := int(probeCount.Add(1))
		return successfulCoinbaseResult(gotUsername, 966500+count, fmt.Sprintf("probe-%d", count))
	}

	requested := 966500
	first, err := getCoinbaseProof(context.Background(), username, candidateHeight(requested), fetch)
	if err != nil {
		t.Fatalf("first proof: %v", err)
	}
	if got := *first.response.BlockHeight; got != 966501 {
		t.Fatalf("first actual height = %d, want 966501", got)
	}

	// The returned proof is cached under its decoded height, so a caller that
	// advances to the actual candidate can reuse it deterministically.
	actual := 966501
	reused, err := getCoinbaseProof(context.Background(), username, candidateHeight(actual), fetch)
	if err != nil {
		t.Fatalf("actual-height proof: %v", err)
	}
	if reused.response.CoinbaseMessage != "probe-1" {
		t.Errorf("actual-height proof = %q, want cached probe-1", reused.response.CoinbaseMessage)
	}
	if got := probeCount.Load(); got != 1 {
		t.Fatalf("actual-height cache unexpectedly probed; count = %d", got)
	}

	// A request still claiming 966500 must not hit a value falsely stored
	// under the stale requested height.
	second, err := getCoinbaseProof(context.Background(), username, candidateHeight(requested), fetch)
	if err != nil {
		t.Fatalf("second proof: %v", err)
	}
	if second.response.CoinbaseMessage != "probe-2" {
		t.Errorf("stale requested height reused %q, want a second probe", second.response.CoinbaseMessage)
	}
	if got := probeCount.Load(); got != 2 {
		t.Fatalf("mismatched candidate probe count = %d, want 2", got)
	}
}

func TestCoinbaseFailedProbeIsNotCached(t *testing.T) {
	useIsolatedCoinbaseState(t)

	var probeCount atomic.Int32
	fetch := func(username string) coinbaseFetchResult {
		count := probeCount.Add(1)
		if count == 1 {
			return coinbaseFetchResult{
				status: http.StatusGatewayTimeout,
				response: CoinbaseResponse{
					Username:  username,
					Timestamp: time.Now().Unix(),
					Error:     "timed out",
				},
			}
		}

		return successfulCoinbaseResult(username, 966500, "recovered")
	}

	height := candidateHeight(966500)
	failed, err := getCoinbaseProof(context.Background(), "miner", height, fetch)
	if err != nil {
		t.Fatalf("failed proof call: %v", err)
	}
	if failed.status != http.StatusGatewayTimeout {
		t.Fatalf("failed status = %d, want %d", failed.status, http.StatusGatewayTimeout)
	}

	recovered, err := getCoinbaseProof(context.Background(), "miner", height, fetch)
	if err != nil {
		t.Fatalf("recovery proof call: %v", err)
	}
	if recovered.response.CoinbaseMessage != "recovered" {
		t.Errorf("recovery response = %q", recovered.response.CoinbaseMessage)
	}
	if got := probeCount.Load(); got != 2 {
		t.Fatalf("probe count = %d, want 2 because failures are not cached", got)
	}
}

func TestHandleCoinbaseRejectsInvalidCandidateHeight(t *testing.T) {
	req := httptest.NewRequest(http.MethodGet, "/coinbase?user=miner&candidate_height=latest", nil)
	rec := httptest.NewRecorder()

	handleCoinbase(rec, req)

	if rec.Code != http.StatusBadRequest {
		t.Fatalf("status = %d, want %d", rec.Code, http.StatusBadRequest)
	}
	var response CoinbaseResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &response); err != nil {
		t.Fatalf("decode response: %v", err)
	}
	if response.Error != "candidate_height must be a positive decimal block height" {
		t.Errorf("error = %q", response.Error)
	}
}

// loadUpdateInterval: the key set, absent (falls back to
// DefaultUpdateInterval), and other non-fatal edge cases (zero, missing
// file, malformed JSON) all degrade the same way loadBtcdRPC does.
func TestLoadUpdateInterval(t *testing.T) {
	dir := t.TempDir()

	write := func(name, body string) string {
		t.Helper()
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte(body), 0o600); err != nil {
			t.Fatalf("writing %s: %v", name, err)
		}
		return p
	}

	withKey := write("with-key.conf", `{"update_interval": 15, "btcd": []}`)
	if got := ckconf.LoadUpdateInterval(withKey); got != 15*time.Second {
		t.Errorf("with key set: got %s, want 15s", got)
	}

	withoutKey := write("without-key.conf", `{"btcd": [{"url": "127.0.0.1:8332"}]}`)
	if got := ckconf.LoadUpdateInterval(withoutKey); got != DefaultUpdateInterval {
		t.Errorf("key absent: got %s, want default %s", got, DefaultUpdateInterval)
	}

	zeroKey := write("zero-key.conf", `{"update_interval": 0}`)
	if got := ckconf.LoadUpdateInterval(zeroKey); got != DefaultUpdateInterval {
		t.Errorf("key zero: got %s, want default %s", got, DefaultUpdateInterval)
	}

	if got := ckconf.LoadUpdateInterval(filepath.Join(dir, "does-not-exist.conf")); got != DefaultUpdateInterval {
		t.Errorf("missing conf: got %s, want default %s", got, DefaultUpdateInterval)
	}

	malformed := write("malformed.conf", `{ not json`)
	if got := ckconf.LoadUpdateInterval(malformed); got != DefaultUpdateInterval {
		t.Errorf("malformed conf: got %s, want default %s", got, DefaultUpdateInterval)
	}
}

func TestTailFileLines(t *testing.T) {
	dir := t.TempDir()

	// Empty file
	emptyPath := filepath.Join(dir, "empty.log")
	if err := os.WriteFile(emptyPath, nil, 0o644); err != nil {
		t.Fatalf("writing empty file: %v", err)
	}
	if lines, err := tailFileLines(emptyPath, 10); err != nil || len(lines) != 0 {
		t.Fatalf("empty file: got %v, err=%v; want []", lines, err)
	}

	// Small file
	smallPath := filepath.Join(dir, "small.log")
	if err := os.WriteFile(smallPath, []byte("line-1\nline-2\nline-3\nline-4\nline-5\n"), 0o644); err != nil {
		t.Fatalf("writing small file: %v", err)
	}
	lines, err := tailFileLines(smallPath, 3)
	if err != nil {
		t.Fatalf("tailFileLines small: %v", err)
	}
	if got, want := strings.Join(lines, ","), "line-3,line-4,line-5"; got != want {
		t.Errorf("tailFileLines small = %q, want %q", got, want)
	}

	// Multi-chunk file (> 256KB) to exercise backward chunk seeking
	largePath := filepath.Join(dir, "large.log")
	var sb strings.Builder
	totalLines := 5000
	padding := strings.Repeat("x", 80)
	for i := 1; i <= totalLines; i++ {
		fmt.Fprintf(&sb, "%s-%04d\n", padding, i)
	}
	if err := os.WriteFile(largePath, []byte(sb.String()), 0o644); err != nil {
		t.Fatalf("writing large file: %v", err)
	}
	tail5, err := tailFileLines(largePath, 5)
	if err != nil {
		t.Fatalf("tailFileLines large: %v", err)
	}
	if len(tail5) != 5 {
		t.Fatalf("len(tail5) = %d, want 5", len(tail5))
	}
	for i, wantNum := range []int{4996, 4997, 4998, 4999, 5000} {
		wantSuffix := fmt.Sprintf("-%04d", wantNum)
		if !strings.HasSuffix(tail5[i], wantSuffix) {
			t.Errorf("tail5[%d] = %q, want suffix %q", i, tail5[i], wantSuffix)
		}
	}
}

func TestGrepFileLines(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "test.log")
	content := strings.Join([]string{
		"line 1 alpha",
		"line 2 beta",
		"line 3 Solved Block 975301",
		"line 4 delta",
		"line 5 epsilon",
		"line 6 [unclosed bracket literal",
		"line 7 omega",
	}, "\n") + "\n"
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatalf("writing test.log: %v", err)
	}

	// Context lines (-C 1)
	withContext, err := grepFileLines(path, "Solved Block 975301", false, 1, 50)
	if err != nil {
		t.Fatalf("grepFileLines with context: %v", err)
	}
	wantContext := []string{
		"line 2 beta",
		"line 3 Solved Block 975301",
		"line 4 delta",
	}
	if strings.Join(withContext, "|") != strings.Join(wantContext, "|") {
		t.Errorf("withContext = %v, want %v", withContext, wantContext)
	}

	// Case-insensitive search
	caseInsensitive, err := grepFileLines(path, "solved block", true, 0, 50)
	if err != nil {
		t.Fatalf("grepFileLines ignoreCase: %v", err)
	}
	if len(caseInsensitive) != 1 || caseInsensitive[0] != "line 3 Solved Block 975301" {
		t.Errorf("caseInsensitive = %v, want [line 3 Solved Block 975301]", caseInsensitive)
	}

	// Invalid regex falls back to literal QuoteMeta
	invalidRegex, err := grepFileLines(path, "[unclosed bracket", false, 0, 50)
	if err != nil {
		t.Fatalf("grepFileLines invalid regex fallback: %v", err)
	}
	if len(invalidRegex) != 1 || invalidRegex[0] != "line 6 [unclosed bracket literal" {
		t.Errorf("invalidRegex = %v, want [line 6 [unclosed bracket literal]", invalidRegex)
	}

	// maxMatches caps returned lines to the most recent matches
	maxTwo, err := grepFileLines(path, "line ", false, 0, 2)
	if err != nil {
		t.Fatalf("grepFileLines maxMatches: %v", err)
	}
	if got, want := strings.Join(maxTwo, "|"), "line 6 [unclosed bracket literal|line 7 omega"; got != want {
		t.Errorf("maxTwo = %q, want %q", got, want)
	}
}

func TestHandleFindBlockInMainLogAndSolvesFallback(t *testing.T) {
	useIsolatedCoinbaseState(t)

	poolRoot := t.TempDir()
	logsDir := filepath.Join(poolRoot, "logs")
	solvesDir := filepath.Join(poolRoot, "solves")
	if err := os.MkdirAll(logsDir, 0o755); err != nil {
		t.Fatalf("mkdir logs: %v", err)
	}
	if err := os.MkdirAll(solvesDir, 0o755); err != nil {
		t.Fatalf("mkdir solves: %v", err)
	}

	origLogPath := logPath
	logPath = filepath.Join(logsDir, "cashstratum.log")
	t.Cleanup(func() { logPath = origLogPath })

	mainLog := strings.Join([]string{
		"[2026-10-31 09:11:20.000] Stored local workbase with 20 transactions",
		"[2026-10-31 09:11:21.755] BLOCK ACCEPTED!",
		"[2026-10-31 09:11:22.022] Solved and confirmed block 975301 by bitcoincash:qpdap8727zduldlgyk7x94yxq49cu4l7lc29tat3a3.nice on SV1",
		"[2026-10-31 09:11:22.023] Block solved after 1941986237248 shares at 380.5% diff",
	}, "\n") + "\n"
	if err := os.WriteFile(logPath, []byte(mainLog), 0o644); err != nil {
		t.Fatalf("writing cashstratum.log: %v", err)
	}

	// 1. Found directly in cashstratum.log
	req1 := httptest.NewRequest(http.MethodGet, "/find-block?height=975301", nil)
	rec1 := httptest.NewRecorder()
	handleFindBlock(rec1, req1)

	var resp1 FindBlockResponse
	if err := json.Unmarshal(rec1.Body.Bytes(), &resp1); err != nil {
		t.Fatalf("decode resp1: %v", err)
	}
	if !resp1.Found || len(resp1.Lines) == 0 {
		t.Fatalf("expected block 975301 to be found in main log, got %+v", resp1)
	}

	// 2. Rotated out of cashstratum.log, preserved in solves/975200-<hash>.log
	solveFile := filepath.Join(solvesDir, "975200-000000000000000000802c1fea3d53378a3588050eab8b0e4cdb496b9086c978.log")
	solveContent := strings.Join([]string{
		"# CashStratum solve context — preserved 2026-10-30 10:00:00 UTC",
		"# height:   975200",
		"[2026-10-30 09:59:58.000] Submitting block data!",
		"[2026-10-30 09:59:59.000] Solved and confirmed block 975200 by bitcoincash:qpdap8727zduldlgyk7x94yxq49cu4l7lc29tat3a3.rig1",
		"[2026-10-30 10:00:00.000] Block solved after 100000 shares at 10.0% diff",
	}, "\n") + "\n"
	if err := os.WriteFile(solveFile, []byte(solveContent), 0o644); err != nil {
		t.Fatalf("writing solveFile: %v", err)
	}

	req2 := httptest.NewRequest(http.MethodGet, "/find-block?height=975200", nil)
	rec2 := httptest.NewRecorder()
	handleFindBlock(rec2, req2)

	var resp2 FindBlockResponse
	if err := json.Unmarshal(rec2.Body.Bytes(), &resp2); err != nil {
		t.Fatalf("decode resp2: %v", err)
	}
	if !resp2.Found || len(resp2.Lines) == 0 {
		t.Fatalf("expected block 975200 to be found via solves/ fallback, got %+v", resp2)
	}
	matchedSolveLine := false
	for _, line := range resp2.Lines {
		if strings.Contains(line, "Solved and confirmed block 975200") {
			matchedSolveLine = true
			break
		}
	}
	if !matchedSolveLine {
		t.Errorf("resp2.Lines = %v, expected solve line from solves/975200-*.log", resp2.Lines)
	}
}

func TestRaisedDefaultAndCustomRateLimit(t *testing.T) {
	if DefaultRateLimitRequests != 600 {
		t.Errorf("DefaultRateLimitRequests = %d, want 600", DefaultRateLimitRequests)
	}
	if DefaultSharesRateLimitRequests != 1200 {
		t.Errorf("DefaultSharesRateLimitRequests = %d, want 1200", DefaultSharesRateLimitRequests)
	}
	if DefaultPingRateLimitRequests != 300 {
		t.Errorf("DefaultPingRateLimitRequests = %d, want 300", DefaultPingRateLimitRequests)
	}

	os.Unsetenv("CASHSTRATUM_RATE_LIMIT")
	os.Unsetenv("CKPOOL_RATE_LIMIT")
	os.Unsetenv("API_RATE_LIMIT")

	if got := parseRateLimitEnvWithFallback("CASHSTRATUM_RATE_LIMIT", "CKPOOL_RATE_LIMIT", DefaultRateLimitRequests); got != 600 {
		t.Errorf("default general rate limit = %d, want 600", got)
	}

	t.Setenv("API_RATE_LIMIT", "2400")
	if got := parseRateLimitEnvWithFallback("CASHSTRATUM_RATE_LIMIT", "CKPOOL_RATE_LIMIT", DefaultRateLimitRequests); got != 2400 {
		t.Errorf("API_RATE_LIMIT override = %d, want 2400", got)
	}
}

func TestFindBlockFoundResponseSurvivesTTLNotFoundDoesNot(t *testing.T) {
	useIsolatedCoinbaseState(t)

	logDir := t.TempDir()
	origLogPath := logPath
	logPath = filepath.Join(logDir, "cashstratum.log")
	t.Cleanup(func() { logPath = origLogPath })
	if err := os.WriteFile(logPath, []byte("[2026-10-31 09:11:22.022] Solved and confirmed block 975301 by x on SV1\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	call := func(h string) FindBlockResponse {
		rec := httptest.NewRecorder()
		handleFindBlock(rec, httptest.NewRequest(http.MethodGet, "/find-block?height="+h, nil))
		var r FindBlockResponse
		if err := json.Unmarshal(rec.Body.Bytes(), &r); err != nil {
			t.Fatal(err)
		}
		return r
	}
	age := func(key string) {
		responseCache.mu.Lock()
		if e, ok := responseCache.cache[key]; ok {
			e.timestamp = time.Now().Add(-time.Hour)
		}
		responseCache.mu.Unlock()
	}

	if !call("975301").Found {
		t.Fatal("block should be found")
	}
	age("block:975301")
	// Remove the evidence: a re-read would now report not found.
	if err := os.WriteFile(logPath, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if !call("975301").Found {
		t.Error("found block was not served from cache after TTL")
	}

	if call("975999").Found {
		t.Fatal("unexpected find")
	}
	if _, ok := responseCache.GetPersistent("block:975999"); ok {
		t.Error("not-found response must not be cached persistently")
	}
}

// A bare P2SH32 CashAddr is 61 characters, not 42; it must still be treated
// as an address, and canonicalised exactly as the daemon does.
func TestCanonicalAuthUserP2SH32(t *testing.T) {
	const bare = "pvch8mmxy0rtfrlarg7ucrxxfzds5pamg73h7370aa87d80gyhqxqaw3dsfwg"
	for in, want := range map[string]string{
		bare:                                   "bitcoincash:" + bare,
		bare + ".rig1":                         "bitcoincash:" + bare,
		strings.ToUpper(bare) + "_w2":          "bitcoincash:" + bare,
		"bitcoincash:" + bare:                  "bitcoincash:" + bare,
		"BITCOINCASH:" + strings.ToUpper(bare): "bitcoincash:" + bare,
	} {
		if got := canonicalAuthUser(in); got != want {
			t.Errorf("canonicalAuthUser(%q) = %q, want %q", in, got, want)
		}
	}
	if !looksLikeCashAddr(bare) {
		t.Errorf("bare P2SH32 %q not recognised", bare)
	}
	for _, s := range []string{bare[:60], bare + "q", "1BpEi6DfDAUFd7GtittLSdBeYJvcoaVggu"} {
		if looksLikeCashAddr(s) {
			t.Errorf("%q recognised as a CashAddr", s)
		}
	}
}

// writeRotatedLogFixture creates a live log, a plain rotated log and a
// gzip-compressed rotated log in a temp dir and points logPath at the live one.
func writeRotatedLogFixture(t *testing.T) string {
	t.Helper()
	useIsolatedCoinbaseState(t)
	dir := t.TempDir()
	origLogPath := logPath
	logPath = filepath.Join(dir, "cashstratum.log")
	t.Cleanup(func() { logPath = origLogPath })

	write := func(name, body string) {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	write("cashstratum.log", "[2026-12-14 00:00:01.000] live line needle\n")
	write("cashstratum.log.20261213", "[2026-12-13 12:00:00.000] Solved and confirmed block 700002 by x\n[2026-12-13 12:00:01.000] plain rotated needle\n")

	var buf bytes.Buffer
	zw := gzip.NewWriter(&buf)
	zw.Write([]byte("[2026-12-12 12:00:00.000] Solved and confirmed block 700001 by y\n[2026-12-12 12:00:01.000] gz rotated needle\n"))
	zw.Close()
	write("cashstratum.log.20261212.gz", buf.String())
	write("cashstratum.log.bak", "[x] Solved and confirmed block 700003 by z\n")
	return dir
}

func TestRotatedLogFilesOrder(t *testing.T) {
	dir := writeRotatedLogFixture(t)
	for _, n := range []string{"cashstratum.log.20261213.1", "cashstratum.log.20261211.gz"} {
		if err := os.WriteFile(filepath.Join(dir, n), nil, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	var got []string
	for _, p := range rotatedLogFiles(logPath) {
		got = append(got, filepath.Base(p))
	}
	want := []string{"cashstratum.log.20261213.1", "cashstratum.log.20261213", "cashstratum.log.20261212.gz", "cashstratum.log.20261211.gz"}
	if strings.Join(got, ",") != strings.Join(want, ",") {
		t.Fatalf("rotated = %v, want %v", got, want)
	}
}

func TestHandleFindBlockSearchesRotatedLogs(t *testing.T) {
	writeRotatedLogFixture(t)
	for _, h := range []string{"700002", "700001"} {
		rec := httptest.NewRecorder()
		handleFindBlock(rec, httptest.NewRequest(http.MethodGet, "/find-block?height="+h, nil))
		var resp FindBlockResponse
		if err := json.Unmarshal(rec.Body.Bytes(), &resp); err != nil {
			t.Fatal(err)
		}
		if !resp.Found || len(resp.Lines) == 0 || !strings.Contains(resp.Lines[0], "block "+h) {
			t.Fatalf("height %s: got %+v", h, resp)
		}
	}
	rec := httptest.NewRecorder()
	handleFindBlock(rec, httptest.NewRequest(http.MethodGet, "/find-block?height=700003", nil))
	var resp FindBlockResponse
	json.Unmarshal(rec.Body.Bytes(), &resp)
	if resp.Found {
		t.Fatalf("a .bak sibling must not be searched: %+v", resp)
	}
}

func TestHandleGrepAndTailIncludeRotatedLogs(t *testing.T) {
	writeRotatedLogFixture(t)
	rec := httptest.NewRecorder()
	handleGrep(rec, httptest.NewRequest(http.MethodGet, "/grep?pattern=needle", nil))
	var g GrepResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &g); err != nil {
		t.Fatal(err)
	}
	if len(g.Lines) != 3 || !strings.Contains(g.Lines[0], "gz rotated") || !strings.Contains(g.Lines[2], "live line") {
		t.Fatalf("grep lines = %v", g.Lines)
	}

	rec = httptest.NewRecorder()
	handleTail(rec, httptest.NewRequest(http.MethodGet, "/tail?lines=3", nil))
	var tr TailResponse
	if err := json.Unmarshal(rec.Body.Bytes(), &tr); err != nil {
		t.Fatal(err)
	}
	if len(tr.Lines) != 3 || !strings.Contains(tr.Lines[0], "Solved and confirmed block 700002") || !strings.Contains(tr.Lines[2], "live line") {
		t.Fatalf("tail lines = %v", tr.Lines)
	}
}
