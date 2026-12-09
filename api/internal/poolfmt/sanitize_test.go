package poolfmt

import (
	"strings"
	"testing"
)

func hasControl(s string) bool {
	return strings.ContainsFunc(s, func(r rune) bool {
		return r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f)
	})
}

func TestParseBodyCleansClientStrings(t *testing.T) {
	cases := []struct {
		line  string
		kind  Kind
		field func(Event) string
		want  string
	}{
		{
			"Authorised client 7 1.2.3.4 worker qq.\x1b[2Jrig as user qq\x1b]0;x\x07 with diff 1",
			KindAuthorised, func(e Event) string { return e.Worker + "|" + e.User }, "qq.rig|qq",
		},
		{
			"NiceHash detected from useragent 'nh\x1b[31m\x9b2Jagent' for client 7, applied difficulty 500000",
			KindRentalDetected, func(e Event) string { return e.Message }, "nhagent",
		},
		{
			"Client 7 workername 'qq.\u009b2Jrig' matched pattern 'rig', applied difficulty 9",
			KindPatternDiff, func(e Event) string { return e.Worker }, "qq.rig",
		},
		{
			"Solved and confirmed block 100 by qq.r\x1b[Hig",
			KindSolved, func(e Event) string { return e.Worker }, "qq.rig",
		},
		{
			"Worker qq.r\x1b[2Jig:{\"workername\":\"qq.r\\u001b[2Jig\",\"hashrate1m\":\"1\",\"rejected\":1,\"lastrejectreason\":\"bad\\u0007\"}",
			KindWorker, func(e Event) string { return e.Name + "|" + e.WStat.Name + "|" + e.WStat.Reject.LastReason.V }, "qq.rig|qq.rig|bad",
		},
	}
	for _, c := range cases {
		ev := ParseBody(c.line)
		if ev.Kind != c.kind {
			t.Errorf("%q: kind %v, want %v", c.line, ev.Kind, c.kind)
			continue
		}
		got := c.field(ev)
		if got != c.want {
			t.Errorf("%q: got %q, want %q", c.line, got, c.want)
		}
		if strings.ContainsRune(got, 0x1b) || hasControl(got) {
			t.Errorf("%q: control bytes survive in %q", c.line, got)
		}
	}
}

func TestParseSharelogLineCleansAgent(t *testing.T) {
	line := `{"workinfoid":1,"clientid":2,"result":true,"workername":"qq.\u001b[2Jrig","username":"qq\r","agent":"cgminer\u001b]0;pwn\u0007/4.11\u009b2J"}`
	s, err := ParseSharelogLine(line)
	if err != nil {
		t.Fatal(err)
	}
	if s.WorkerName != "qq.rig" || s.UserName != "qq" || s.Agent != "cgminer/4.11" {
		t.Fatalf("got worker %q user %q agent %q", s.WorkerName, s.UserName, s.Agent)
	}
}

func TestParseUserFileCleansWorkerNames(t *testing.T) {
	js := `{"hashrate1m":"1","shares":1,"worker":[{"workername":"qq.\u001b[31mrig","hashrate1m":"1","lastdisconnectreason":"x\u001b[2J"}]}`
	u, err := ParseUserFile(strings.NewReader(js))
	if err != nil {
		t.Fatal(err)
	}
	if len(u.Worker) != 1 || u.Worker[0].Name != "qq.rig" || u.Worker[0].LastDisconnectReason.V != "x" {
		t.Fatalf("got %+v", u.Worker)
	}
}

func TestParseSolveHeaderCleansFinder(t *testing.T) {
	h, err := ParseSolveHeader(strings.NewReader("# height: 5\n# finder: qq.\x1b[2Jrig\n"))
	if err != nil {
		t.Fatal(err)
	}
	if h.Finder != "qq.rig" {
		t.Fatalf("finder %q", h.Finder)
	}
}
