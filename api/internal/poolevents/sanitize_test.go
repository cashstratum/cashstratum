package poolevents

import "testing"

func TestPoolBlockEventCleansWorkerStrings(t *testing.T) {
	rig := "r\x1b[2Jig"
	ev := NewPoolBlockEvent("id", 1, "qq.r\x1b[2Jig", "q\u009b31mq", &rig)
	if ev.WorkerName != "qq.rig" || ev.Username != "qq" || ev.Worker == nil || *ev.Worker != "rig" {
		t.Fatalf("got workername %q username %q worker %v", ev.WorkerName, ev.Username, ev.Worker)
	}
	if rig != "r\x1b[2Jig" {
		t.Fatal("caller's worker string was modified")
	}
	reason := "bad\x07"
	if r := NewPoolBlockRejectedEvent("id", 1, &reason); r.Reason == nil || *r.Reason != "bad" {
		t.Fatalf("reason %v", r.Reason)
	}
}
