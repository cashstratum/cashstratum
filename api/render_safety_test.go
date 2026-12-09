package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"unicode/utf8"
)

// hostile is a worker/agent suffix carrying a screen clear, a title change,
// an 8-bit CSI, a carriage return and DEL.
const hostile = "\x1b[2J\x1b]0;pwned\x07\u009b31m\r\x7f"

// unsafeStrings walks a decoded JSON value and returns every string (keys
// included) that still holds a control character or invalid UTF-8. The body
// is decoded first because encoding/json already escapes ESC as \u001b, so a
// byte scan of the raw body would miss it.
func unsafeStrings(v any) []string {
	var bad []string
	check := func(s string) {
		if !utf8.ValidString(s) || strings.ContainsFunc(s, func(r rune) bool {
			return r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f)
		}) {
			bad = append(bad, s)
		}
	}
	var walk func(any)
	walk = func(v any) {
		switch t := v.(type) {
		case string:
			check(t)
		case []any:
			for _, e := range t {
				walk(e)
			}
		case map[string]any:
			for k, e := range t {
				check(k)
				walk(e)
			}
		}
	}
	walk(v)
	return bad
}

func decodeAny(t *testing.T, body []byte) any {
	t.Helper()
	var v any
	if err := json.Unmarshal(body, &v); err != nil {
		t.Fatalf("body not JSON: %v: %s", err, body)
	}
	return v
}

func TestSharesStripsControlBytesFromClientStrings(t *testing.T) {
	base := useTempSharelogDir(t)
	resetShareCache(t)
	user := "bitcoincash:qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	writeSharelog(t, base, 500, 1, []string{marshalShare(t, ShareRecord{
		WorkinfoID: 1,
		Workername: user + ".rig" + hostile,
		Username:   user,
		Agent:      "cgminer" + hostile,
		CreateDate: "1735689600,1",
		Error:      json.RawMessage(`"bad` + `\u001b[2J"`),
		Result:     false,
	})}, true)

	req := httptest.NewRequest(http.MethodGet, "/shares?limit=10", nil)
	rec := httptest.NewRecorder()
	handleShares(rec, req)
	v := decodeAny(t, rec.Body.Bytes())
	if bad := unsafeStrings(v); len(bad) > 0 {
		t.Fatalf("control bytes in /shares: %q", bad)
	}
	resp := getShares(t, map[string]string{"limit": "10"})
	if len(resp.Shares) != 1 {
		t.Fatalf("shares = %d, want 1", len(resp.Shares))
	}
	s := resp.Shares[0]
	if s.Agent != "cgminer" || s.Workername != user+".rig" || s.Worker != "rig" {
		t.Errorf("agent %q workername %q worker %q", s.Agent, s.Workername, s.Worker)
	}
	if s.RejectReason == nil || *s.RejectReason != "bad" {
		t.Errorf("reject-reason %v", s.RejectReason)
	}
}

func TestUsersStripsControlBytesFromWorkerNames(t *testing.T) {
	env := newUsersEnv(t)
	body, _ := json.Marshal(map[string]any{
		"hashrate1m": "1", "lastshare": 1793000000, "shares": 1,
		"worker": []any{map[string]any{"workername": usersAddrA + ".rig" + hostile, "shares": 1}},
	})
	env.writeUser(usersAddrA, string(body))

	rec := httptest.NewRecorder()
	handleUsers(rec, httptest.NewRequest(http.MethodGet, "/users?workers=1", nil))
	v := decodeAny(t, rec.Body.Bytes())
	if bad := unsafeStrings(v); len(bad) > 0 {
		t.Fatalf("control bytes in /users: %q", bad)
	}
	if !strings.Contains(rec.Body.String(), usersAddrA+`.rig"`) {
		t.Fatalf("cleaned worker name missing: %s", rec.Body.String())
	}
}

func TestUserFileStripsControlBytes(t *testing.T) {
	dir := useTempUserLogDir(t)
	const addr = "qzxq7lc575az8tw357ck50wdl7cmn4lc2v9kp3rz4u"
	body, _ := json.Marshal(map[string]any{
		"shares": 1,
		"worker": []any{map[string]any{"workername": addr + ".rig" + hostile}},
	})
	if err := os.WriteFile(filepath.Join(dir, addr), body, 0o644); err != nil {
		t.Fatal(err)
	}
	rec := httptest.NewRecorder()
	handleUserFile(rec, httptest.NewRequest(http.MethodGet, "/user-file?user="+addr, nil))
	v := decodeAny(t, rec.Body.Bytes())
	if bad := unsafeStrings(v); len(bad) > 0 {
		t.Fatalf("control bytes in /user-file: %q", bad)
	}
	if !strings.Contains(rec.Body.String(), addr+`.rig"`) {
		t.Fatalf("cleaned worker name missing: %s", rec.Body.String())
	}
}

func TestTailStripsControlBytes(t *testing.T) {
	dir := t.TempDir()
	orig := logPath
	logPath = filepath.Join(dir, "cashstratum.log")
	t.Cleanup(func() { logPath = orig })
	line := "[2026-01-01 00:00:00.000] NiceHash detected from useragent 'nh" + hostile + "\xff" +
		"' for client 7, applied difficulty 500000\n"
	if err := os.WriteFile(logPath, []byte(line), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, target := range []string{"/tail?lines=5", "/grep?pattern=NiceHash"} {
		rec := httptest.NewRecorder()
		req := httptest.NewRequest(http.MethodGet, target, nil)
		if strings.HasPrefix(target, "/tail") {
			handleTail(rec, req)
		} else {
			handleGrep(rec, req)
		}
		v := decodeAny(t, rec.Body.Bytes())
		if bad := unsafeStrings(v); len(bad) > 0 {
			t.Fatalf("control bytes in %s: %q", target, bad)
		}
		if !strings.Contains(rec.Body.String(), "useragent 'nh?'") {
			t.Fatalf("%s: cleaned line missing: %s", target, rec.Body.String())
		}
	}
}
