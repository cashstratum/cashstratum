package textsafe

import (
	"testing"
	"unicode/utf8"
)

// Safe reports whether s holds no control character, no ESC and only valid
// UTF-8: the property Clean guarantees.
func Safe(s string) bool {
	if !utf8.ValidString(s) {
		return false
	}
	for _, r := range s {
		if r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f) {
			return false
		}
	}
	return true
}

func TestClean(t *testing.T) {
	cases := []struct{ name, in, want string }{
		{"clean ascii", "bc1q.rig-01", "bc1q.rig-01"},
		{"clean utf8", "minério.ñandú-☃", "minério.ñandú-☃"},
		{"replacement char kept", "a�b", "a�b"},
		{"clear screen", "a\x1b[2Jb", "ab"},
		{"cursor home", "a\x1b[Hb", "ab"},
		{"sgr colour", "\x1b[31mred\x1b[0m", "red"},
		{"private csi", "a\x1b[?1049hb", "ab"},
		{"osc title bel", "a\x1b]0;pwned\x07b", "ab"},
		{"osc title st", "a\x1b]0;pwned\x1b\\b", "ab"},
		{"osc hyperlink", "\x1b]8;;http://x\x1b\\link\x1b]8;;\x1b\\", "link"},
		{"osc unterminated", "a\x1b]0;rest", "a"},
		{"dcs", "a\x1bPq#0\x1b\\b", "ab"},
		{"apc", "a\x1b_hidden\x07b", "ab"},
		{"esc c reset", "a\x1bcb", "ab"},
		{"charset", "a\x1b(Bb", "ab"},
		{"lone esc", "ab\x1b", "ab"},
		{"broken csi keeps tail", "a\x1b[12\x01bc", "abc"},
		{"carriage return", "rig\roverwrite", "rigoverwrite"},
		{"newline", "line1\nline2", "line1line2"},
		{"tab", "a\tb", "a b"},
		{"nul", "a\x00b", "ab"},
		{"backspace", "abc\x08\x08x", "abcx"},
		{"del", "a\x7fb", "ab"},
		{"c1 csi utf8", "a\u009b2Jb", "ab"},
		{"c1 csi raw byte", "a\x9b31mb", "ab"},
		{"c1 osc utf8", "a\u009d0;t\u009cb", "ab"},
		{"c1 nel", "a\u0085b", "ab"},
		{"invalid utf8", "a\xff\xfeb", "a??b"},
		{"truncated rune", "a\xe2\x98", "a?"}, // the stray 0x98 is read as C1 SOS
		{"overlong", "a\xc0\xafb", "a??b"},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			got := Clean(c.in)
			if got != c.want {
				t.Errorf("Clean(%q) = %q, want %q", c.in, got, c.want)
			}
			if !Safe(got) {
				t.Errorf("Clean(%q) = %q is not safe", c.in, got)
			}
			if again := Clean(got); again != got {
				t.Errorf("Clean not idempotent: %q -> %q", got, again)
			}
		})
	}
}

func TestCleanNoAllocWhenClean(t *testing.T) {
	s := "bitcoincash:qq.rig-ñ"
	if n := testing.AllocsPerRun(100, func() { _ = Clean(s) }); n != 0 {
		t.Fatalf("Clean allocated %v times on a clean string", n)
	}
}

func TestCleanAllBytes(t *testing.T) {
	for b := 0; b < 256; b++ {
		for _, in := range []string{string([]byte{byte(b)}), "x" + string([]byte{byte(b)}) + "[2Jy"} {
			if out := Clean(in); !Safe(out) {
				t.Fatalf("Clean(%q) = %q is not safe", in, out)
			}
		}
	}
}

func TestCleanTree(t *testing.T) {
	v := map[string]interface{}{
		"workername": "a.\x1b[2Jrig",
		"k\x1b[1m":   "v",
		"list":       []interface{}{"x\ry", 1.5, map[string]interface{}{"agent": "\x1b]0;t\x07cgminer"}},
	}
	out := CleanTree(v).(map[string]interface{})
	if out["workername"] != "a.rig" {
		t.Errorf("workername = %q", out["workername"])
	}
	if out["k"] != "v" {
		t.Errorf("key not cleaned: %v", out)
	}
	list := out["list"].([]interface{})
	if list[0] != "xy" || list[2].(map[string]interface{})["agent"] != "cgminer" {
		t.Errorf("list = %#v", list)
	}
	if CleanTree("\x1b[31mraw") != "raw" {
		t.Error("top-level string not cleaned")
	}
}
