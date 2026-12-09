// Package textsafe makes untrusted strings safe to print on a terminal or to
// hand to a client that may. Miners choose their user agent and worker name,
// so anything derived from them can carry control bytes or escape sequences
// that a terminal would act on.
package textsafe

import (
	"strings"
	"unicode/utf8"
)

const (
	esc = 0x1b
	bel = 0x07
	del = 0x7f

	c1CSI = 0x9b
	c1ST  = 0x9c
	c1DCS = 0x90
	c1SOS = 0x98
	c1OSC = 0x9d
	c1PM  = 0x9e
	c1APC = 0x9f
)

// Clean returns s with every control character and terminal escape sequence
// removed:
//
//   - ESC-introduced sequences are removed whole: CSI (ESC [ params final),
//     the string sequences OSC, DCS, SOS, PM and APC (ESC ] P X ^ _ up to BEL,
//     ESC \ or ST; an unterminated one runs to the end of s), and two- or
//     three-byte escapes such as ESC c or ESC ( B. A CSI that breaks off
//     before its final byte ends there, so it never swallows the text after.
//   - C1 controls U+0080..U+009F are removed; U+009B, U+0090, U+0098, U+009D,
//     U+009E and U+009F introduce the same sequences as their ESC forms.
//   - Other C0 controls and DEL are removed, except TAB, which becomes a
//     space.
//   - Invalid UTF-8 bytes become '?', except a stray byte 0x80..0x9F, which is
//     treated as the C1 control of that value.
//
// Printable Unicode is kept. A string that is already clean is returned as
// is, without allocating.
func Clean(s string) string {
	if isClean(s) {
		return s
	}
	var b strings.Builder
	b.Grow(len(s))
	for i := 0; i < len(s); {
		c, n := next(s, i)
		switch {
		case c == esc:
			i = skipEsc(s, i+n)
		case c >= 0x80 && c <= 0x9f:
			i = skipC1(s, c, i+n)
		case c == '\t':
			b.WriteByte(' ')
			i += n
		case c < 0x20 || c == del:
			i += n
		case c == utf8.RuneError && n == 1:
			b.WriteByte('?')
			i++
		default:
			b.WriteString(s[i : i+n])
			i += n
		}
	}
	return b.String()
}

// isClean reports whether Clean would return s unchanged.
func isClean(s string) bool {
	for i := 0; i < len(s); {
		c := s[i]
		if c < utf8.RuneSelf {
			if c < 0x20 || c == del {
				return false
			}
			i++
			continue
		}
		r, n := utf8.DecodeRuneInString(s[i:])
		if (r == utf8.RuneError && n == 1) || (r >= 0x80 && r <= 0x9f) {
			return false
		}
		i += n
	}
	return true
}

// next decodes the character at s[i]. A byte that is not valid UTF-8 comes
// back as its own value when it lies in the C1 range, else as RuneError, with
// width 1 in both cases.
func next(s string, i int) (rune, int) {
	if s[i] < utf8.RuneSelf {
		return rune(s[i]), 1
	}
	r, n := utf8.DecodeRuneInString(s[i:])
	if r == utf8.RuneError && n == 1 && s[i] >= 0x80 && s[i] <= 0x9f {
		return rune(s[i]), 1
	}
	return r, n
}

// skipEsc returns the index just past the sequence whose ESC ended at i.
func skipEsc(s string, i int) int {
	if i >= len(s) {
		return i
	}
	switch c := s[i]; {
	case c == '[':
		return skipCSI(s, i+1)
	case c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_':
		return skipString(s, i+1)
	case c >= 0x20 && c <= 0x2f:
		// nF escape: intermediates, then one final byte.
		for i < len(s) && s[i] >= 0x20 && s[i] <= 0x2f {
			i++
		}
		if i < len(s) && s[i] >= 0x30 && s[i] <= 0x7e {
			i++
		}
		return i
	case c >= 0x30 && c <= 0x7e:
		return i + 1
	}
	return i
}

// skipC1 returns the index just past the C1 control c (ending at i) and the
// sequence it introduces, if any.
func skipC1(s string, c rune, i int) int {
	switch c {
	case c1CSI:
		return skipCSI(s, i)
	case c1DCS, c1SOS, c1OSC, c1PM, c1APC:
		return skipString(s, i)
	}
	return i
}

// skipCSI skips CSI parameter and intermediate bytes and the final byte. If
// the sequence breaks off, it stops before the offending byte.
func skipCSI(s string, i int) int {
	for i < len(s) && s[i] >= 0x30 && s[i] <= 0x3f {
		i++
	}
	for i < len(s) && s[i] >= 0x20 && s[i] <= 0x2f {
		i++
	}
	if i < len(s) && s[i] >= 0x40 && s[i] <= 0x7e {
		i++
	}
	return i
}

// skipString skips a control string up to and including its terminator: BEL,
// ESC \, or ST (U+009C or a raw 0x9C byte). Unterminated, it runs to the end.
func skipString(s string, i int) int {
	for i < len(s) {
		c, n := next(s, i)
		switch {
		case c == bel || c == c1ST:
			return i + n
		case c == esc && i+1 < len(s) && s[i+1] == '\\':
			return i + 2
		}
		i += n
	}
	return i
}

// CleanTree cleans every string in a value decoded from JSON into interface{}
// form, map keys included, in place where it can. It returns the cleaned
// value, which the caller must use for a top-level string.
func CleanTree(v interface{}) interface{} {
	switch t := v.(type) {
	case string:
		return Clean(t)
	case []interface{}:
		for i := range t {
			t[i] = CleanTree(t[i])
		}
	case map[string]interface{}:
		var renamed map[string]interface{}
		for k, val := range t {
			t[k] = CleanTree(val)
			if ck := Clean(k); ck != k {
				if renamed == nil {
					renamed = map[string]interface{}{}
				}
				renamed[ck] = t[k]
				delete(t, k)
			}
		}
		for k, val := range renamed {
			if _, taken := t[k]; !taken {
				t[k] = val
			}
		}
	}
	return v
}

// Lines cleans each element of lines in place and returns it.
func Lines(lines []string) []string {
	for i, l := range lines {
		lines[i] = Clean(l)
	}
	return lines
}
